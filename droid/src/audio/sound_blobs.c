/*
 * DroidNew - sound data import.
 *
 * The ROM stores instrument banks (sound_data.ctl) as big-endian structures
 * with 32-bit offsets.  The game's audio loader expects them in the *native*
 * layout (64-bit pointers, little endian) with offsets in the pointer fields,
 * so we rebuild every bank here using the game's own struct definitions.
 * Sample data (sound_data.tbl) and sequences are byte streams and are copied.
 */
#include <ultra64.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "audio/internal.h"
#include "droid/assets.h"
#include "droid/platform.h"

#define CTL_CAP   (512 * 1024)
#define TBL_CAP   (2400 * 1024)
#define MUSIC_CAP (256 * 1024)

ALIGNED16 u8 gSoundDataADSR[CTL_CAP];
ALIGNED16 u8 gSoundDataRaw[TBL_CAP];
ALIGNED16 u8 gMusicData[MUSIC_CAP];
ALIGNED16 u8 gBankSetsData[0x100];

static u32 rd32(const u8 *p) {
    return (u32) p[0] << 24 | (u32) p[1] << 16 | (u32) p[2] << 8 | p[3];
}
static u16 rd16(const u8 *p) {
    return (u16) (p[0] << 8 | p[1]);
}
static f32 rdf32(const u8 *p) {
    u32 v = rd32(p);
    f32 f;
    memcpy(&f, &v, 4);
    return f;
}

/* ----------------------------------------------------------- bank builder */

struct Memo {
    u32 from;
    u32 to;
};

struct Builder {
    const u8 *src;     /* big endian bank body */
    u32 srcLen;
    u8 *out;           /* native bank body */
    u32 outLen;
    u32 cap;
    struct Memo memo[4][256];
    int memoCount[4];
    bool error;
};

enum { MEMO_SAMPLE, MEMO_ENV, MEMO_LOOP, MEMO_BOOK };

static u32 alloc_out(struct Builder *b, u32 size, u32 align) {
    u32 at = (b->outLen + align - 1) & ~(align - 1);
    if (at + size > b->cap) {
        b->error = true;
        return 0;
    }
    memset(b->out + at, 0, size);
    b->outLen = at + size;
    return at;
}

static int memo_find(struct Builder *b, int kind, u32 from, u32 *to) {
    int i;
    for (i = 0; i < b->memoCount[kind]; i++) {
        if (b->memo[kind][i].from == from) {
            *to = b->memo[kind][i].to;
            return 1;
        }
    }
    return 0;
}

static void memo_add(struct Builder *b, int kind, u32 from, u32 to) {
    if (b->memoCount[kind] < 256) {
        b->memo[kind][b->memoCount[kind]].from = from;
        b->memo[kind][b->memoCount[kind]].to = to;
        b->memoCount[kind]++;
    } else {
        b->error = true;
    }
}

static bool src_ok(struct Builder *b, u32 off, u32 len) {
    if (off + len > b->srcLen) {
        b->error = true;
        return false;
    }
    return true;
}

#define PTR_FROM_OFF(off) ((void *) (uintptr_t) (off))

static u32 conv_envelope(struct Builder *b, u32 off) {
    u32 to, n = 0, at;
    if (memo_find(b, MEMO_ENV, off, &to)) {
        return to;
    }
    /* envelopes stay big-endian (the engine byte-swaps them when reading) */
    for (;;) {
        s16 delay;
        if (!src_ok(b, off + n * 4, 4)) {
            return 0;
        }
        delay = (s16) rd16(b->src + off + n * 4);
        n++;
        if (delay == 0 || delay == -1 || delay == -2 || delay == -3 || n > 64) {
            break;
        }
    }
    at = alloc_out(b, n * 4, 8);
    if (!b->error) {
        memcpy(b->out + at, b->src + off, n * 4);
    }
    memo_add(b, MEMO_ENV, off, at);
    return at;
}

