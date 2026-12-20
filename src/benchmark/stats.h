/*
 * stats.h — Raw C99 translation of discovery/benchmark/stats.hpp
 * Original C++ Tailslayer by LaurieWired (Apache-2.0).
 */

#ifndef TAILSLAYER_BENCH_STATS_H
#define TAILSLAYER_BENCH_STATS_H

#include <stdint.h>

typedef struct ts_percentiles {
    uint64_t min;
    uint64_t p50;
    uint64_t p90;
    uint64_t p95;
    uint64_t p99;
    uint64_t p999;
    uint64_t p9999;
    uint64_t max;
    double   mean;
} ts_percentiles_t;

typedef struct ts_sample {
    uint64_t timestamp;
    uint64_t latency;
} ts_sample_t;

typedef struct ts_stats {
    double      tsc_ghz;
    const char *raw_prefix;
} ts_stats_t;

void             ts_stats_print_percentiles(const ts_stats_t *st, const char *label, int n, const ts_percentiles_t *p);
void             ts_stats_emit_csv_row(const ts_stats_t *st, const char *arm, int n_samples, int n_paired, const ts_percentiles_t *p);
void             ts_stats_dump_raw_latencies(const ts_stats_t *st, const char *arm_name, const uint64_t *latencies, int n);
void             ts_stats_report_stride(const ts_stats_t *st, const char *label, const ts_sample_t *s, int n);
ts_percentiles_t ts_stats_compute_percentiles(uint64_t *data, int n);

#endif /* TAILSLAYER_BENCH_STATS_H */
