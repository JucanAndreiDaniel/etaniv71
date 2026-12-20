/*
 * main.c — Channel-hedged DRAM read benchmark (Raw C99 translation)
 *
 * Compatible with gcc/clang and xspe's tools/xcc.
 * Original C++ Tailslayer by LaurieWired (Apache-2.0).
 */

#include "app_config.h"
#include "benchmark.h"
#include <tailslayer/ts_hw.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <inttypes.h>

typedef struct ts_memory_setup {
    void             *replica_page;
    size_t            replica_bytes;
    int               replica_mode;
    void             *stress_page;
    size_t            stress_bytes;
    int               stress_mode;
    volatile uint8_t *replicas[TS_BENCH_MAX_CHANNELS];
    int               ok;
} ts_memory_setup_t;

static double setup_environment(const ts_app_config_t *cfg)
{
    double tsc_ghz;
    if (ts_pin_to_core(cfg->core_main) != 0)
        perror("pin main to coordinator core");
    else
        fprintf(stderr, "Main thread pinned to core %d\n", cfg->core_main);

    tsc_ghz = ts_calibrate_tsc_ghz();
    fprintf(stderr, "TSC frequency: %.3f GHz\n", tsc_ghz);
    return tsc_ghz;
}

static int setup_replica_page(const ts_app_config_t *cfg, ts_memory_setup_t *mem)
{
    uint64_t phys_addrs[TS_BENCH_MAX_CHANNELS];
    int channels[TS_BENCH_MAX_CHANNELS];
    int pagemap_ok = 1;
    int i, j;

    mem->replica_page = ts_alloc_dram_region(TS_SIZE_1G, TS_BENCH_FALLBACK_REPLICA_BYTES,
                                             0x42, cfg->try_hugetlb,
                                             &mem->replica_bytes, &mem->replica_mode);
    if (mem->replica_page == NULL) {
        perror("mmap replica page");
        return 0;
    }

    fprintf(stderr, "Replica page: %zu bytes (%s)\n",
            mem->replica_bytes, ts_mem_mode_name(mem->replica_mode));

    mem->replicas[0] = (volatile uint8_t *)mem->replica_page;
    for (i = 1; i < cfg->n_channels; i++) {
        size_t off = (size_t)i * (size_t)cfg->channel_offset;
        if (off + 64u > mem->replica_bytes) {
            fprintf(stderr, "Channel offset %zu exceeds replica page size %zu\n",
                    off, mem->replica_bytes);
            ts_free_dram_region(mem->replica_page, mem->replica_bytes);
            mem->replica_page = NULL;
            return 0;
        }
        mem->replicas[i] = mem->replicas[0] + off;
        memcpy((uint8_t *)mem->replica_page + off, mem->replica_page, 64u);
    }

    for (i = 0; i < cfg->n_channels; i++) {
        phys_addrs[i] = ts_virt_to_phys((uint64_t)(uintptr_t)mem->replicas[i]);
        if (phys_addrs[i] == 0) {
            pagemap_ok = 0;
            break;
        }
        channels[i] = ts_compute_channel(phys_addrs[i], cfg->channel_bit);
        fprintf(stderr, "replica_%d: virt=%p phys=0x%" PRIx64 " channel=%d\n",
                i, (const void *)mem->replicas[i], phys_addrs[i], channels[i]);
    }

    if (!pagemap_ok) {
        if (cfg->require_pagemap) {
            fprintf(stderr, "ERROR: Cannot read physical addresses from /proc/self/pagemap (need root/CAP_SYS_ADMIN)\n");
            ts_free_dram_region(mem->replica_page, mem->replica_bytes);
            mem->replica_page = NULL;
            return 0;
        }
        fprintf(stderr, "[warn] /proc/self/pagemap PFN unavailable (non-root/Docker); "
                "relying on virtual offset (channel_offset=%d, bit=%d)\n",
                cfg->channel_offset, cfg->channel_bit);
        for (i = 0; i < cfg->n_channels; i++) {
            fprintf(stderr, "replica_%d: virt=%p offset=+%d\n",
                    i, (const void *)mem->replicas[i], i * cfg->channel_offset);
        }
        return 1;
    }

    if (cfg->n_channels == 2) {
        for (i = 0; i < cfg->n_channels; i++) {
            for (j = i + 1; j < cfg->n_channels; j++) {
                if (channels[i] == channels[j]) {
                    fprintf(stderr, "ERROR: Replicas %d and %d on same channel (%d)!\n",
                            i, j, channels[i]);
                    ts_free_dram_region(mem->replica_page, mem->replica_bytes);
                    mem->replica_page = NULL;
                    return 0;
                }
            }
        }
    }

    return 1;
}

