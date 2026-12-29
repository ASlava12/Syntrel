// Take one exited process's counters before reaping it. The launcher avoids
// carrying the Python generator's RSS high-water mark into a Linux child.
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#endif

static long long nanos(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) abort();
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static int writes(pid_t pid, unsigned long long *bytes) {
#ifdef __APPLE__
    struct rusage_info_v4 info;
    if (proc_pid_rusage(pid, RUSAGE_INFO_V4, (rusage_info_t *)&info)) return -1;
    *bytes = info.ri_diskio_byteswritten;
    return 0;
#else
    char path[64], line[128];
    snprintf(path, sizeof(path), "/proc/%d/io", pid);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int result = -1;
    while (fgets(line, sizeof(line), f))
        if (sscanf(line, "write_bytes: %llu", bytes) == 1) result = 0;
    fclose(f);
    return result;
#endif
}

int main(int argc, char **argv) {
    if (argc < 2) return 125;
    long long start = nanos();
    pid_t pid = fork();
    if (pid < 0) return 125;
    if (!pid) {
        execvp(argv[1], argv + 1);
        perror("exec");
        _exit(127);
    }
    siginfo_t info;
    while (waitid(P_PID, pid, &info, WEXITED | WNOWAIT))
        if (errno != EINTR) return 125;
    long long elapsed = nanos() - start;
    unsigned long long bytes = 0;
    int unavailable = writes(pid, &bytes);
    int status;
    struct rusage usage;
    while (wait4(pid, &status, 0, &usage) < 0)
        if (errno != EINTR) return 125;
    if (!WIFEXITED(status) || WEXITSTATUS(status)) return 1;
    if (unavailable) {
        fprintf(stderr, "OS write counter unavailable\n");
        return 125;
    }
    long long rss = usage.ru_maxrss;
#ifdef __linux__
    rss *= 1024;
#endif
    fprintf(stderr, "%lld %lld %llu\n", elapsed, rss, bytes);
    return 0;
}
