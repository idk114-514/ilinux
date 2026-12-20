/* Something for gdb to debug: symbols, a call chain, a value to change. */
#include <stdio.h>
static int add(int a, int b) { return a + b; }
int main(void) {
    int x = add(2, 3);
    printf("x=%d\n", x);
    return 0;
}
