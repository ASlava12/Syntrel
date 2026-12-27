// Linux keeps the launcher's peak RSS across exec. Fork from this small,
// freshly loaded image so the measured child never inherits the generator's
// Python heap. Only the child owns the benchmark's input and output pipes.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc < 3) return 125;
    int report = atoi(argv[1]);
    if (report < 3) return 125;
    pid_t parent = getpid();
    pid_t child = fork();
    if (child < 0) return 125;
    if (child == 0) {
        close(report);
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || getppid() != parent) _exit(125);
        execvp(argv[2], argv + 2);
        perror("benchmark exec");
        _exit(127);
    }
    close(STDIN_FILENO);
    close(STDOUT_FILENO);
    close(STDERR_FILENO);
    struct rusage usage;
    int status;
    while (wait4(child, &status, 0, &usage) < 0) {
        if (errno != EINTR) return 125;
    }
    if (dprintf(report, "%d %ld %ld\n", status, usage.ru_maxrss, usage.ru_oublock) < 0)
        return 125;
    return 0;
}
