/*
 * LanVid Cross-Process ChronoSync Playout Horizon & Min-RTT Clock Contract
 * Copyright (c) 2026 LanVid Project Contributors
 * SPDX-License-Identifier: MIT
 *
 * Standalone pure-C99 / C++20 SeqLock shared-memory header.
 * Zero GPL headers, zero third-party dependencies, zero floating-point math.
 * POSIX SHM name: "/LanVid_ChronoSync_v1" (20 chars <= 30)
 * Win32 SHM name: "Local\\LanVid_ChronoSync_v1"
 */

#ifndef LANVID_CHRONOSYNC_SHM_H
#define LANVID_CHRONOSYNC_SHM_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <intrin.h>
#else
#  include <fcntl.h>
#  include <sys/mman.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

#if defined(__cplusplus)
#  define LV_CSYNC_INLINE inline
#  define LV_CSYNC_STATIC_ASSERT(cond, name) static_assert((cond), #name)
extern "C" {
#else
#  if defined(_MSC_VER)
#    define LV_CSYNC_INLINE static __inline
#  elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 199901L
#    define LV_CSYNC_INLINE static inline
#  else
#    define LV_CSYNC_INLINE static
#  endif
#  if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#    define LV_CSYNC_STATIC_ASSERT(cond, name) _Static_assert((cond), #name)
#  else
#    define LV_CSYNC_STATIC_ASSERT(cond, name) typedef char lv_csync_sa_##name[(cond) ? 1 : -1]
#  endif
#endif

/* ---- Constants & Identifiers ---- */

#define LV_CHRONOSYNC_SHM_NAME          "LanVid_ChronoSync_v1"
#define LV_CHRONOSYNC_SHM_NAME_WIN      "Local\\LanVid_ChronoSync_v1"
#define LV_CHRONOSYNC_SHM_NAME_POSIX    "/LanVid_ChronoSync_v1"

#define LV_CHRONOSYNC_MAGIC             0x3156434E59534843ULL /* "CHSYNCV1" */
#define LV_CHRONOSYNC_VERSION           1u
#define LV_CHRONOSYNC_MAX_STREAMS       32u
#define LV_CHRONOSYNC_MAX_HORIZON_NS    250000000ULL  /* 250 ms */
#define LV_CHRONOSYNC_STALE_TIMEOUT_NS  2000000000ULL /* 2000 ms */
#define LV_CHRONOSYNC_MINRTT_WINDOW     32u
#define LV_CHRONOSYNC_MAX_SLEW_PPM      1500ULL       /* <= 1500 ppm */

typedef enum LvChronoSyncMode {
    LV_CHRONOSYNC_MODE_GENLOCK        = 0, /* Shared group playout horizon */
    LV_CHRONOSYNC_MODE_ULTRA_LOW_SOLO = 1  /* 0 ms extra horizon */
} LvChronoSyncMode;

/* ---- Shared Memory Layout ---- */

typedef struct LvChronoSyncStream {
    uint32_t stream_id;
    uint32_t active;
    uint64_t heartbeat_ns;
    uint64_t measured_pipeline_latency_ns;
    uint64_t last_capture_qpc_ns;
    int64_t  clock_offset_tx_to_rx_ns;
    uint64_t min_rtt_ns;
    uint32_t fps_num;
    uint32_t fps_den;
} LvChronoSyncStream;

typedef struct LvChronoSyncShm {
    uint64_t           magic;
    uint32_t           version;
    uint32_t           struct_size;
    uint64_t           seq; /* SeqLock: odd while writing, even when stable */
    uint64_t           manual_horizon_ns;
    uint64_t           safety_margin_ns;
    uint32_t           sync_mode;
    uint32_t           reserved;
    LvChronoSyncStream streams[LV_CHRONOSYNC_MAX_STREAMS];
} LvChronoSyncShm;

LV_CSYNC_STATIC_ASSERT(sizeof(LvChronoSyncStream) == 56u,   lv_csync_stream_56b);
LV_CSYNC_STATIC_ASSERT(sizeof(LvChronoSyncShm)    == 1840u, lv_csync_shm_1840b);

/* ---- Atomic & SeqLock Primitives ---- */

LV_CSYNC_INLINE void lv_csync_fence_acquire(void) {
#if defined(_MSC_VER)
    _ReadWriteBarrier();
    MemoryBarrier();
#else
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
}

LV_CSYNC_INLINE void lv_csync_fence_release(void) {
#if defined(_MSC_VER)
    _ReadWriteBarrier();
    MemoryBarrier();
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

LV_CSYNC_INLINE uint64_t lv_csync_atomic_load_u64_acq(const uint64_t* p) {
#if defined(_MSC_VER)
    uint64_t v = (uint64_t)__iso_volatile_load64((const volatile __int64*)p);
    _ReadWriteBarrier();
    return v;
#else
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
#endif
}

LV_CSYNC_INLINE void lv_csync_atomic_store_u64_rel(uint64_t* p, uint64_t v) {
#if defined(_MSC_VER)
    _ReadWriteBarrier();
    __iso_volatile_store64((volatile __int64*)p, (__int64)v);
#else
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
#endif
}

/* ---- Cross-Platform SHM Open / Create / Close ---- */

typedef struct LvChronoSyncHandle {
    LvChronoSyncShm* view;
    int              is_owner;
#if defined(_WIN32)
    HANDLE           map_handle;
#else
    int              fd;
#endif
} LvChronoSyncHandle;

LV_CSYNC_INLINE int lv_chronosync_open(LvChronoSyncHandle* h, int create_if_missing) {
    if (!h) return 0;
    memset(h, 0, sizeof(*h));
#if !defined(_WIN32)
    h->fd = -1;
#endif

#if defined(_WIN32)
    if (create_if_missing) {
        h->map_handle = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                           0, (DWORD)sizeof(LvChronoSyncShm), LV_CHRONOSYNC_SHM_NAME_WIN);
        if (!h->map_handle) return 0;
        h->is_owner = (GetLastError() != ERROR_ALREADY_EXISTS) ? 1 : 0;
    } else {
        h->map_handle = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, LV_CHRONOSYNC_SHM_NAME_WIN);
        if (!h->map_handle) return 0;
    }
    h->view = (LvChronoSyncShm*)MapViewOfFile(h->map_handle, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(LvChronoSyncShm));
    if (!h->view) {
        CloseHandle(h->map_handle);
        h->map_handle = NULL;
        return 0;
    }
#else
    {
        int flags = create_if_missing ? (O_RDWR | O_CREAT) : O_RDWR;
        h->fd = shm_open(LV_CHRONOSYNC_SHM_NAME_POSIX, flags, 0666);
        if (h->fd < 0) return 0;
        if (create_if_missing) {
            struct stat st;
            if (fstat(h->fd, &st) == 0 && (size_t)st.st_size < sizeof(LvChronoSyncShm)) {
                if (ftruncate(h->fd, (off_t)sizeof(LvChronoSyncShm)) != 0) {
                    (void)close(h->fd);
                    h->fd = -1;
                    return 0;
                }
                h->is_owner = 1;
            }
        }
        {
            void* p = mmap(NULL, sizeof(LvChronoSyncShm), PROT_READ | PROT_WRITE, MAP_SHARED, h->fd, 0);
            if (p == MAP_FAILED) {
                (void)close(h->fd);
                h->fd = -1;
                return 0;
            }
            h->view = (LvChronoSyncShm*)p;
        }
    }
#endif

    if (h->view->magic != LV_CHRONOSYNC_MAGIC || h->view->version != LV_CHRONOSYNC_VERSION) {
        if (create_if_missing) {
            memset(h->view, 0, sizeof(LvChronoSyncShm));
            h->view->magic = LV_CHRONOSYNC_MAGIC;
            h->view->version = LV_CHRONOSYNC_VERSION;
            h->view->struct_size = (uint32_t)sizeof(LvChronoSyncShm);
            h->view->safety_margin_ns = 4000000ULL; /* 4 ms default safety margin */
            h->view->sync_mode = (uint32_t)LV_CHRONOSYNC_MODE_GENLOCK;
            lv_csync_atomic_store_u64_rel(&h->view->seq, 2ULL);
        }
    }
    return 1;
}

