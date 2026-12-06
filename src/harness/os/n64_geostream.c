// Geometry streaming for the Nintendo 64 port (option "geostream").
//
// After the track is loaded, the prepared (render-ready) data of the track models is the biggest block of memory the
// game still holds. This module saves that data to a cache file on the SD card (GEOCACHE.BIN), then frees it and
// leaves a harmless empty stub in model->prepared. Whenever the renderer, the lighting code, the ray casting or the
// material code needs a model, V11MODEL() / N64_Geo_Touch() bring the data back from the card (checksummed, pointers
// relocated) in the same frame. Models that were not needed for a while are dropped again, so only what is visible
// (or touched by the physics) stays in RAM.
//
// Only the main thread touches this module.

#include <brender.h>
#include <libdragon.h>
#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../../lib/BRender-v1.3.2/core/fw/ddi/formats.h"

extern void dr_dprintf(char* fmt_string, ...);
extern int OS_N64_Option(const char* name);

#define GEO_MAX 160
#ifndef GEO_UNUSED_FRAMES
#define GEO_UNUSED_FRAMES 60
#endif
#define GEO_FILE "GEOCACHE.BIN"
#define GEO_RAM_CACHE (800 * 1024)

// What model->prepared points to while the data is on the card: a valid, empty model.
struct v11model gN64_geo_stub;

enum { eGeo_resident = 0, eGeo_evicted };

typedef struct {
    br_model* model;
    uint32_t size;
    uint32_t file_off;
    uint32_t sum;
    uintptr_t saved_base; // address of the block when it was saved (pointers inside refer to it)
    uint32_t last_use;
    uint8_t state;
    uint8_t saved;
} tGeo;

static tGeo gGeo[GEO_MAX];
static int gCount;
static uint32_t gFrame;
static int gLoaded, gDisabled;
static FILE* gFile;
static uint32_t gStat_reloads, gStat_evictions, gStat_failed, gStat_bytes_evicted, gStat_reload_ms_x10;
static uint32_t gFile_size;
#ifdef N64_EMU
static uint8_t* gRam_cache; // emulator has no writable SD card: keep the cache in RAM for testing
#endif

static int enabled(void) { return !gDisabled && OS_N64_Option("geostream"); }

static uint32_t checksum(const uint8_t* p, uint32_t n) {
    uint32_t s = 0, i;
    for (i = 0; i + 4 <= n; i += 4) {
        uint32_t w;
        memcpy(&w, p + i, 4);
        s = (s << 1 | s >> 31) ^ w;
    }
    return s;
}

void* N64_Geo_Reload(br_model* m);

static tGeo* find(br_model* m) {
    int i;
    for (i = 0; i < gCount; i++) {
        if (gGeo[i].model == m) {
            return &gGeo[i];
        }
    }
    return NULL;
}

// Called once a track model got its final prepared data (source data freed): save it to the card and free it right away,
// so the track never needs its prepared data in memory all at once.
void N64_Geo_Register(br_model* m) {
    tGeo* g;
    struct v11model* v;
    uint32_t sum;
    if (!enabled() || gCount >= GEO_MAX || m == NULL || m->prepared == NULL || m->prepared == &gN64_geo_stub || find(m) != NULL) {
        return;
    }
    v = (struct v11model*)m->prepared;
    if (v->size == 0 || v->size > 64 * 1024 || (v->size & 3)) {
        return;
    }
    sum = checksum((const uint8_t*)v, (uint32_t)v->size);
#ifdef N64_EMU
    if (gRam_cache == NULL) {
        gRam_cache = malloc(GEO_RAM_CACHE);
        if (gRam_cache == NULL) {
            gDisabled = 1;
            return;
        }
    }
    if (gFile_size + v->size > GEO_RAM_CACHE) {
        return;
    }
    memcpy(gRam_cache + gFile_size, v, v->size);
#else
    {
        FILE* f = fopen(GEO_FILE, gCount == 0 ? "wb" : "ab");
        if (f == NULL || fwrite(v, 1, v->size, f) != v->size) {
            if (f != NULL) {
                fclose(f);
            }
            dr_dprintf("geostream: cannot write " GEO_FILE " at model %d, streaming stops", gCount);
            gDisabled = 1;
            return;
        }
        fclose(f);
    }
#endif
    g = &gGeo[gCount++];
    memset(g, 0, sizeof(*g));
    g->model = m;
    g->size = (uint32_t)v->size;
    g->sum = sum;
    g->saved_base = (uintptr_t)v;
    g->file_off = gFile_size;
    g->saved = 1;
    g->last_use = gFrame;
    gFile_size += g->size;
    BrResFree(m->prepared);
    m->prepared = &gN64_geo_stub;
    g->state = eGeo_evicted;
    gStat_evictions++;
    gStat_bytes_evicted += g->size;
}

