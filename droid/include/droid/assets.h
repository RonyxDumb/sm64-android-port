#ifndef DROID_ASSETS_H
#define DROID_ASSETS_H

#include <stdint.h>

/* ROM location of an asset that is installed at runtime from the user's ROM. */
struct DroidAssetLoc {
    int32_t mio0;   /* ROM offset of the MIO0 block holding the asset, -1 when stored raw */
    int32_t pos;    /* offset inside the decompressed block (or absolute ROM offset if raw) */
    int32_t size;
    int32_t chunk;  /* size of each placeholder when the asset is split (skybox/cake tiles), else 0 */
};

struct DroidSoundLayout {
    int32_t ctlOffset, ctlSize;
    int32_t tblOffset, tblSize;
    int32_t seqFirst, seqEnd, seqCount;
};

struct DroidSkybox {
    const char *name;
    int assetIndex;
    const void *const *tiles;
    int numTiles;
    const void **ptrList; /* 80 entries, rebuilt from the ROM table */
    struct DroidSkybox *next;
};

extern const struct DroidAssetLoc gDroidAssetTable[];
extern const int gDroidAssetCount;
extern const struct DroidSoundLayout gDroidSoundLayout;
extern struct DroidSkybox *gDroidSkyboxes;

void droid_register_skybox(struct DroidSkybox *sb);

#define DROID_SKYBOX_REGISTER(name_, idx_, tiles_, ntiles_, ptrlist_)                     \
    static struct DroidSkybox sDroidSkybox_##name_ = {                                   \
        #name_, idx_, (const void *const *) tiles_, ntiles_, (const void **) ptrlist_, 0 \
    };                                                                                   \
    __attribute__((constructor)) static void droid_skybox_ctor_##name_(void) {           \
        droid_register_skybox(&sDroidSkybox_##name_);                                    \
    }

#endif
