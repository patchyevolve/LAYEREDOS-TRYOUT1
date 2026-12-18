#include <unistd.h>
int main(void) { return write(2, "WORKER FAILED\n", 14) == 14 ? 17 : 18; }
