// One listener, one independent Syntrel reactor per process. No HTTP proxy.
#ifndef __APPLE__
#define _GNU_SOURCE
#endif
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
extern char **environ;

static volatile sig_atomic_t stopping;
static void stop(int sig) { (void)sig; stopping = 1; }

static long number(const char *s, long max) {
    char *end;
    errno = 0;
    long n = strtol(s, &end, 10);
    if (errno || end == s || *end || n < 0 || n > max) return -1;
    return n;
}

static int launch(pid_t *pid, int listener, int group, int out, char **cmd) {
    posix_spawn_file_actions_t files;
    posix_spawnattr_t attr;
    int err = posix_spawn_file_actions_init(&files);
    if (err) return err;
    err = posix_spawnattr_init(&attr);
    if (!err) {
        err = posix_spawn_file_actions_adddup2(&files, out, STDOUT_FILENO);
        if (!err) err = posix_spawn_file_actions_adddup2(&files, listener, 3);
        if (!err && group >= 0) err = posix_spawn_file_actions_adddup2(&files, group, 4);
        if (!err) err = posix_spawn_file_actions_addopen(&files, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
#ifdef __APPLE__
        if (!err) err = posix_spawn_file_actions_addinherit_np(&files, STDERR_FILENO);
        if (!err) err = posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
#else
        if (!err) err = posix_spawn_file_actions_addclosefrom_np(&files, group >= 0 ? 5 : 4);
#endif
        if (!err) err = posix_spawn(pid, cmd[0], &files, &attr, cmd, environ);
        posix_spawnattr_destroy(&attr);
    }
    posix_spawn_file_actions_destroy(&files);
    return err;
}

static void shutdown_group(pid_t *pids, int count) {
    for (int i = 0; i < count; ++i) kill(pids[i], SIGTERM);
    for (int step = 0; step < 100; ++step) {
        int pending = 0;
        for (int i = 0; i < count; ++i) if (pids[i] > 0) {
            if (waitpid(pids[i], NULL, WNOHANG) == pids[i]) pids[i] = 0;
            else ++pending;
        }
        if (!pending) return;
        nanosleep(&(struct timespec){0, 10000000}, NULL);
    }
    for (int i = 0; i < count; ++i) if (pids[i] > 0) {
        kill(pids[i], SIGKILL);
        while (waitpid(pids[i], NULL, 0) < 0 && errno == EINTR) {}
    }
}

int main(int argc, char **argv) {
    long count = 0, port = 0;
    char *limit = NULL;
    if (argc < 5 || argc % 2 == 0) goto usage;
    for (int i = 3; i < argc; i += 2) {
        if (!strcmp(argv[i], "--workers")) count = number(argv[i+1], INT_MAX);
        else if (!strcmp(argv[i], "--port")) port = number(argv[i+1], 65535);
        else if (!strcmp(argv[i], "--max-connections")) limit = argv[i+1];
        else goto usage;
    }
    if (count < 1 || port < 0 || (limit && number(limit, UINT32_MAX) < 0)) goto usage;
    pid_t *pids = calloc(count, sizeof(*pids));
    struct pollfd *pipes = calloc(count, sizeof(*pipes));
    unsigned char *offset = calloc(count, 1);
    if (!pids || !pipes || !offset) { perror("allocate workers"); return 1; }
    struct sigaction action = {.sa_handler = stop};
    sigemptyset(&action.sa_mask);
    if (signal(SIGCHLD, SIG_DFL) == SIG_ERR || sigaction(SIGTERM, &action, NULL) || sigaction(SIGINT, &action, NULL) ||
        sigaction(SIGPIPE, &action, NULL) || setenv("SYNTREL_LISTEN_FD", "3", 1)) {
        perror("prepare launcher"); return 1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0), yes = 1;
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(port),
                               .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(addr);
    if (fd < 3 || fcntl(fd, F_SETFL, O_NONBLOCK) < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) ||
        bind(fd, (struct sockaddr *)&addr, len) || listen(fd, SOMAXCONN) ||
        getsockname(fd, (struct sockaddr *)&addr, &len)) {
        perror("listen"); return 1;
    }
    // Unlinked shared storage, touched only on connection open and close.
    // Format matches the optional listener group in the TCP runtime.
    FILE *group = NULL;
    if (unsetenv("SYNTREL_LISTEN_GROUP_FD")) { perror("environment"); return 1; }
    if (count > 1) {
        uint64_t header[] = {UINT64_C(0x53594e4752503031), (uint64_t)count, 0};
        group = tmpfile();
        if (!group || fwrite(header, sizeof header, 1, group) != 1 || fflush(group) ||
            setenv("SYNTREL_LISTEN_GROUP_FD", "4", 1)) {
            perror("load counters unavailable, using ordinary shared listener");
            if (group) fclose(group);
            group = NULL;
        }
    }
    char ready[32];
    int length = snprintf(ready, sizeof ready, "127.0.0.1:%u\n", ntohs(addr.sin_port));
    char *cmd[] = {argv[1], "--http-inherited", argv[2], limit ? "--max-connections" : NULL, limit, NULL};
    int started = 0;
    while (started < count && !stopping) {
        int pair[2];
        if (pipe(pair)) { perror("pipe"); break; }
        int err = launch(&pids[started], fd, group ? fileno(group) : -1, pair[1], cmd);
        close(pair[1]);
        if (err) { close(pair[0]); errno = err; perror("start Edge"); break; }
        pipes[started++] = (struct pollfd){pair[0], POLLIN, 0};
    }
    close(fd);
    if (group) fclose(group);
    int status = 1, remaining = started;
    // Read each readiness line independently. Drain later reload notifications
    // without presenting a single worker's update as a group-wide commit.
    while (started == count && !stopping) {
        int n = poll(pipes, count, 500);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { perror("poll"); break; }
        for (int i = 0; i < started; ++i) if (pipes[i].revents) {
            char buf[256];
            ssize_t nr = read(pipes[i].fd, buf, sizeof buf);
            if (nr < 0 && errno == EINTR) continue;
            if (nr <= 0) { fprintf(stderr, "Edge worker %d exited\n", i+1); goto done; }
            if (offset[i] < length) {
                int part = length - offset[i];
                if (nr < part) part = (int)nr;
                if (memcmp(buf, ready + offset[i], part)) {
                    fprintf(stderr, "unexpected response from worker %d\n", i+1);
                    goto done;
                }
                offset[i] += part;
                if (offset[i] == length && --remaining == 0) {
                    if (fputs(ready, stdout) == EOF || fflush(stdout)) goto done;
                }
            }
        }
    }
done:
    if (stopping) status = 0;
    shutdown_group(pids, started);
    for (int i = 0; i < started; ++i) close(pipes[i].fd);
    free(offset);
    free(pids);
    free(pipes);
    return status;
usage:
    fprintf(stderr, "usage: %s EDGE MANIFEST --workers N [--port PORT] [--max-connections N]\n", argv[0]);
    return 64;
}
