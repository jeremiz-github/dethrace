#ifndef HARNESS_N64_STREAM_H
#define HARNESS_N64_STREAM_H

#include <stdint.h>

// Asset streaming for the Nintendo 64 port.
//
// A fixed memory pool is filled by a low-priority kernel thread that reads (DMA through the SD driver) asset
// ranges from the SD card while the game thread keeps running. The game asks for an asset with
// OS_Stream_Request(), keeps playing, and picks the data up with OS_Stream_Get() once it is ready. Assets that are
// no longer pinned are evicted least-recently-used when the pool is full.
//
// All functions below are called from the game (main) thread only, except the internal worker.

// Handle values: 0 is "no handle".
typedef uint32_t tStream_handle;

enum {
    eStream_invalid = 0, // stale/unknown handle
    eStream_loading = 1,
    eStream_ready = 2,
    eStream_failed = 3,
};

// Create the pool and the worker thread. Starts the libdragon kernel if needed. Returns 1 on success.
int OS_Stream_Init(uint32_t pool_bytes);

// Ask for `size` bytes at `offset` of `path` (resolved against the current directory, like fopen). `size` 0 = whole
// file (the file size is read from the filesystem). `prio` 0..7: higher is loaded first. The returned handle is pinned
// (cannot be evicted) until OS_Stream_Release(). Requesting the same range twice returns the same handle.
// Returns 0 when the pool cannot hold the data right now (everything pinned) or the request table is full.
tStream_handle OS_Stream_Request(const char* path, uint32_t offset, uint32_t size, int prio);

int OS_Stream_State(tStream_handle h);

// Data pointer (16-byte aligned) when ready, NULL otherwise. Size via OS_Stream_Size().
const void* OS_Stream_Get(tStream_handle h);
uint32_t OS_Stream_Size(tStream_handle h);

// Block (yielding to the worker) until the asset is ready or failed. Fallback when the data is needed right now.
const void* OS_Stream_Wait(tStream_handle h);

// Unpin: the data stays cached until its space is needed.
void OS_Stream_Release(tStream_handle h);

// Called once per frame from the main loop: updates statistics and runs the optional self-test.
void OS_Stream_Tick(void);

int OS_Stream_Active(void);

#endif
