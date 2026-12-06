// Texture streaming for the Nintendo 64 port (option "stream").
//
// Index-8 textures loaded from .PIX files are normally kept in the heap for the whole race. With this module, once the
// track is loaded, every texture that was read unmodified from the SD card is evicted: its pixel pointer is replaced by
// a tag inside a small grey placeholder buffer (valid memory, so any reader sees a grey texture instead of crashing).
// When the renderer binds a texture whose pointer is a tag, the texture is requested from the SD card through the
// cooperative streaming loader (n64_stream.c); once it arrives, the pixel pointer is switched to the pool copy at the
// start of the next frame. Textures that are not bound for a while go back to the placeholder.
//
// Only the main thread touches this module.

#include "n64_stream.h"

#include <brender.h>
#include <malloc.h>
#include <stdint.h>
#include <string.h>

extern void dr_dprintf(char* fmt_string, ...);
extern int OS_N64_Option(const char* name);
extern const uint8_t* OS_Stream_PoolBase(void);
extern uint32_t OS_Stream_PoolSize(void);

#define TS_MAX 128
#define TS_MIN_BYTES 1024
#define TS_MAX_BYTES 8192
#define TS_TAG_STRIDE 16
#ifndef TS_UNUSED_FRAMES
#define TS_UNUSED_FRAMES 90
#endif
#define TS_PATHPOOL (10 * 1024)

enum { eTs_noted = 0, eTs_evicted, eTs_loading, eTs_resident, eTs_dead, eTs_free = 255 };

typedef struct {
    br_pixelmap* pm;
    uint8_t* orig;     // pixels pointer right after the load
    const char* path;  // in gPaths
    uint32_t offset;
    uint32_t bytes;
    uint32_t sum;      // checksum of the pixels right after the load (detects later modification)
    tStream_handle h;
    uint32_t last_use; // frame
    uint8_t state;
    uint8_t want;
    uint8_t fails;
} tTex;

static tTex gTex[TS_MAX];
static int gCount;
static char* gPaths;
static uint32_t gPaths_used;
static uint8_t* gPlaceholder;
static uint32_t gFrame;
unsigned gN64_tex_gen; // bumped whenever a pixel pointer changed (renderer re-matches its primitive state)

static uint32_t gStat_evicted, gStat_loaded, gStat_reverted, gStat_requests, gStat_nopool, gStat_modified;
static int gEvicted_once;
static uint32_t gUse_tag, gUse_pool;

static uint32_t checksum(const uint8_t* p, uint32_t n) {
    uint32_t s = 0, i;
    const uint32_t* w = (const uint32_t*)p;
    for (i = 0; i < n / 4; i++) {
        s = (s << 1 | s >> 31) ^ w[i];
    }
    return s;
}

static int enabled(void) { return gPlaceholder != NULL && OS_Stream_Active(); }

static void ensure_init(void) {
    if (gPlaceholder == NULL && OS_Stream_Active()) {
        gPlaceholder = memalign(16, TS_MAX_BYTES + TS_MAX * TS_TAG_STRIDE + 16);
        gPaths = malloc(TS_PATHPOOL);
        if (gPlaceholder == NULL || gPaths == NULL) {
            free(gPlaceholder);
            free(gPaths);
            gPlaceholder = NULL;
            gPaths = NULL;
            return;
        }
        memset(gPlaceholder, 0x60, TS_MAX_BYTES + TS_MAX * TS_TAG_STRIDE + 16);
        dr_dprintf("texstream: ready (placeholder %u B, paths %u KB)", (unsigned)(TS_MAX_BYTES + TS_MAX * TS_TAG_STRIDE), TS_PATHPOOL / 1024);
    }
}

static uint8_t* tag_of(int i) { return gPlaceholder + (uint32_t)i * TS_TAG_STRIDE; }

