/*
 * stats.c — Raw C99 translation of discovery/benchmark/stats.cpp
 * Original C++ Tailslayer by LaurieWired (Apache-2.0).
 */

#include "stats.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

static int cmp_u64(const void *a, const void *b)
{
    uint64_t va = *(const uint64_t *)a;
    uint64_t vb = *(const uint64_t *)b;
    return (va > vb) - (va < vb);
}

static int min_int(int a, int b)
{
    return a < b ? a : b;
}

void ts_stats_print_percentiles(const ts_stats_t *st, const char *label, int n, const ts_percentiles_t *p)
{
    double ghz = st->tsc_ghz;
    fprintf(stderr, "\n=== ARM: %s (n=%d) ===\n", label, n);
    fprintf(stderr,
            "  min=%" PRIu64 " (%.1fns)  p50=%" PRIu64 " (%.1fns)  "
            "p90=%" PRIu64 " (%.1fns)  p95=%" PRIu64 " (%.1fns)\n",
            p->min, (double)p->min / ghz, p->p50, (double)p->p50 / ghz,
            p->p90, (double)p->p90 / ghz, p->p95, (double)p->p95 / ghz);
    fprintf(stderr,
            "  p99=%" PRIu64 " (%.1fns)  p99.9=%" PRIu64 " (%.1fns)  "
            "p99.99=%" PRIu64 " (%.1fns)  max=%" PRIu64 " (%.1fns)\n",
            p->p99, (double)p->p99 / ghz, p->p999, (double)p->p999 / ghz,
            p->p9999, (double)p->p9999 / ghz, p->max, (double)p->max / ghz);
    fprintf(stderr, "  mean=%.1f (%.1fns)\n", p->mean, p->mean / ghz);
}

void ts_stats_emit_csv_row(const ts_stats_t *st, const char *arm, int n_samples, int n_paired, const ts_percentiles_t *p)
{
    printf("%s,%d,%d,%.3f,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ","
           "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%.1f\n",
           arm, n_samples, n_paired, st->tsc_ghz,
           p->min, p->p50, p->p90, p->p95,
           p->p99, p->p999, p->p9999, p->max, p->mean);
}

void ts_stats_dump_raw_latencies(const ts_stats_t *st, const char *arm_name, const uint64_t *latencies, int n)
{
    char path[512];
    FILE *f;
    int i;

    if (st->raw_prefix == NULL || st->raw_prefix[0] == '\0')
        return;

    snprintf(path, sizeof(path), "%s_%s.csv", st->raw_prefix, arm_name);
    f = fopen(path, "w");
    if (f == NULL) {
        perror(path);
        return;
    }
    fprintf(f, "latency_cyc\n");
    for (i = 0; i < n; i++)
        fprintf(f, "%" PRIu64 "\n", latencies[i]);
    fclose(f);
    fprintf(stderr, "  Dumped %d raw latencies to %s\n", n, path);
}

void ts_stats_report_stride(const ts_stats_t *st, const char *label, const ts_sample_t *s, int n)
{
    int count, i;
    uint64_t *strides;
    (void)st;

    if (n < 2)
        return;
    count = min_int(n - 1, 10000);
    strides = (uint64_t *)malloc((size_t)count * sizeof(uint64_t));
    if (strides == NULL)
        return;

    for (i = 0; i < count; i++)
        strides[i] = s[i + 1].timestamp - s[i].timestamp;

    qsort(strides, (size_t)count, sizeof(uint64_t), cmp_u64);
    fprintf(stderr,
            "  %s stride: min=%" PRIu64 " p50=%" PRIu64 " p99=%" PRIu64
            " max=%" PRIu64 " (first %d samples)\n",
            label, strides[0], strides[count / 2],
            strides[(int)((double)count * 0.99)], strides[count - 1], count);
    free(strides);
}

ts_percentiles_t ts_stats_compute_percentiles(uint64_t *data, int n)
{
    ts_percentiles_t out;
    double sum = 0.0;
    int i;

    memset(&out, 0, sizeof(out));
    if (n <= 0 || data == NULL)
        return out;

    qsort(data, (size_t)n, sizeof(uint64_t), cmp_u64);

    out.min   = data[0];
    out.p50   = data[(int)((double)n * 0.50)];
    out.p90   = data[(int)((double)n * 0.90)];
    out.p95   = data[(int)((double)n * 0.95)];
    out.p99   = data[(int)((double)n * 0.99)];
    out.p999  = data[min_int(n - 1, (int)((double)n * 0.999))];
    out.p9999 = data[min_int(n - 1, (int)((double)n * 0.9999))];
    out.max   = data[n - 1];

    for (i = 0; i < n; i++)
        sum += (double)data[i];
    out.mean = sum / (double)n;
    return out;
}
