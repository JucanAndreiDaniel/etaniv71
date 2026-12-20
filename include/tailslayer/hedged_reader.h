/*
 * hedged_reader.h — Raw C99 translation of Tailslayer's HedgedReader
 *
 * Replicates elements across N independent DRAM channels and spawns N pinned
 * worker threads that wait on a signal function, read their channel's replica,
 * and invoke a work callback on the fetched value.
 *
 * Provides both:
 *   1. Runtime-generic API (`ts_hedged_reader_t`)
 *   2. Zero-overhead compile-time typed generator (`TS_DEFINE_HEDGED_READER`)
 *      equivalent to the original C++20 template specialization.
 *
 * Original C++ Tailslayer by LaurieWired (Apache-2.0).
 */

#ifndef TAILSLAYER_HEDGED_READER_H
#define TAILSLAYER_HEDGED_READER_H

#include "ts_hw.h"

#include <stdio.h>
#include <pthread.h>

#define TS_DEFAULT_CHANNEL_OFFSET 256u
#define TS_DEFAULT_CHANNEL_BIT    8
#define TS_DEFAULT_NUM_CHANNELS   2u
#define TS_DEFAULT_NUM_REPLICAS   2u
#define TS_MAX_REPLICAS           16u
#define TS_SUPERPAGE_SIZE         TS_SIZE_1G
#define TS_FALLBACK_PAGE_SIZE     TS_SIZE_2M

#define TS_DEFAULT_CORE_MEAS_A    11
#define TS_DEFAULT_CORE_MEAS_B    12
#define TS_DEFAULT_CORE_MAIN      14

static inline void ts_pick_default_cores(int *cores, size_t n_replicas)
{
    int ncpus = ts_online_cpus();
    size_t i;

    if (ncpus > TS_DEFAULT_CORE_MAIN) {
        cores[0] = TS_DEFAULT_CORE_MEAS_A;
        if (n_replicas > 1u)
            cores[1] = TS_DEFAULT_CORE_MEAS_B;
        for (i = 2u; i < n_replicas; i++)
            cores[i] = (TS_DEFAULT_CORE_MEAS_B + (int)(i - 1u)) % ncpus;
    } else {
        for (i = 0u; i < n_replicas; i++)
            cores[i] = (int)((i + 1u) % (size_t)ncpus);
    }
}

/* =========================================================================
 * 1. Runtime-generic C99 HedgedReader API
 * ========================================================================= */

typedef size_t (*ts_wait_fn)(void *ctx);
typedef void   (*ts_work_fn)(const void *elem_ptr, void *ctx);

struct ts_hedged_reader;

struct ts_worker_arg {
    struct ts_hedged_reader *reader;
    size_t                   worker_idx;
};

typedef struct ts_hedged_reader {
    size_t elem_size;
    size_t channel_offset;
    int    channel_bit;
    size_t num_channels;
    size_t num_replicas;

    void  *replica_page;
    size_t page_bytes;
    int    mem_mode;

    size_t logical_index;
    size_t capacity;

    size_t chunk_shift;
    size_t chunk_mask;
    size_t stride_in_elements;

    uint8_t             *replicas[TS_MAX_REPLICAS];
    int                  cores[TS_MAX_REPLICAS];
    pthread_t            workers[TS_MAX_REPLICAS];
    struct ts_worker_arg worker_args[TS_MAX_REPLICAS];
    int                  workers_started;

    ts_wait_fn wait_fn;
    void      *wait_ctx;
    ts_work_fn work_fn;
    void      *work_ctx;
} ts_hedged_reader_t;

static inline uint8_t *ts_hr_elem_addr(const ts_hedged_reader_t *r,
                                       size_t replica_idx,
                                       size_t logical_index)
{
    size_t chunk_idx       = logical_index >> r->chunk_shift;
    size_t offset_in_chunk = logical_index & r->chunk_mask;
    size_t element_offset  = (chunk_idx * r->stride_in_elements) + offset_in_chunk;
    return r->replicas[replica_idx] + (element_offset * r->elem_size);
}

static inline void *ts_hr_worker_entry(void *arg)
{
    struct ts_worker_arg *wa = (struct ts_worker_arg *)arg;
    ts_hedged_reader_t *r    = wa->reader;
    size_t idx               = wa->worker_idx;
    size_t read_index;
    const uint8_t *target;

    (void)ts_pin_to_core(r->cores[idx]);

    read_index = r->wait_fn(r->wait_ctx);
    target     = ts_hr_elem_addr(r, idx, read_index);
    r->work_fn(target, r->work_ctx);
    return NULL;
}

