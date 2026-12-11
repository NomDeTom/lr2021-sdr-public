// Host-only round-trip test for the WAV writer: uses the real writer functions
// from tools/spi_capture.c (no SPI), writes synthetic WAVs, then reads the
// header, data, auxi and sigm chunks back and checks them.
#define main tool_main_unused
#include "spi_capture.c"
#undef main

#include <sys/stat.h>

static int write_one(const char *out, int bits)
{
    int pb = bits == 16 ? 4 : 2;
    int fd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { perror(out); return 1; }
    if (wav_write_header(fd, bits, pb, 1000000)) { perror("hdr"); return 1; }
    if (lseek(fd, WAV_HDR_LEN, SEEK_SET) < 0) { perror("lseek"); return 1; }
    uint64_t data_bytes;
    if (bits == 16) {
        int16_t s16[] = { 0, 1, -1, 1000, -1000, 32767, -32768, 42 };
        if (write(fd, s16, sizeof s16) != (ssize_t)sizeof s16) return 1;
        data_bytes = sizeof s16;
    } else {
        int8_t s8[] = { -128, -127, -1, 0, 1, 127 };
        uint8_t b[sizeof s8];
        for (size_t i = 0; i < sizeof s8; i++) b[i] = (uint8_t)(s8[i] + 128);
        if (write(fd, b, sizeof b) != (ssize_t)sizeof b) return 1;
        data_bytes = sizeof b;
    }
    close(fd);
    struct timespec w; clock_gettime(CLOCK_REALTIME, &w);
    wav_drop drops[1] = { { 100, 7 } };
    wav_seg segs[1] = { { 5000 } };
    wav_meta m = {
        .freq = 869525000, .bw = 250000, .gain_step = 10, .hz = 16000000, .chunk = 512,
        .route = "source2", .rfsw = "5:6:2,6:4:3,7:0:3,8:6:3,10:0:3,11:0:3",
        .path = out, .hw = "synthetic", .commit = "test",
        .bits = bits, .pair_bytes = pb, .exact_rate = 1000000, .fmt_rate = 1000000,
        .start_us = (uint64_t)w.tv_sec * 1000000ull + (uint64_t)(w.tv_nsec / 1000),
        .drops = drops, .ndrops = 1, .segs = segs, .nsegs = 1
    };
    if (wav_finalize(&m, data_bytes)) { perror("finalize"); return 1; }
    printf("wrote %s bits=%d data=%llu\n", out, bits, (unsigned long long)data_bytes);
    return 0;
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static int read_at(int fd, off_t off, void *buf, size_t n)
{
    ssize_t r = pread(fd, buf, n, off);
    return r == (ssize_t)n ? 0 : -1;
}

static int check_one(const char *path, int bits, uint64_t data_bytes)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) { perror(path); return 1; }
    uint8_t h[WAV_HDR_LEN];
    if (read_at(fd, 0, h, sizeof h)) { fprintf(stderr, "%s: header read\n", path); close(fd); return 1; }
    if (memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) { fprintf(stderr, "%s: not RIFF/WAVE\n", path); close(fd); return 1; }
    if (memcmp(h + 4064, "fmt ", 4) || le32(h + 4068) != 16) { fprintf(stderr, "%s: fmt chunk\n", path); close(fd); return 1; }
    if (h[4072] != 1 || h[4074] != 2) { fprintf(stderr, "%s: format/channels\n", path); close(fd); return 1; }
    if (le32(h + 4076) != 1000000) { fprintf(stderr, "%s: rate\n", path); close(fd); return 1; }
    if (h[4086] != (uint8_t)bits) { fprintf(stderr, "%s: bits\n", path); close(fd); return 1; }
    if (memcmp(h + 4088, "data", 4) || le32(h + 4092) != (uint32_t)data_bytes) {
        fprintf(stderr, "%s: data chunk\n", path); close(fd); return 1;
    }
    uint8_t data[32];
    if (read_at(fd, WAV_HDR_LEN, data, data_bytes)) { fprintf(stderr, "%s: data read\n", path); close(fd); return 1; }
    if (bits == 16) {
        int16_t want[] = { 0, 1, -1, 1000, -1000, 32767, -32768, 42 };
        if (memcmp(data, want, sizeof want)) { fprintf(stderr, "%s: int16 data\n", path); close(fd); return 1; }
    } else {
        uint8_t want[] = { 0, 1, 127, 128, 129, 255 };
        if (memcmp(data, want, sizeof want)) { fprintf(stderr, "%s: int8 data\n", path); close(fd); return 1; }
    }
    off_t off = (off_t)WAV_HDR_LEN + (off_t)data_bytes;
    uint8_t aux[60];
    if (read_at(fd, off, aux, sizeof aux)) { fprintf(stderr, "%s: auxi read\n", path); close(fd); return 1; }
    if (memcmp(aux, "auxi", 4) || le32(aux + 4) != 52) { fprintf(stderr, "%s: auxi chunk\n", path); close(fd); return 1; }
    if (le32(aux + 8 + 32) != 869525000) { fprintf(stderr, "%s: centre frequency\n", path); close(fd); return 1; }
    off += 60;
    uint8_t sh[8];
    if (read_at(fd, off, sh, sizeof sh) || memcmp(sh, "sigm", 4)) { fprintf(stderr, "%s: sigm chunk\n", path); close(fd); return 1; }
    uint32_t n = le32(sh + 4);
    char *j = malloc((size_t)n + 1);
    if (!j || read_at(fd, off + 8, j, n)) { fprintf(stderr, "%s: sigm read\n", path); free(j); close(fd); return 1; }
    j[n] = 0;
    const char *dtype = bits == 16 ? "\"core:datatype\":\"ci16_le\"" : "\"core:datatype\":\"cu8\"";
    int ok = strstr(j, dtype) && strstr(j, "\"core:frequency\":869525000")
          && strstr(j, "\"lr2021:route\":\"source2\"") && strstr(j, "\"core:label\":\"drop\"");
    free(j); close(fd);
    if (!ok) { fprintf(stderr, "%s: sigm json\n", path); return 1; }
    printf("checked %s\n", path);
    return 0;
}

int main(int argc, char **argv)
{
    char dir[512], a[600], b[600];
    if (argc > 1) {
        snprintf(dir, sizeof dir, "%s", argv[1]);
    } else {
        snprintf(dir, sizeof dir, "%s", "/tmp/lr2021-wav-XXXXXX");
        if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    }
    snprintf(a, sizeof a, "%s/synth16.wav", dir);
    snprintf(b, sizeof b, "%s/synth8.wav", dir);
    if (write_one(a, 16) || write_one(b, 8)) return 1;
    if (check_one(a, 16, 16) || check_one(b, 8, 6)) return 1;
    printf("WAV writer round-trip passed\n");
    return 0;
}