LV_CSYNC_INLINE void lv_chronosync_close(LvChronoSyncHandle* h) {
    if (!h) return;
#if defined(_WIN32)
    if (h->view) {
        UnmapViewOfFile(h->view);
        h->view = NULL;
    }
    if (h->map_handle) {
        CloseHandle(h->map_handle);
        h->map_handle = NULL;
    }
#else
    if (h->view) {
        (void)munmap(h->view, sizeof(LvChronoSyncShm));
        h->view = NULL;
    }
    if (h->fd >= 0) {
        (void)close(h->fd);
        h->fd = -1;
    }
#endif
}

/* ---- SeqLock Snapshot Read & Stream Update ---- */

LV_CSYNC_INLINE int lv_chronosync_read_snapshot(const LvChronoSyncShm* shm, LvChronoSyncShm* out_snap) {
    uint32_t tries;
    if (!shm || !out_snap) return 0;
    for (tries = 0u; tries < 64u; ++tries) {
        uint64_t s0 = lv_csync_atomic_load_u64_acq(&shm->seq);
        if ((s0 & 1ULL) != 0ULL) {
            continue;
        }
        memcpy(out_snap, shm, sizeof(LvChronoSyncShm));
        lv_csync_fence_acquire();
        {
            uint64_t s1 = lv_csync_atomic_load_u64_acq(&shm->seq);
            if (s0 == s1 && out_snap->magic == LV_CHRONOSYNC_MAGIC && out_snap->version == LV_CHRONOSYNC_VERSION) {
                return 1;
            }
        }
    }
    return 0;
}

