#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

// Measures wall-clock time from fork+exec to child exit.
// Usage: ./measure <program> [args...]
int main(int argc, char *argv[]) {
    if (argc < 2) {
        fprintf(stderr, "usage: measure <program> [args...]\n");
        return 1;
    }

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    pid_t pid = fork();
    if (pid == 0) {
        // Child: redirect stdout to /dev/null to avoid terminal I/O noise
        if (!freopen("/dev/null", "w", stdout))
            _exit(126);
        execvp(argv[1], &argv[1]);
        perror("execvp");
        _exit(127);
    }

    int status;
    waitpid(pid, &status, 0);
    clock_gettime(CLOCK_MONOTONIC, &t1);

    long ns = (t1.tv_sec - t0.tv_sec) * 1000000000L + (t1.tv_nsec - t0.tv_nsec);
    printf("%.3f ms\n", ns / 1e6);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}
