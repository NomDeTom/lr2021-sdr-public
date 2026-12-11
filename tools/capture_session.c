/* SPDX-License-Identifier: MIT */
/* Thin capture CLI over the shared checked session (lr2021_iq_stream_session),
 * with the opt-in gap-tolerant mode: on a FIFO overflow the session advances
 * first_pair and continues, and this tool zero-fills the jump in the file. */
#define _GNU_SOURCE
#include "host_internal.h"
#include "lr2021_host.h"
#include "lr2021_iq_dev.h"
#include "lr2021_iq.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static volatile sig_atomic_t stop;
static void on_sig(int s) { (void)s; stop = 1; }

typedef struct {
    FILE *f; unsigned pair_bytes;
    uint64_t expected, pairs, gaps, gap_pairs;
} cap;
static bool sink(void *ctx, const uint8_t *data, size_t n, uint64_t first)
{
    cap *c = ctx;
    if (stop) return false;
    if (first != c->expected) {
        uint64_t miss = first > c->expected ? first - c->expected : 0;
        static const uint8_t z[4] = {0};
        for (uint64_t i = 0; i < miss; i++) fwrite(z, 1, c->pair_bytes, c->f);
        c->gaps++; c->gap_pairs += miss; c->expected = first;
    }
    fwrite(data, 1, n, c->f);
    c->expected += n / c->pair_bytes; c->pairs += n / c->pair_bytes;
    return true;
}

int main(int argc, char **argv)
{
    unsigned bw = 250000, gain = 0, seconds = 6, hz = 16000000, fast = 0;
    unsigned route = 0, fifo_cap = 1024; const char *rfsw = NULL, *out = NULL; int gap = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--bw") && i + 1 < argc) bw = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--gain") && i + 1 < argc) gain = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--seconds") && i + 1 < argc) seconds = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--spi-hz") && i + 1 < argc) hz = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--fast-hz") && i + 1 < argc) fast = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--route") && i + 1 < argc) route = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--rfsw") && i + 1 < argc) rfsw = argv[++i];
        else if (!strcmp(a, "--cap") && i + 1 < argc) fifo_cap = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--gap-tolerant")) gap = 1;
        else if (!strcmp(a, "--out") && i + 1 < argc) out = argv[++i];
        else { fprintf(stderr, "unknown/incomplete %s\n", a); return 2; }
    }
    if (!out) { fprintf(stderr, "need --out\n"); return 2; }
    signal(SIGINT, on_sig); signal(SIGTERM, on_sig);

    lr2021_host_args args; lr2021_host_args_init(&args); lrh_lyra_defaults(&args);
    if (rfsw) snprintf(args.rfsw, sizeof args.rfsw, "%s", rfsw);
    args.spi_hz = hz; args.spi_hz_fast = fast;
    lr2021_iq_board board; char err[256];
    if (lrh_parse_board(&args, &board)) { fprintf(stderr, "board parse\n"); return 1; }
    lr2021_iq_bus bus;
    void *spi = lrh_spidev_open(&bus, &args, err, sizeof err);
    if (!spi) { fprintf(stderr, "spidev: %s\n", err); return 1; }
    lr2021_iq_rx rx = { 869525000u, bw, (uint8_t)gain, 0, LR2021_IQ_PATH_AUTO,
                        (uint8_t)route, 0xFF, 0 };
    lr2021_iq_dev dev;
    int e = lr2021_iq_dev_open(&dev, &bus, &board, &rx);
    if (e) { fprintf(stderr, "dev open: %s\n", lr2021_iq_strerror(e)); return 1; }
    uint16_t errors = 0;
    e = lr2021_iq_configure(&dev.hal, &rx, &errors);
    if (e) { fprintf(stderr, "configure: %s (%u)\n", lr2021_iq_strerror(e), errors); return 1; }

    FILE *f = fopen(out, "wb");
    if (!f) { perror(out); return 1; }
    cap c = { f, lr2021_iq_rx_pair_bytes(&rx), 0, 0, 0, 0 };
    static uint8_t stage[8192];
    lr2021_iq_session s = { seconds * 1000, fifo_cap, NULL, NULL, 0, 1020, 4096,
                           stage, sizeof stage, 0, 0, NULL, gap ? true : false };
    lr2021_iq_result r;
    e = lr2021_iq_stream_session(&dev.hal, &s, sink, &c, &r);
    fclose(f);
    if (e) fprintf(stderr, "session: %s (%d)\n", lr2021_iq_strerror(e), e);
    printf("RESULT err=%d route=%u bw=%u pairs=%llu gaps=%llu gap_pairs=%llu "
           "flags=0x%02x max_level=%u elapsed_us=%llu validated=%zu\n",
           e, route, bw, (unsigned long long)c.pairs, (unsigned long long)c.gaps,
           (unsigned long long)c.gap_pairs, r.fifo_flags, r.max_fifo_level,
           (unsigned long long)r.elapsed_us, r.validated_bytes);
    lrh_spidev_close(spi);
    return e ? 1 : 0;
}