// Called by the BRender file loader for every pixel block it reads (any pixelmap file).
void N64_TexStream_Note(br_pixelmap* pm, const char* path, long offset, int bytes) {
    tTex* t;
    uint32_t len;
    if (!OS_N64_Option("stream")) {
        return;
    }
    ensure_init();
    if (!enabled() || gEvicted_once || gCount >= TS_MAX || pm == NULL || pm->pixels == NULL || path == NULL
        || bytes < TS_MIN_BYTES || bytes > TS_MAX_BYTES || (bytes & 3) || pm->type != BR_PMT_INDEX_8 || offset < 0) {
        return;
    }
    len = (uint32_t)strlen(path) + 1;
    if (gPaths_used + len > TS_PATHPOOL || len > 92) {
        return;
    }
    memcpy(gPaths + gPaths_used, path, len);
    t = &gTex[gCount++];
    memset(t, 0, sizeof(*t));
    t->pm = pm;
    t->orig = (uint8_t*)pm->pixels;
    t->path = gPaths + gPaths_used;
    gPaths_used += len;
    t->offset = (uint32_t)offset;
    t->bytes = (uint32_t)bytes;
    t->sum = checksum(t->orig, (uint32_t)bytes);
    t->state = eTs_noted;
}

static void set_pixels(tTex* t, void* p) {
    t->pm->pixels = p;
    if (t->pm->stored) {
        BrMapUpdate(t->pm, BR_MAPU_DATA);
    }
    gN64_tex_gen++;
}

// Evict every texture that is still exactly what the file contains and is not shared with a shrunk/edited copy.
void N64_TexStream_EvictAll(void) {
    int i, n = 0;
    uint32_t bytes = 0;
    if (!enabled() || gEvicted_once) {
        return;
    }
    gEvicted_once = 1;
    for (i = 0; i < gCount; i++) {
        tTex* t = &gTex[i];
        br_pixelmap* pm = t->pm;
        if (t->state != eTs_noted) {
            continue;
        }
        if (pm->pixels != t->orig || pm->row_bytes * pm->height != (int)t->bytes || pm->base_x != 0 || pm->base_y != 0
            || pm->mip_offset != 0 || checksum(t->orig, t->bytes) != t->sum) {
            t->state = eTs_dead;
            gStat_modified++;
            continue;
        }
        BrResFree(t->orig);
        t->orig = NULL;
        set_pixels(t, tag_of(i));
        t->state = eTs_evicted;
        t->last_use = gFrame;
        n++;
        bytes += t->bytes;
    }
    gStat_evicted = (uint32_t)n;
    dr_dprintf("texstream: evicted %d textures (%u KB) of %d noted, %u modified/shrunk kept", n, (unsigned)(bytes / 1024), gCount, (unsigned)gStat_modified);
}

// A pixelmap is being freed.
void N64_TexStream_Forget(br_pixelmap* pm) {
    int i;
    if (gCount == 0) {
        return;
    }
    for (i = 0; i < gCount; i++) {
        tTex* t = &gTex[i];
        if (t->pm == pm && t->state != eTs_free) {
            if (t->h) {
                OS_Stream_Release(t->h);
                t->h = 0;
            }
            t->state = eTs_free;
            t->pm = NULL;
        }
    }
    // compact the table when everything is gone (race over)
    for (i = 0; i < gCount; i++) {
        if (gTex[i].state != eTs_free) {
            return;
        }
    }
    gCount = 0;
    gPaths_used = 0;
    gEvicted_once = 0;
}

