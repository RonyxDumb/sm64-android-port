/*
 * DroidNew - ROM import and runtime asset installation.
 *
 * The binary ships with correctly sized, tagged placeholder arrays instead of
 * Nintendo's textures/demo data (see droid/tools/gen_assets.py).  At start-up
 * we verify the user's ROM, locate every tagged placeholder inside our own
 * loaded image and copy the real bytes over it.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <link.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "droid/assets.h"
#include "droid/platform.h"
#include "droid/runtime.h"

bool droid_sound_install(const uint8_t *rom, uint32_t romSize);

static uint8_t *sRom;
static uint32_t sRomSize;

struct DroidSkybox *gDroidSkyboxes;

void droid_register_skybox(struct DroidSkybox *sb) {
    sb->next = gDroidSkyboxes;
    gDroidSkyboxes = sb;
}

/* ------------------------------------------------------------------ SHA-1 */

static uint32_t rol(uint32_t v, int n) {
    return (v << n) | (v >> (32 - n));
}

void droid_sha1(const uint8_t *data, uint32_t len, uint8_t out[20]) {
    uint32_t h[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
    uint64_t bitLen = (uint64_t) len * 8;
    uint32_t total = ((len + 8) / 64 + 1) * 64;
    uint32_t off;
    for (off = 0; off < total; off += 64) {
        uint8_t block[64];
        uint32_t w[80], a, b, c, d, e, i;
        for (i = 0; i < 64; i++) {
            uint32_t p = off + i;
            if (p < len) {
                block[i] = data[p];
            } else if (p == len) {
                block[i] = 0x80;
            } else if (p >= total - 8) {
                block[i] = (uint8_t) (bitLen >> (8 * (total - 1 - p)));
            } else {
                block[i] = 0;
            }
        }
        for (i = 0; i < 16; i++) {
            w[i] = (uint32_t) block[i * 4] << 24 | (uint32_t) block[i * 4 + 1] << 16
                   | (uint32_t) block[i * 4 + 2] << 8 | block[i * 4 + 3];
        }
        for (i = 16; i < 80; i++) {
            w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }
        a = h[0]; b = h[1]; c = h[2]; d = h[3]; e = h[4];
        for (i = 0; i < 80; i++) {
            uint32_t f, k, t;
            if (i < 20) {
                f = (b & c) | (~b & d); k = 0x5A827999;
            } else if (i < 40) {
                f = b ^ c ^ d; k = 0x6ED9EBA1;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC;
            } else {
                f = b ^ c ^ d; k = 0xCA62C1D6;
            }
            t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    for (int i = 0; i < 5; i++) {
        out[i * 4] = h[i] >> 24;
        out[i * 4 + 1] = h[i] >> 16;
        out[i * 4 + 2] = h[i] >> 8;
        out[i * 4 + 3] = h[i];
    }
}

/* ------------------------------------------------------------------- MIO0 */

static uint32_t be32(const uint8_t *p) {
    return (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3];
}

uint8_t *droid_mio0_decode(const uint8_t *src, uint32_t srcLen, uint32_t *outLen) {
    uint32_t size, compOff, rawOff, bitIdx = 0, outPos = 0;
    uint8_t *out;
    if (srcLen < 16 || memcmp(src, "MIO0", 4) != 0) {
        return NULL;
    }
    size = be32(src + 4);
    compOff = be32(src + 8);
    rawOff = be32(src + 12);
    out = malloc(size ? size : 1);
    if (out == NULL) {
        return NULL;
    }
    while (outPos < size) {
        uint32_t layoutByte = 16 + bitIdx / 8;
        int bit;
        if (layoutByte >= srcLen) {
            break;
        }
        bit = (src[layoutByte] >> (7 - (bitIdx & 7))) & 1;
        bitIdx++;
        if (bit) {
            if (rawOff >= srcLen) {
                break;
            }
            out[outPos++] = src[rawOff++];
        } else {
            uint32_t v, len, dist, i;
            if (compOff + 1 >= srcLen) {
                break;
            }
            v = (uint32_t) src[compOff] << 8 | src[compOff + 1];
            compOff += 2;
            len = (v >> 12) + 3;
            dist = (v & 0xFFF) + 1;
            if (dist > outPos) {
                break;
            }
            for (i = 0; i < len && outPos < size; i++) {
                out[outPos] = out[outPos - dist];
                outPos++;
            }
        }
    }
    if (outPos != size) {
        free(out);
        return NULL;
    }
    *outLen = size;
    return out;
}

/* -------------------------------------------------------------------- ROM */

static const char *kUsSha1 = "9bef1128717f958171a4afac3ed78ee2bb4e86ce";

const char *droid_rom_status_string(enum DroidRomStatus st) {
    switch (st) {
        case ROM_OK: return "OK";
        case ROM_MISSING: return "No ROM selected";
        case ROM_UNREADABLE: return "The ROM file could not be read";
        case ROM_WRONG_VERSION: return "This is not a Super Mario 64 (USA) ROM";
    }
    return "?";
}

/* Normalise .n64 (little endian) and .v64 (byte swapped) dumps to .z64. */
static void rom_normalise(uint8_t *rom, uint32_t size) {
    uint32_t i;
    if (size < 4) {
        return;
    }
    if (rom[0] == 0x37 && rom[1] == 0x80) { /* v64 */
        for (i = 0; i + 1 < size; i += 2) {
            uint8_t t = rom[i]; rom[i] = rom[i + 1]; rom[i + 1] = t;
        }
    } else if (rom[0] == 0x40 && rom[1] == 0x12) { /* n64 */
        for (i = 0; i + 3 < size; i += 4) {
            uint8_t a = rom[i], b = rom[i + 1];
            rom[i] = rom[i + 3]; rom[i + 1] = rom[i + 2]; rom[i + 2] = b; rom[i + 3] = a;
        }
    }
}

enum DroidRomStatus droid_rom_load(const char *path) {
    FILE *f;
    long size;
    uint8_t digest[20];
    char hex[41];
    int i;

    if (path == NULL || path[0] == '\0') {
        return ROM_MISSING;
    }
    f = fopen(path, "rb");
    if (f == NULL) {
        return ROM_MISSING;
    }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > 64 * 1024 * 1024) {
        fclose(f);
        return ROM_UNREADABLE;
    }
    sRom = malloc(size);
    if (sRom == NULL || fread(sRom, 1, size, f) != (size_t) size) {
        fclose(f);
        free(sRom);
        sRom = NULL;
        return ROM_UNREADABLE;
    }
    fclose(f);
    sRomSize = (uint32_t) size;
    rom_normalise(sRom, sRomSize);

    droid_sha1(sRom, sRomSize, digest);
    for (i = 0; i < 20; i++) {
        snprintf(hex + i * 2, 3, "%02x", digest[i]);
    }
    if (strcmp(hex, kUsSha1) != 0) {
        platform_log("ROM sha1 %s does not match the USA release", hex);
        free(sRom);
        sRom = NULL;
        return ROM_WRONG_VERSION;
    }
    return ROM_OK;
}

/* ------------------------------------------------------- asset installing */

struct Mio0Cache {
    int32_t romOffset;
    uint8_t *data;
    uint32_t size;
};
static struct Mio0Cache sMio0[256];
static int sMio0Count;

static const uint8_t *asset_block(int32_t mio0, uint32_t *size) {
    int i;
    if (mio0 < 0) {
        *size = sRomSize;
        return sRom;
    }
    for (i = 0; i < sMio0Count; i++) {
        if (sMio0[i].romOffset == mio0) {
            *size = sMio0[i].size;
            return sMio0[i].data;
        }
    }
    if (sMio0Count == (int) (sizeof(sMio0) / sizeof(sMio0[0]))) {
        return NULL;
    }
    sMio0[sMio0Count].data = droid_mio0_decode(sRom + mio0, sRomSize - mio0, &sMio0[sMio0Count].size);
    if (sMio0[sMio0Count].data == NULL) {
        platform_log("MIO0 block at 0x%X failed to decode", mio0);
        return NULL;
    }
    sMio0[sMio0Count].romOffset = mio0;
    *size = sMio0[sMio0Count].size;
    return sMio0[sMio0Count++].data;
}

static void mio0_cache_free(void) {
    int i;
    for (i = 0; i < sMio0Count; i++) {
        free(sMio0[i].data);
    }
    sMio0Count = 0;
}

/* Copy into memory that may be mapped read-only (.rodata). */
static void write_protected(void *dst, const void *src, size_t n) {
    long page = sysconf(_SC_PAGESIZE);
    uintptr_t start = (uintptr_t) dst & ~(uintptr_t) (page - 1);
    uintptr_t end = ((uintptr_t) dst + n + page - 1) & ~(uintptr_t) (page - 1);
    mprotect((void *) start, end - start, PROT_READ | PROT_WRITE);
    memcpy(dst, src, n);
}

struct ScanCtx {
    uintptr_t base;
    int found;
    int failed;
    int inExec;   /* placeholders the linker put in an executable (unwritable) segment */
};

static void install_tag(uint8_t *p, struct ScanCtx *ctx) {
    uint32_t idx, sub, inv, blockSize, size;
    const struct DroidAssetLoc *loc;
    const uint8_t *block;
    memcpy(&idx, p + 4, 4);
    memcpy(&sub, p + 8, 4);
    memcpy(&inv, p + 12, 4);
    if ((idx ^ inv) != 0xFFFFFFFFu || idx >= (uint32_t) gDroidAssetCount) {
        return; /* random bytes that happen to start with the magic */
    }
    loc = &gDroidAssetTable[idx];
    size = loc->chunk ? (uint32_t) loc->chunk : (uint32_t) loc->size;
    block = asset_block(loc->mio0, &blockSize);
    if (block != NULL && loc->chunk == 0x800 && (uint32_t) loc->pos + sub + size > blockSize) {
        return; /* skybox tile slot that this ROM's (deduplicated) image does not use */
    }
    if (block == NULL || (uint32_t) loc->pos + sub + size > blockSize) {
        platform_log("asset %u (mio0 0x%X pos 0x%X sub 0x%X size 0x%X) out of range (block 0x%X)", idx,
                     (unsigned) loc->mio0, (unsigned) loc->pos, sub, size, block ? blockSize : 0);
        ctx->failed++;
        return;
    }
    write_protected(p, block + loc->pos + sub, size);
    ctx->found++;
}

static int scan_phdr(struct dl_phdr_info *info, size_t sz, void *data) {
    struct ScanCtx *ctx = data;
    int i;
    (void) sz;
    if (info->dlpi_addr != ctx->base) {
        return 0;
    }
    for (i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        uint8_t *seg, *p, *end;
        if (ph->p_type != PT_LOAD) {
            continue;
        }
        seg = (uint8_t *) (info->dlpi_addr + ph->p_vaddr);
        end = seg + ph->p_filesz;
        p = seg;
        while (p + 16 <= end) {
            uint8_t *hit = memmem(p, end - p, "DRDA", 4);
            if (hit == NULL || hit + 16 > end) {
                break;
            }
            if (ph->p_flags & PF_X) {
                /* W^X: can't patch code pages. The build must keep rodata in its own
                 * segment (-Wl,--rosegment); just count so the failure is visible. */
                uint32_t idx, inv;
                memcpy(&idx, hit + 4, 4);
                memcpy(&inv, hit + 12, 4);
                if ((idx ^ inv) == 0xFFFFFFFFu && idx < (uint32_t) gDroidAssetCount) {
                    ctx->inExec++;
                }
            } else {
                install_tag(hit, ctx);
            }
            p = hit + 4;
        }
    }
    return 1;
}

static bool install_skyboxes(void) {
    struct DroidSkybox *sb;
    for (sb = gDroidSkyboxes; sb != NULL; sb = sb->next) {
        const struct DroidAssetLoc *loc = &gDroidAssetTable[sb->assetIndex];
        uint32_t blockSize, i;
        const uint8_t *block = asset_block(loc->mio0, &blockSize);
        const uint8_t *table;
        uint32_t numTiles;
        if (block == NULL || blockSize < (uint32_t) loc->pos + 80 * 4) {
            platform_log("skybox %s: block too small", sb->name);
            return false;
        }
        /* the tile pointer table follows the unique tiles at the end of the block */
        numTiles = (blockSize - loc->pos - 80 * 4) / 0x800;
        if (numTiles > (uint32_t) sb->numTiles) {
            numTiles = sb->numTiles;
        }
        table = block + loc->pos + numTiles * 0x800;
        for (i = 0; i < 80; i++) {
            uint32_t tile = (be32(table + i * 4) & 0xFFFFFF) / 0x800;
            sb->ptrList[i] = sb->tiles[tile < numTiles ? tile : 0];
        }
    }
    return true;
}

int droid_find_bias(const void *addr, uintptr_t *bias);

bool droid_assets_install(void) {
    struct ScanCtx ctx = { 0, 0, 0, 0 };
    uint64_t t0 = platform_time_us();
    bool ok = true;

    if (sRom == NULL) {
        return false;
    }
    /* Only scan our own image (the module that contains the asset table). */
    if (!droid_find_bias((const void *) &gDroidAssetTable, &ctx.base)) {
        return false;
    }
    dl_iterate_phdr(scan_phdr, &ctx);
    if (!install_skyboxes()) {
        ok = false;
    }
    if (!droid_sound_install(sRom, sRomSize)) {
        ok = false;
    }
    mio0_cache_free();
    platform_log("Installed %d asset blocks (%d failed, %d in code segment) in %.1f ms", ctx.found, ctx.failed,
                 ctx.inExec, (platform_time_us() - t0) / 1000.0);
    droid_diag(DIAG_ASSETS, "assets %d ok, %d failed, %d unwritable", ctx.found, ctx.failed, ctx.inExec);
    free(sRom);
    sRom = NULL;
    return ok && ctx.failed == 0 && ctx.inExec == 0 && ctx.found > 0;
}

struct BiasFind {
    uintptr_t addr;
    uintptr_t bias;
    int found;
};

static int bias_cb(struct dl_phdr_info *info, size_t sz, void *data) {
    struct BiasFind *bf = data;
    int i;
    (void) sz;
    for (i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        uintptr_t s = info->dlpi_addr + ph->p_vaddr;
        if (ph->p_type == PT_LOAD && bf->addr >= s && bf->addr < s + ph->p_memsz) {
            bf->bias = info->dlpi_addr;
            bf->found = 1;
            return 1;
        }
    }
    return 0;
}

int droid_find_bias(const void *addr, uintptr_t *bias) {
    struct BiasFind bf = { (uintptr_t) addr, 0, 0 };
    dl_iterate_phdr(bias_cb, &bf);
    *bias = bf.bias;
    return bf.found;
}