static u32 conv_loop(struct Builder *b, u32 off) {
    u32 to, at, i;
    struct AdpcmLoop *loop;
    if (memo_find(b, MEMO_LOOP, off, &to)) {
        return to;
    }
    if (!src_ok(b, off, 16)) {
        return 0;
    }
    at = alloc_out(b, sizeof(struct AdpcmLoop), 8);
    if (b->error) {
        return 0;
    }
    loop = (struct AdpcmLoop *) (b->out + at);
    loop->start = rd32(b->src + off);
    loop->end = rd32(b->src + off + 4);
    loop->count = rd32(b->src + off + 8);
    loop->pad = rd32(b->src + off + 12);
    if (loop->count != 0 && src_ok(b, off + 16, 32)) {
        for (i = 0; i < 16; i++) {
            loop->state[i] = (s16) rd16(b->src + off + 16 + i * 2);
        }
    }
    memo_add(b, MEMO_LOOP, off, at);
    return at;
}

static u32 conv_book(struct Builder *b, u32 off) {
    u32 to, at, i, n;
    s32 order, npred;
    struct AdpcmBook *book;
    if (memo_find(b, MEMO_BOOK, off, &to)) {
        return to;
    }
    if (!src_ok(b, off, 8)) {
        return 0;
    }
    order = (s32) rd32(b->src + off);
    npred = (s32) rd32(b->src + off + 4);
    if (order < 0 || order > 8 || npred < 0 || npred > 16) {
        b->error = true;
        return 0;
    }
    n = 8 * order * npred;
    if (!src_ok(b, off + 8, n * 2)) {
        return 0;
    }
    at = alloc_out(b, 8 + n * 2 + 16, 8);
    if (b->error) {
        return 0;
    }
    book = (struct AdpcmBook *) (b->out + at);
    book->order = order;
    book->npredictors = npred;
    for (i = 0; i < n; i++) {
        book->book[i] = (s16) rd16(b->src + off + 8 + i * 2);
    }
    memo_add(b, MEMO_BOOK, off, at);
    return at;
}

static u32 conv_sample(struct Builder *b, u32 off) {
    u32 to, at, loopOff, bookOff;
    struct AudioBankSample *s;
    if (memo_find(b, MEMO_SAMPLE, off, &to)) {
        return to;
    }
    if (!src_ok(b, off, 20)) {
        return 0;
    }
    at = alloc_out(b, sizeof(struct AudioBankSample), 8);
    if (b->error) {
        return 0;
    }
    memo_add(b, MEMO_SAMPLE, off, at); /* before recursing */
    loopOff = conv_loop(b, rd32(b->src + off + 8));
    bookOff = conv_book(b, rd32(b->src + off + 12));
    s = (struct AudioBankSample *) (b->out + at); /* out may not move, but re-derive anyway */
    s->unused = b->src[off];
    s->loaded = b->src[off + 1];
    s->sampleAddr = PTR_FROM_OFF(rd32(b->src + off + 4));
    s->loop = PTR_FROM_OFF(loopOff);
    s->book = PTR_FROM_OFF(bookOff);
    s->sampleSize = rd32(b->src + off + 16);
    return at;
}

static void conv_sound(struct Builder *b, struct AudioBankSound *dst, u32 off) {
    u32 sampleOff;
    if (!src_ok(b, off, 8)) {
        return;
    }
    sampleOff = rd32(b->src + off);
    dst->tuning = rdf32(b->src + off + 4);
    dst->sample = sampleOff ? PTR_FROM_OFF(conv_sample(b, sampleOff)) : NULL;
}