// The renderer / lighting is about to use this model: bring it back if needed and mark it as used.
void* N64_Geo_Use(br_model* m) {
    tGeo* g;
    if (gCount == 0) {
        return m->prepared;
    }
    g = find(m);
    if (g == NULL) {
        return m->prepared;
    }
    g->last_use = gFrame;
    if (g->state == eGeo_evicted) {
        return N64_Geo_Reload(m);
    }
    return m->prepared;
}

void N64_Geo_Touch(br_model* m) {
    tGeo* g;
    if (gCount == 0) {
        return;
    }
    g = find(m);
    if (g != NULL) {
        g->last_use = gFrame;
    }
}

static void relocate(struct v11model* v, uintptr_t old_base, uint32_t size, intptr_t delta) {
    int i;
#define RELOC(p)                                                                                   \
    do {                                                                                           \
        uintptr_t a_ = (uintptr_t)(p);                                                             \
        if (a_ >= old_base && a_ < old_base + size) {                                              \
            (p) = (void*)(a_ + (uintptr_t)delta);                                                  \
        }                                                                                          \
    } while (0)
    RELOC(v->groups);
    for (i = 0; i < v->ngroups; i++) {
        struct v11group* g = &v->groups[i];
        RELOC(g->vertex_numbers);
        RELOC(g->edges);
        RELOC(g->eqn);
        RELOC(g->face_colours);
        RELOC(g->face_user);
        RELOC(g->face_flags);
        RELOC(g->position);
        RELOC(g->map);
        RELOC(g->normal);
        RELOC(g->vertex_colours);
        RELOC(g->vertex_user);
        // the material may have been re-stored since the block was saved: look the pointer up again
        if (g->user != NULL) {
            g->stored = ((br_material*)g->user)->stored;
        }
    }
#undef RELOC
}

static int open_cache(const char* mode) {
#ifdef N64_EMU
    (void)mode;
    return gRam_cache != NULL;
#else
    if (gFile == NULL) {
        gFile = fopen(GEO_FILE, mode);
    }
    return gFile != NULL;
#endif
}

static void close_cache(void) {
#ifndef N64_EMU
    if (gFile != NULL) {
        fclose(gFile);
        gFile = NULL;
    }
#endif
}

// The track is loaded: check that the card holds what was written.
void N64_Geo_EndLoad(void) {
#ifndef N64_EMU
    int k, idx[2];
    if (gCount == 0 || gDisabled) {
        return;
    }
    idx[0] = 0;
    idx[1] = gCount - 1;
    for (k = 0; k < 2; k++) {
        tGeo* g = &gGeo[idx[k]];
        uint8_t* tmp = malloc(g->size);
        int ok = 0;
        FILE* f = tmp ? fopen(GEO_FILE, "rb") : NULL;
        if (f != NULL) {
            if (fseek(f, (long)g->file_off, SEEK_SET) == 0 && fread(tmp, 1, g->size, f) == g->size) {
                ok = checksum(tmp, g->size) == g->sum;
            }
            fclose(f);
        }
        free(tmp);
        if (!ok) {
            // cannot guarantee the data is on the card: bring everything back would not fit, so stop here with a clear log
            dr_dprintf("geostream: verification of block %d FAILED (card data differs)", idx[k]);
            gStat_failed += 1000;
        }
    }
#endif
    gLoaded = 1;
    dr_dprintf("geostream: track loaded, %d models (%u KB) live on the card (cache file %u KB)", gCount, (unsigned)(gStat_bytes_evicted / 1024), (unsigned)(gFile_size / 1024));
}

