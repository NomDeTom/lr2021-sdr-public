/* SPDX-License-Identifier: MIT */
/* LR2021 Linux SPI capture and timing tool: instrumented FIFO loop for the
 *
 * Phases timed with CLOCK_MONOTONIC: level command, each ReadRxFifo frame,
 * staging copy, and the gap between passes. Modes:
 *   level   read the FIFO level every pass (baseline)
 *   fixed   read a fixed chunk and pace it to the nominal rate (timer-paced)
 *   predict read the level every N passes and estimate the rest
 * With --save the burst streams through a fixed ring into the file from a writer
 * thread on another core, so --seconds is bounded only by disk (0 = until
 * SIGINT/SIGTERM; fractional values allowed). The tool never writes to /tmp. */
#define _GNU_SOURCE
#include "host_internal.h"
#include "lr2021_host.h"
#include "lr2021_iq_dev.h"
#include "lr2021_iq.h"
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stop;
static void on_sig(int s) { (void)s; stop = 1; }

/* Lock-free single-producer/single-consumer byte ring drained by a writer
 * thread on another core, so a capture is bounded only by disk. The producer
 * (the SPI read loop) does one memcpy plus two atomic stores per chunk; a slow
 * writer raises ring_overflow and stops the run instead of dropping silently. */
typedef struct {
    uint8_t *buf;
    size_t cap;
    _Atomic uint64_t wpos, rpos;
    _Atomic int done, overflow, err;
    int fd, cpu, odirect, istcp;
    const char *path;
    unsigned flush_mb;      /* write back + drop dirty pages every N MiB (0 = off) */
    uint64_t highwater, written, flushed;
    uint64_t wav_off;       /* bytes of WAV header before the data payload (0 = raw) */
    int wav_u8;             /* WAV 8-bit: store int8 IQ as unsigned (value + 128) */
    uint8_t *scratch; size_t scratch_cap;
} stream_ring;

static void stream_flush(stream_ring *s, uint64_t upto)
{
    /* Force this range to disk and drop the clean pages, so the page cache
     * never grows to the point where a global writeback stalls the reader. */
    const uint64_t block = 4096;
    uint64_t end = upto / block * block;
    if (end <= s->flushed) return;
    off_t off = (off_t)s->flushed;
    size_t len = (size_t)(end - s->flushed);
    if (sync_file_range(s->fd, off, len,
                        SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE |
                        SYNC_FILE_RANGE_WAIT_AFTER))
        atomic_store_explicit(&s->err, errno, memory_order_release);
    posix_fadvise(s->fd, off, (off_t)len, POSIX_FADV_DONTNEED);
    s->flushed = end;
}

static int tcp_accept(unsigned port)
{
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0) return -1;
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = INADDR_ANY,
                             .sin_port = htons((uint16_t)port) };
    if (bind(ls, (void *)&a, sizeof a) || listen(ls, 1)) { close(ls); return -1; }
    struct pollfd pfd = { .fd = ls, .events = POLLIN };
    int pr = poll(&pfd, 1, 300000);
    int c = pr > 0 ? accept(ls, NULL, NULL) : -1;
    close(ls);
    if (c >= 0) {
        int sz = 4 * 1024 * 1024;
        setsockopt(c, SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz);
    }
    return c;
}

static int stream_push(stream_ring *s, const uint8_t *data, size_t n)
{
    uint64_t w = atomic_load_explicit(&s->wpos, memory_order_relaxed);
    uint64_t r = atomic_load_explicit(&s->rpos, memory_order_acquire);
    if (n > s->cap - (size_t)(w - r)) {
        atomic_store_explicit(&s->overflow, 1, memory_order_release);
        return -1;
    }
    size_t at = (size_t)(w % s->cap);
    size_t k = s->cap - at < n ? s->cap - at : n;
    memcpy(s->buf + at, data, k);
    if (k < n) memcpy(s->buf, data + k, n - k);
    w += n;
    atomic_store_explicit(&s->wpos, w, memory_order_release);
    if (w - r > s->highwater) s->highwater = w - r;
    return 0;
}

static void *stream_writer(void *arg)
{
    stream_ring *s = arg;
    if (s->cpu >= 0) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(s->cpu, &set);
        sched_setaffinity(0, sizeof set, &set);
    }
    /* The read loop is SCHED_FIFO; keep the writer off that policy. */
    struct sched_param sp = { .sched_priority = 0 };
    sched_setscheduler(0, SCHED_OTHER, &sp);
    setpriority(PRIO_PROCESS, 0, 5);
    uint64_t r = 0;
    for (;;) {
        uint64_t w = atomic_load_explicit(&s->wpos, memory_order_acquire);
        size_t avail = (size_t)(w - r);
        if (avail == 0) {
            if (atomic_load_explicit(&s->done, memory_order_acquire)) break;
            usleep(1000);
            continue;
        }
        size_t at = (size_t)(r % s->cap);
        size_t k = s->cap - at < avail ? s->cap - at : avail;
        if (s->odirect && !s->istcp) {
            /* O_DIRECT needs a 4096-aligned buffer, offset and length. The
             * ring base, cap and r are all 4096-aligned, so cap-at stays a
             * multiple of 4096; only the final sub-block tail is buffered. */
            k &= ~(size_t)4095;
            if (k > (1u << 20)) k = 1u << 20;
            if (k == 0) {
                if (!atomic_load_explicit(&s->done, memory_order_acquire)) {
                    usleep(500);
                    continue;
                }
                int fd2 = open(s->path, O_WRONLY);
                if (fd2 >= 0) {
                    while (r < w) {
                        size_t a2 = (size_t)(r % s->cap);
                        size_t c2 = s->cap - a2 < (size_t)(w - r) ? s->cap - a2 : (size_t)(w - r);
                        const uint8_t *w2 = s->buf + a2;
                        if (s->wav_u8) { if (c2 > s->scratch_cap) c2 = s->scratch_cap & ~(size_t)3; for (size_t wi = 0; wi < c2; wi++) s->scratch[wi] = (uint8_t)(s->buf[a2 + wi] ^ 0x80); w2 = s->scratch; }
                        ssize_t g2 = pwrite(fd2, w2, c2, (off_t)(r + s->wav_off));
                        if (g2 <= 0) { atomic_store_explicit(&s->err, errno, memory_order_release); break; }
                        r += (uint64_t)g2;
                    }
                    close(fd2);
                } else {
                    atomic_store_explicit(&s->err, errno, memory_order_release);
                }
                s->written = r;
                atomic_store_explicit(&s->rpos, r, memory_order_release);
                break;
            }
        }
        const uint8_t *wsrc = s->buf + at;
        if (s->wav_u8 && !s->istcp) {
            if (k > s->scratch_cap) { k = s->scratch_cap & ~(size_t)3; if (!k) { usleep(500); continue; } }
            for (size_t wi = 0; wi < k; wi++) s->scratch[wi] = (uint8_t)(s->buf[at + wi] ^ 0x80);
            wsrc = s->scratch;
        }
        ssize_t got = s->istcp ? send(s->fd, wsrc, k, MSG_NOSIGNAL)
                               : write(s->fd, wsrc, k);
        if (got < 0) {
            if (errno == EINTR) continue;
            atomic_store_explicit(&s->err, errno, memory_order_release);
            break;
        }
        r += (uint64_t)got;
        s->written = r;
        atomic_store_explicit(&s->rpos, r, memory_order_release);
        if (s->flush_mb && !s->odirect && r - s->flushed >= (uint64_t)s->flush_mb << 20)
            stream_flush(s, r);
    }
    return NULL;
}

static uint64_t now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000ull + (uint64_t)t.tv_nsec / 1000;
}

typedef struct { uint64_t *v; size_t n, cap; uint64_t total, dropped; } hist;
static void hpush(hist *h, uint64_t x);
static int (*g_transfer)(void *, uint8_t *, size_t);
static int (*g_busy)(void *);
static uint64_t g_xfer_us, g_busy_us;
static unsigned g_xfer_n, g_busy_n;
static hist hxfer;
static int wrap_transfer(void *c, uint8_t *b, size_t n)
{
    uint64_t a = now_us();
    int r = g_transfer(c, b, n);
    uint64_t d = now_us() - a;
    g_xfer_us += d; g_xfer_n++; hpush(&hxfer, d);
    return r;
}
static int wrap_busy(void *c)
{
    uint64_t a = now_us();
    int r = g_busy(c);
    g_busy_us += now_us() - a; g_busy_n++;
    return r;
}

