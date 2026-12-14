/*
 * DroidNew - replacement for src/game/main.c.
 *
 * Defines the globals main.c owned and drives the game with a deterministic
 * single-threaded scheduler:
 *   - the game loop (thread5) runs on the native game thread,
 *   - every time it waits for a vertical blank, droid_vi_retrace() runs the
 *     audio frame (thread4's job), the rumble thread step and the vblank
 *     handlers,
 *   - display lists are rendered synchronously by the GLES renderer.
 */
#include <ultra64.h>
#include <PR/os.h>
#include <string.h>

#include "sm64.h"
#include "buffers/buffers.h"
#include "game/game_init.h"
#include "game/main.h"
#include "game/memory.h"
#include "game/sound_init.h"
#include "game/rumble_init.h"
#include "audio/external.h"
#include "audio/load.h"
#include "segment_symbols.h"

#include "droid/platform.h"
#include "droid/runtime.h"

OSThread gIdleThread;
OSThread gMainThread;
OSThread gGameLoopThread;
OSThread gSoundThread;

OSIoMesg gDmaIoMesg;
OSMesg gMainReceivedMesg;

OSMesgQueue gDmaMesgQueue;
OSMesgQueue gSIEventMesgQueue;
OSMesgQueue gPIMesgQueue;
OSMesgQueue gIntrMesgQueue;
OSMesgQueue gSPTaskMesgQueue;

OSMesg gDmaMesgBuf[1];
OSMesg gPIMesgBuf[32];
OSMesg gSIEventMesgBuf[1];
OSMesg gIntrMesgBuf[16];
OSMesg gUnknownMesgBuf[16];

struct VblankHandler *gVblankHandler1 = NULL;
struct VblankHandler *gVblankHandler2 = NULL;
struct SPTask *gActiveSPTask = NULL;
u32 gNumVblanks = 0;
s8 gResetTimer = 0;
s8 gNmiResetBarsTimer = 0;
s8 gDebugLevelSelect = FALSE;
s8 D_8032C650 = 0;
s8 gShowProfiler = FALSE;
s8 gShowDebugText = FALSE;

static s8 sAudioEnabled = TRUE;
static bool sAudioReady = false;
static bool sResetRequested = false;

extern void thread5_game_loop(void *arg);

void set_vblank_handler(s32 index, struct VblankHandler *handler, OSMesgQueue *queue, OSMesg *msg) {
    handler->queue = queue;
    handler->msg = msg;
    if (index == 1) {
        gVblankHandler1 = handler;
    } else if (index == 2) {
        gVblankHandler2 = handler;
    }
}

void dispatch_audio_sptask(struct SPTask *spTask) {
    if (sAudioEnabled && spTask != NULL) {
        aud_run_task(spTask->task.t.data_ptr, spTask->task.t.data_size);
    }
}

/* Render the frame's display list right away; the "RSP" finishes instantly. */
void exec_display_list(struct SPTask *spTask) {
    if (spTask == NULL) {
        return;
    }
    spTask->state = SPTASK_STATE_RUNNING;
    gfx_run(spTask->task.t.data_ptr);
    spTask->state = SPTASK_STATE_FINISHED_DP;
    if (spTask->msgqueue != NULL) {
        osSendMesg(spTask->msgqueue, spTask->msg, OS_MESG_NOBLOCK);
    }
}

void turn_on_audio(void) {
    sAudioEnabled = TRUE;
}

void turn_off_audio(void) {
    sAudioEnabled = FALSE;
}

void droid_request_reset(void) {
    sResetRequested = true;
}

/* One vertical retrace of the emulated VI (60 Hz NTSC). */
void droid_vi_retrace(void) {
    gNumVblanks++;

    /* Soft reset, as handle_nmi_request() would do on the console. */
    if (sResetRequested && gResetTimer == 0) {
        sResetRequested = false;
        gResetTimer = 1;
        gNmiResetBarsTimer = 0;
        stop_sounds_in_continuous_banks();
        sound_banks_disable(SEQ_PLAYER_SFX, SOUND_BANKS_BACKGROUND);
        fadeout_music(90);
        rumble_stop_all();
    }
    if (gResetTimer > 0 && gResetTimer < 100) {
        gResetTimer++;
    }

    /* thread4: build one audio frame and run it through the software RSP. */
    if (sAudioReady && gResetTimer < 25) {
        struct SPTask *spTask = create_next_audio_frame_task();
        if (spTask != NULL) {
            dispatch_audio_sptask(spTask);
        }
    }

    /* thread6: rumble pak */
    rumble_thread_update_vi();
    rumble_vi_update();

    if (gVblankHandler1 != NULL) {
        osSendMesg(gVblankHandler1->queue, gVblankHandler1->msg, OS_MESG_NOBLOCK);
    }
    if (gVblankHandler2 != NULL) {
        osSendMesg(gVblankHandler2->queue, gVblankHandler2->msg, OS_MESG_NOBLOCK);
    }
}

static void setup_mesg_queues(void) {
    osCreateMesgQueue(&gDmaMesgQueue, gDmaMesgBuf, ARRAY_COUNT(gDmaMesgBuf));
    osCreateMesgQueue(&gSIEventMesgQueue, gSIEventMesgBuf, ARRAY_COUNT(gSIEventMesgBuf));
    osCreateMesgQueue(&gSPTaskMesgQueue, gUnknownMesgBuf, ARRAY_COUNT(gUnknownMesgBuf));
    osCreateMesgQueue(&gIntrMesgQueue, gIntrMesgBuf, ARRAY_COUNT(gIntrMesgBuf));
}

/* The N64 had 4 MB of RDRAM; 64-bit pointers roughly double the game's data sizes. */
#define DROID_POOL_SIZE (32 * 1024 * 1024)
static u8 sDroidPool[DROID_POOL_SIZE] __attribute__((aligned(16)));

static void alloc_pool(void) {
    main_pool_init(sDroidPool, sDroidPool + DROID_POOL_SIZE);
    gEffectsMemoryPool = mem_pool_init(0x4000, MEMORY_POOL_LEFT);
}

int droid_main(void) {
    enum DroidRomStatus st;

    settings_load();

    st = droid_rom_load(platform_rom_path());
    if (st != ROM_OK) {
        platform_log("ROM error: %s", droid_rom_status_string(st));
        return 1;
    }
    if (!droid_assets_install()) {
        platform_log("Asset installation failed");
        return 2;
    }

    gfx_init();
    aud_init();

    setup_mesg_queues();
    alloc_pool();

    /* thread4_sound's initialisation (its loop body runs in droid_vi_retrace) */
    audio_init();
    sound_init();
    sAudioReady = true;

    /* thread5 never returns */
    thread5_game_loop(NULL);
    return 0;
}
