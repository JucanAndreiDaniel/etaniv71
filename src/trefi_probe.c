/*
 * trefi_probe.c — Detect periodic DRAM refresh (tREFI) jitter via clflush timing
 *
 * Raw C99 translation with minimal dependencies (no getopt.h, compatible with
 * gcc/clang and xspe's tools/xcc, with automatic hugepage fallback for Docker).
 *
 * Probes a single address with clflush+reload, records spike timestamps, and
 * reports both harmonic binning against expected tREFI and a wide-range peak
 * scan across [1.5 us, 16.0 us] (covering LPDDR5/DDR5 1.95/3.9 us and DDR4 7.8 us).
 *
 * Original by LaurieWired (Apache-2.0).
 */

#include <tailslayer/ts_hw.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <inttypes.h>
#include <math.h>

#define CALIB_PROBES      500000
#define MAX_SPIKES        2000000
#define DEFAULT_PROBES    20000000
#define DEFAULT_TREFI_US  7.8

static int cmp_u64(const void *a, const void *b)
{
    uint64_t va = *(const uint64_t *)a;
    uint64_t vb = *(const uint64_t *)b;
    return (va > vb) - (va < vb);
}

struct spike {
    uint64_t tsc;
    uint64_t latency;
};

static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  -n, --probes N       Number of probes (default: %d)\n"
            "  -T, --threshold N    Manual spike threshold in cycles (default: auto)\n"
            "  -t, --trefi-us F     Expected tREFI in us (default: %.1f; DDR5/LPDDR5: 3.9)\n"
            "  -m, --thresh-mult F  Auto threshold multiplier of median (default: 2.0)\n"
            "  -c, --core N         Pin probe thread to CPU core N (default: no pin)\n"
            "      --no-csv         Suppress spike CSV output on stdout\n"
            "      --no-hugetlb     Skip MAP_HUGETLB and use anon mmap directly\n"
            "  -h, --help           Show this help\n",
            prog, DEFAULT_PROBES, DEFAULT_TREFI_US);
}

