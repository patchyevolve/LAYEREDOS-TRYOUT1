#include <fcntl.h>
#include <unistd.h>

int main(void) {
    int a=open("/hello-dyn.elf",O_RDONLY);
    int b=open("/hello-dyn.elf",O_RDONLY);
    int c=open("/hello-dyn.elf",O_RDONLY);
    if (a!=3 || b!=4 || c!=5) return 1;
    static const char out[]="RECOVERY STDOUT PASS\n";
    static const char err[]="RECOVERY STDERR PASS\n";
    static const char input[]="RECOVERY STDIN READY\n";
    static const char done[]="RECOVERY STDIN PASS\n";
    if (write(1,out,sizeof out-1)!=sizeof out-1 || write(2,err,sizeof err-1)!=sizeof err-1 ||
        write(1,input,sizeof input-1)!=sizeof input-1) return 2;
    char line[16];
    int n=read(0,line,sizeof line);
    /* OPERtur's canonical console returns the line without its delimiter. */
    if (n!=1 || line[0]!='q') return 3;
    if (close(a) || close(b) || close(c)) return 4;
    return write(1,done,sizeof done-1)==sizeof done-1?0:5;
}
