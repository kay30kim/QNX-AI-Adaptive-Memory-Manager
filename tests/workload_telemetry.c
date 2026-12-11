#include "../src/workloads/telemetry.h"
#include <assert.h>

int main(void) {
    telemetry_sample_t samples[101] = {0};
    telemetry_workspace_t work = {0};
    telemetry_stats_t stats, recent, failed, mixed, empty;
    assert(telemetry_reserve(&work, 101));
    uint64_t *reserved = work.values;
    /* Reverse service order proves that percentile calculation sorts samples. */
    for (uint64_t i = 0; i < 100; ++i)
        samples[i] = (telemetry_sample_t){.end_ns = (i + 1) * 1000, .service_ns = (100 - i) * 1000,
                                        .lateness_ns = i * 1000, .success = true};
    assert(telemetry_summarize(samples, 0, 100, 0, 1000000000, &work, &stats));
    assert(stats.completed == 100 && stats.failures == 0);
    assert(stats.p50_ns == 50000 && stats.p95_ns == 95000 && stats.p99_ns == 99000);
    assert(stats.max_ns == 100000 && stats.late_p99_ns == 98000);
    assert(stats.throughput == 100 && stats.elapsed_seconds == 1);
    assert(telemetry_recent(samples, 100, 10, &work, &recent));
    assert(recent.attempted == 10 && recent.p99_ns == 10000);
    assert(recent.elapsed_seconds == 0.00001 && recent.throughput > 999999 && recent.throughput < 1000001);
    assert(telemetry_recent(samples, 100, 100, &work, &recent));
    assert(recent.p99_ns == 99000 && recent.completed == 100);
    assert(telemetry_recent(samples, 100, 1000, &work, &recent) && recent.p99_ns == 99000);
    assert(telemetry_recent(NULL, 0, 100, &work, &recent) && recent.throughput == 0);
    samples[100] = (telemetry_sample_t){.end_ns = 100001, .service_ns = 9999999, .lateness_ns = 9999999};
    samples[100].memory.allocation_calls = samples[100].memory.allocation_failures = 1;
    assert(telemetry_summarize(samples, 100, 101, 100000, 100001, &work, &failed));
    assert(failed.attempted == 1 && failed.completed == 0 && failed.failures == 1);
    assert(failed.p99_ns == 0 && failed.throughput == 0);
    assert(telemetry_summarize(samples, 0, 101, 0, 1000000000, &work, &mixed));
    assert(mixed.p99_ns == 99000 && mixed.failures == 1);
    assert(telemetry_recent(samples, 101, 10, &work, &recent));
    assert(recent.failures == 1 && recent.completed == 9 && recent.p99_ns == 9000);
    assert(telemetry_summarize(samples, 0, 0, 0, 0, &work, &empty));
    assert(empty.attempted == 0 && empty.throughput == 0);
    /* Recovering a failed optional growth counts as successful work, while
     * keeping the raw allocation denial visible in totals and interval deltas. */
    buffer_stats_t recovered = {.allocation_calls = 2, .allocations = 1,
                                .allocation_failures = 1, .recovered_allocations = 1};
    telemetry_sample_t reused[2] = {{.end_ns = 100, .service_ns = 50, .success = true, .memory = recovered}};
    recovered.allocation_calls = 3;
    recovered.allocation_failures = recovered.recovered_allocations = 2;
    reused[1] = (telemetry_sample_t){.end_ns = 200, .service_ns = 50, .success = true, .memory = recovered};
    assert(telemetry_summarize(reused, 0, 2, 0, 200, &work, &stats));
    assert(stats.completed == 2 && stats.failures == 0);
    assert(stats.memory.allocation_failures == 2 && stats.memory.recovered_allocations == 2);
    assert(telemetry_summarize(reused, 1, 2, 100, 200, &work, &stats));
    assert(stats.memory.allocation_failures == 1 && stats.memory.recovered_allocations == 1);
    assert(work.values == reserved); /* Reporting reuses its sorting space. */
    assert(!telemetry_reserve(&work, SIZE_MAX));
    assert(work.values == reserved && work.capacity == 101);
    telemetry_workspace_t small = {0};
    assert(!telemetry_summarize(samples, 0, 1, 0, 1000, &small, &stats));
    assert(telemetry_recent(NULL, 0, 10, &small, &stats) && stats.throughput == 0);
    telemetry_csv_header(stdout);
    telemetry_csv_row(stdout, "failure-test", "summary", "allocation_failed", "steady", 42,
                      1, 64, 65536, 0, 100, 0, 0, 1, &failed, 32, 0, 0,
                      "baseline", 0, 0, 0, 0, 0, 0, 0);
    telemetry_destroy(&work);
    telemetry_destroy(&work);
    puts("TELEMETRY_UNIT_PASS");
}
