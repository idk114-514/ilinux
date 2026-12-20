/* system(3) -- glibc's uses posix_spawn, which is the path make's recipes take. */
#include <stdio.h>
#include <stdlib.h>
int main(void) { printf("system -> %d\n", system("echo child-ran")); return 0; }