static uint64_t g_rng = 0x9E3779B97F4A7C15ull;
static uint64_t xrand(void)
{
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17;
    return g_rng;
}
/* Fixed-size reservoir: no realloc on the read thread (a large realloc blocks
 * the reader for up to tens of milliseconds and overflows the FIFO). */
static void hpalloc(hist *h, size_t cap)
{
    if (h->v) return;
    h->cap = cap;
    h->v = malloc(cap * sizeof(*h->v));
    if (!h->v) { perror("malloc"); exit(1); }
}
static void hpush(hist *h, uint64_t x)
{
    if (!h->v) hpalloc(h, 1u << 18);
    h->total++;
    if (h->n < h->cap) {
        h->v[h->n++] = x;
    } else {
        uint64_t j = xrand() % h->total;
        if (j < h->cap) h->v[j] = x; else h->dropped++;
    }
}
static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
static void hprint(const char *name, hist *h)
{
    if (!h->n) { printf("  %-10s n=0\n", name); return; }
    qsort(h->v, h->n, sizeof(*h->v), cmp_u64);
    uint64_t p50 = h->v[h->n * 50 / 100], p90 = h->v[h->n * 90 / 100];
    uint64_t p99 = h->v[h->n * 99 / 100];
    printf("  %-10s n=%zu total=%llu min=%llu p50=%llu p90=%llu p99=%llu max=%llu us\n",
           name, h->n, (unsigned long long)h->total, (unsigned long long)h->v[0], (unsigned long long)p50,
           (unsigned long long)p90, (unsigned long long)p99,
           (unsigned long long)h->v[h->n - 1]);
    unsigned long buckets[24] = {0};
    for (size_t i = 0; i < h->n; i++) {
        unsigned b = 0; uint64_t x = h->v[i] ? h->v[i] : 1;
        while (x >>= 1) b++;
        if (b > 23) b = 23;
        buckets[b]++;
    }
    printf("    hist us:");
    for (unsigned b = 0; b < 24; b++)
        if (buckets[b]) printf(" %llu-%llu:%lu", 1ull << b,
                               (2ull << b) - 1, buckets[b]);
    printf("\n");
}

static void wait_until(uint64_t target)
{
    for (;;) {
        uint64_t t = now_us();
        if (t >= target) return;
        uint64_t left = target - t;
        if (left > 120) {
            struct timespec ts = { .tv_sec = (time_t)(left / 1000000),
                                   .tv_nsec = (long)(left % 1000000) * 1000 };
            nanosleep(&ts, NULL);
        }
        if (stop) return;
    }
}

static int verify_fifo(const lr2021_iq_hal *h, uint32_t want_base, uint32_t want_size,
                       uint32_t *got_base, uint32_t *got_size)
{
    uint32_t base = 0, size = 0;
    int e = h->read32(h->context, 0xF30028, &base);
    if (!e) e = h->read32(h->context, 0xF30030, &size);
    if (got_base) *got_base = base;
    if (got_size) *got_size = size;
    return e ? e : (((base & 0xFFFF) == (want_base & 0xFFFF)) && size == want_size ? 0 : -1);
}

#include <time.h>
#include <strings.h>
#ifndef LR2021_TOOL_COMMIT
#define LR2021_TOOL_COMMIT "unknown"
#endif
#define WAV_HDR_LEN 4096u
typedef struct { uint64_t sample, lost; } wav_drop;
typedef struct { uint64_t sample; } wav_seg;
typedef struct {
    unsigned freq, bw, gain_step, hz, chunk;
    const char *route, *rfsw, *path, *hw, *commit;
    int bits, pair_bytes;
    double exact_rate; unsigned fmt_rate;
    uint64_t start_us;
    const wav_drop *drops; size_t ndrops;
    const wav_seg *segs; size_t nsegs;
} wav_meta;
static void wv32(uint8_t *p, uint32_t v){ p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24); }
static void wv64(uint8_t *p, uint64_t v){ for (int i=0;i<8;i++) p[i]=(uint8_t)(v>>(8*i)); }
static int wav_write_header(int fd, int bits, int pair_bytes, unsigned rate)
{
    uint8_t h[WAV_HDR_LEN]; memset(h,0,sizeof h);
    memcpy(h,"RIFF",4); wv32(h+4,0xFFFFFFFFu); memcpy(h+8,"WAVE",4);
    /* JUNK at 12 reserves the RF64 ds64 slot and pads the payload to 4096. */
    memcpy(h+12,"JUNK",4); wv32(h+16,4044);
    uint8_t *f=h+4064; memcpy(f,"fmt ",4); wv32(f+4,16);
    f[8]=1; f[9]=0; f[10]=2; f[11]=0;
    wv32(f+12,rate); wv32(f+16,rate*(unsigned)pair_bytes); f[20]=(uint8_t)pair_bytes; f[21]=0; f[22]=(uint8_t)bits; f[23]=0;
    memcpy(h+4088,"data",4); wv32(h+4092,0xFFFFFFFFu);
    return pwrite(fd,h,sizeof h,0)==(ssize_t)sizeof h ? 0 : -1;
}
static void wav_systime(uint64_t us, uint8_t *out)
{
    time_t s=(time_t)(us/1000000ull); struct tm tm; gmtime_r(&s,&tm);
    uint16_t w[8]={ (uint16_t)(tm.tm_year+1900),(uint16_t)(tm.tm_mon+1),(uint16_t)tm.tm_wday,
                    (uint16_t)tm.tm_mday,(uint16_t)tm.tm_hour,(uint16_t)tm.tm_min,
                    (uint16_t)tm.tm_sec,(uint16_t)((us%1000000ull)/1000ull) };
    for (int i=0;i<8;i++){ out[2*i]=(uint8_t)w[i]; out[2*i+1]=(uint8_t)(w[i]>>8); }
}
static void wchunk(FILE *f, const char *id, const void *data, size_t n)
{
    uint8_t h[8]; memcpy(h,id,4); wv32(h+4,(uint32_t)n); fwrite(h,1,8,f); fwrite(data,1,n,f); if (n&1) fputc(0,f);
}
static int wav_finalize(const wav_meta *m, uint64_t data)
{
    FILE *f=fopen(m->path,"r+b"); if (!f) return -1;
    struct tm tm; time_t s=(time_t)(m->start_us/1000000ull); gmtime_r(&s,&tm);
    char dt[32]; strftime(dt,sizeof dt,"%Y-%m-%dT%H:%M:%SZ",&tm);
    size_t cap = 1024 + m->ndrops*128 + m->nsegs*160
               + strlen(m->route) + strlen(m->rfsw?m->rfsw:"") + strlen(m->commit) + strlen(m->hw) + 512;
    char *j=malloc(cap); if(!j){fclose(f);return -1;}
    const char *dtype = m->bits==16 ? "ci16_le" : "cu8";
    int n=0;
    #define JAPP(...) do { if ((size_t)n >= cap) { free(j); fclose(f); return -1; } \
        int w_ = snprintf(j+n, cap-(size_t)n, __VA_ARGS__); \
        if (w_ < 0) { free(j); fclose(f); return -1; } n += w_; } while (0)
    JAPP("{\"global\":{\"core:datatype\":\"%s\",\"core:sample_rate\":%.3f,"
      "\"core:frequency\":%u,\"core:datetime\":\"%s\",\"core:version\":\"1.2.0\","
      "\"core:hw\":\"%s\",\"lr2021:route\":\"%s\",\"lr2021:bandwidth\":%u,"
      "\"lr2021:gain_step\":%u,\"lr2021:rfsw\":\"%s\",\"lr2021:spi_hz\":%u,"
      "\"lr2021:chunk\":%u,\"lr2021:commit\":\"%s\"},"
      "\"captures\":[", dtype, m->exact_rate, m->freq, dt, m->hw, m->route, m->bw,
      m->gain_step, m->rfsw?m->rfsw:"", m->hz, m->chunk, m->commit);
    JAPP("{\"core:sample_start\":0,\"core:datetime\":\"%s\"}", dt);
    for (size_t i=0;i<m->nsegs;i++) {
        char sdt[32];
        uint64_t us = m->start_us + (uint64_t)((double)m->segs[i].sample / (m->exact_rate>0?m->exact_rate:1.0) * 1000000.0);
        time_t ss=(time_t)(us/1000000ull); struct tm stm; gmtime_r(&ss,&stm);
        strftime(sdt,sizeof sdt,"%Y-%m-%dT%H:%M:%SZ",&stm);
        JAPP(",{\"core:sample_start\":%llu,\"core:datetime\":\"%s\"}",
             (unsigned long long)m->segs[i].sample, sdt);
    }
    JAPP("],\"annotations\":[");
    for (size_t i=0;i<m->ndrops;i++)
        JAPP("%s{\"core:sample_start\":%llu,\"core:sample_count\":%llu,\"core:label\":\"drop\"}",
             i?",":"",(unsigned long long)m->drops[i].sample,(unsigned long long)m->drops[i].lost);
    JAPP("]}");
    #undef JAPP
    uint64_t trailing = (8+24) + (8+(uint64_t)n+(uint64_t)(n&1));
    uint64_t total = WAV_HDR_LEN + data + trailing;
    if (total > 0xFFFFFFFFull) {
        uint8_t hb[56]; memset(hb,0,sizeof hb);
        memcpy(hb,"RF64",4); wv32(hb+4,0xFFFFFFFFu); memcpy(hb+8,"WAVE",4);
        memcpy(hb+12,"ds64",4); wv32(hb+16,28); wv64(hb+20,total-8); wv64(hb+28,data);
        wv64(hb+36,data/m->pair_bytes); wv32(hb+44,0);
        memcpy(hb+48,"JUNK",4); wv32(hb+52,4008);
        fseeko(f,0,SEEK_SET); fwrite(hb,1,sizeof hb,f);
        uint8_t ff[4]={0xff,0xff,0xff,0xff}; fseeko(f,4092,SEEK_SET); fwrite(ff,1,4,f);
    } else {
        uint8_t hb[12]; memcpy(hb,"RIFF",4); wv32(hb+4,(uint32_t)(total-8)); memcpy(hb+8,"WAVE",4);
        fseeko(f,0,SEEK_SET); fwrite(hb,1,12,f);
        uint8_t v[4]; wv32(v,(uint32_t)data); fseeko(f,4092,SEEK_SET); fwrite(v,1,4,f);
    }
    fseeko(f,(off_t)(WAV_HDR_LEN+data),SEEK_SET);
    uint8_t aux[52]; memset(aux,0,sizeof aux);
    uint64_t stop_us = m->start_us + (uint64_t)((double)(data / (uint64_t)m->pair_bytes) / (m->exact_rate>0?m->exact_rate:1.0) * 1000000.0);
    wav_systime(m->start_us, aux);
    wav_systime(stop_us, aux+16);
    wv32(aux+32, (uint32_t)m->freq);
    wv32(aux+36, (uint32_t)(m->exact_rate + 0.5));
    wv32(aux+40, 0);
    wv32(aux+44, (uint32_t)m->bw);
    wv32(aux+48, 0);
    wchunk(f,"auxi",aux,52);
    wchunk(f,"sigm",j,(size_t)n);
    fflush(f); fclose(f); free(j); return 0;
}

