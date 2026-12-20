/*
 * app_config.c — Raw C99 CLI parser for hedged DRAM benchmark (no getopt.h)
 * Original C++ Tailslayer by LaurieWired (Apache-2.0).
 */

#include "app_config.h"
#include <tailslayer/ts_hw.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void ts_config_init_defaults(ts_app_config_t *cfg)
{
    int ncpus = ts_online_cpus();
    memset(cfg, 0, sizeof(*cfg));

    cfg->n_cpus                = ncpus;
    cfg->n_samples             = TS_BENCH_DEFAULT_SAMPLES;
    cfg->n_stress              = TS_BENCH_DEFAULT_STRESS;
    cfg->channel_bit           = TS_BENCH_DEFAULT_CHANNEL_BIT;
    cfg->channel_offset        = TS_BENCH_DEFAULT_CHANNEL_OFFSET;
    cfg->n_channels            = TS_BENCH_DEFAULT_NUM_CHANNELS;
    cfg->try_hugetlb           = 1;
    cfg->require_pagemap       = 0;
    cfg->stress_fallback_bytes = TS_BENCH_FALLBACK_STRESS_BYTES;
    cfg->raw_prefix            = NULL;

    if (ncpus > 14) {
        cfg->core_a    = 11;
        cfg->core_b    = 12;
        cfg->core_main = 14;
    } else {
        cfg->core_main = 0;
        cfg->core_a    = (ncpus > 1) ? 1 : 0;
        cfg->core_b    = (ncpus > 2) ? 2 : cfg->core_a;
    }
}

void ts_config_usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  -a, --all                 Run all four arms\n"
            "  -A, --arm ARM             Run specific arm:\n"
            "                              single_quiet, dual_quiet,\n"
            "                              single_stress, dual_stress\n"
            "  -n, --samples N           Samples per arm (default: %d)\n"
            "  -s, --stress-threads N    Number of stress threads (default: %d)\n"
            "  -1, --core-a N            Measurement core A\n"
            "  -2, --core-b N            Measurement core B\n"
            "      --core-main N         Coordinator core\n"
            "  -B, --channel-bit N       Physical address bit for channel (default: %d)\n"
            "  -O, --channel-offset N    Byte offset between channel replicas (default: %d)\n"
            "  -C, --channels N          Number of memory channels (default: %d)\n"
            "  -R, --raw-prefix PATH     Dump raw latencies to PATH_<arm>.csv\n"
            "      --stress-mb N         Fallback stress buffer MiB (power of 2, default: 32)\n"
            "      --no-hugetlb          Skip MAP_HUGETLB and use anon mmap directly\n"
            "      --require-pagemap     Abort if /proc/self/pagemap PFN cannot be verified\n"
            "  -h, --help                Show this help\n",
            prog,
            TS_BENCH_DEFAULT_SAMPLES,
            TS_BENCH_DEFAULT_STRESS,
            TS_BENCH_DEFAULT_CHANNEL_BIT,
            TS_BENCH_DEFAULT_CHANNEL_OFFSET,
            TS_BENCH_DEFAULT_NUM_CHANNELS);
}

static size_t round_pow2_down(size_t v)
{
    size_t p = 4096u;
    while ((p << 1u) > p && (p << 1u) <= v)
        p <<= 1u;
    return p;
}

