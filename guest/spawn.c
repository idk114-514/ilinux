/* posix_spawn (glibc: clone3 + CLONE_VM|CLONE_VFORK) against plain fork+exec. */
#include <stdio.h>
#include <spawn.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/wait.h>
extern char **environ;

int main(void)
{
    pid_t pid = 0;
    int st = 0, r;
    char *argv[] = { "/bin/sh", "-c", "echo spawned-ok", NULL };

    r = posix_spawn(&pid, "/bin/sh", NULL, NULL, argv, environ);
    printf("posix_spawn -> %d, pid %d\n", r, (int)pid);
    if (r == 0) {
        if (waitpid(pid, &st, 0) < 0) perror("waitpid(spawn)");
        else printf("  spawn: exited=%d code=%d sig=%d\n",
                    WIFEXITED(st), WEXITSTATUS(st), WTERMSIG(st));
    }

    pid = fork();
    if (pid == 0) { execl("/bin/sh", "sh", "-c", "echo forked-ok", (char *)0); _exit(127); }
    if (pid < 0) { perror("fork"); return 1; }
    if (waitpid(pid, &st, 0) < 0) perror("waitpid(fork)");
    else printf("  fork:  exited=%d code=%d sig=%d\n",
                WIFEXITED(st), WEXITSTATUS(st), WTERMSIG(st));
    return 0;
}