LV_CSYNC_INLINE void lv_chronosync_write_stream(LvChronoSyncShm* shm,
                                                uint32_t slot_idx,
                                                const LvChronoSyncStream* entry) {
    uint64_t seq;
    if (!shm || !entry || slot_idx >= LV_CHRONOSYNC_MAX_STREAMS) return;
    seq = lv_csync_atomic_load_u64_acq(&shm->seq);
    if ((seq & 1ULL) != 0ULL) {
        ++seq;
    }
    lv_csync_atomic_store_u64_rel(&shm->seq, seq + 1ULL);
    lv_csync_fence_release();

    shm->streams[slot_idx] = *entry;

    lv_csync_fence_release();
    lv_csync_atomic_store_u64_rel(&shm->seq, seq + 2ULL);
}

/* ---- Playout Horizon Resolver (0..250 ms) ---- */

LV_CSYNC_INLINE uint64_t lv_chronosync_effective_horizon_ns(const LvChronoSyncShm* snap,
                                                            uint64_t now_ns) {
    uint32_t i;
    uint64_t max_lat = 0ULL;
    uint64_t target;

    if (!snap) return 0ULL;
    if (snap->sync_mode == (uint32_t)LV_CHRONOSYNC_MODE_ULTRA_LOW_SOLO) {
        return 0ULL;
    }
    if (snap->manual_horizon_ns > 0ULL) {
        return (snap->manual_horizon_ns > LV_CHRONOSYNC_MAX_HORIZON_NS)
                   ? LV_CHRONOSYNC_MAX_HORIZON_NS
                   : snap->manual_horizon_ns;
    }

    for (i = 0u; i < LV_CHRONOSYNC_MAX_STREAMS; ++i) {
        const LvChronoSyncStream* s = &snap->streams[i];
        if (!s->active || s->heartbeat_ns == 0ULL) {
            continue;
        }
        if (now_ns > s->heartbeat_ns && (now_ns - s->heartbeat_ns) > LV_CHRONOSYNC_STALE_TIMEOUT_NS) {
            continue;
        }
        if (s->measured_pipeline_latency_ns > max_lat) {
            max_lat = s->measured_pipeline_latency_ns;
        }
    }

    target = max_lat + snap->safety_margin_ns;
    if (target < max_lat || target > LV_CHRONOSYNC_MAX_HORIZON_NS) {
        target = LV_CHRONOSYNC_MAX_HORIZON_NS;
    }
    return target;
}

/* ---- 32-Sample Sliding Window Min-RTT/2 Clock Sync (Pure Integer, 0 FP) ---- */

typedef struct LvMinRttSample {
    uint64_t rtt_ns;
    int64_t  offset_ns;
    uint64_t rx_time_ns;
    uint8_t  valid;
    uint8_t  pad[7];
} LvMinRttSample;

typedef struct LvMinRttClockSync {
    LvMinRttSample samples[LV_CHRONOSYNC_MINRTT_WINDOW];
    uint32_t       write_idx;
    uint32_t       count;
    int64_t        smoothed_offset_ns;
    uint64_t       min_rtt_ns;
    uint64_t       last_update_ns;
    uint8_t        initialized;
    uint8_t        pad[7];
} LvMinRttClockSync;

LV_CSYNC_INLINE void lv_minrtt_sync_init(LvMinRttClockSync* s) {
    if (!s) return;
    memset(s, 0, sizeof(*s));
}

