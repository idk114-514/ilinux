/* SIGTSTP + waitpid(WUNTRACED) without a tty: does a stopped child report as
   WIFSTOPPED with SIGTSTP, or as WIFCONTINUED? */
#include <stdio.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
int main(void) {
    signal(SIGTSTP, SIG_DFL);   /* a background job inherits it ignored */
    pid_t c = fork();
    if (c == 0) { setpgid(0, 0); for (;;) pause(); }  /* own pgrp: an orphaned pgrp's SIGTSTP is discarded */
    usleep(100000);
    kill(c, SIGTSTP);
    int st = 0;
    pid_t r = waitpid(c, &st, WUNTRACED);
    printf("wait=%d stopped=%d cont=%d sig=%d raw=%#x\n",
           (int)r, WIFSTOPPED(st), WIFCONTINUED(st),
           WIFSTOPPED(st) ? WSTOPSIG(st) : -1, (unsigned)st);
    if (WIFSTOPPED(st)) {
        kill(c, SIGCONT);
        usleep(100000);
        kill(c, SIGKILL);
        waitpid(c, &st, 0);
        printf("after CONT+KILL: exited=%d sig=%d\n", WIFEXITED(st), WIFSIGNALED(st) ? WTERMSIG(st) : -1);
    }
    return 0;
}
