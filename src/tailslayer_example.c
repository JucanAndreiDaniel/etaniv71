/*
 * tailslayer_example.c — Raw C99 translation of tailslayer_example.cpp
 *
 * Demonstrates compile-time specialized HedgedReader in pure C99.
 * Original C++ Tailslayer by LaurieWired (Apache-2.0).
 */

#include <tailslayer/hedged_reader.h>

#include <stdio.h>
#include <stdint.h>

struct signal_args {
    uint64_t wait_cycles;
    size_t   target_index;
};

static inline size_t dummy_read_signal(void *ctx)
{
    const struct signal_args *args = (const struct signal_args *)ctx;
    uint64_t start = ts_rdtsc_lfence();
    uint64_t elapsed;

    do {
        elapsed = ts_rdtsc_lfence() - start;
    } while (elapsed < args->wait_cycles);

    return args->target_index;
}

static inline void dummy_final_work(uint8_t val, void *ctx)
{
    (void)ctx;
    ts_sink_u8(val);
    printf("Val: %c (0x%02x)\n", (int)val, (unsigned)val);
}

TS_DEFINE_HEDGED_READER(demo, uint8_t, TS_DEFAULT_NUM_REPLICAS,
                        dummy_read_signal, dummy_final_work)

int main(void)
{
    demo_reader_t reader;
    struct signal_args sig_args;
    int main_core;

    main_core = ts_online_cpus() > TS_DEFAULT_CORE_MAIN ? TS_DEFAULT_CORE_MAIN : 0;
    (void)ts_pin_to_core(main_core);

    printf("Start tailslayer C99 demo.\n");

    /* Wait ~50M cycles (~15 ms at 3.3 GHz) then read index 1 ('D' = 0x44) */
    sig_args.wait_cycles  = 50000000ULL;
    sig_args.target_index = 1u;

    if (demo_init(&reader, TS_DEFAULT_CHANNEL_OFFSET, TS_DEFAULT_CHANNEL_BIT,
                  TS_DEFAULT_NUM_CHANNELS, &sig_args, NULL) != 0) {
        fprintf(stderr, "Failed to initialize hedged reader\n");
        return 1;
    }

    fprintf(stderr, "Allocated replica memory (%s, %zu bytes, capacity=%zu)\n",
            ts_mem_mode_name(reader.mem_mode), reader.page_bytes, reader.capacity);

    demo_insert(&reader, 0x43); /* 'C' */
    demo_insert(&reader, 0x44); /* 'D' */

    if (demo_start_workers(&reader) != 0) {
        demo_destroy(&reader);
        return 1;
    }

    demo_destroy(&reader); /* joins workers and unmaps page */
    printf("End tailslayer C99 demo.\n");
    return 0;
}