static inline int ts_hr_init(ts_hedged_reader_t *r,
                             size_t elem_size,
                             size_t num_replicas,
                             size_t num_channels,
                             size_t channel_offset,
                             int channel_bit,
                             ts_wait_fn wait_fn,
                             void *wait_ctx,
                             ts_work_fn work_fn,
                             void *work_ctx)
{
    size_t elements_per_chunk;
    size_t stride_bytes;
    size_t max_strides;
    size_t i;

    if (r == NULL || elem_size == 0 || wait_fn == NULL || work_fn == NULL)
        return -1;
    if (num_replicas == 0 || num_replicas > TS_MAX_REPLICAS || num_replicas > num_channels)
        return -1;
    if (channel_offset == 0 || (channel_offset % elem_size) != 0)
        return -1;

    elements_per_chunk = channel_offset / elem_size;
    if ((elements_per_chunk & (elements_per_chunk - 1u)) != 0)
        return -1; /* must be power of 2 for shift/mask hot path */

    memset(r, 0, sizeof(*r));
    r->elem_size          = elem_size;
    r->channel_offset     = channel_offset;
    r->channel_bit        = channel_bit;
    r->num_channels       = num_channels;
    r->num_replicas       = num_replicas;
    r->chunk_mask         = elements_per_chunk - 1u;
    r->chunk_shift        = ts_ctz_size(elements_per_chunk);
    r->stride_in_elements = (num_channels * channel_offset) / elem_size;
    r->wait_fn            = wait_fn;
    r->wait_ctx           = wait_ctx;
    r->work_fn            = work_fn;
    r->work_ctx           = work_ctx;

    r->replica_page = ts_alloc_dram_region(TS_SUPERPAGE_SIZE, TS_FALLBACK_PAGE_SIZE,
                                           0x42, 1, &r->page_bytes, &r->mem_mode);
    if (r->replica_page == NULL) {
        perror("ts_hr_init: mmap replica page");
        return -1;
    }

    stride_bytes = num_channels * channel_offset;
    max_strides  = r->page_bytes / stride_bytes;
    r->capacity  = max_strides * elements_per_chunk;

    for (i = 0; i < num_replicas; i++)
        r->replicas[i] = (uint8_t *)r->replica_page + (i * channel_offset);

    ts_pick_default_cores(r->cores, num_replicas);
    return 0;
}

static inline int ts_hr_insert(ts_hedged_reader_t *r, const void *elem)
{
    size_t i;
    if (r->logical_index >= r->capacity)
        return -1;
    for (i = 0; i < r->num_replicas; i++) {
        uint8_t *dst = ts_hr_elem_addr(r, i, r->logical_index);
        memcpy(dst, elem, r->elem_size);
    }
    r->logical_index++;
    return 0;
}

static inline int ts_hr_start_workers(ts_hedged_reader_t *r)
{
    size_t i;
    for (i = 0; i < r->num_replicas; i++) {
        r->worker_args[i].reader     = r;
        r->worker_args[i].worker_idx = i;
        if (pthread_create(&r->workers[i], NULL, ts_hr_worker_entry, &r->worker_args[i]) != 0) {
            perror("ts_hr_start_workers: pthread_create");
            return -1;
        }
    }
    r->workers_started = 1;
    ts_sleep_us(10000); /* 10 ms so workers reach their pinned cores */
    return 0;
}

static inline void ts_hr_join_workers(ts_hedged_reader_t *r)
{
    size_t i;
    if (!r->workers_started)
        return;
    for (i = 0; i < r->num_replicas; i++)
        (void)pthread_join(r->workers[i], NULL);
    r->workers_started = 0;
}

static inline void ts_hr_destroy(ts_hedged_reader_t *r)
{
    if (r == NULL)
        return;
    ts_hr_join_workers(r);
    ts_free_dram_region(r->replica_page, r->page_bytes);
    r->replica_page = NULL;
    r->page_bytes   = 0;
}

/* =========================================================================
 * 2. Compile-time typed HedgedReader generator (zero-overhead inlined calls)
 * ========================================================================= */

