/*
 * benchmark.c — Raw C99 translation of discovery/benchmark/benchmark.cpp
 * Original C++ Tailslayer by LaurieWired (Apache-2.0).
 */

#include "benchmark.h"
#include <tailslayer/ts_hw.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <pthread.h>

struct measurement_context {
    ts_benchmark_t   *bench;
    volatile uint8_t *addr;
    int               core_id;
    int               n_samples;
    ts_sample_t      *samples;
};

struct stress_context {
    volatile uint8_t *region;
    uint64_t          region_size;
    int               core_id;
    int              *go;
    int              *stop;
};

struct stress_group {
    pthread_t             threads[TS_BENCH_MAX_STRESS];
    struct stress_context contexts[TS_BENCH_MAX_STRESS];
    int                   count;
    int                   go;
    int                   stop;
};

static const int DEFAULT_STRESS_CORES[] = {8, 9, 10, 13, 15, 24, 25, 26, 29, 31};

void ts_benchmark_init(ts_benchmark_t *b, const ts_app_config_t *config, double tsc_ghz)
{
    b->config         = config;
    b->tsc_ghz        = tsc_ghz;
    b->ready_count    = 0;
    b->measure_signal = 0;
}

void ts_benchmark_reset(ts_benchmark_t *b)
{
    __atomic_store_n(&b->ready_count, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&b->measure_signal, 0, __ATOMIC_RELEASE);
}

static void *measurement_thread(void *arg)
{
    struct measurement_context *ctx = (struct measurement_context *)arg;
    volatile uint8_t *addr = ctx->addr;
    ts_sample_t *samples   = ctx->samples;
    int n                  = ctx->n_samples;
    int i;

    if (ts_pin_to_core(ctx->core_id) != 0) {
        perror("measurement_thread: sched_setaffinity");
        __atomic_fetch_add(&ctx->bench->ready_count, 1, __ATOMIC_RELEASE);
        return NULL;
    }

    __atomic_fetch_add(&ctx->bench->ready_count, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&ctx->bench->measure_signal, __ATOMIC_ACQUIRE))
        ts_pause();

    for (i = 0; i < TS_BENCH_WARMUP_ITERS; i++)
        (void)ts_timed_load_u8(addr, NULL);

    for (i = 0; i < n; i++) {
        uint64_t t0 = 0;
        uint64_t lat = ts_timed_load_u8(addr, &t0);
        samples[i].timestamp = t0;
        samples[i].latency   = lat;
    }
    return NULL;
}

static void *stress_thread(void *arg)
{
    struct stress_context *ctx = (struct stress_context *)arg;
    volatile uint8_t *region   = ctx->region;
    uint64_t size              = ctx->region_size;
    uint64_t mask              = (size - 1ULL) & ~63ULL;
    uint64_t state             = 0xdeadbeef12345678ULL ^ (uint64_t)(uintptr_t)ctx;

    if (ts_pin_to_core(ctx->core_id) != 0) {
        perror("stress_thread: sched_setaffinity");
        return NULL;
    }

    while (!__atomic_load_n(ctx->go, __ATOMIC_ACQUIRE))
        ts_pause();

    while (!__atomic_load_n(ctx->stop, __ATOMIC_ACQUIRE)) {
        uint64_t off;
        volatile uint8_t *target;
        uint8_t val;

        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;

        off    = state & mask;
        target = region + off;
        ts_clflush(target);
        ts_mfence();
        val = *target;
        ts_sink_u8(val);
        ts_mfence();
    }
    return NULL;
}

static void start_stress_threads(const ts_app_config_t *cfg,
                                 int with_stress,
                                 volatile uint8_t *stress_region,
                                 size_t stress_region_size,
                                 struct stress_group *group)
{
    int ncpus, i, n_defaults;

    memset(group, 0, sizeof(*group));
    if (!with_stress || stress_region == NULL || cfg->n_stress <= 0)
        return;

    ncpus = cfg->n_cpus > 0 ? cfg->n_cpus : 1;
    n_defaults = (int)(sizeof(DEFAULT_STRESS_CORES) / sizeof(DEFAULT_STRESS_CORES[0]));

    for (i = 0; i < cfg->n_stress; i++) {
        int core = DEFAULT_STRESS_CORES[i % n_defaults] % ncpus;
        group->contexts[i].region      = stress_region;
        group->contexts[i].region_size = (uint64_t)stress_region_size;
        group->contexts[i].core_id     = core;
        group->contexts[i].go          = &group->go;
        group->contexts[i].stop        = &group->stop;
        if (pthread_create(&group->threads[i], NULL, stress_thread, &group->contexts[i]) != 0) {
            perror("stress_thread: pthread_create");
            break;
        }
        group->count++;
    }

    __atomic_store_n(&group->go, 1, __ATOMIC_RELEASE);
    ts_sleep_us(50000); /* 50 ms so stress threads reach steady state */
}

static void stop_stress_threads(struct stress_group *group)
{
    int i;
    if (group->count <= 0)
        return;
    __atomic_store_n(&group->stop, 1, __ATOMIC_RELEASE);
    for (i = 0; i < group->count; i++)
        (void)pthread_join(group->threads[i], NULL);
    group->count = 0;
}

