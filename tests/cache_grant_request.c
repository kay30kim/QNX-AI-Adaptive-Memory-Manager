/* Integration-test consumer: require more than free headroom, forcing a donor. */
#include "../src/libmemgov/libmemgov.h"
int main(void) {
    int fd = open(MEMGOV_PATH, O_RDONLY);
    memgov_status_t s;
    if (fd == -1 || devctl(fd, DCMD_MEMGOV_STATUS, &s, sizeof s, NULL) != EOK) return 1;
    close(fd);
    uint64_t reserve = s.total_bytes / 2;
    uint64_t wanted = (s.free_bytes > reserve ? s.free_bytes - reserve : 0) + 2 * 1048576;
    memgov_grant_t grant;
    if (memgov_request(wanted, wanted, 2000, 2000, &grant) != 0) {
        perror("grant request"); return 1;
    }
    printf("GRANT credited=%llu donors=%u\n", (unsigned long long)grant.reclaimed_bytes, grant.donors);
    memgov_request(0, 0, 100, 0, NULL);
    return grant.reclaimed_bytes > 0 && grant.donors > 0 ? 0 : 1;
}
