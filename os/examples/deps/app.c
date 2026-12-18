#include <stdio.h>
#ifndef DEP_EXPECT
#define DEP_EXPECT 42
#endif
extern int depmath_answer(int n);
int main(void) {
    int answer = depmath_answer(20);
    printf("dep-app: computed %d\n", answer);
    if (answer != DEP_EXPECT) return 1;
    puts("DEPENDENCY-APP PASS");
    return 0;
}
