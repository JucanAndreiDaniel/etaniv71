/*
 * app_config.h — Raw C99 translation of discovery/benchmark/app_config.hpp
 * Original C++ Tailslayer by LaurieWired (Apache-2.0).
 */

#ifndef TAILSLAYER_BENCH_APP_CONFIG_H
#define TAILSLAYER_BENCH_APP_CONFIG_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stddef.h>
#include <stdint.h>

#define TS_BENCH_MAX_CHANNELS           16
#define TS_BENCH_MAX_STRESS             16
#define TS_BENCH_DEFAULT_CHANNEL_OFFSET 256
#define TS_BENCH_DEFAULT_CHANNEL_BIT    8
#define TS_BENCH_DEFAULT_NUM_CHANNELS   2
#define TS_BENCH_DEFAULT_SAMPLES        5000000
#define TS_BENCH_DEFAULT_STRESS         4
#define TS_BENCH_WARMUP_ITERS           5000
#define TS_BENCH_MAX_PAIR_GAP           400ULL
#define TS_BENCH_FALLBACK_REPLICA_BYTES ((size_t)2u * 1024u * 1024u)
#define TS_BENCH_FALLBACK_STRESS_BYTES  ((size_t)32u * 1024u * 1024u)

typedef struct ts_app_config {
    int do_all;
    int do_single_quiet;
    int do_hedged_quiet;
    int do_single_stress;
    int do_hedged_stress;

    int n_samples;
    int n_stress;

    int core_main;
    int core_a;
    int core_b;
    int n_cpus;
    int channel_bit;
    int channel_offset;
    int n_channels;

    int try_hugetlb;
    int require_pagemap;
    size_t stress_fallback_bytes;

    const char *raw_prefix;
} ts_app_config_t;

void ts_config_init_defaults(ts_app_config_t *cfg);
int  ts_config_parse_cli(ts_app_config_t *cfg, int argc, char **argv);
void ts_config_usage(const char *prog);

#endif /* TAILSLAYER_BENCH_APP_CONFIG_H */
