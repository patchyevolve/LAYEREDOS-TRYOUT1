#ifndef DEP_BONUS
#define DEP_BONUS 2
#endif
extern int depbase_add(int a, int b);
int depmath_answer(int n) { return depbase_add(n, n) + DEP_BONUS; }
