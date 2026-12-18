#include <errno.h>
#include <stdio.h>
#include <tls.h>
#include <unistd.h>

int main(void) {
    int fd[2];
    if (pipe(fd)) return 1;
    tls_ctx_t* ctx = tls_new(fd[1]);
    if (!ctx) return 2;
    int ret = tls_connect(ctx);
    int unsupported = ret < 0 && errno == EOPNOTSUPP;
    int blocked = tls_send(ctx, "data", 4) < 0;
    int ended = tls_close(ctx);
    tls_free(ctx);
    char unexpected;
    int empty = read(fd[0], &unexpected, 1) == 0;
    close(fd[0]);
    if (!unsupported || !blocked || ended || !empty) {
        puts("TLS-BOUNDARY FAIL");
        return 3;
    }
    puts("TLS-BOUNDARY PASS");
    return 0;
}