#define STR_(x) #x
#define STR(x) STR_(x)
#define DEF_BW 62500
#define DEF_HZ 16000000
#define DEF_FAST_HZ 0
#define DEF_CHUNK 512
#define DEF_SECONDS 3.0
#define DEF_RING_MB 16
#define DEF_FLUSH_MB 0
#define DEF_TCP_PORT 0
#define DEF_STALL_US 2000
#define DEF_MODE 1
#define DEF_LEVEL_EVERY 8
#define DEF_FLAG_MS 10
#define DEF_RESYNC_MS 200
#define DEF_DRAIN 0
#define DEF_FIFO_BASE 0x804400
#define DEF_FIFO_SIZE 0x3E8
#define DEF_CAPACITY 1024
#define DEF_ROUTE_RATE 0
#define DEF_INPUT_CODE 0xFF
#define DEF_GAIN_STEP 10
#define DEF_FREQ 869525000
#define DEF_IRQ_MASK 0x00040020
#define DEF_IRQ_CLEAR_MS 0
#define DEF_PACE_US -1
#define DEF_FIFO_PRIO 0
#define DEF_CPU -1
#define DEF_WRITER_CPU -2
#define DEF_NICE 0
#define DEF_TRACK_DROPS 0
#define DEF_GAIN_EVERY 0

