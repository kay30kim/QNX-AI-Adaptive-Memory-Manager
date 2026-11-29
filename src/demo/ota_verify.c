/* OTA image verifier, three ways, for the RAM-footprint benchmarks. All compute the same CRC32
 * over the whole image; they differ only in the working buffer:
 *   whole     reads the whole image into one buffer (the naive implementation)
 *   stream    a fixed 256 KiB buffer (a better implementation, no memgov needed)
 *   adaptive  asks memgov for its own policy (DCMD_MEMGOV_POLICY) and sizes its buffer to fit
 *             its budget: half the headroom between its private memory and its cap, in 64 KiB
 *             steps. Without memgov, or with memgov in dry-run, it behaves like "whole".
 * The completed buffer stays resident for two seconds so independent QNX private-memory samples
 * can see it. The hold is outside the measured service time. */
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../libmemgov/libmemgov.h"

#define STREAM_BYTES (256u * 1024u)
#define STEP_BYTES (64u * 1024u)

static uint64_t now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) { perror("clock_gettime"); exit(1); }
    return (uint64_t)ts.tv_sec * 1000000000u + ts.tv_nsec;
}

int main(int argc, char **argv) {
    if (argc != 3 || (strcmp(argv[1], "whole") && strcmp(argv[1], "stream") && strcmp(argv[1], "adaptive"))) {
        fprintf(stderr, "usage: ota-verify whole|stream|adaptive image\n");
        return 2;
    }
    const char *strategy = argv[1];
    /* Ask before opening anything, so the answer describes the process as it starts its work. */
    memgov_policy_t pol;
    memset(&pol, 0, sizeof pol);
    const char *memgov = "absent";
    if (!strcmp(strategy, "adaptive") && memgov_my_policy(&pol) == 0) memgov = pol.enforced ? "enforcing" : "dry-run";
    FILE *image = fopen(argv[2], "rb");
    if (!image) { perror("open image"); return 1; }
    struct stat st;
    if (fstat(fileno(image), &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 || (uint64_t)st.st_size > SIZE_MAX) {
        fprintf(stderr, "expected a nonempty regular image\n"); fclose(image); return 1;
    }
    size_t capacity = (size_t)st.st_size;
    uint64_t limit = 0;
    if (!strcmp(strategy, "stream") && capacity > STREAM_BYTES) capacity = STREAM_BYTES;
    if (!strcmp(strategy, "adaptive") && pol.enforced) {
        limit = pol.cap_bytes ? pol.cap_bytes : pol.budget_bytes;
        if (limit) {
            uint64_t headroom = limit > pol.private_bytes ? limit - pol.private_bytes : 0;
            uint64_t fit = headroom / 2 / STEP_BYTES * STEP_BYTES;
            if (fit < STEP_BYTES) { fprintf(stderr, "budget of %" PRIu64 " bytes leaves no room for a working buffer\n", limit); fclose(image); return 1; }
            if (fit < capacity) capacity = (size_t)fit;
        }
    }
    uint32_t table[256];
    for (unsigned i = 0; i < 256; ++i) {
        uint32_t v = i;
        for (unsigned bit = 0; bit < 8; ++bit) v = (v >> 1) ^ ((v & 1) ? UINT32_C(0xedb88320) : 0);
        table[i] = v;
    }
    uint64_t start = now_ns(), bytes = 0;
    unsigned char *buffer = malloc(capacity);
    if (!buffer) { perror("allocate image buffer"); fclose(image); return 1; }
    memset(buffer, 0, capacity);                   /* the whole buffer is used, so it is real RAM */
    uint32_t crc = UINT32_MAX;
    size_t n;
    while ((n = fread(buffer, 1, capacity, image)) > 0) {
        for (size_t i = 0; i < n; ++i) crc = table[(crc ^ buffer[i]) & 255] ^ (crc >> 8);
        bytes += n;
    }
    int read_error = ferror(image);
    if (fclose(image) || read_error || bytes != (uint64_t)st.st_size) {
        fprintf(stderr, "incomplete image\n"); free(buffer); return 1;
    }
    uint64_t resident = now_ns();
    struct timespec wait = {2, 0};
    while (nanosleep(&wait, &wait) == -1 && errno == EINTR) {}
    uint64_t end = now_ns();
    free(buffer);
    printf("{\"strategy\":\"%s\",\"pid\":%ld,\"bytes\":%" PRIu64 ",\"crc32\":%" PRIu32
           ",\"buffer_bytes\":%zu,\"resident_from_ns\":%" PRIu64 ",\"resident_until_ns\":%" PRIu64
           ",\"service_ns\":%" PRIu64 ",\"memgov\":\"%s\",\"limit_bytes\":%" PRIu64 ",\"policy_private_bytes\":%" PRIu64 "}\n",
           strategy, (long)getpid(), bytes, ~crc, capacity, resident, end, resident - start, memgov, limit, pol.private_bytes);
    return 0;
}
