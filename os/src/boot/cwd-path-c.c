#include <fcntl.h>
#include <file_info.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int put(const char* path,const char* data) {
    int fd=open(path,O_WRONLY|O_CREAT|O_EXCL,0644);
    if (fd<0) return -1;
    int bad=write(fd,data,strlen(data))!=(int)strlen(data);
    return close(fd) || bad;
}

static int read_is(const char* path,const char* data) {
    char buf[96];
    int fd=open(path,O_RDONLY);
    if (fd<0) return -1;
    int n=read(fd,buf,sizeof buf), bad=n!=(int)strlen(data) || memcmp(buf,data,(size_t)n);
    return close(fd) || bad;
}

static int check(void) {
    if (chdir("/tmp") || put("cwd-mount-test","TMPFS") || read_is("./cwd-mount-test","TMPFS") || unlink("cwd-mount-test") || chdir("/") || mkdir("pathwork/") || mkdir("pathwork/abc") ||
        mkdir("pathwork/abc/nest")) return 1;
    if (put("mark","PARENT") || put("pathwork/mark","LOGICAL") ||
        put("pathwork/abc/mark","RESOLVED") || chdir("pathwork")) return 2;
    if (symlink("abc/nest","jump")) return 3;
    char target[32];
    int n=readlink("jump",target,sizeof target);
    if (n!=8 || memcmp(target,"abc/nest",8) || read_is("./mark","LOGICAL") ||
        read_is("../mark","PARENT") || read_is("jump/../mark","RESOLVED")) return 4;
    vfs_stat_t st;
    int directory=open("jump/",O_RDONLY);
    if (file_lstat("jump",&st) || !(st.flags&OP_FILE_SYMLINK) ||
        directory<0 || close(directory) || rmdir("jump")>=0) return 5;
    int bad=open("mark/",O_RDONLY);
    if (bad>=0) { close(bad); return 6; }
    if (file_lstat("mark/.",&st)==0 || file_lstat("mark/..",&st)==0 ||
        file_lstat("../../proc/self/status",&st) || file_lstat("/./proc/self/status",&st) ||
        file_lstat("//proc/self/status",&st) || file_lstat("/tmp/../proc/self/status",&st)) return 7;
    if (mkdir("./scratch/") || rmdir("./scratch/")) return 8;
    int child=fork(),status;
    if (child<0) return 9;
    if (!child) _exit(read_is("mark","LOGICAL")?11:0);
    if (chdir("/") || waitpid(child,&status,0)!=child || status) return 10;
    if (unlink("/pathwork/jump") || unlink("/pathwork/abc/mark") ||
        rmdir("/pathwork/abc/nest") || rmdir("/pathwork/abc") ||
        unlink("/pathwork/mark") || rmdir("/pathwork") || unlink("/mark")) return 12;
    puts("CWD PATH PASS: relative mutation, mount crossing and dot-dot after symlinks");
    return 0;
}

int main(void) {
    int r=check();
    if (r) printf("CWD PATH FAIL %d\n",r);
    return r;
}
