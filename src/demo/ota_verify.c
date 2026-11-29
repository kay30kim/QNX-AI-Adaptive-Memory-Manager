/* Two implementations of the same OTA image CRC. Keep the completed buffer
 * resident for two seconds so independent QNX private-memory samples can see it.
 * The hold is outside measured service time. CRC32 tests integrity of the fixture. */
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) { perror("clock_gettime"); exit(1); }
    return (uint64_t)ts.tv_sec * 1000000000u + ts.tv_nsec;
}

int main(int argc, char **argv) {
    if (argc != 3 || (strcmp(argv[1], "whole") && strcmp(argv[1], "stream"))) {
        fprintf(stderr, "usage: ota-verify whole|stream image\n");
        return 2;
    }
    FILE *image = fopen(argv[2], "rb");
    if (!image) { perror("open image"); return 1; }
    struct stat st;
    if (fstat(fileno(image), &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 || (uint64_t)st.st_size > SIZE_MAX) {
        fprintf(stderr, "expected a nonempty regular image\n"); fclose(image); return 1;
    }
    size_t capacity = (size_t)st.st_size;
    if (!strcmp(argv[1], "stream") && capacity > 256 * 1024) capacity = 256 * 1024;
    uint32_t table[256];
    for (unsigned i = 0; i < 256; ++i) {
        uint32_t v = i;
        for (unsigned bit = 0; bit < 8; ++bit) v = (v >> 1) ^ ((v & 1) ? UINT32_C(0xedb88320) : 0);
        table[i] = v;
    }
    uint64_t start = now_ns(), bytes = 0;
    unsigned char *buffer = malloc(capacity);
    if (!buffer) { perror("allocate image buffer"); fclose(image); return 1; }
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
           ",\"service_ns\":%" PRIu64 "}\n", argv[1], (long)getpid(), bytes, ~crc, capacity, resident, end, resident-start);
    return 0;
}
