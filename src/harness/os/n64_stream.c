// Asset streaming: see n64_stream.h

#include "n64_stream.h"

#include <fcntl.h>
#include <libdragon.h>
#include <malloc.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern void dr_dprintf(char* fmt_string, ...);

extern int __real_open(const char* path, int flags, ...);
extern int __real_close(int fd);
extern void OS_N64_ResolvePath(const char* in, char* out, unsigned out_size);

#define STREAM_MAX_ENTRIES 160
#define STREAM_PATH_MAX 96
#define STREAM_CHUNK 8192
#define STREAM_ALIGN 16u

typedef struct {
    uint8_t state; // 0 free, 1 loading, 2 ready, 3 failed (eStream_*; 0 = free slot)
    uint8_t prio;
    uint16_t gen;
    int16_t pin;
    char path[STREAM_PATH_MAX];
    uint32_t offset, size, pool_off, last_use;
} tEntry;

static tEntry gEntries[STREAM_MAX_ENTRIES];
static uint8_t* gPool;
static uint32_t gPool_size;
static uint32_t gClock;
static int gActive;

// statistics (written by the worker under the lock, read by the main thread)
static uint32_t gStat_loaded_bytes, gStat_loaded_files, gStat_failed, gStat_evictions, gStat_ticks;
static uint64_t gStat_busy_ticks;

static inline uint32_t align_up(uint32_t v) { return (v + STREAM_ALIGN - 1) & ~(STREAM_ALIGN - 1); }
static inline tStream_handle make_handle(int idx) { return ((uint32_t)gEntries[idx].gen << 8) | (uint32_t)(idx + 1); }

static tEntry* lookup(tStream_handle h) {
    int idx = (int)(h & 0xff) - 1;
    if (idx < 0 || idx >= STREAM_MAX_ENTRIES) {
        return NULL;
    }
    if (gEntries[idx].state == 0 || gEntries[idx].gen != (uint16_t)(h >> 8)) {
        return NULL;
    }
    return &gEntries[idx];
}

// Called with gLock held. Finds room for `size` bytes, evicting unpinned entries least-recently-used first.
// Returns the pool offset, or 0xFFFFFFFF.
static uint32_t pool_alloc(uint32_t size) {
    for (;;) {
        // first fit in the gaps between live entries (the table is small: gather and sort by offset)
        int order[STREAM_MAX_ENTRIES], n = 0, i, j;
        uint32_t cursor = 0;
        for (i = 0; i < STREAM_MAX_ENTRIES; i++) {
            if (gEntries[i].state != 0 && gEntries[i].size != 0 && gEntries[i].pool_off != 0xFFFFFFFFu) {
                order[n++] = i;
            }
        }
        for (i = 1; i < n; i++) { // insertion sort by pool offset
            int k = order[i];
            for (j = i - 1; j >= 0 && gEntries[order[j]].pool_off > gEntries[k].pool_off; j--) {
                order[j + 1] = order[j];
            }
            order[j + 1] = k;
        }
        for (i = 0; i < n; i++) {
            tEntry* e = &gEntries[order[i]];
            if (e->pool_off >= cursor && e->pool_off - cursor >= size) {
                return cursor;
            }
            cursor = e->pool_off + align_up(e->size);
        }
        if (gPool_size >= cursor && gPool_size - cursor >= size) {
            return cursor;
        }
        // no room: evict the least recently used unpinned entry
        {
            int victim = -1;
            for (i = 0; i < STREAM_MAX_ENTRIES; i++) {
                tEntry* e = &gEntries[i];
                if (e->state != 0 && e->pin <= 0 && e->state != eStream_loading
                    && (victim < 0 || e->last_use < gEntries[victim].last_use)) {
                    victim = i;
                }
            }
            if (victim < 0) {
                return 0xFFFFFFFFu;
            }
            gEntries[victim].state = 0;
            gEntries[victim].gen++;
            gStat_evictions++;
        }
    }
}

// Cooperative "background thread": the kernel threads of libdragon's preview kernel crash on the real console, so the
// loader is a state machine stepped once per frame (OS_Stream_Tick) that reads one small chunk per step into the pool.
static int gJob_idx = -1, gJob_fd = -1;
static uint32_t gJob_done;
static uint64_t gJob_t0;

static void job_finish(int ok) {
    tEntry* e = &gEntries[gJob_idx];
    if (gJob_fd >= 0) {
        __real_close(gJob_fd);
        gJob_fd = -1;
    }
    gStat_busy_ticks += get_ticks() - gJob_t0;
    e->state = ok ? eStream_ready : eStream_failed;
    if (ok) {
        gStat_loaded_bytes += e->size;
        gStat_loaded_files++;
    } else {
        gStat_failed++;
    }
    gJob_idx = -1;
}