static const char usage_text[] =
"usage: lr2021_spi_capture [options]\n"
"\n"
"Capture LR2021 IQ over SPI, save it to a file or stream it over TCP.\n"
"The defaults are the verified operating point: source2, BW 62.5 kHz,\n"
"fixed pacing, gain 10, 16 MHz SPI and 512-byte chunks.\n"
"\n"
"Radio:\n"
"  --route NAME         source2, source1, source0 or raw0b (default source2)\n"
"  --bw HZ              LoRa bandwidth (default " STR(DEF_BW) "); source2 IQ rate is 4x BW\n"
"  --hz HZ              SPI setup clock (default " STR(DEF_HZ) ")\n"
"  --fast-hz HZ         large-read SPI clock, 0 = use --hz (default " STR(DEF_FAST_HZ) ")\n"
"  --freq HZ            centre frequency (default " STR(DEF_FREQ) ")\n"
"  --path N             RX path, 0 = LF, 1 = HF, 2 = auto (default 2)\n"
"  --tcxo VALUE         TCXO setting; the board preset is used unless set\n"
"  --calib              recalibrate for the centre frequency after setup\n"
"  --route-rate HZ      explicit route rate; source1 derives it from --input-code\n"
"  --input-code CODE    source1 divider/input code (default " STR(DEF_INPUT_CODE) ")\n"
"  --code CODE          short alias for --input-code\n"
"  --fifo-base ADDR     FIFO base written to 0xF30028 (default " STR(DEF_FIFO_BASE) ")\n"
"  --fifo-size BYTES    FIFO size written to 0xF30030 (default " STR(DEF_FIFO_SIZE) ")\n"
"  --capacity BYTES     expected FIFO capacity for pacing and overflow (default " STR(DEF_CAPACITY) ");\n"
"                       the chip FIFO mapping is written only at this default\n"
"\n"
"Pacing:\n"
"  --mode MODE          level, fixed or predict (default fixed)\n"
"  --chunk BYTES        bytes per read, a multiple of 4 from 4 to 1020 (default " STR(DEF_CHUNK) ")\n"
"  --level-every N      predict mode: read the level every N passes (default " STR(DEF_LEVEL_EVERY) ")\n"
"  --pace-us US         fixed mode: override the pace (default " STR(DEF_PACE_US) " = one chunk of production time)\n"
"  --resync-ms MS       level read and servo interval (default " STR(DEF_RESYNC_MS) ")\n"
"  --drain PASSES       un-paced full chunks read at startup (default " STR(DEF_DRAIN) ")\n"
"  --control            enable the level servo\n"
"  --no-control         disable the level servo (default)\n"
"\n"
"Drops and stalls:\n"
"  --track-drops N      check drop flags every N passes (default " STR(DEF_TRACK_DROPS) " = off)\n"
"  --drop-log PATH      JSONL drop log (default <save>.drops.jsonl when tracking)\n"
"  --stall-us US        log a pass longer than US (default " STR(DEF_STALL_US) ")\n"
"  --flags              read FIFO flags periodically\n"
"  --no-flags           do not read FIFO flags periodically (default)\n"
"  --flag-ms MS         minimum interval between flag reads (default " STR(DEF_FLAG_MS) ")\n"
"  --level-trace        print the FIFO level at each resync\n"
"\n"
"Gain and RF:\n"
"  --gain STEP          RX gain step, 0 = AGC, 1..13 fixed (default " STR(DEF_GAIN_STEP) ")\n"
"  --gain-every N       read gain and RSSI every N passes (default " STR(DEF_GAIN_EVERY) " = off)\n"
"  --gain-log PATH      JSONL gain log (default <save>.gain.jsonl when reading)\n"
"  --rfsw TABLE         DIO RF switch table, e.g. \"5:6:2,6:4,8:6\" (default none)\n"
"\n"
"IRQ/DIO:\n"
"  --dio                shorthand for --dio-state 9 (DIO5 and DIO8 high)\n"
"  --dio-state BITS     drive DIO5..DIO8 as outputs, bit i sets DIO(5+i) (default off)\n"
"  --dio-force DIO:LVL  drive one DIO5..DIO11 static high (1) or low (0)\n"
"  --irq-dio N          configure DIO N as the IRQ pin\n"
"  --irq-mask MASK      IRQ mask (default " STR(DEF_IRQ_MASK) " = RX_DONE | PREAMBLE_DETECTED)\n"
"  --irq-clear-ms MS    re-arm the IRQ every MS (default " STR(DEF_IRQ_CLEAR_MS) " = never)\n"
"\n"
"Output:\n"
"  --save PATH          write IQ to PATH; a .wav suffix selects WAV/SigMF, else raw\n"
"  --seconds S          capture length, 0 = until SIGINT/SIGTERM (default " STR(DEF_SECONDS) ")\n"
"  --tcp-listen PORT    listen on PORT and stream to one client instead of a file\n"
"  --ring-mb MB         streaming ring size (default " STR(DEF_RING_MB) ")\n"
"  --flush-mb MB        sync and drop page cache every MB (default " STR(DEF_FLUSH_MB) " = off)\n"
"  --odirect            use O_DIRECT for the output file\n"
"\n"
"Scheduling:\n"
"  --cpu N              pin the reader to CPU N (default " STR(DEF_CPU) " = unpinned)\n"
"  --writer-cpu N       pin the writer thread (default (cpu+1) % ncpu)\n"
"  --nice N             reader nice value (default " STR(DEF_NICE) ")\n"
"  --fifo PRIO          run the reader SCHED_FIFO at PRIO (default " STR(DEF_FIFO_PRIO) " = off)\n"
"  --mlock              mlockall and lock the streaming ring\n"
"  -h, --help           print this help and exit\n";

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            fputs(usage_text, stdout);
            return 0;
        }
    unsigned bw = DEF_BW, hz = DEF_HZ, fast = DEF_FAST_HZ, chunk = DEF_CHUNK, ring_mb = DEF_RING_MB, flush_mb = DEF_FLUSH_MB, tcp_port = DEF_TCP_PORT, stall_us = DEF_STALL_US;
    double seconds = DEF_SECONDS; /* <= 0 runs until SIGINT/SIGTERM */
    unsigned mode = DEF_MODE; /* 0 level, 1 fixed, 2 predict; fixed is the verified default */
    unsigned level_every = DEF_LEVEL_EVERY, flag_ms = DEF_FLAG_MS, resync_ms = DEF_RESYNC_MS, drain_passes = DEF_DRAIN;
    unsigned fifo_base = DEF_FIFO_BASE, fifo_size = DEF_FIFO_SIZE, capacity = DEF_CAPACITY;
    unsigned route_rate = DEF_ROUTE_RATE, input_code = DEF_INPUT_CODE, route_id = LR2021_IQ_ROUTE_SOURCE2, use_source0 = 0, gain_step = DEF_GAIN_STEP, rx_path = LR2021_IQ_PATH_AUTO;
    unsigned freq = DEF_FREQ, dio_state = 0, force_dio = 0, force_level = 0, irq_dio = 0, irq_mask = DEF_IRQ_MASK, irq_clear_ms = DEF_IRQ_CLEAR_MS; int have_dio_state = 0, have_force = 0, have_irq = 0, calib_after = 0;
    const char *rfsw_opt = NULL, *tcxo_opt = NULL, *drop_log = NULL, *gain_log = NULL;
    unsigned track_drops = DEF_TRACK_DROPS, gain_every = DEF_GAIN_EVERY;
    int pace_us = DEF_PACE_US, fifo_prio = DEF_FIFO_PRIO, cpu = DEF_CPU, writer_cpu = DEF_WRITER_CPU, do_mlock = 0, save = 0, odirect = 0, nicev = DEF_NICE, no_flags = 1, level_trace = 0, no_control = 1;
    const char *out = NULL;
    int wav = 0; const char *route_name = "source2";
    wav_drop wdrops[512]; size_t nwdrops = 0;
    wav_seg wsegs[256]; size_t nwsegs = 0;
    struct timespec wall0; clock_gettime(CLOCK_REALTIME, &wall0);
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--bw") && i + 1 < argc) bw = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--hz") && i + 1 < argc) hz = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--fast-hz") && i + 1 < argc) fast = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--chunk") && i + 1 < argc) chunk = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--seconds") && i + 1 < argc) seconds = strtod(argv[++i], 0);
        else if (!strcmp(a, "--ring-mb") && i + 1 < argc) ring_mb = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--writer-cpu") && i + 1 < argc) writer_cpu = atoi(argv[++i]);
        else if (!strcmp(a, "--tcp-listen") && i + 1 < argc) tcp_port = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--stall-us") && i + 1 < argc) stall_us = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--flush-mb") && i + 1 < argc) flush_mb = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--odirect")) odirect = 1;
        else if (!strcmp(a, "--mode")) {
            if (i + 1 >= argc) return 2;
            const char *m = argv[++i];
            if (!strcmp(m, "level")) mode = 0;
            else if (!strcmp(m, "fixed")) mode = 1;
            else if (!strcmp(m, "predict")) mode = 2;
            else return 2;
        }
        else if (!strcmp(a, "--level-every") && i + 1 < argc) level_every = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--flag-ms") && i + 1 < argc) flag_ms = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--resync-ms") && i + 1 < argc) resync_ms = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--drain") && i + 1 < argc) drain_passes = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--fifo-base") && i + 1 < argc) fifo_base = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--fifo-size") && i + 1 < argc) fifo_size = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--capacity") && i + 1 < argc) capacity = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--route-rate") && i + 1 < argc) route_rate = strtoul(argv[++i], 0, 0);
        else if ((!strcmp(a, "--input-code") || !strcmp(a, "--code")) && i + 1 < argc) input_code = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--route") && i + 1 < argc) {
            const char *r = argv[++i];
            if (!strcmp(r, "source2")) route_id = LR2021_IQ_ROUTE_SOURCE2;
            else if (!strcmp(r, "source1")) route_id = LR2021_IQ_ROUTE_SOURCE1;
            else if (!strcmp(r, "source0")) route_id = LR2021_IQ_ROUTE_SOURCE0;
            else if (!strcmp(r, "raw0b")) route_id = LR2021_IQ_ROUTE_RAW0B;
            else return 2;
            use_source0 = route_id == LR2021_IQ_ROUTE_SOURCE0;
        }
        else if (!strcmp(a, "--gain") && i + 1 < argc) gain_step = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--path") && i + 1 < argc) rx_path = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--rfsw") && i + 1 < argc) rfsw_opt = argv[++i];
        else if (!strcmp(a, "--tcxo") && i + 1 < argc) tcxo_opt = argv[++i];
        else if (!strcmp(a, "--pace-us") && i + 1 < argc) pace_us = atoi(argv[++i]);
        else if (!strcmp(a, "--fifo") && i + 1 < argc) fifo_prio = atoi(argv[++i]);
        else if (!strcmp(a, "--cpu") && i + 1 < argc) cpu = atoi(argv[++i]);
        else if (!strcmp(a, "--mlock")) do_mlock = 1;
        else if (!strcmp(a, "--nice") && i + 1 < argc) nicev = atoi(argv[++i]);
        else if (!strcmp(a, "--no-flags")) no_flags = 1;
        else if (!strcmp(a, "--flags")) no_flags = 0;
        else if (!strcmp(a, "--track-drops") && i + 1 < argc) track_drops = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--drop-log") && i + 1 < argc) drop_log = argv[++i];
        else if (!strcmp(a, "--gain-every") && i + 1 < argc) gain_every = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--gain-log") && i + 1 < argc) gain_log = argv[++i];
        else if (!strcmp(a, "--level-trace")) level_trace = 1;
        else if (!strcmp(a, "--no-control")) no_control = 1;
        else if (!strcmp(a, "--control")) no_control = 0;
        else if (!strcmp(a, "--dio")) { have_dio_state = 1; dio_state = 9; }
        else if (!strcmp(a, "--dio-state") && i + 1 < argc) { have_dio_state = 1; dio_state = strtoul(argv[++i], 0, 0) & 15; }
        else if (!strcmp(a, "--dio-force") && i + 1 < argc) { if (sscanf(argv[++i], "%u:%u", &force_dio, &force_level) == 2) have_force = 1; }
        else if (!strcmp(a, "--irq-dio") && i + 1 < argc) { irq_dio = strtoul(argv[++i], 0, 0); have_irq = 1; }
        else if (!strcmp(a, "--irq-mask") && i + 1 < argc) irq_mask = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--irq-clear-ms") && i + 1 < argc) irq_clear_ms = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--freq") && i + 1 < argc) freq = strtoul(argv[++i], 0, 0);
        else if (!strcmp(a, "--calib")) calib_after = 1;
        else if (!strcmp(a, "--save") && i + 1 < argc) { save = 1; out = argv[++i]; }
        else { fprintf(stderr, "unknown/incomplete %s\n", a); return 2; }
    }
    signal(SIGINT, on_sig); signal(SIGTERM, on_sig);
    if (tcp_port) save = 1; /* TCP sink implies the streaming ring */
    if (chunk < 4 || chunk > 1020 || chunk % 4) return 2;
    if (level_every < 1) level_every = 1;

    lr2021_host_args args;
    lr2021_host_args_init(&args);
    lrh_lyra_defaults(&args);
    if (tcxo_opt) snprintf(args.tcxo, sizeof args.tcxo, "%s", tcxo_opt);
    if (rfsw_opt) snprintf(args.rfsw, sizeof args.rfsw, "%s", rfsw_opt);
    args.spi_hz = hz;
    args.spi_hz_fast = fast;
    lr2021_iq_board board;
    char err[256];
    if (lrh_parse_board(&args, &board)) { fprintf(stderr, "board parse\n"); return 1; }
    lr2021_iq_bus bus;
    void *spi = lrh_spidev_open(&bus, &args, err, sizeof err);
    if (!spi) { fprintf(stderr, "spidev: %s\n", err); return 1; }
    g_transfer = bus.transfer; bus.transfer = wrap_transfer;
    g_busy = bus.busy; bus.busy = wrap_busy;
    const bool is_source2 = route_id == LR2021_IQ_ROUTE_SOURCE2;
    const bool is_source1 = route_id == LR2021_IQ_ROUTE_SOURCE1;
    route_name = is_source2 ? "source2" : is_source1 ? "source1" :
                 route_id == LR2021_IQ_ROUTE_SOURCE0 ? "source0" : "raw0b";
    /* Source1 rate is 8 MHz / divider(code), as in the upstream route table;
       derive it from --code when no explicit rate is given. */
    if (is_source1 && !route_rate) route_rate = lr2021_iq_input_rate((uint8_t)input_code);
    if (is_source1 && !route_rate) { fprintf(stderr, "source1 needs --code or --route-rate\n"); return 2; }
    unsigned eff_rate = route_rate ? route_rate : (use_source0 ? 500000u : 0u);
    lr2021_iq_rx rx = { freq, bw, (uint8_t)gain_step, 0, (uint8_t)rx_path,
                        (uint8_t)route_id, (uint8_t)input_code, eff_rate };
    lr2021_iq_dev dev;
    int e = lr2021_iq_dev_open(&dev, &bus, &board, &rx);
    if (e) { fprintf(stderr, "dev open: %s\n", lr2021_iq_strerror(e)); return 1; }
    uint16_t errors = 0;
    e = lr2021_iq_configure(&dev.hal, &rx, &errors);
    if (e) { fprintf(stderr, "configure: %s (%u)\n", lr2021_iq_strerror(e), errors); return 1; }
    const lr2021_iq_hal *h = &dev.hal;
    if (have_dio_state) {
        /* Drive DIO5..DIO8 as plain outputs; bit i high = DIO(5+i) HIGH. */
        for (unsigned i = 0; i < 4; i++) {
            uint8_t dio = (uint8_t)(5 + i);
            uint8_t func = (dio_state >> i) & 1 ? 0x60 : 0x50; /* GPIO_OUTPUT_HIGH/LOW */
            uint8_t pull = dio == 5 ? 2 : 3;                  /* DIO5 needs sleep pull-up */
            uint8_t a[2] = {dio, (uint8_t)(func | pull)};
            h->write(h->context, 0x0112, a, 2);
        }
    }
    if (have_force && force_dio >= 5 && force_dio <= 11) {
        /* Drive one DIO static HIGH/LOW as a plain output, over the reference
         * switch table; used for the RF-switch receive sweep. */
        uint8_t func = force_level ? 0x60 : 0x50;
        uint8_t pull = force_dio == 5 ? 2 : 3;
        uint8_t a[2] = {(uint8_t)force_dio, (uint8_t)(func | pull)};
        h->write(h->context, 0x0112, a, 2);
    }
    if (have_irq && irq_dio >= 5 && irq_dio <= 11) {
        /* DIO as IRQ (function 0x1), pull down (DIO5 needs pull up), with the
         * IRQ mask (default RX_DONE | PREAMBLE_DETECTED). The host reads the
         * module IRQ pin; this is for the IRQ wiring check, not the reader. */
        uint8_t f = (uint8_t)(0x10 | (irq_dio == 5 ? 2 : 1));
        uint8_t a[2] = {(uint8_t)irq_dio, f};
        h->write(h->context, 0x0112, a, 2);
        uint8_t b[5] = {(uint8_t)irq_dio, (uint8_t)(irq_mask >> 24), (uint8_t)(irq_mask >> 16),
                        (uint8_t)(irq_mask >> 8), (uint8_t)irq_mask};
        h->write(h->context, 0x0115, b, 5);
    }
    {
        uint8_t d[4] = {0};
        int r1 = h->read(h->context, 0x0112, d, 2);
        printf("DIOFUNC read rc=%d bytes=%02x %02x\n", r1, d[0], d[1]);
        memset(d, 0, sizeof d);
        int r2 = h->read(h->context, 0x0113, d, 2);
        printf("DIORFSW read rc=%d bytes=%02x %02x\n", r2, d[0], d[1]);
        lr2021_iq_gain_state gs;
        int rg = lr2021_iq_read_gain(h, &gs);
        printf("GAIN rc=%d step=%u gain=%u rssi=%u\n", rg, gs.step, gs.gain_value, gs.rssi_raw);
    }
    void *c = h->context;
    const uint8_t clear[2] = { 0x3F, 0x3F }, raw_type = 0x0B;
    /* Source 2 uses the LoRa setup; its rate field is normally native (4 x BW),
     * but an explicit --route-rate is passed through to test whether the chip
     * honours it there too. Source 1 is the upstream IQ8 route: code in byte 0,
     * output rate big-endian in bytes 1..4, source bit 0x09. */
    const unsigned rate_field = is_source2 && !route_rate ? 0 : eff_rate;
    const uint8_t route[11] = { (uint8_t)(is_source2 ? 0xFF : input_code),
        (uint8_t)(rate_field >> 24), (uint8_t)(rate_field >> 16),
        (uint8_t)(rate_field >> 8), (uint8_t)rate_field,
        (uint8_t)(is_source2 ? 0x0A : is_source1 ? 0x09 : 0x08), 0, 0, 0, 0, 1 };
    const uint64_t rate_pairs = is_source1 ? eff_rate : (eff_rate ? eff_rate : 4ull * bw);
    const unsigned pair_bytes = is_source2 ? 4u : 2u;
    const uint64_t rate_bytes = rate_pairs * pair_bytes;

    if (!e) e = h->fast(c, true);
    if (!e) e = h->standby(c);
    if (!e && route_id == LR2021_IQ_ROUTE_RAW0B) e = h->write(c, 0x0207, &raw_type, 1);
    if (!e) e = h->write(c, 0x0290, route, sizeof route);
    uint32_t got_base = 0, got_size = 0;
    if (capacity == 1024) {
        if (!e) e = h->write32(c, 0xF30028, fifo_base);
        if (!e) e = h->write32(c, 0xF30030, fifo_size);
        if (!e) {
            int v = verify_fifo(h, fifo_base, fifo_size, &got_base, &got_size);
            if (v) {
                fprintf(stderr, "fifo readback base=0x%x size=0x%x (want 0x%x/0x%x)\n",
                        got_base, got_size, fifo_base, fifo_size);
                e = LR2021_IQ_DATA;
            }
        }
    }
    if (!e && calib_after) {
        unsigned path = lr2021_iq_path(freq, rx_path);
        unsigned cell = (freq / 4000000u) | (path ? 0x8000u : 0);
        uint8_t cal[6] = {(uint8_t)(cell >> 8), (uint8_t)cell, 0, 0, 0, 0};
        e = h->write(c, 0x0123, cal, 6);
    }
    if (!e) e = h->write(c, 0x0114, clear, 2);
    if (!e) e = h->receive(c);

    /* Startup: either drain the backlog (level/predict) or fill it (fixed). */
    if (!e) {
        if (mode == 1) {
            /* Prime the FIFO, then drain it to <= capacity-chunk so the paced
             * loop has a full chunk of headroom at the first read. */
            for (unsigned i = 0; i < 2000 && !e && !stop; i++) {
                uint8_t lv[2] = {0};
                e = h->read(c, 0x011C, lv, 2);
                unsigned level = ((unsigned)lv[0] << 8) | lv[1];
                if (level >= chunk) break;
                h->sleep_us(c, 100);
            }
            for (unsigned d = 0; d < 64 && !e && !stop; d++) {
                uint8_t lv[2] = {0};
                e = h->read(c, 0x011C, lv, 2);
                unsigned level = ((unsigned)lv[0] << 8) | lv[1];
                if (level <= capacity - chunk) break;
                unsigned left = level;
                while (!e && left) {
                    uint8_t junk[1020];
                    unsigned k = left > chunk ? chunk : left;
                    k &= ~3u; /* whole IQ pairs; clear_fifo drains the tail */
                    if (k < 4) break;
                    e = h->read_fifo(c, junk, k);
                    left -= k;
                }
            }
        } else {
            for (unsigned d = 0; d < 16 && !e; d++) {
                uint8_t lv[2] = {0};
                e = h->read(c, 0x011C, lv, 2);
                unsigned level = ((unsigned)lv[0] << 8) | lv[1];
                if (level < capacity / 2) break;
                unsigned left = level > capacity ? capacity : level;
                while (!e && left) {
                    uint8_t junk[1020];
                    unsigned k = left > sizeof junk ? sizeof junk : left;
                    e = h->read_fifo(c, junk, k);
                    left -= k;
                }
            }
        }
        if (!e) e = h->clear_fifo(c);
        if (!e) e = h->write(c, 0x0114, clear, 2);
    }
    if (e) { fprintf(stderr, "startup: %s\n", lr2021_iq_strerror(e)); return 1; }
    uint64_t next_read = 0;
    unsigned first_chunk = 0;
    if (mode == 1) {
        uint8_t lv[2] = {0};
        if (!h->read(c, 0x011C, lv, 2)) {
            unsigned level = ((unsigned)lv[0] << 8) | lv[1];
            first_chunk = level > chunk ? chunk : level;
            first_chunk &= ~3u; /* whole IQ pairs only: an odd count swaps I/Q */
            if (first_chunk < 4) first_chunk = 0;
        }
    }

    stream_ring st = { .fd = -1, .cpu = -1 };
    uint8_t *ring = NULL;
    uint8_t *buf = malloc(chunk);
    if (!buf) { perror("malloc"); return 1; }
    pthread_t writer;
    int have_writer = 0;
    if (save) {
        size_t ring_bytes = (size_t)ring_mb * 1024 * 1024;
        if (ring_bytes < (size_t)chunk * 64) ring_bytes = (size_t)chunk * 64;
        if (posix_memalign((void **)&ring, 4096, ring_bytes)) { perror("posix_memalign"); return 1; }
        st.buf = ring; st.cap = ring_bytes;
        atomic_init(&st.wpos, 0); atomic_init(&st.rpos, 0);
        atomic_init(&st.done, 0); atomic_init(&st.overflow, 0); atomic_init(&st.err, 0);
        long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
        if (writer_cpu == -2)
            writer_cpu = (cpu >= 0 && ncpu > 0) ? (int)((cpu + 1) % ncpu) : -1;
        if (writer_cpu >= 0 && ncpu > 0 && writer_cpu >= ncpu) writer_cpu %= (int)ncpu;
        st.cpu = writer_cpu;
        st.flush_mb = flush_mb;
        st.odirect = odirect;
        st.path = out;
        if (tcp_port) {
            st.istcp = 1;
            st.fd = tcp_accept(tcp_port);
            if (st.fd < 0) { fprintf(stderr, "tcp listen %u: %s\n", tcp_port, strerror(errno)); return 1; }
        } else {
            int oflags = O_WRONLY | O_CREAT | O_TRUNC | (odirect ? O_DIRECT : 0);
            st.fd = open(out, oflags, 0644);
            if (st.fd < 0) { perror(out); return 1; }
        }
        if (out && strlen(out) > 4 && !strcasecmp(out + strlen(out) - 4, ".wav")) {
            if (tcp_port) { fprintf(stderr, "--tcp-listen is a stream; a .wav path is a file\n"); return 1; }
            wav = 1;
            if (wav_write_header(st.fd, is_source2 ? 16 : 8, (int)pair_bytes, eff_rate)) { perror("wav header"); return 1; }
            st.wav_off = WAV_HDR_LEN;
            st.wav_u8 = !is_source2;
            if (lseek(st.fd, WAV_HDR_LEN, SEEK_SET) < 0) { perror("lseek"); return 1; }
            st.scratch_cap = 1u << 20;
            if (posix_memalign((void **)&st.scratch, 4096, st.scratch_cap)) { perror("scratch"); return 1; }
        }
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 128 * 1024);
        if (pthread_create(&writer, &at, stream_writer, &st)) { perror("pthread_create"); return 1; }
        pthread_attr_destroy(&at);
        have_writer = 1;
    }
    if (do_mlock) {
        if (mlockall(MCL_CURRENT | MCL_FUTURE)) perror("mlockall");
        if (ring && mlock(ring, st.cap)) perror("mlock");
    }
    if (cpu >= 0) {
        cpu_set_t set; CPU_ZERO(&set); CPU_SET(cpu, &set);
        if (sched_setaffinity(0, sizeof set, &set)) perror("sched_setaffinity");
    }
    if (nicev) { if (setpriority(PRIO_PROCESS, 0, nicev)) perror("setpriority"); }
    if (fifo_prio > 0) {
        struct sched_param sp = { .sched_priority = fifo_prio };
        if (sched_setscheduler(0, SCHED_FIFO, &sp)) perror("sched_setscheduler");
    }
    hist hlevel = {0}, hdata = {0}, hcopy = {0}, hgap = {0}, hover = {0}, hflag = {0};
    hpalloc(&hlevel, 1u << 18); hpalloc(&hdata, 1u << 18); hpalloc(&hcopy, 1u << 18);
    hpalloc(&hgap, 1u << 18); hpalloc(&hover, 1u << 18); hpalloc(&hflag, 1u << 18);
    /* The startup drain runs before the writer thread and scheduler setup, so
     * drain again here: a full FIFO during that gap sets a sticky overflow bit
     * that would look like a capture drop. */
    if (mode == 1 && !e) {
        for (unsigned d = 0; d < 64 && !e; d++) {
            uint8_t lv[2] = {0};
            e = h->read(c, 0x011C, lv, 2);
            if (!e) {
                unsigned level = ((unsigned)lv[0] << 8) | lv[1];
                if (level <= capacity - chunk) break;
                unsigned left = level;
                while (!e && left) {
                    uint8_t junk[1020];
                    unsigned k = left > chunk ? chunk : left;
                    k &= ~3u;
                    if (k < 4) break;
                    e = h->read_fifo(c, junk, k);
                    left -= k;
                }
            }
        }
        if (!e) e = h->clear_fifo(c);
        if (!e) e = h->write(c, 0x0114, clear, 2);
        uint8_t lv[2] = {0};
        if (!e && !h->read(c, 0x011C, lv, 2)) {
            unsigned level = ((unsigned)lv[0] << 8) | lv[1];
            first_chunk = level > chunk ? chunk : level;
            first_chunk &= ~3u;
            if (first_chunk < 4) first_chunk = 0;
        }
    }
    if (e) { fprintf(stderr, "pre-loop drain: %s\n", lr2021_iq_strerror(e)); return 1; }

    int base_pace = pace_us;
    if (mode == 1 && base_pace < 0)
        /* Exactly one chunk of production time. The old -2 us made the reader
         * faster than the radio, so it over-read the FIFO and inserted/repeated
         * bytes (the 2-byte I/Q slip). */
        base_pace = (int)((double)chunk * 1000000.0 / (double)rate_bytes + 0.5);
    uint64_t t0 = now_us(), t_prev_end = t0;
    uint64_t next_minute = t0 + 60000000ull, minute_max_gap = 0, minute_max_pass = 0;
    uint64_t next_irq_clear = t0;
    uint64_t next_flag = t0 + (uint64_t)flag_ms * 1000;
    uint64_t next_resync = t0 + (uint64_t)resync_ms * 1000;
    if (mode == 1) next_read = t0 + (uint64_t)base_pace;
    unsigned drain_left = drain_passes;
    size_t bytes = 0;
    uint64_t zero_pairs = 0;
    static const uint8_t zeros[4096] = {0};
    unsigned passes = 0, overflows = 0, underflows = 0, flag_checks = 0;
    double level_min = 1e9, level_max = -1, level_sum = 0;
    uint64_t level_max_us = 0;
    unsigned level_n = 0;
    uint64_t overflow_us = 0, underflow_us = 0;
    unsigned sample_level = 0, drained = 0, predict_pass = 0;
    uint64_t sample_us = t0;
    static char drop_path[512];
    FILE *drop_f = NULL;
    if (track_drops && !drop_log && save && out) {
        snprintf(drop_path, sizeof drop_path, "%s.drops.jsonl", out);
        drop_log = drop_path;
    }
    if (track_drops && drop_log) drop_f = fopen(drop_log, "a");
    unsigned drops_logged = 0, flag_events = 0;
    static char gain_path[512];
    FILE *gain_f = NULL;
    if (gain_every && !gain_log && save && out) {
        snprintf(gain_path, sizeof gain_path, "%s.gain.jsonl", out);
        gain_log = gain_path;
    }
    if (gain_every && gain_log) gain_f = fopen(gain_log, "a");
    unsigned gain_logged = 0;

    while (!e && !stop &&
           (seconds <= 0 || now_us() - t0 < (uint64_t)(seconds * 1000000.0))) {
        uint64_t pass0 = now_us();
        uint64_t pass_gap = pass0 - t_prev_end;
        hpush(&hgap, pass_gap);
        if (pass_gap > minute_max_gap) minute_max_gap = pass_gap;
        unsigned remaining = 0;
        if (mode == 0) {
            uint8_t lv[2] = {0};
            uint64_t a = now_us();
            e = h->read(c, 0x011C, lv, 2);
            uint64_t b = now_us();
            hpush(&hlevel, b - a);
            unsigned level = ((unsigned)lv[0] << 8) | lv[1];
            /* Closed loop: a full FIFO is drained, not treated as fatal, so a
             * late first pass after clear_fifo cannot abort the capture. */
            if (!e && level >= capacity) { overflows++; overflow_us = b - t0; }
            remaining = (level & ~3u);
        } else if (mode == 1) {
            if (first_chunk) {
                remaining = first_chunk;
                first_chunk = 0;
                next_read = now_us() + (uint64_t)base_pace;
            } else if (drain_left) {
                remaining = chunk;
                if (--drain_left == 0) next_read = now_us() + (uint64_t)base_pace;
            } else {
                wait_until(next_read);
                next_read += (uint64_t)base_pace;
                remaining = chunk;
                if (now_us() > next_read + 10000) next_read = now_us(); /* catch up */
            }
        } else {
            if (!predict_pass || predict_pass % level_every == 0) {
                uint8_t lv[2] = {0};
                uint64_t a = now_us();
                e = h->read(c, 0x011C, lv, 2);
                uint64_t b = now_us();
                hpush(&hlevel, b - a);
                unsigned level = ((unsigned)lv[0] << 8) | lv[1];
                /* A full FIFO after clear_fifo is drained, not fatal. */
                if (!e && level >= capacity) { overflows++; overflow_us = b - t0; }
                sample_level = level; sample_us = b; drained = 0;
                remaining = (level & ~3u);
            } else {
                /* Conservative on purpose: never ask for more than arrived,
                 * so the chip cannot return stale bytes (the 2-byte I/Q slip). */
                uint64_t arrived = (now_us() - sample_us) * rate_bytes * 98 / 100 / 1000000;
                unsigned est = sample_level + (unsigned)arrived - drained;
                remaining = est < capacity ? est : capacity;
                remaining &= ~3u;
                if (remaining < 64) remaining = 0;
            }
            predict_pass++;
        }
        while (!e && remaining) {
            unsigned n = remaining > chunk ? chunk : remaining;
            uint64_t a = now_us();
            e = h->read_fifo(c, buf, n);
            uint64_t b = now_us();
            hpush(&hdata, b - a);
            unsigned long wire = (unsigned long)((uint64_t)(n + 2) * 8000ull / (hz ? hz : 1));
            if ((unsigned long)(b - a) > wire) hpush(&hover, (b - a) - wire);
            else hpush(&hover, 0);
            if (!e) {
                uint64_t s0 = now_us();
                int pushed = ring ? stream_push(&st, buf, n) : 0;
                uint64_t s1 = now_us();
                hpush(&hcopy, s1 - s0);
                if (pushed) {
                    /* A blocked writer means the SD cannot keep up; stop with
                     * the overflow flag rather than dropping samples. */
                    fprintf(stderr, "RING_OVERFLOW at sample %zu\n", bytes / pair_bytes);
                    stop = 1;
                    break;
                }
                bytes += n;
                if (mode == 2) drained += n;
            }
            remaining -= n;
        }
        if (track_drops && !e && passes % track_drops == 0) {
            uint8_t fl[2] = {0};
            if (!h->read(c, 0x011B, fl, 2)) {
                if (fl[0] & 0x30) {
                    uint8_t lv[2] = {0};
                    unsigned level = 0;
                    if (!h->read(c, 0x011C, lv, 2)) level = ((unsigned)lv[0] << 8) | lv[1];
                    /* 0x011B also raises bits on internal periodic events while
                     * the FIFO is not full, so only a level at capacity confirms
                     * lost samples; otherwise it is a status event, not a drop. */
                    flag_events++;
                    if (level >= capacity) {
                        /* Zero-fill the estimated loss so the output sample
                         * index keeps tracking time after the gap. */
                        uint64_t now = now_us();
                        uint64_t expected = (now - t0) * rate_pairs / 1000000;
                        uint64_t have = bytes / pair_bytes;
                        uint64_t lost = expected > have ? expected - have : 0;
                        uint64_t at_sample = have;
                        if (lost) {
                            size_t zleft = (size_t)(lost * pair_bytes);
                            while (zleft && !stop) {
                                size_t zn = zleft > sizeof zeros ? sizeof zeros : zleft;
                                if (ring && stream_push(&st, zeros, zn)) { stop = 1; break; }
                                bytes += zn;
                                zleft -= zn;
                            }
                            zero_pairs += lost;
                        }
                        if (wav && nwdrops < 512) { wdrops[nwdrops].sample = at_sample; wdrops[nwdrops].lost = lost; nwdrops++; }
                        if (drop_f) {
                            fprintf(drop_f, "{\"t_us\":%llu,\"sample\":%llu,\"lost\":%llu,\"zero_filled\":%d,\"level\":%u,\"flags\":%u}\n",
                                    (unsigned long long)(now - t0),
                                    (unsigned long long)at_sample, (unsigned long long)lost,
                                    ring ? 1 : 0, level, fl[0]);
                            fflush(drop_f);
                        }
                        drops_logged++;
                    }
                    uint8_t clr[2] = {0x3F, 0x3F};
                    h->write(c, 0x0114, clr, 2);
                }
            }
        }
        if (gain_every && !e && passes % gain_every == 0) {
            lr2021_iq_gain_state gs;
            int ge = lr2021_iq_read_gain(h, &gs);
            if (gain_f) {
                fprintf(gain_f, "{\"t_us\":%llu,\"sample\":%llu,\"rc\":%d,\"step\":%u,\"manual\":%u,\"gain\":%u,\"rssi\":%u}\n",
                        (unsigned long long)(now_us() - t0), (unsigned long long)(bytes / pair_bytes),
                        ge, gs.step, gs.manual, gs.gain_value, gs.rssi_raw);
                fflush(gain_f);
            }
            gain_logged++;
        }
        passes++;
        if (!no_flags && !e && !drain_left && now_us() >= next_flag) {
            uint8_t fl[2] = {0};
            uint64_t a = now_us();
            e = h->read(c, 0x011B, fl, 2);
            uint64_t b = now_us();
            hpush(&hflag, b - a);
            flag_checks++;
            next_flag = b + (uint64_t)flag_ms * 1000;
            if (!e && (fl[0] & 0x10)) { overflows++; overflow_us = b - t0; break; }
            if (!e && (fl[0] & 0x20)) { underflows++; underflow_us = b - t0; break; }
        }
        if (!e && now_us() >= next_resync) {
            uint8_t lv[2] = {0};
            e = h->read(c, 0x011C, lv, 2);
            unsigned level = ((unsigned)lv[0] << 8) | lv[1];
            if (level < level_min) level_min = level;
            if (level > level_max) { level_max = level; level_max_us = now_us() - t0; }
            if (level_trace) printf("LV t=%.1f level=%u\n", (now_us() - t0) / 1000.0, level);
            level_sum += level; level_n++;
            if (mode == 1 && !no_control) {
                int err = 512 - (int)level;
                int step = err / 128;
                if (step > 3) step = 3;
                if (step < -3) step = -3;
                base_pace += step;
                if (base_pace < 50) base_pace = 50;
                if (base_pace > 4 * (int)((double)chunk * 1000000.0 / (double)rate_bytes + 1)) base_pace = 4 * (int)((double)chunk * 1000000.0 / (double)rate_bytes + 1);
            }
            next_resync = now_us() + (uint64_t)resync_ms * 1000;
        }
        if (have_irq && irq_clear_ms && !e && now_us() >= next_irq_clear) {
            uint8_t b[4] = {(uint8_t)(irq_mask >> 24), (uint8_t)(irq_mask >> 16), (uint8_t)(irq_mask >> 8), (uint8_t)irq_mask};
            h->write(c, 0x0116, b, 4); /* ClearIrq: re-arm the DIO IRQ line per event */
            next_irq_clear = now_us() + (uint64_t)irq_clear_ms * 1000;
        }
        uint64_t pass_dur = now_us() - pass0;
        if (pass_dur > minute_max_pass) minute_max_pass = pass_dur;
        if (drop_f && stall_us && pass_dur > (uint64_t)stall_us * 1000) {
            if (wav && nwsegs < 256) { wsegs[nwsegs].sample = bytes / pair_bytes; nwsegs++; }
            fprintf(drop_f, "{\"t_us\":%llu,\"sample\":%llu,\"lost\":0,\"stall_us\":%llu}\n",
                    (unsigned long long)(now_us() - t0), (unsigned long long)(bytes / pair_bytes),
                    (unsigned long long)pass_dur);
            fflush(drop_f);
        }
        t_prev_end = now_us();
        if (now_us() >= next_minute) {
            printf("MINUTE t_s=%.0f max_gap_us=%llu max_pass_us=%llu passes=%u level_max=%u\n",
                   (now_us() - t0) / 1000000.0, (unsigned long long)minute_max_gap,
                   (unsigned long long)minute_max_pass, passes, level_n ? (unsigned)level_max : 0);
            fflush(stdout);
            minute_max_gap = 0;
            minute_max_pass = 0;
            next_minute = now_us() + 60000000ull;
        }
    }
    uint64_t elapsed = now_us() - t0;
    uint8_t endflags[2] = {0};
    int ef = h->read(c, 0x011B, endflags, 2);
    h->standby(c);
    h->fast(c, false);
    if (have_writer) {
        atomic_store_explicit(&st.done, 1, memory_order_release);
        pthread_join(writer, NULL);
        if (st.fd >= 0 && close(st.fd)) perror("close");
    }

    printf("RESULT bw=%u rate_pairs=%llu mode=%s hz=%u fast=%u fifo=%d cpu=%d mlock=%d "
           "chunk=%u pace_us=%d drain=%u seconds=%.3f fifo_base=0x%x fifo_size=0x%x got_base=0x%x got_size=0x%x elapsed_ms=%.1f bytes=%zu passes=%u xfer_n=%u xfer_ms=%.1f busy_n=%u busy_ms=%.1f level_max_ms=%.1f end_flags=0x%02x "
           "overflows=%u underflows=%u overflow_ms=%.1f underflow_ms=%.1f "
           "level_min=%.0f level_max=%.0f level_mean=%.0f\n",
           bw, (unsigned long long)rate_pairs,
           mode == 0 ? "level" : mode == 1 ? "fixed" : "predict",
           hz, fast, fifo_prio, cpu, do_mlock, chunk, base_pace, drain_passes, seconds, fifo_base, fifo_size, got_base, got_size,
           elapsed / 1000.0, bytes, passes, g_xfer_n, g_xfer_us / 1000.0,
           g_busy_n, g_busy_us / 1000.0, level_max_us / 1000.0, ef ? 0xEE : endflags[0], overflows, underflows,
           overflow_us / 1000.0, underflow_us / 1000.0,
           level_n ? level_min : 0, level_n ? level_max : 0,
           level_n ? level_sum / level_n : 0);
    hprint("gap", &hgap);
    hprint("level", &hlevel);
    hprint("data", &hdata);
    hprint("overhead", &hover);
    hprint("copy", &hcopy);
    hprint("flag", &hflag);
    hprint("xfer", &hxfer);
    if (track_drops) printf("drop_tracking every %u passes, confirmed drops %u, status flag events %u\n", track_drops, drops_logged, flag_events);
    if (gain_every) printf("gain_tracking every %u passes, logged %u\n", gain_every, gain_logged);
    if (drop_f) fclose(drop_f);
    if (gain_f) fclose(gain_f);
    if (save) {
        printf("STREAM ring_mb=%u cap=%zu highwater=%llu pushed=%zu written=%llu "
               "zero_pairs=%llu overflow=%d err=%d seconds=%.3f\n",
               ring_mb, st.cap, (unsigned long long)st.highwater, bytes,
               (unsigned long long)st.written, (unsigned long long)zero_pairs,
               atomic_load_explicit(&st.overflow, memory_order_acquire),
               atomic_load_explicit(&st.err, memory_order_acquire), seconds);
        fdatasync(st.fd);
        close(st.fd);
        if (wav) {
            wav_meta m = { .freq = freq, .bw = bw, .gain_step = gain_step, .hz = hz, .chunk = chunk,
                           .route = route_name, .rfsw = args.rfsw, .path = out,
                           .hw = "Luckfox Lyra + NiceRF LoRa2021", .commit = LR2021_TOOL_COMMIT,
                           .bits = is_source2 ? 16 : 8, .pair_bytes = (int)pair_bytes,
                           .exact_rate = (double)eff_rate, .fmt_rate = eff_rate,
                           .start_us = (uint64_t)wall0.tv_sec * 1000000ull + (uint64_t)(wall0.tv_nsec / 1000),
                           .drops = wdrops, .ndrops = nwdrops, .segs = wsegs, .nsegs = nwsegs };
            if (wav_finalize(&m, st.written)) perror("wav_finalize");
        }
    }
    lrh_spidev_close(spi);
    return 0;
}
