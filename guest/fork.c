/*
 * fork.c - isolate the fork path from busybox's pipeline logic.
 *
 * If the child branch prints, our fork/vfork emulation is sound and the busybox
 * problem is in its job handling.  If only the parent prints, the trap handler
 * is not returning 0 to the child.
 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/wait.h>

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("parent pid=%d\n", (int)getpid());

    pid_t p = fork();
    if (p == 0) {
        printf("  CHILD  pid=%d ppid=%d  <- this line proves fork works\n",
               (int)getpid(), (int)getppid());
        _exit(7);
    }
    printf("parent: fork returned %d\n", (int)p);

    int st = 0;
    pid_t r = waitpid(p, &st, 0);
    printf("parent: reaped %d status=%d exited=%d code=%d\n",
           (int)r, st, WIFEXITED(st), WIFEXITED(st) ? WEXITSTATUS(st) : -1);
    return 0;
}