static u32 conv_instrument(struct Builder *b, u32 off) {
    u32 at = alloc_out(b, sizeof(struct Instrument), 8);
    u32 env;
    struct AudioBankSound low, normal, high;
    struct Instrument *ins;
    if (b->error || !src_ok(b, off, 32)) {
        return 0;
    }
    env = conv_envelope(b, rd32(b->src + off + 4));
    conv_sound(b, &low, off + 8);
    conv_sound(b, &normal, off + 16);
    conv_sound(b, &high, off + 24);
    ins = (struct Instrument *) (b->out + at);
    ins->loaded = b->src[off];
    ins->normalRangeLo = b->src[off + 1];
    ins->normalRangeHi = b->src[off + 2];
    ins->releaseRate = b->src[off + 3];
    ins->envelope = PTR_FROM_OFF(env);
    ins->lowNotesSound = low;
    ins->normalNotesSound = normal;
    ins->highNotesSound = high;
    return at;
}

static u32 conv_drum(struct Builder *b, u32 off) {
    u32 at = alloc_out(b, sizeof(struct Drum), 8);
    u32 env;
    struct AudioBankSound snd;
    struct Drum *d;
    if (b->error || !src_ok(b, off, 16)) {
        return 0;
    }
    conv_sound(b, &snd, off + 4);
    env = conv_envelope(b, rd32(b->src + off + 12));
    d = (struct Drum *) (b->out + at);
    d->releaseRate = b->src[off];
    d->pan = b->src[off + 1];
    d->loaded = b->src[off + 2];
    d->sound = snd;
    d->envelope = PTR_FROM_OFF(env);
    return at;
}

/* Converts one bank body. Returns native body length or 0 on error. */
static u32 convert_bank(const u8 *src, u32 srcLen, u32 numInst, u32 numDrums, u8 *out, u32 cap) {
    struct Builder *b = calloc(1, sizeof(struct Builder));
    u32 headerSize = sizeof(struct Drum **) + numInst * sizeof(struct Instrument *);
    u32 i, result;
    u32 drumTableBe;
    b->src = src;
    b->srcLen = srcLen;
    b->out = out;
    b->cap = cap;

    alloc_out(b, headerSize, 16);
    drumTableBe = rd32(src);

    for (i = 0; i < numInst; i++) {
        u32 insBe = rd32(src + 4 + i * 4);
        u32 ins = insBe ? conv_instrument(b, insBe) : 0;
        ((struct AudioBank *) out)->instruments[i] = insBe ? PTR_FROM_OFF(ins) : NULL;
    }
    if (drumTableBe != 0 && numDrums > 0) {
        u32 table = alloc_out(b, numDrums * sizeof(struct Drum *), 8);
        ((struct AudioBank *) out)->drums = PTR_FROM_OFF(table);
        for (i = 0; i < numDrums; i++) {
            u32 drumBe = rd32(src + drumTableBe + i * 4);
            u32 drum = drumBe ? conv_drum(b, drumBe) : 0;
            ((struct Drum **) (out + table))[i] = drumBe ? PTR_FROM_OFF(drum) : NULL;
        }
    } else {
        ((struct AudioBank *) out)->drums = NULL;
    }
    result = b->error ? 0 : b->outLen;
    free(b);
    return result;
}

/* ----------------------------------------------------------------- install */

static bool install_ctl(const u8 *ctl, u32 ctlLen) {
    ALSeqFile *hdr = (ALSeqFile *) gSoundDataADSR;
    u32 count = rd16(ctl + 2);
    u32 at = (u32) (offsetof(ALSeqFile, seqArray) + count * sizeof(ALSeqData));
    u32 i;
    at = (at + 15) & ~15u;
    hdr->revision = (s16) rd16(ctl);
    hdr->seqCount = (s16) count;
    for (i = 0; i < count; i++) {
        u32 off = rd32(ctl + 4 + i * 8);
        u32 len = rd32(ctl + 8 + i * 8);
        u32 numInst, numDrums, body;
        if (off + len > ctlLen || len < 16) {
            return false;
        }
        numInst = rd32(ctl + off);
        numDrums = rd32(ctl + off + 4);
        if (at + 16 >= CTL_CAP) {
            return false;
        }
        ((u32 *) (gSoundDataADSR + at))[0] = numInst;
        ((u32 *) (gSoundDataADSR + at))[1] = numDrums;
        body = convert_bank(ctl + off + 16, len - 16, numInst, numDrums, gSoundDataADSR + at + 16,
                            CTL_CAP - at - 16 - 64);
        if (body == 0) {
            platform_log("sound: bank %u conversion failed", i);
            return false;
        }
        hdr->seqArray[i].offset = (u8 *) (uintptr_t) at;
        hdr->seqArray[i].len = (s32) (16 + body);
        at = (at + 16 + body + 15) & ~15u;
    }
    return true;
}

