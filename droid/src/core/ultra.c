/*
 * DroidNew - libultra replacement.
 *
 * The game keeps calling the N64 OS API; this file implements it on top of the
 * host.  The whole game runs on a single native thread: whenever the game
 * blocks on an empty message queue we advance the emulated video interface
 * (droid_vi_retrace), which is exactly what would have woken it up on the N64.
 */
#include <ultra64.h>
#include <PR/os.h>
#include <PR/os_motor.h>
#include <PR/ucode.h>
#include <stdio.h>
#include <string.h>

#include "droid/platform.h"
#include "droid/runtime.h"

u64 osClockRate = 62500000;
u32 osTvType = 1; /* NTSC */
u32 osResetType = 0;
u32 osMemSize = 0x800000;

/* Microcode symbols are only used as opaque pointers in OSTask structures. */
u64 rspF3DBootStart[1], rspF3DBootEnd[1];
u64 rspF3DStart[1], rspF3DEnd[1];
u64 rspF3DDataStart[1], rspF3DDataEnd[1];
u64 rspAspMainStart[1], rspAspMainEnd[1];
u64 rspAspMainDataStart[1], rspAspMainDataEnd[1];

/* ------------------------------------------------------------------ threads */

void osCreateThread(OSThread *thread, OSId id, void (*entry)(void *), void *arg, void *sp, OSPri pri) {
    (void) thread; (void) id; (void) entry; (void) arg; (void) sp; (void) pri;
}
void osStartThread(OSThread *thread) {
    (void) thread;
}
void osSetThreadPri(OSThread *thread, OSPri pri) {
    (void) thread; (void) pri;
}

/* ----------------------------------------------------------------- messages */

void osCreateMesgQueue(OSMesgQueue *mq, OSMesg *msgBuf, s32 count) {
    mq->mtqueue = NULL;
    mq->fullqueue = NULL;
    mq->validCount = 0;
    mq->first = 0;
    mq->msgCount = count;
    mq->msg = msgBuf;
}

s32 osSendMesg(OSMesgQueue *mq, OSMesg msg, s32 flag) {
    (void) flag;
    if (mq == NULL || mq->msg == NULL) {
        return -1;
    }
    if (mq->validCount >= mq->msgCount) {
        return -1;
    }
    mq->msg[(mq->first + mq->validCount) % mq->msgCount] = msg;
    mq->validCount++;
    return 0;
}

s32 osJamMesg(OSMesgQueue *mq, OSMesg msg, s32 flag) {
    (void) flag;
    if (mq->validCount >= mq->msgCount) {
        return -1;
    }
    mq->first = (mq->first + mq->msgCount - 1) % mq->msgCount;
    mq->msg[mq->first] = msg;
    mq->validCount++;
    return 0;
}

s32 osRecvMesg(OSMesgQueue *mq, OSMesg *msg, s32 flag) {
    int guard = 0;
    while (mq->validCount == 0) {
        if (flag == OS_MESG_NOBLOCK) {
            return -1;
        }
        /* Nothing will arrive unless time passes: emulate one VI retrace. */
        droid_vi_retrace();
        if (++guard > 600) {
            platform_log("osRecvMesg: queue %p never received a message", (void *) mq);
            return -1;
        }
    }
    if (msg != NULL) {
        *msg = mq->msg[mq->first];
    }
    mq->first = (mq->first + 1) % mq->msgCount;
    mq->validCount--;
    return 0;
}

void osSetEventMesg(OSEvent e, OSMesgQueue *mq, OSMesg m) {
    (void) e; (void) mq; (void) m;
}
void osViSetEvent(OSMesgQueue *mq, OSMesg m, u32 retraceCount) {
    (void) mq; (void) m; (void) retraceCount;
}

/* -------------------------------------------------------------- cache / mem */

void osInvalDCache(void *p, size_t n) { (void) p; (void) n; }
void osInvalICache(void *p, size_t n) { (void) p; (void) n; }
void osWritebackDCache(void *p, size_t n) { (void) p; (void) n; }
void osWritebackDCacheAll(void) { }

uintptr_t osVirtualToPhysical(void *addr) {
    return (uintptr_t) addr;
}
void *osPhysicalToVirtual(u32 addr) {
    return (void *) (uintptr_t) addr;
}

/* "ROM" addresses in the native build are plain host pointers. */
s32 osPiStartDma(OSIoMesg *mb, s32 priority, s32 direction, uintptr_t devAddr, void *vAddr, size_t nbytes,
                 OSMesgQueue *mq) {
    (void) priority;
    if (direction == OS_READ) {
        memcpy(vAddr, (const void *) devAddr, nbytes);
    } else {
        memcpy((void *) devAddr, vAddr, nbytes);
    }
    if (mq != NULL) {
        osSendMesg(mq, mb, OS_MESG_NOBLOCK);
    }
    return 0;
}

