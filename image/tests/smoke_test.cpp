#include <pthread.h>
#include <sched.h>
#include <sys/wait.h>
#include <unistd.h>
#include <time.h>
#include <cstdlib>
#include <cstdio>
#include <cerrno>
#include <cstring>

static void *allocate(void *result) {
    auto bytes = static_cast<volatile unsigned char *>(std::malloc(65536));
    if (!bytes) return nullptr;
    for (size_t i = 0; i < 65536; ++i) bytes[i] = static_cast<unsigned char>(i);
    std::free(const_cast<unsigned char *>(bytes));
    return result;
}

int main() {
    timespec start{}, end{};
    if (clock_gettime(CLOCK_MONOTONIC, &start)) return 1;
    int marker = 0;
    pthread_t worker;
    void *result = nullptr;
    if (pthread_create(&worker, nullptr, allocate, &marker) ||
        pthread_join(worker, &result) || result != &marker) return 2;

    int channel[2];
    if (pipe(channel)) return 3;
    pid_t child = fork();
    if (child < 0) return 4;
    if (child == 0) {
        close(channel[0]);
        _exit(write(channel[1], "Q", 1) == 1 ? 0 : 1);
    }
    close(channel[1]);
    char byte = 0;
    auto count = read(channel[0], &byte, 1);
    close(channel[0]);
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) || count != 1 || byte != 'Q') return 5;

    int policy;
    sched_param original{}, trial{};
    if (pthread_getschedparam(pthread_self(), &policy, &original)) return 6;
    trial.sched_priority = sched_get_priority_min(SCHED_FIFO);
    int err = pthread_setschedparam(pthread_self(), SCHED_FIFO, &trial);
    if (!err && pthread_setschedparam(pthread_self(), policy, &original)) return 7;
    std::printf("FIFO: %s\n", err ? std::strerror(err) : "ok");
    if (err && err != EPERM && err != EACCES) return 8;
    if (clock_gettime(CLOCK_MONOTONIC, &end)) return 9;
    long long ns = (end.tv_sec - start.tv_sec) * 1000000000LL + end.tv_nsec - start.tv_nsec;
    std::printf("thread, 64 KiB allocation/free, pipe IPC, monotonic elapsed: %lld ns\n", ns);
    return ns < 0;
}