static bool install_tbl(const u8 *tbl, u32 tblLen) {
    ALSeqFile *hdr = (ALSeqFile *) gSoundDataRaw;
    u32 count = rd16(tbl + 2);
    u32 h = (u32) (offsetof(ALSeqFile, seqArray) + count * sizeof(ALSeqData));
    u32 i;
    h = (h + 15) & ~15u;
    if (h + tblLen > TBL_CAP) {
        return false;
    }
    memcpy(gSoundDataRaw + h, tbl, tblLen);
    hdr->revision = (s16) rd16(tbl);
    hdr->seqCount = (s16) count;
    for (i = 0; i < count; i++) {
        hdr->seqArray[i].offset = (u8 *) (uintptr_t) (h + rd32(tbl + 4 + i * 8));
        hdr->seqArray[i].len = (s32) rd32(tbl + 8 + i * 8);
    }
    return true;
}

static bool install_sequences(const u8 *rom, u32 romSize) {
    u32 first = (u32) gDroidSoundLayout.seqFirst;
    u32 base = 0, s, count, i, at, end = 0;
    ALSeqFile *hdr = (ALSeqFile *) gMusicData;
    const u8 *sets;

    /* find the sequence file header that precedes the first known sequence */
    for (s = first & ~15u; s + 0x10000 > first && s >= 16; s -= 16) {
        if (rd16(rom + s) == 3 && rd16(rom + s + 2) > 1 && rd16(rom + s + 2) < 64
            && rd32(rom + s + 12) == first - s) {
            base = s;
            break;
        }
    }
    if (base == 0) {
        platform_log("sound: sequence header not found");
        return false;
    }
    count = rd16(rom + base + 2);
    at = (u32) (offsetof(ALSeqFile, seqArray) + count * sizeof(ALSeqData));
    at = (at + 15) & ~15u;
    hdr->revision = 3;
    hdr->seqCount = (s16) count;
    for (i = 0; i < count; i++) {
        u32 off = rd32(rom + base + 4 + i * 8);
        u32 len = rd32(rom + base + 8 + i * 8);
        if (base + off + len > romSize || at + len > MUSIC_CAP) {
            return false;
        }
        memcpy(gMusicData + at, rom + base + off, len);
        hdr->seqArray[i].offset = (u8 *) (uintptr_t) at;
        hdr->seqArray[i].len = (s32) len;
        at = (at + len + 15) & ~15u;
        if (off + len > end) {
            end = off + len;
        }
    }

    /* bank sets follow the sequence data: u16 offset table + byte lists */
    sets = rom + base + ((end + 15) & ~15u);
    memcpy(gBankSetsData, sets, 0x100);
    for (i = 0; i < count; i++) {
        ((u16 *) gBankSetsData)[i] = rd16(sets + i * 2);
    }
    return true;
}

bool droid_sound_install(const uint8_t *rom, uint32_t romSize) {
    const struct DroidSoundLayout *L = &gDroidSoundLayout;
    if ((u32) (L->ctlOffset + L->ctlSize) > romSize || (u32) (L->tblOffset + L->tblSize) > romSize) {
        return false;
    }
    if (!install_ctl(rom + L->ctlOffset, L->ctlSize)) {
        platform_log("sound: ctl install failed");
        return false;
    }
    if (!install_tbl(rom + L->tblOffset, L->tblSize)) {
        platform_log("sound: tbl install failed");
        return false;
    }
    return install_sequences(rom, romSize);
}