int ts_config_parse_cli(ts_app_config_t *cfg, int argc, char **argv)
{
    int i;
    ts_config_init_defaults(cfg);

    for (i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "-a") == 0 || strcmp(arg, "--all") == 0) {
            cfg->do_all = 1;
        } else if ((strcmp(arg, "-A") == 0 || strcmp(arg, "--arm") == 0) && i + 1 < argc) {
            const char *arm = argv[++i];
            if (strcmp(arm, "single_quiet") == 0)       cfg->do_single_quiet = 1;
            else if (strcmp(arm, "dual_quiet") == 0)    cfg->do_hedged_quiet = 1;
            else if (strcmp(arm, "hedged_quiet") == 0)  cfg->do_hedged_quiet = 1;
            else if (strcmp(arm, "single_stress") == 0) cfg->do_single_stress = 1;
            else if (strcmp(arm, "dual_stress") == 0)   cfg->do_hedged_stress = 1;
            else if (strcmp(arm, "hedged_stress") == 0) cfg->do_hedged_stress = 1;
            else {
                fprintf(stderr, "Unknown arm: %s\n", arm);
                ts_config_usage(argv[0]);
                return -1;
            }
        } else if ((strcmp(arg, "-n") == 0 || strcmp(arg, "--samples") == 0) && i + 1 < argc) {
            cfg->n_samples = atoi(argv[++i]);
        } else if ((strcmp(arg, "-s") == 0 || strcmp(arg, "--stress-threads") == 0) && i + 1 < argc) {
            cfg->n_stress = atoi(argv[++i]);
        } else if ((strcmp(arg, "-1") == 0 || strcmp(arg, "--core-a") == 0) && i + 1 < argc) {
            cfg->core_a = atoi(argv[++i]);
        } else if ((strcmp(arg, "-2") == 0 || strcmp(arg, "--core-b") == 0) && i + 1 < argc) {
            cfg->core_b = atoi(argv[++i]);
        } else if (strcmp(arg, "--core-main") == 0 && i + 1 < argc) {
            cfg->core_main = atoi(argv[++i]);
        } else if ((strcmp(arg, "-B") == 0 || strcmp(arg, "--channel-bit") == 0) && i + 1 < argc) {
            cfg->channel_bit = atoi(argv[++i]);
            cfg->channel_offset = 1 << cfg->channel_bit;
        } else if ((strcmp(arg, "-O") == 0 || strcmp(arg, "--channel-offset") == 0) && i + 1 < argc) {
            cfg->channel_offset = atoi(argv[++i]);
        } else if ((strcmp(arg, "-C") == 0 || strcmp(arg, "--channels") == 0) && i + 1 < argc) {
            cfg->n_channels = atoi(argv[++i]);
        } else if ((strcmp(arg, "-R") == 0 || strcmp(arg, "--raw-prefix") == 0) && i + 1 < argc) {
            cfg->raw_prefix = argv[++i];
        } else if (strcmp(arg, "--stress-mb") == 0 && i + 1 < argc) {
            int mb = atoi(argv[++i]);
            if (mb < 1) mb = 1;
            cfg->stress_fallback_bytes = round_pow2_down((size_t)mb * 1024u * 1024u);
        } else if (strcmp(arg, "--no-hugetlb") == 0) {
            cfg->try_hugetlb = 0;
        } else if (strcmp(arg, "--require-pagemap") == 0) {
            cfg->require_pagemap = 1;
        } else if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            ts_config_usage(argv[0]);
            return 1;
        } else {
            fprintf(stderr, "Unknown or incomplete option: %s\n", arg);
            ts_config_usage(argv[0]);
            return -1;
        }
    }

    if (cfg->do_all) {
        cfg->do_single_quiet = 1;
        cfg->do_hedged_quiet = 1;
        cfg->do_single_stress = 1;
        cfg->do_hedged_stress = 1;
    }

    if (!cfg->do_single_quiet && !cfg->do_hedged_quiet &&
        !cfg->do_single_stress && !cfg->do_hedged_stress) {
        ts_config_usage(argv[0]);
        return -1;
    }

    if (cfg->n_samples <= 0) {
        fprintf(stderr, "Invalid --samples\n");
        return -1;
    }
    if (cfg->n_channels < 1 || cfg->n_channels > TS_BENCH_MAX_CHANNELS) {
        fprintf(stderr, "--channels must be between 1 and %d\n", TS_BENCH_MAX_CHANNELS);
        return -1;
    }
    if (cfg->n_stress < 0)
        cfg->n_stress = 0;
    if (cfg->n_stress > TS_BENCH_MAX_STRESS)
        cfg->n_stress = TS_BENCH_MAX_STRESS;

    return 0;
}