// returns 1 if there was work
static int stream_step(void) {
    uint64_t t0 = get_ticks();
    if (gJob_idx < 0) {
        int i, idx = -1;
        for (i = 0; i < STREAM_MAX_ENTRIES; i++) {
            tEntry* e = &gEntries[i];
            if (e->state == eStream_loading && (idx < 0 || e->prio > gEntries[idx].prio)) {
                idx = i;
            }
        }
        if (idx < 0) {
            return 0;
        }
        gJob_idx = idx;
        gJob_done = 0;
        gJob_t0 = t0;
        gJob_fd = __real_open(gEntries[idx].path, O_RDONLY);
        if (gJob_fd < 0 || lseek(gJob_fd, (off_t)gEntries[idx].offset, SEEK_SET) != (off_t)gEntries[idx].offset) {
            job_finish(0);
            return 1;
        }
    }
    {
        tEntry* e = &gEntries[gJob_idx];
        uint32_t want = e->size - gJob_done > STREAM_CHUNK ? STREAM_CHUNK : e->size - gJob_done;
        int got = want ? read(gJob_fd, gPool + e->pool_off + gJob_done, want) : 0;
        if (got <= 0 && want) {
            job_finish(0);
        } else {
            gJob_done += (uint32_t)got;
            if (gJob_done >= e->size) {
                job_finish(1);
            }
        }
    }
    return 1;
}

int OS_Stream_Init(uint32_t pool_bytes) {
    if (gActive) {
        return 1;
    }
    pool_bytes &= ~(STREAM_ALIGN - 1);
    gPool = memalign(STREAM_ALIGN, pool_bytes);
    if (gPool == NULL) {
        dr_dprintf("stream: no memory for a %u KB pool", (unsigned)(pool_bytes / 1024));
        return 0;
    }
    gPool_size = pool_bytes;
    memset(gEntries, 0, sizeof(gEntries));
    gActive = 1;
    dr_dprintf("stream: pool %u KB, cooperative loader started (no kernel)", (unsigned)(pool_bytes / 1024));
    return 1;
}

int OS_Stream_Active(void) { return gActive; }
const uint8_t* OS_Stream_PoolBase(void) { return gPool; }
uint32_t OS_Stream_PoolSize(void) { return gPool_size; }

tStream_handle OS_Stream_Request(const char* path, uint32_t offset, uint32_t size, int prio) {
    char full[STREAM_PATH_MAX];
    tStream_handle h = 0;
    int i, free_idx = -1;

    if (!gActive || path == NULL) {
        return 0;
    }
    OS_N64_ResolvePath(path, full, sizeof(full));
    if (size == 0) {
        struct stat st;
        if (stat(full, &st) != 0 || (uint32_t)st.st_size <= offset) {
            return 0;
        }
        size = (uint32_t)st.st_size - offset;
    }
    if (prio < 0) prio = 0;
    if (prio > 7) prio = 7;

    for (i = 0; i < STREAM_MAX_ENTRIES; i++) {
        tEntry* e = &gEntries[i];
        if (e->state == 0) {
            if (free_idx < 0) free_idx = i;
        } else if (e->offset == offset && e->size == size && strcmp(e->path, full) == 0) {
            if (e->state == eStream_failed) {
                // allow a retry of a failed read
                e->state = 0;
                e->gen++;
                if (free_idx < 0) free_idx = i;
                continue;
            }
            e->pin++;
            e->last_use = ++gClock;
            if (e->state == eStream_loading && prio > e->prio) e->prio = (uint8_t)prio;
            h = make_handle(i);
            return h;
        }
    }
    if (free_idx >= 0 && size <= gPool_size) {
        uint32_t off = pool_alloc(align_up(size));
        // pool_alloc may have evicted entries: free_idx stays valid (it was free or is now free)
        if (off != 0xFFFFFFFFu) {
            tEntry* e = &gEntries[free_idx];
            strncpy(e->path, full, STREAM_PATH_MAX - 1);
            e->path[STREAM_PATH_MAX - 1] = '\0';
            e->offset = offset;
            e->size = size;
            e->pool_off = off;
            e->prio = (uint8_t)prio;
            e->pin = 1;
            e->last_use = ++gClock;
            e->state = eStream_loading;
            h = make_handle(free_idx);
        }
    }
    return h;
}

int OS_Stream_State(tStream_handle h) {
    int s;
    tEntry* e;
    if (!gActive) return eStream_invalid;
    e = lookup(h);
    s = e ? e->state : eStream_invalid;
    return s;
}

const void* OS_Stream_Get(tStream_handle h) {
    const void* p = NULL;
    tEntry* e;
    if (!gActive) return NULL;
    e = lookup(h);
    if (e && e->state == eStream_ready) {
        e->last_use = ++gClock;
        p = gPool + e->pool_off;
    }
    return p;
}

uint32_t OS_Stream_Size(tStream_handle h) {
    uint32_t s = 0;
    tEntry* e;
    if (!gActive) return 0;
    e = lookup(h);
    if (e) s = e->size;
    return s;
}

const void* OS_Stream_Wait(tStream_handle h) {
    tEntry* e;
    const void* p = NULL;
    if (!gActive) return NULL;
    while ((e = lookup(h)) != NULL && e->state == eStream_loading) {
        stream_step();
    }
    if (e && e->state == eStream_ready) {
        e->last_use = ++gClock;
        p = gPool + e->pool_off;
    }
    return p;
}