static int setup_stress_page(const ts_app_config_t *cfg, ts_memory_setup_t *mem)
{
    if (!cfg->do_single_stress && !cfg->do_hedged_stress)
        return 1;

    mem->stress_page = ts_alloc_dram_region(TS_SIZE_1G, cfg->stress_fallback_bytes,
                                            0xAB, cfg->try_hugetlb,
                                            &mem->stress_bytes, &mem->stress_mode);
    if (mem->stress_page == NULL) {
        perror("mmap stress page");
        return 0;
    }

    fprintf(stderr, "Stress page:  %zu bytes (%s)\n",
            mem->stress_bytes, ts_mem_mode_name(mem->stress_mode));
    return 1;
}

static void setup_memory(const ts_app_config_t *cfg, ts_memory_setup_t *mem)
{
    memset(mem, 0, sizeof(*mem));
    if (!setup_replica_page(cfg, mem))
        return;
    if (!setup_stress_page(cfg, mem)) {
        ts_free_dram_region(mem->replica_page, mem->replica_bytes);
        mem->replica_page = NULL;
        return;
    }
    mem->ok = 1;
}

static void execute_benchmarks(const ts_app_config_t *cfg, double tsc_ghz, const ts_memory_setup_t *mem)
{
    ts_benchmark_t bench;
    int cores[TS_BENCH_MAX_CHANNELS];
    int ncpus = cfg->n_cpus > 0 ? cfg->n_cpus : 1;
    int i;
    volatile uint8_t *stress = (volatile uint8_t *)mem->stress_page;

    printf("arm,n_samples,n_paired,tsc_ghz,min_cyc,p50_cyc,p90_cyc,p95_cyc,"
           "p99_cyc,p999_cyc,p9999_cyc,max_cyc,mean_cyc\n");

    ts_benchmark_init(&bench, cfg, tsc_ghz);

    cores[0] = cfg->core_a % ncpus;
    if (cfg->n_channels > 1)
        cores[1] = cfg->core_b % ncpus;
    for (i = 2; i < cfg->n_channels; i++)
        cores[i] = (cfg->core_b + i - 1) % ncpus;

    if (cfg->do_single_quiet) {
        ts_benchmark_run_arm(&bench, "single_quiet", &mem->replicas[0], &cores[0], 1, 0, NULL, 0);
        ts_benchmark_reset(&bench);
    }
    if (cfg->do_hedged_quiet) {
        ts_benchmark_run_arm(&bench, "hedged_quiet", mem->replicas, cores, cfg->n_channels, 0, NULL, 0);
        ts_benchmark_reset(&bench);
    }
    if (cfg->do_single_stress) {
        ts_benchmark_run_arm(&bench, "single_stress", &mem->replicas[0], &cores[0], 1, 1, stress, mem->stress_bytes);
        ts_benchmark_reset(&bench);
    }
    if (cfg->do_hedged_stress) {
        ts_benchmark_run_arm(&bench, "hedged_stress", mem->replicas, cores, cfg->n_channels, 1, stress, mem->stress_bytes);
        ts_benchmark_reset(&bench);
    }
}

int main(int argc, char **argv)
{
    ts_app_config_t cfg;
    ts_memory_setup_t mem;
    double tsc_ghz;
    int rc;

    rc = ts_config_parse_cli(&cfg, argc, argv);
    if (rc != 0)
        return rc > 0 ? 0 : 1;

    tsc_ghz = setup_environment(&cfg);
    if (tsc_ghz <= 0.0)
        return 1;

    setup_memory(&cfg, &mem);
    if (!mem.ok)
        return 1;

    execute_benchmarks(&cfg, tsc_ghz, &mem);

    ts_free_dram_region(mem.stress_page, mem.stress_bytes);
    ts_free_dram_region(mem.replica_page, mem.replica_bytes);
    return 0;
}