int main(int argc, char **argv)
{
    int n_probes = DEFAULT_PROBES;
    uint64_t manual_threshold = 0;
    double trefi_us = DEFAULT_TREFI_US;
    double thresh_mult = 2.0;
    int pin_core = -1;
    int emit_csv = 1;
    int try_hugetlb = 1;
    int i;

    for (i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if ((strcmp(arg, "-n") == 0 || strcmp(arg, "--probes") == 0) && i + 1 < argc) {
            n_probes = atoi(argv[++i]);
        } else if ((strcmp(arg, "-T") == 0 || strcmp(arg, "--threshold") == 0) && i + 1 < argc) {
            manual_threshold = (uint64_t)strtoull(argv[++i], NULL, 0);
        } else if ((strcmp(arg, "-t") == 0 || strcmp(arg, "--trefi-us") == 0) && i + 1 < argc) {
            trefi_us = atof(argv[++i]);
        } else if ((strcmp(arg, "-m") == 0 || strcmp(arg, "--thresh-mult") == 0) && i + 1 < argc) {
            thresh_mult = atof(argv[++i]);
        } else if ((strcmp(arg, "-c") == 0 || strcmp(arg, "--core") == 0) && i + 1 < argc) {
            pin_core = atoi(argv[++i]);
        } else if (strcmp(arg, "--no-csv") == 0) {
            emit_csv = 0;
        } else if (strcmp(arg, "--no-hugetlb") == 0) {
            try_hugetlb = 0;
        } else if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown or incomplete option: %s\n", arg);
            usage(argv[0]);
            return 1;
        }
    }

    if (n_probes <= 0) {
        fprintf(stderr, "Invalid --probes value\n");
        return 1;
    }

    if (pin_core >= 0) {
        if (ts_pin_to_core(pin_core) != 0)
            perror("pin_to_core");
        else
            fprintf(stderr, "Pinned to core %d\n", pin_core);
    }

    double tsc_ghz = ts_calibrate_tsc_ghz();
    fprintf(stderr, "TSC: %.3f GHz\n", tsc_ghz);

    double expected_trefi_cyc = trefi_us * 1000.0 * tsc_ghz;
    fprintf(stderr, "Expected tREFI: %.2f us = %.0f cycles\n",
            trefi_us, expected_trefi_cyc);

    size_t map_bytes = 0;
    int mem_mode = TS_MEM_FAILED;
    void *p = ts_alloc_dram_region(TS_SIZE_2M, TS_SIZE_2M, 0x42,
                                   try_hugetlb, &map_bytes, &mem_mode);
    if (p == NULL) {
        perror("ts_alloc_dram_region");
        return 1;
    }
    fprintf(stderr, "Probe page: %zu bytes (%s)\n", map_bytes, ts_mem_mode_name(mem_mode));

    volatile uint8_t *addr = (volatile uint8_t *)p;

    fprintf(stderr, "\n=== CALIBRATING ===\n");
    uint64_t *calib = (uint64_t *)malloc((size_t)CALIB_PROBES * sizeof(uint64_t));
    if (calib == NULL) {
        perror("malloc calib");
        ts_free_dram_region(p, map_bytes);
        return 1;
    }

    for (i = 0; i < 2000; i++)
        (void)ts_timed_load_u8(addr, NULL);
    for (i = 0; i < CALIB_PROBES; i++)
        calib[i] = ts_timed_load_u8(addr, NULL);

    qsort(calib, (size_t)CALIB_PROBES, sizeof(uint64_t), cmp_u64);

    uint64_t median = calib[CALIB_PROBES / 2];
    uint64_t p90    = calib[(int)(CALIB_PROBES * 0.90)];
    uint64_t p99    = calib[(int)(CALIB_PROBES * 0.99)];
    uint64_t p999   = calib[(int)(CALIB_PROBES * 0.999)];
    uint64_t p9999  = calib[(int)(CALIB_PROBES * 0.9999)];

    uint64_t threshold = (manual_threshold > 0)
                             ? manual_threshold
                             : (uint64_t)(thresh_mult * (double)median);

    int n_above = 0;
    for (i = 0; i < CALIB_PROBES; i++) {
        if (calib[i] > threshold)
            n_above++;
    }

    fprintf(stderr, "  %d probes: median=%" PRIu64 " (%.1fns) p90=%" PRIu64
            " p99=%" PRIu64 " p99.9=%" PRIu64 " p99.99=%" PRIu64 "\n",
            CALIB_PROBES, median, (double)median / tsc_ghz, p90, p99, p999, p9999);
    fprintf(stderr, "  Threshold: %" PRIu64 " (%.1fx median)\n", threshold, thresh_mult);
    fprintf(stderr, "  Calibration spikes: %d (%.3f%%)\n",
            n_above, 100.0 * (double)n_above / (double)CALIB_PROBES);
    free(calib);

    struct spike *spikes = (struct spike *)malloc((size_t)MAX_SPIKES * sizeof(struct spike));
    if (spikes == NULL) {
        perror("malloc spikes");
        ts_free_dram_region(p, map_bytes);
        return 1;
    }
    int n_spikes = 0;

    fprintf(stderr, "\n=== PROBING (%d probes) ===\n", n_probes);
    uint64_t tsc_start = ts_rdtsc_lfence();

    for (i = 0; i < n_probes; i++) {
        uint64_t t0 = 0;
        uint64_t lat = ts_timed_load_u8(addr, &t0);

        if (lat > threshold && n_spikes < MAX_SPIKES) {
            spikes[n_spikes].tsc = t0;
            spikes[n_spikes].latency = lat;
            n_spikes++;
        }
    }

    uint64_t tsc_end = ts_rdtscp_lfence();
    double elapsed_s = (double)(tsc_end - tsc_start) / (tsc_ghz * 1e9);

    fprintf(stderr, "  Duration: %.2f s\n", elapsed_s);
    fprintf(stderr, "  Spikes: %d (%.4f%%)\n",
            n_spikes, 100.0 * (double)n_spikes / (double)n_probes);

    if (emit_csv) {
        printf("abs_tsc,latency_cyc\n");
        for (i = 0; i < n_spikes; i++)
            printf("%" PRIu64 ",%" PRIu64 "\n", spikes[i].tsc, spikes[i].latency);
    }

    fprintf(stderr, "\n=== PERIODICITY ANALYSIS ===\n");

    if (n_spikes < 10) {
        fprintf(stderr, "  Too few spikes (%d) for analysis\n", n_spikes);
        fprintf(stderr, "  VERDICT: INSUFFICIENT DATA\n");
        free(spikes);
        ts_free_dram_region(p, map_bytes);
        return 0;
    }

    int n_intervals = n_spikes - 1;
    double *intervals = (double *)malloc((size_t)n_intervals * sizeof(double));
    if (intervals == NULL) {
        perror("malloc intervals");
        free(spikes);
        ts_free_dram_region(p, map_bytes);
        return 1;
    }
    for (i = 0; i < n_intervals; i++)
        intervals[i] = (double)(spikes[i + 1].tsc - spikes[i].tsc);

    /* Harmonic binning around expected tREFI */
    double T = expected_trefi_cyc;
    int count_1T = 0, count_2T = 0, count_3T = 0, count_other = 0;
    for (i = 0; i < n_intervals; i++) {
        double iv = intervals[i];
        if (iv >= T * 0.85 && iv <= T * 1.15)       count_1T++;
        else if (iv >= T * 1.85 && iv <= T * 2.15)  count_2T++;
        else if (iv >= T * 2.85 && iv <= T * 3.15)  count_3T++;
        else                                        count_other++;
    }

    double frac_1T       = (double)count_1T / (double)n_intervals;
    double frac_2T       = (double)count_2T / (double)n_intervals;
    double frac_3T       = (double)count_3T / (double)n_intervals;
    double frac_harmonic = (double)(count_1T + count_2T + count_3T) / (double)n_intervals;

    fprintf(stderr, "  Expected tREFI: %.0f cycles (%.2f us)\n", T, trefi_us);
    fprintf(stderr, "  Intervals: %d total\n", n_intervals);
    fprintf(stderr, "  1T (+-15%%): %d (%.1f%%)\n", count_1T, frac_1T * 100.0);
    fprintf(stderr, "  2T (+-15%%): %d (%.1f%%)\n", count_2T, frac_2T * 100.0);
    fprintf(stderr, "  3T (+-15%%): %d (%.1f%%)\n", count_3T, frac_3T * 100.0);
    fprintf(stderr, "  Other:     %d (%.1f%%)\n", count_other,
            100.0 * (double)count_other / (double)n_intervals);
    fprintf(stderr, "  Harmonic total: %.1f%%\n", frac_harmonic * 100.0);

    /* Fine-grained histogram near 1T */
    int hist_bins = 200;
    double bin_lo = T * 0.5;
    double bin_hi = T * 1.5;
    double bin_width = (bin_hi - bin_lo) / (double)hist_bins;
    int *hist = (int *)calloc((size_t)hist_bins, sizeof(int));
    if (hist == NULL) {
        perror("calloc hist");
        free(intervals);
        free(spikes);
        ts_free_dram_region(p, map_bytes);
        return 1;
    }

    for (i = 0; i < n_intervals; i++) {
        double iv = intervals[i];
        if (iv >= bin_lo && iv < bin_hi) {
            int bin = (int)((iv - bin_lo) / bin_width);
            if (bin >= 0 && bin < hist_bins)
                hist[bin]++;
        }
    }

    int peak_bin = 0, peak_count = 0;
    for (i = 0; i < hist_bins; i++) {
        if (hist[i] > peak_count) {
            peak_count = hist[i];
            peak_bin = i;
        }
    }
    double peak_cyc = bin_lo + ((double)peak_bin + 0.5) * bin_width;
    double peak_us  = peak_cyc / (tsc_ghz * 1000.0);

    fprintf(stderr, "\n  Histogram peak (near 1T): %.0f cycles (%.2f us), count=%d\n",
            peak_cyc, peak_us, peak_count);
    fprintf(stderr, "  Expected:                 %.0f cycles (%.2f us)\n", T, trefi_us);
    fprintf(stderr, "  Deviation:                %.1f%%\n",
            fabs(peak_cyc - T) / T * 100.0);

    /* Wide scan across [1.5 us .. 16.0 us] in 0.05 us bins to detect unknown DDR4/DDR5/LPDDR5 tREFI */
    {
        enum { WIDE_BINS = 290 };
        int wide[WIDE_BINS];
        double w_lo_us = 1.5;
        double w_step_us = 0.05;
        int w_peak = 0, w_cnt = 0;
        memset(wide, 0, sizeof(wide));
        for (i = 0; i < n_intervals; i++) {
            double iv_us = intervals[i] / (tsc_ghz * 1000.0);
            if (iv_us >= w_lo_us && iv_us < w_lo_us + WIDE_BINS * w_step_us) {
                int b = (int)((iv_us - w_lo_us) / w_step_us);
                if (b >= 0 && b < WIDE_BINS)
                    wide[b]++;
            }
        }
        for (i = 0; i < WIDE_BINS; i++) {
            if (wide[i] > w_cnt) {
                w_cnt = wide[i];
                w_peak = i;
            }
        }
        fprintf(stderr, "  Wide scan [1.5..16.0 us]: peak at %.2f us (count=%d)\n",
                w_lo_us + ((double)w_peak + 0.5) * w_step_us, w_cnt);
    }

    /* Spike latency stats */
    uint64_t lat_min = UINT64_MAX, lat_max = 0;
    double lat_sum = 0.0;
    for (i = 0; i < n_spikes; i++) {
        if (spikes[i].latency < lat_min) lat_min = spikes[i].latency;
        if (spikes[i].latency > lat_max) lat_max = spikes[i].latency;
        lat_sum += (double)spikes[i].latency;
    }
    fprintf(stderr, "\n  Spike latency: min=%" PRIu64 " avg=%.0f max=%" PRIu64 " cycles\n",
            lat_min, lat_sum / (double)n_spikes, lat_max);
    fprintf(stderr, "  Spike latency: min=%.1f avg=%.1f max=%.1f ns\n",
            (double)lat_min / tsc_ghz,
            (lat_sum / (double)n_spikes) / tsc_ghz,
            (double)lat_max / tsc_ghz);

    fprintf(stderr, "\n");
    if (frac_harmonic > 0.30) {
        fprintf(stderr, "  VERDICT: PERIODIC -- %.0f%% of intervals at tREFI harmonics\n",
                frac_harmonic * 100.0);
        fprintf(stderr, "  tREFI is visible via clflush timing on this system\n");
    } else if (frac_harmonic > 0.15) {
        fprintf(stderr, "  VERDICT: WEAK SIGNAL -- %.0f%% at harmonics (borderline)\n",
                frac_harmonic * 100.0);
    } else {
        fprintf(stderr, "  VERDICT: NO PERIODIC SIGNAL -- %.0f%% at harmonics\n",
                frac_harmonic * 100.0);
        fprintf(stderr, "  Try adjusting --trefi-us (e.g. 3.9 for DDR5/LPDDR5) or --thresh-mult\n");
    }

    free(hist);
    free(intervals);
    free(spikes);
    ts_free_dram_region(p, map_bytes);
    return 0;
}