#define TS_DEFINE_HEDGED_READER(PREFIX, T, N_REP, WAIT_FN, WORK_FN)                           \
typedef struct PREFIX##_reader PREFIX##_reader_t;                                             \
struct PREFIX##_warg {                                                                        \
    PREFIX##_reader_t *reader;                                                                \
    size_t             idx;                                                                   \
};                                                                                            \
struct PREFIX##_reader {                                                                      \
    size_t               channel_offset;                                                      \
    int                  channel_bit;                                                         \
    size_t               num_channels;                                                        \
    void                *replica_page;                                                        \
    size_t               page_bytes;                                                          \
    int                  mem_mode;                                                            \
    size_t               logical_index;                                                       \
    size_t               capacity;                                                            \
    size_t               chunk_shift;                                                         \
    size_t               chunk_mask;                                                          \
    size_t               stride_in_elements;                                                  \
    T                   *replicas[N_REP];                                                     \
    int                  cores[N_REP];                                                        \
    pthread_t            workers[N_REP];                                                      \
    struct PREFIX##_warg wargs[N_REP];                                                        \
    int                  workers_started;                                                     \
    void                *wait_ctx;                                                            \
    void                *work_ctx;                                                            \
};                                                                                            \
static inline T *PREFIX##_addr(const PREFIX##_reader_t *r, size_t rep, size_t lidx)           \
{                                                                                             \
    size_t chunk_idx       = lidx >> r->chunk_shift;                                          \
    size_t offset_in_chunk = lidx & r->chunk_mask;                                            \
    size_t element_offset  = (chunk_idx * r->stride_in_elements) + offset_in_chunk;           \
    return r->replicas[rep] + element_offset;                                                 \
}                                                                                             \
static inline void *PREFIX##_worker(void *arg)                                                \
{                                                                                             \
    struct PREFIX##_warg *wa = (struct PREFIX##_warg *)arg;                                   \
    PREFIX##_reader_t *r     = wa->reader;                                                    \
    size_t idx               = wa->idx;                                                       \
    size_t read_index;                                                                        \
    volatile T *target;                                                                       \
    (void)ts_pin_to_core(r->cores[idx]);                                                      \
    read_index = WAIT_FN(r->wait_ctx);                                                        \
    target     = PREFIX##_addr(r, idx, read_index);                                           \
    WORK_FN(*target, r->work_ctx);                                                            \
    return NULL;                                                                              \
}                                                                                             \
static inline int PREFIX##_init(PREFIX##_reader_t *r,                                         \
                                size_t channel_offset, int channel_bit, size_t num_channels,  \
                                void *wait_ctx, void *work_ctx)                               \
{                                                                                             \
    size_t elems_per_chunk, stride_bytes, i;                                                  \
    if (r == NULL || (size_t)(N_REP) > num_channels) return -1;                               \
    if (channel_offset == 0 || (channel_offset % sizeof(T)) != 0) return -1;                  \
    elems_per_chunk = channel_offset / sizeof(T);                                             \
    if ((elems_per_chunk & (elems_per_chunk - 1u)) != 0) return -1;                           \
    memset(r, 0, sizeof(*r));                                                                 \
    r->channel_offset     = channel_offset;                                                   \
    r->channel_bit        = channel_bit;                                                      \
    r->num_channels       = num_channels;                                                     \
    r->chunk_mask         = elems_per_chunk - 1u;                                             \
    r->chunk_shift        = ts_ctz_size(elems_per_chunk);                                     \
    r->stride_in_elements = (num_channels * channel_offset) / sizeof(T);                      \
    r->wait_ctx           = wait_ctx;                                                         \
    r->work_ctx           = work_ctx;                                                         \
    r->replica_page       = ts_alloc_dram_region(TS_SUPERPAGE_SIZE, TS_FALLBACK_PAGE_SIZE,    \
                                                 0x42, 1, &r->page_bytes, &r->mem_mode);      \
    if (r->replica_page == NULL) return -1;                                                   \
    stride_bytes = num_channels * channel_offset;                                             \
    r->capacity  = (r->page_bytes / stride_bytes) * elems_per_chunk;                          \
    for (i = 0; i < (size_t)(N_REP); i++)                                                     \
        r->replicas[i] = (T *)((uint8_t *)r->replica_page + (i * channel_offset));            \
    ts_pick_default_cores(r->cores, (size_t)(N_REP));                                         \
    return 0;                                                                                 \
}                                                                                             \
static inline int PREFIX##_insert(PREFIX##_reader_t *r, T val)                                \
{                                                                                             \
    size_t i;                                                                                 \
    if (r->logical_index >= r->capacity) return -1;                                           \
    for (i = 0; i < (size_t)(N_REP); i++)                                                     \
        *PREFIX##_addr(r, i, r->logical_index) = val;                                         \
    r->logical_index++;                                                                       \
    return 0;                                                                                 \
}                                                                                             \
static inline int PREFIX##_start_workers(PREFIX##_reader_t *r)                                \
{                                                                                             \
    size_t i;                                                                                 \
    for (i = 0; i < (size_t)(N_REP); i++) {                                                   \
        r->wargs[i].reader = r;                                                               \
        r->wargs[i].idx    = i;                                                               \
        if (pthread_create(&r->workers[i], NULL, PREFIX##_worker, &r->wargs[i]) != 0)         \
            return -1;                                                                        \
    }                                                                                         \
    r->workers_started = 1;                                                                   \
    ts_sleep_us(10000);                                                                       \
    return 0;                                                                                 \
}                                                                                             \
static inline void PREFIX##_destroy(PREFIX##_reader_t *r)                                     \
{                                                                                             \
    size_t i;                                                                                 \
    if (r == NULL) return;                                                                    \
    if (r->workers_started) {                                                                 \
        for (i = 0; i < (size_t)(N_REP); i++)                                                 \
            (void)pthread_join(r->workers[i], NULL);                                          \
        r->workers_started = 0;                                                               \
    }                                                                                         \
    ts_free_dram_region(r->replica_page, r->page_bytes);                                      \
    r->replica_page = NULL;                                                                   \
    r->page_bytes   = 0;                                                                      \
}

#endif /* TAILSLAYER_HEDGED_READER_H */