void OS_Stream_Release(tStream_handle h) {
    tEntry* e;
    if (!gActive) return;
    e = lookup(h);
    if (e && e->pin > 0) {
        e->pin--;
    }
}

// ---- self-test (option "stream"): streams the game's sound files in a loop and checks every byte against a direct
// read made by the game thread, which also exercises the shared filesystem lock. ----

static const char* const kTestFiles[] = {
    "DATA/SOUND/AAARGH.WAV", "DATA/SOUND/ACIDBATH.WAV", "DATA/SOUND/BIGGIBS.WAV", "DATA/SOUND/BIGGIBS2.WAV",
    "DATA/SOUND/BIGHIT1.WAV",
};
#define TEST_COUNT (int)(sizeof(kTestFiles) / sizeof(kTestFiles[0]))
#define TEST_MAX_BYTES (24 * 1024)

static struct {
    tStream_handle h;
    int file;
    uint32_t t_request;
    int pending;
} gTest;
static int gTest_next, gTest_enabled;
static uint32_t gTest_ok, gTest_bad, gTest_frames_waited, gTest_unavail;
static uint32_t gTest_last_report;

void OS_Stream_SelfTest(int enable) { gTest_enabled = enable; }

static int test_verify(const char* path, const void* data, uint32_t size) {
    char full[STREAM_PATH_MAX];
    int fd, ok = 0;
    static uint8_t tmp[2048];
    uint32_t done = 0;
    OS_N64_ResolvePath(path, full, sizeof(full));
    fd = open(full, O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    ok = 1;
    while (done < size) {
        uint32_t want = size - done > sizeof(tmp) ? (uint32_t)sizeof(tmp) : size - done;
        int got = read(fd, tmp, want);
        if (got <= 0 || memcmp(tmp, (const uint8_t*)data + done, (size_t)got) != 0) {
            ok = 0;
            break;
        }
        done += (uint32_t)got;
    }
    close(fd);
    return ok && done == size;
}

// Start-up is deferred: the kernel must be started only after the display, audio and RDP drivers have installed
// their interrupt handlers, so the option only records the request and the first frames of the game start it.
static uint32_t gDeferred_pool, gDeferred_frames;

void OS_Stream_InitDeferred(uint32_t pool_bytes, int self_test) {
    gDeferred_pool = pool_bytes;
    gTest_enabled = self_test;
}

void OS_Stream_Tick(void) {
    if (!gActive) {
        if (gDeferred_pool != 0 && ++gDeferred_frames >= 120) {
            uint32_t pool = gDeferred_pool;
            gDeferred_pool = 0;
            dr_dprintf("stream: starting (frame %u)", (unsigned)gDeferred_frames);
            if (!OS_Stream_Init(pool)) {
                gTest_enabled = 0;
            }
            dr_dprintf("stream: loader started, active %d", gActive);
        }
        return;
    }
    gStat_ticks++;
    stream_step();
    if (gTest_enabled) {
        if (!gTest.pending) {
            const char* path = kTestFiles[gTest_next % TEST_COUNT];
            uint32_t want = TEST_MAX_BYTES;
            {
                char full[STREAM_PATH_MAX];
                struct stat st;
                OS_N64_ResolvePath(path, full, sizeof(full));
                if (stat(full, &st) == 0 && (uint32_t)st.st_size < want) {
                    want = (uint32_t)st.st_size;
                }
            }
            gTest.h = want ? OS_Stream_Request(path, 0, want, 3) : 0;
            gTest.file = gTest_next % TEST_COUNT;
            gTest_next++;
            gTest.pending = 1;
            gTest.t_request = gStat_ticks;
            if (gTest.h == 0) {
                gTest.pending = 0;
                gTest_unavail++;
            }
        } else {
            int st = OS_Stream_State(gTest.h);
            if (st == eStream_ready) {
                const void* data = OS_Stream_Get(gTest.h);
                if (data && test_verify(kTestFiles[gTest.file], data, OS_Stream_Size(gTest.h))) {
                    gTest_ok++;
                } else {
                    gTest_bad++;
                }
                gTest_frames_waited += gStat_ticks - gTest.t_request;
                OS_Stream_Release(gTest.h);
                gTest.pending = 0;
            } else if (st != eStream_loading) {
                gTest_bad++;
                gTest.pending = 0;
            }
        }
    }
    if (gStat_ticks - gTest_last_report >= 100) {
        gTest_last_report = gStat_ticks;
        dr_dprintf("stream: loaded %u files / %u KB, failed %u, evictions %u, worker busy %u ms; test ok %u bad %u unavailable %u, avg latency %u frames",
            (unsigned)gStat_loaded_files, (unsigned)(gStat_loaded_bytes / 1024), (unsigned)gStat_failed, (unsigned)gStat_evictions,
            (unsigned)(gStat_busy_ticks / (TICKS_PER_SECOND / 1000)), (unsigned)gTest_ok, (unsigned)gTest_bad,
            (unsigned)gTest_unavail, (unsigned)(gTest_ok ? gTest_frames_waited / gTest_ok : 0));
    }
}
