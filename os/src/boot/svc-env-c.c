#include <stdio.h>
#include <string.h>
int main(int argc, char **argv, char **env) {
    (void)argv;
    if (argc != 1 || !env || !env[0] || !env[1] || env[2] ||
        strcmp(env[0], "PROFILE=development=local") || strcmp(env[1], "EMPTY=")) {
        puts("SERVICE ENV FAIL");
        return 41;
    }
    puts("SERVICE ENV PASS");
    return 0;
}