/* ------------------------------------------------------------------- time */

OSTime osGetTime(void) {
    /* 46.875 MHz CPU counter on the N64 (osClockRate * 3 / 4) */
    return (OSTime) (platform_time_us() * 46875ULL / 1000ULL);
}

/* --------------------------------------------------------------------- VI */

void osViBlack(u8 active) { (void) active; }
void osViSetSpecialFeatures(u32 func) { (void) func; }
void osViSwapBuffer(void *vaddr) {
    (void) vaddr;
    gfx_frame_done();
}

/* ----------------------------------------------------------------- EEPROM */

#define EEPROM_SIZE 512
static u8 sEeprom[EEPROM_SIZE];
static int sEepromLoaded;

static void eeprom_path(char *out, size_t n) {
    snprintf(out, n, "%s/sm64_save_file.eep", platform_data_dir());
}

static void eeprom_load(void) {
    char path[512];
    FILE *f;
    if (sEepromLoaded) {
        return;
    }
    sEepromLoaded = 1;
    eeprom_path(path, sizeof(path));
    f = fopen(path, "rb");
    if (f != NULL) {
        fread(sEeprom, 1, EEPROM_SIZE, f);
        fclose(f);
    }
}

s32 osEepromProbe(OSMesgQueue *mq) {
    (void) mq;
    eeprom_load();
    return EEPROM_TYPE_4K;
}

s32 osEepromLongRead(OSMesgQueue *mq, u8 address, u8 *buffer, int nbytes) {
    (void) mq;
    eeprom_load();
    if (address * 8 + nbytes > EEPROM_SIZE) {
        return -1;
    }
    memcpy(buffer, sEeprom + address * 8, nbytes);
    return 0;
}

s32 osEepromLongWrite(OSMesgQueue *mq, u8 address, u8 *buffer, int nbytes) {
    char path[512], tmp[520];
    FILE *f;
    (void) mq;
    eeprom_load();
    if (address * 8 + nbytes > EEPROM_SIZE) {
        return -1;
    }
    memcpy(sEeprom + address * 8, buffer, nbytes);
    /* write atomically: temp file + rename, so a killed app never corrupts saves */
    eeprom_path(path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    f = fopen(tmp, "wb");
    if (f != NULL) {
        fwrite(sEeprom, 1, EEPROM_SIZE, f);
        fclose(f);
        rename(tmp, path);
    }
    return 0;
}

s32 osEepromRead(OSMesgQueue *mq, u8 address, u8 *buffer) {
    return osEepromLongRead(mq, address, buffer, 8);
}
s32 osEepromWrite(OSMesgQueue *mq, u8 address, u8 *buffer) {
    return osEepromLongWrite(mq, address, buffer, 8);
}

/* ------------------------------------------------------------- controllers */

s32 osContInit(OSMesgQueue *mq, u8 *bitpattern, OSContStatus *status) {
    (void) mq;
    *bitpattern = 1;
    status[0].type = CONT_TYPE_NORMAL;
    status[0].status = CONT_CARD_ON; /* a "pak" is inserted: the rumble pak */
    status[0].errnum = 0;
    input_init();
    return 0;
}

s32 osContStartReadData(OSMesgQueue *mq) {
    input_update();
    osSendMesg(mq, (OSMesg) 0, OS_MESG_NOBLOCK);
    return 0;
}

void osContGetReadData(OSContPad *pad) {
    uint16_t buttons;
    int8_t x, y;
    input_get_n64(&buttons, &x, &y);
    pad[0].button = buttons;
    pad[0].stick_x = x;
    pad[0].stick_y = y;
    pad[0].errnum = 0;
}

/* ---------------------------------------------------------- rumble pak */

s32 osMotorInit(OSMesgQueue *mq, OSPfs *pfs, int channel) {
    (void) mq; (void) pfs; (void) channel;
    return gDroidSettings.rumble ? 0 : 1;
}
s32 osMotorStart(OSPfs *pfs) {
    (void) pfs;
    rumble_motor(true);
    return 0;
}
s32 osMotorStop(OSPfs *pfs) {
    (void) pfs;
    rumble_motor(false);
    return 0;
}

/* ------------------------------------------------------------------ audio */

s32 osAiSetFrequency(u32 freq) {
    return (s32) freq;
}
u32 osAiGetLength(void) {
    return (u32) aud_ai_remaining_bytes();
}
s32 osAiSetNextBuffer(void *buf, u32 size) {
    aud_ai_submit((const int16_t *) buf, size);
    return 0;
}