/*
 * NTP-style 4-timestamp Min-RTT/2 offset estimator:
 *   t1: TX request send time (TX clock)
 *   t2: RX request receive time (RX clock)
 *   t3: RX reply send time (RX clock)
 *   t4: TX reply receive time (TX clock)
 *   rtt    = (t4 - t1) - (t3 - t2)
 *   offset = ((t2 - t1) + (t3 - t4)) / 2   (tx_to_rx: rx_time ~= tx_time + offset)
 * Applies gentle slew clamp <= 1500 ppm to track 59.94 vs 60.00 fps & quartz drift cleanly.
 */
LV_CSYNC_INLINE int64_t lv_minrtt_sync_update(LvMinRttClockSync* s,
                                              uint64_t t1_tx_req_ns,
                                              uint64_t t2_rx_req_ns,
                                              uint64_t t3_rx_rep_ns,
                                              uint64_t t4_tx_rep_ns,
                                              uint64_t now_ns) {
    uint64_t total_dt, proc_dt, rtt_ns;
    int64_t d1, d2, raw_offset;
    uint32_t i, best_idx = 0u;
    uint64_t best_rtt = UINT64_MAX;
    int64_t best_offset = 0;

    if (!s) return 0;

    total_dt = (t4_tx_rep_ns >= t1_tx_req_ns) ? (t4_tx_rep_ns - t1_tx_req_ns) : 0ULL;
    proc_dt  = (t3_rx_rep_ns >= t2_rx_req_ns) ? (t3_rx_rep_ns - t2_rx_req_ns) : 0ULL;
    rtt_ns   = (total_dt >= proc_dt) ? (total_dt - proc_dt) : 0ULL;

    d1 = (int64_t)(t2_rx_req_ns - t1_tx_req_ns);
    d2 = (int64_t)(t3_rx_rep_ns - t4_tx_rep_ns);
    /* Overflow-safe integer average: (d1 + d2) / 2 */
    raw_offset = (d1 / 2) + (d2 / 2) + (((d1 % 2) + (d2 % 2)) / 2);

    s->samples[s->write_idx].rtt_ns = rtt_ns;
    s->samples[s->write_idx].offset_ns = raw_offset;
    s->samples[s->write_idx].rx_time_ns = now_ns;
    s->samples[s->write_idx].valid = 1u;
    s->write_idx = (s->write_idx + 1u) % LV_CHRONOSYNC_MINRTT_WINDOW;
    if (s->count < LV_CHRONOSYNC_MINRTT_WINDOW) {
        ++s->count;
    }

    for (i = 0u; i < LV_CHRONOSYNC_MINRTT_WINDOW; ++i) {
        if (s->samples[i].valid && s->samples[i].rtt_ns < best_rtt) {
            best_rtt = s->samples[i].rtt_ns;
            best_offset = s->samples[i].offset_ns;
            best_idx = i;
        }
    }
    (void)best_idx;
    s->min_rtt_ns = (best_rtt == UINT64_MAX) ? rtt_ns : best_rtt;

    if (!s->initialized) {
        s->smoothed_offset_ns = best_offset;
        s->last_update_ns = now_ns;
        s->initialized = 1u;
        return s->smoothed_offset_ns;
    }

    {
        uint64_t dt_ns = (now_ns > s->last_update_ns) ? (now_ns - s->last_update_ns) : 0ULL;
        /* Slew clamp: max_delta = dt_ns * 1500 / 1,000,000 (overflow-safe split) */
        uint64_t max_u = (dt_ns / 1000000ULL) * LV_CHRONOSYNC_MAX_SLEW_PPM +
                         ((dt_ns % 1000000ULL) * LV_CHRONOSYNC_MAX_SLEW_PPM) / 1000000ULL;
        int64_t max_delta = (int64_t)max_u;
        int64_t diff = best_offset - s->smoothed_offset_ns;

        if (dt_ns > 0ULL && max_delta == 0) {
            max_delta = 1;
        }
        if (diff > max_delta) {
            diff = max_delta;
        } else if (diff < -max_delta) {
            diff = -max_delta;
        }
        s->smoothed_offset_ns += diff;
        s->last_update_ns = now_ns;
    }

    return s->smoothed_offset_ns;
}

#if defined(__cplusplus)
} /* extern "C" */
#endif

#endif /* LANVID_CHRONOSYNC_SHM_H */
