#include <fcntl.h>
#include <file_info.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char witness[]="/tmp/fd-witness";
static void fd_path(char out[80], int pid, int fd) {
    if (pid) snprintf(out,80,"/proc/%d/fd/%d",pid,fd);
    else snprintf(out,80,"/proc/self/fd/%d",fd);
}

static int points_to(int pid,int fd,const char* want) {
    char name[80],target[300];
    fd_path(name,pid,fd);
    int n=readlink(name,target,sizeof target);
    return n!=(int)strlen(want) || memcmp(target,want,(size_t)n);
}

static int absent(int fd) {
    char name[80],target[300];
    vfs_stat_t st;
    fd_path(name,0,fd);
    return readlink(name,target,sizeof target)<0 && file_lstat(name,&st)<0;
}

static int has_entry(int slot) {
    int fd=open("/proc/self/fd",O_RDONLY);
    if (fd<0) return 0;
    int found=0;
    for (unsigned i=0;i<128;i++) {
        char name[OP_DIR_NAME_CAP],wanted[16];
        snprintf(wanted,sizeof wanted,"%d",slot);
        if (dir_name_at(fd,i,name)<=0) break;
        if (!strcmp(name,wanted)) { found=1; break; }
    }
    close(fd);
    return found;
}

static int launch_view(const char* path, int argc,char** argv) {
    char target[300], expected[256], observed[256];
    int n=readlink("/proc/self/exe",target,sizeof target);
    if (n!=(int)strlen(path) || memcmp(target,path,(size_t)n)) return -1;
    unsigned used=0;
    for (int i=0;i<argc;i++) {
        size_t bytes=strlen(argv[i])+1;
        if (bytes>sizeof expected-used) return -1;
        memcpy(expected+used,argv[i],bytes);
        used+=(unsigned)bytes;
    }
    int fd=open("/proc/self/cmdline",O_RDONLY);
    if (fd<0) return -1;
    int got=read(fd,observed,sizeof observed);
    return close(fd) || got!=(int)used || memcmp(observed,expected,used);
}

static int check(const char* self) {
    char* original[]={(char*)self,NULL};
    char init_target[32];
    if (launch_view(self,1,original) ||
        readlink("/proc/1/exe",init_target,sizeof init_target)!=9 ||
        memcmp(init_target,"/init.elf",9)) return 14;
    int file=open(witness,O_RDWR|O_CREAT|O_EXCL,0644);
    if (file<0 || write(file,"PROC-FD-DATA",12)!=12 || points_to(0,file,witness)) return 1;
    int dupe=fcntl(file,F_DUPFD,100);
    if (dupe<100 || points_to(0,dupe,witness) || !has_entry(dupe) || close(file) || !absent(file))
        return 2;
    char name[80],buf[24];
    fd_path(name,0,dupe);
    int alias=open(name,O_RDONLY);
    if (alias<0 || read(alias,buf,sizeof buf)!=12 || memcmp(buf,"PROC-FD-DATA",12) || close(alias))
        return 3;
    int gate[2];
    if (pipe(gate)) return 4;
    char plink[80],target[128];
    fd_path(plink,0,gate[0]);
    int n=readlink(plink,target,sizeof target);
    if (n<6 || memcmp(target,"pipe:",5)) return 5;
    int child=fork(),status;
    if (child<0) return 6;
    if (!child) {
        close(gate[1]);
        char go;
        if (read(gate[0],&go,1)!=1 || points_to(0,dupe,witness)) _exit(7);
        close(gate[0]);
        int clo=fcntl(dupe,F_DUPFD,110);
        if (clo<110 || fcntl(clo,F_SETFD,FD_CLOEXEC) || points_to(0,clo,witness)) _exit(8);
        char keep[12],drop[12];
        snprintf(keep,sizeof keep,"%d",dupe);
        snprintf(drop,sizeof drop,"%d",clo);
        char* args[]={"spoofed-name","executed",keep,drop,"two words","",NULL};
        if (launch_view(self,1,original) || execve(witness,args,NULL)>=0 ||
            launch_view(self,1,original)) _exit(15);
        execve(self,args,NULL);
        _exit(9);
    }
    close(gate[0]);
    if (points_to(child,dupe,witness) || close(dupe) || !absent(dupe) ||
        write(gate[1],"g",1)!=1 || close(gate[1])) return 10;
    if (waitpid(child,&status,0)!=child || status) {
        printf("descriptor child status=%d\n",status);
        return 11;
    }
    if (unlink(witness)) return 12;
    puts("PROC FD PASS: descriptors, fork, exec metadata and CLOEXEC");
    return 0;
}

int main(int argc,char** argv) {
    if (argc==6 && !strcmp(argv[1],"executed"))
        return points_to(0,atoi(argv[2]),witness) || !absent(atoi(argv[3])) ||
               launch_view("/proc-fd.elf",argc,argv) ? 13 : 0;
    int r=check(argv[0]);
    if (r) printf("PROC FD FAIL %d\n",r);
    return r;
}