// The renderer is about to draw with this texture base.
void N64_TexStream_Use(const void* base) {
    const uint8_t* b = (const uint8_t*)base;
    int i;
    if (gCount == 0 || !enabled()) {
        return;
    }
    if (b >= gPlaceholder && b < gPlaceholder + TS_MAX * TS_TAG_STRIDE) {
        gUse_tag++;
        i = (int)((b - gPlaceholder) / TS_TAG_STRIDE);
        if (i < gCount && gTex[i].state == eTs_evicted) {
            gTex[i].want = 1;
            gTex[i].last_use = gFrame;
        }
        return;
    }
    {
        const uint8_t* pb = OS_Stream_PoolBase();
        if (b >= pb && b < pb + OS_Stream_PoolSize()) {
            gUse_pool++;
            for (i = 0; i < gCount; i++) {
                if (gTex[i].state == eTs_resident && (const uint8_t*)gTex[i].pm->pixels == b) {
                    gTex[i].last_use = gFrame;
                    return;
                }
            }
        }
    }
}

static void revert(tTex* t) {
    set_pixels(t, tag_of((int)(t - gTex)));
    OS_Stream_Release(t->h);
    t->h = 0;
    t->state = eTs_evicted;
    gStat_reverted++;
}

// Once per frame, between frames (nothing is being drawn).
void N64_TexStream_Tick(void) {
    int i, started = 0;
    if (gCount == 0 || !enabled()) {
        return;
    }
    gFrame++;
    for (i = 0; i < gCount; i++) {
        tTex* t = &gTex[i];
        switch (t->state) {
        case eTs_loading: {
            int st = OS_Stream_State(t->h);
            if (st == eStream_ready) {
                const void* p = OS_Stream_Get(t->h);
                if (p != NULL) {
                    set_pixels(t, (void*)p);
                    t->state = eTs_resident;
                    t->last_use = gFrame;
                    gStat_loaded++;
                } else {
                    OS_Stream_Release(t->h);
                    t->h = 0;
                    t->state = eTs_evicted;
                }
            } else if (st != eStream_loading) {
                // failed or stale: try again later, give up after 3 failures
                OS_Stream_Release(t->h);
                t->h = 0;
                t->state = eTs_evicted;
                if (++t->fails >= 3) {
                    t->state = eTs_dead; // stays on the placeholder
                }
            }
            break;
        }
        case eTs_resident:
            if (gFrame - t->last_use > TS_UNUSED_FRAMES) {
                revert(t);
            }
            break;
        case eTs_evicted:
            if (t->want && started < 6) {
                t->want = 0;
                t->h = OS_Stream_Request(t->path, t->offset, t->bytes, 4);
                if (t->h == 0) {
                    // pool full of pinned textures: free the ones that were used the longest time ago
                    int j, worst = -1;
                    for (j = 0; j < gCount; j++) {
                        if (gTex[j].state == eTs_resident && (worst < 0 || gTex[j].last_use < gTex[worst].last_use)) {
                            worst = j;
                        }
                    }
                    if (worst >= 0 && gFrame - gTex[worst].last_use > 2) {
                        revert(&gTex[worst]);
                        t->h = OS_Stream_Request(t->path, t->offset, t->bytes, 4);
                    }
                    if (t->h == 0) {
                        gStat_nopool++;
                        t->want = 1; // try again next frame
                        break;
                    }
                }
                gStat_requests++;
                t->state = eTs_loading;
                started++;
            }
            break;
        default:
            break;
        }
    }
    if ((gFrame % 100) == 0) {
        int res = 0, ev = 0, ld = 0, dead = 0;
        for (i = 0; i < gCount; i++) {
            res += gTex[i].state == eTs_resident;
            ev += gTex[i].state == eTs_evicted;
            ld += gTex[i].state == eTs_loading;
            dead += gTex[i].state == eTs_dead;
        }
        dr_dprintf("texstream: draws with placeholder %u, with streamed texture %u", (unsigned)gUse_tag, (unsigned)gUse_pool);
        dr_dprintf("texstream: %d resident, %d evicted, %d loading, %d kept; requests %u loaded %u reverted %u pool-full %u",
            res, ev, ld, dead, (unsigned)gStat_requests, (unsigned)gStat_loaded, (unsigned)gStat_reverted, (unsigned)gStat_nopool);
    }
}