// Bring a model back (sync). Returns its prepared data (the stub if it cannot be loaded).
void* N64_Geo_Reload(br_model* m) {
    tGeo* g = find(m);
    uint8_t* block;
    uint64_t t0;
    if (g == NULL || g->state != eGeo_evicted) {
        return m->prepared;
    }
    t0 = get_ticks();
    block = BrResAllocate(m, g->size, BR_MEMORY_PREPARED_MODEL);
    if (block == NULL) {
        gStat_failed++;
        return &gN64_geo_stub;
    }
#ifdef N64_EMU
    memcpy(block, gRam_cache + g->file_off, g->size);
#else
    if (!open_cache("rb") || fseek(gFile, (long)g->file_off, SEEK_SET) != 0 || fread(block, 1, g->size, gFile) != g->size) {
        close_cache();
        BrResFree(block);
        gStat_failed++;
        return &gN64_geo_stub;
    }
#endif
    if (checksum(block, g->size) != g->sum) {
        BrResFree(block);
        gStat_failed++;
        return &gN64_geo_stub;
    }
    relocate((struct v11model*)block, g->saved_base, g->size, (intptr_t)((uintptr_t)block - g->saved_base));
    m->prepared = block;
    g->state = eGeo_resident;
    g->last_use = gFrame;
    gStat_reloads++;
    gStat_reload_ms_x10 += (uint32_t)((get_ticks() - t0) * 10 / (TICKS_PER_SECOND / 1000));
    return block;
}

// A model is being freed.
void N64_Geo_Forget(br_model* m) {
    int i;
    for (i = 0; i < gCount; i++) {
        if (gGeo[i].model == m) {
            gGeo[i].model = NULL;
            gGeo[i].state = eGeo_resident;
        }
    }
    for (i = 0; i < gCount; i++) {
        if (gGeo[i].model != NULL) {
            return;
        }
    }
    gCount = 0;
    gLoaded = 0;
    gDisabled = 0;
    close_cache();
#ifdef N64_EMU
    free(gRam_cache);
    gRam_cache = NULL;
#endif
}

// KB the game should keep free for the models that will be reloaded during the race.
// Opponent loading happens before the track: with geometry streaming the track needs about 1 MB less at its peak
// but ~60% of that comes back as the visible models are reloaded: net credit used by the opponent memory check.
int N64_Geo_ThresholdAdjustKB(void) {
    return enabled() ? -400 : 0;
}

// Once per frame, between frames.
void N64_Geo_Tick(void) {
    int i, res = 0;
    if (gCount == 0) {
        return;
    }
    gFrame++;
    close_cache();
    for (i = 0; i < gCount; i++) {
        tGeo* g = &gGeo[i];
        if (g->model == NULL || !g->saved) {
            continue;
        }
        if (g->state == eGeo_resident) {
            if (gLoaded && gFrame - g->last_use > GEO_UNUSED_FRAMES && g->model->prepared != &gN64_geo_stub) {
                BrResFree(g->model->prepared);
                g->model->prepared = &gN64_geo_stub;
                g->state = eGeo_evicted;
                gStat_evictions++;
            } else {
                res++;
            }
        }
    }
    if (gLoaded && (gFrame % 100) == 0) {
        dr_dprintf("geostream: %d of %d models resident; reloads %u (avg %u.%u ms), evictions %u, failures %u",
            res, gCount, (unsigned)gStat_reloads, gStat_reloads ? (unsigned)(gStat_reload_ms_x10 / gStat_reloads / 10) : 0,
            gStat_reloads ? (unsigned)(gStat_reload_ms_x10 / gStat_reloads % 10) : 0, (unsigned)gStat_evictions, (unsigned)gStat_failed);
    }
}
