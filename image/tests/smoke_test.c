#include <pthread.h>
#include <sched.h>
#include <sys/wait.h>
#include <unistd.h>
#include <time.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <string.h>

static void *allocate(void *result) {
    unsigned char *raw = malloc(65536);
    volatile unsigned char *bytes = raw;
    if (!bytes) return NULL;
    for (size_t i = 0; i < 65536; ++i) bytes[i] = (unsigned char)i;
    free(raw);
    return result;
}

int main(void) {
    struct timespec start = {0}, end = {0};
    if (clock_gettime(CLOCK_MONOTONIC, &start)) return 1;
    int marker = 0;
    pthread_t worker;
    void *result = NULL;
    if (pthread_create(&worker, NULL, allocate, &marker) ||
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
    ssize_t count = read(channel[0], &byte, 1);
    close(channel[0]);
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) || count != 1 || byte != 'Q') return 5;

    int policy;
    struct sched_param original = {0}, trial = {0};
    if (pthread_getschedparam(pthread_self(), &policy, &original)) return 6;
    trial.sched_priority = sched_get_priority_min(SCHED_FIFO);
    int err = pthread_setschedparam(pthread_self(), SCHED_FIFO, &trial);
    if (!err && pthread_setschedparam(pthread_self(), policy, &original)) return 7;
    printf("FIFO: %s\n", err ? strerror(err) : "ok");
    if (err && err != EPERM && err != EACCES) return 8;
    if (clock_gettime(CLOCK_MONOTONIC, &end)) return 9;
    long long ns = (end.tv_sec - start.tv_sec) * 1000000000LL + end.tv_nsec - start.tv_nsec;
    printf("thread, 64 KiB allocation/free, pipe IPC, monotonic elapsed: %lld ns\n", ns);
    return ns < 0;
}
