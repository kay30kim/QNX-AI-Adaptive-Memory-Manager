#ifndef WORKLOAD_TEST_ALLOCATOR_H
#define WORKLOAD_TEST_ALLOCATOR_H
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(condition) do { if (!(condition)) { \
    printf("FAIL line %d: %s\n", __LINE__, #condition); fflush(stdout); abort(); \
} } while (0)

/* Track live pointers to catch leaks, double frees and foreign frees. */
static void *outstanding[4096];
static size_t outstanding_count;
static bool fail_next, deny_growth;

static inline void *allocate(size_t bytes) {
    if (deny_growth || fail_next) { fail_next = false; return NULL; }
    void *p = malloc(bytes);
    CHECK(p && outstanding_count < sizeof outstanding / sizeof *outstanding);
    for (size_t i = 0; i < outstanding_count; ++i) CHECK(outstanding[i] != p);
    outstanding[outstanding_count++] = p;
    return p;
}
static inline void deallocate(void *p) {
    size_t i = 0;
    while (i < outstanding_count && outstanding[i] != p) ++i;
    CHECK(i < outstanding_count);
    outstanding[i] = outstanding[--outstanding_count];
    free(p);
}
#endif
