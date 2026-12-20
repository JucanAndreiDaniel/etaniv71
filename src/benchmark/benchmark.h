/*
 * benchmark.h — Raw C99 translation of discovery/benchmark/benchmark.hpp
 * Original C++ Tailslayer by LaurieWired (Apache-2.0).
 */

#ifndef TAILSLAYER_BENCH_BENCHMARK_H
#define TAILSLAYER_BENCH_BENCHMARK_H

#include "app_config.h"
#include "stats.h"

#include <stddef.h>
#include <stdint.h>

typedef struct ts_benchmark {
    const ts_app_config_t *config;
    double                 tsc_ghz;
    int                    ready_count;
    int                    measure_signal;
} ts_benchmark_t;

void ts_benchmark_init(ts_benchmark_t *b, const ts_app_config_t *config, double tsc_ghz);
void ts_benchmark_reset(ts_benchmark_t *b);
void ts_benchmark_run_arm(ts_benchmark_t *b,
                          const char *name,
                          volatile uint8_t *const *addrs,
                          const int *cores,
                          int n_channels,
                          int with_stress,
                          volatile uint8_t *stress_region,
                          size_t stress_region_size);

#endif /* TAILSLAYER_BENCH_BENCHMARK_H */