static int pair_samples_n(ts_sample_t *const *all_samples,
                          int n_channels,
                          int num_samples,
                          uint64_t *out_effective)
{
    int indices[TS_BENCH_MAX_CHANNELS];
    int out_count = 0;
    int c;

    if (n_channels <= 0 || n_channels > TS_BENCH_MAX_CHANNELS)
        return 0;

    memset(indices, 0, sizeof(indices));

    for (;;) {
        uint64_t min_ts      = UINT64_MAX;
        uint64_t max_ts      = 0;
        uint64_t min_latency = UINT64_MAX;
        int min_idx_channel  = -1;
        int out_of_bounds    = 0;

        for (c = 0; c < n_channels; c++) {
            uint64_t ts, lat;
            if (indices[c] >= num_samples) {
                out_of_bounds = 1;
                break;
            }
            ts  = all_samples[c][indices[c]].timestamp;
            lat = all_samples[c][indices[c]].latency;
            if (ts < min_ts) {
                min_ts = ts;
                min_idx_channel = c;
            }
            if (ts > max_ts)
                max_ts = ts;
            if (lat < min_latency)
                min_latency = lat;
        }
        if (out_of_bounds)
            break;

        if ((max_ts - min_ts) < TS_BENCH_MAX_PAIR_GAP) {
            out_effective[out_count++] = min_latency;
            for (c = 0; c < n_channels; c++)
                indices[c]++;
        } else {
            indices[min_idx_channel]++;
        }
    }

    return out_count;
}

static void process_and_write(const ts_benchmark_t *b,
                              const char *name,
                              ts_sample_t *const *channel_samples,
                              int n_channels)
{
    ts_stats_t stats;
    int n_samples = b->config->n_samples;
    uint64_t *lat;
    int c, i;

    stats.tsc_ghz    = b->tsc_ghz;
    stats.raw_prefix = b->config->raw_prefix;

    lat = (uint64_t *)malloc((size_t)n_samples * sizeof(uint64_t));
    if (lat == NULL) {
        perror("process_and_write: malloc lat");
        return;
    }

    for (c = 0; c < n_channels; c++) {
        char label[128];
        ts_percentiles_t p;

        if (n_channels == 1) {
            snprintf(label, sizeof(label), "%s", name);
        } else {
            snprintf(label, sizeof(label), "%s_ch%d", name, c);
            ts_stats_report_stride(&stats, label, channel_samples[c], n_samples);
        }

        for (i = 0; i < n_samples; i++)
            lat[i] = channel_samples[c][i].latency;

        p = ts_stats_compute_percentiles(lat, n_samples);
        ts_stats_print_percentiles(&stats, label, n_samples, &p);
        ts_stats_emit_csv_row(&stats, label, n_samples, n_samples, &p);
        ts_stats_dump_raw_latencies(&stats, label, lat, n_samples);
    }

    if (n_channels > 1) {
        int n_paired = pair_samples_n(channel_samples, n_channels, n_samples, lat);
        ts_percentiles_t pe;

        fprintf(stderr, "  Pairing: %d/%d samples paired across %d channels (%.1f%%)\n",
                n_paired, n_samples, n_channels,
                100.0 * (double)n_paired / (double)n_samples);

        pe = ts_stats_compute_percentiles(lat, n_paired);
        ts_stats_print_percentiles(&stats, name, n_paired, &pe);
        ts_stats_emit_csv_row(&stats, name, n_samples, n_paired, &pe);
        ts_stats_dump_raw_latencies(&stats, name, lat, n_paired);
    }

    free(lat);
}

void ts_benchmark_run_arm(ts_benchmark_t *b,
                          const char *name,
                          volatile uint8_t *const *addrs,
                          const int *cores,
                          int n_channels,
                          int with_stress,
                          volatile uint8_t *stress_region,
                          size_t stress_region_size)
{
    ts_sample_t *all_samples[TS_BENCH_MAX_CHANNELS];
    void *raw_ptrs[TS_BENCH_MAX_CHANNELS];
    struct measurement_context mcontexts[TS_BENCH_MAX_CHANNELS];
    pthread_t mthreads[TS_BENCH_MAX_CHANNELS];
    struct stress_group stress_group;
    int started = 0;
    int i;

    if (n_channels <= 0 || n_channels > TS_BENCH_MAX_CHANNELS)
        return;

    fprintf(stderr, "\n--- Starting arm: %s ---\n", name);

    memset(all_samples, 0, sizeof(all_samples));
    memset(raw_ptrs, 0, sizeof(raw_ptrs));

    for (i = 0; i < n_channels; i++) {
        all_samples[i] = (ts_sample_t *)ts_alloc_aligned64(
            (size_t)b->config->n_samples * sizeof(ts_sample_t), &raw_ptrs[i]);
        if (all_samples[i] == NULL) {
            perror("ts_benchmark_run_arm: alloc samples");
            while (--i >= 0)
                free(raw_ptrs[i]);
            return;
        }
        mcontexts[i].bench     = b;
        mcontexts[i].addr      = addrs[i];
        mcontexts[i].core_id   = cores[i];
        mcontexts[i].n_samples = b->config->n_samples;
        mcontexts[i].samples   = all_samples[i];
    }

    start_stress_threads(b->config, with_stress, stress_region, stress_region_size, &stress_group);

    for (i = 0; i < n_channels; i++) {
        if (pthread_create(&mthreads[i], NULL, measurement_thread, &mcontexts[i]) != 0) {
            perror("measurement_thread: pthread_create");
            break;
        }
        started++;
    }

    while (__atomic_load_n(&b->ready_count, __ATOMIC_ACQUIRE) < started)
        ts_pause();

    __atomic_store_n(&b->measure_signal, 1, __ATOMIC_RELEASE);

    for (i = 0; i < started; i++)
        (void)pthread_join(mthreads[i], NULL);

    stop_stress_threads(&stress_group);

    if (started == n_channels)
        process_and_write(b, name, all_samples, n_channels);

    for (i = 0; i < n_channels; i++)
        free(raw_ptrs[i]);
}
