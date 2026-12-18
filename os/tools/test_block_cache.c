#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#define BLOCK_SIZE 512
#define ERR_OK 0
#define ERR_IO -1
#define ERR_INVAL -2
#define kmemcpy memcpy
#define kstrcmp strcmp
#define kprintf(...) ((void)0)
typedef int err_t;
typedef int cpu_flags_t;
typedef struct {const char* name; int held;} spinlock_t;
typedef struct block_dev block_dev_t;
struct block_dev { const char* name; err_t (*read)(block_dev_t*,uint64_t,uint8_t,void*); err_t (*write)(block_dev_t*,uint64_t,uint8_t,const void*); uint32_t block_size; };
static void spinlock_acquire(spinlock_t* l,cpu_flags_t* f){*f=0;assert(!l->held);l->held=1;}
static int spinlock_try_acquire(spinlock_t* l,cpu_flags_t* f){if(l->held)return 0;spinlock_acquire(l,f);return 1;}
static void spinlock_release(spinlock_t* l,cpu_flags_t f){(void)f;assert(l->held);l->held=0;}
#include "block_under_test.inc"
static unsigned char sectors[100];
static unsigned read_calls, write_calls;
static int mode, refuse_write;
static err_t mock_write(block_dev_t* dev,uint64_t pos,uint8_t count,const void* buf) {
    (void)dev; assert(count==1 && pos<100);
    ++write_calls;
    if(refuse_write) return ERR_IO;
    sectors[pos]=*(const unsigned char*)buf;
    return ERR_OK;
}
static err_t mock_read(block_dev_t* dev,uint64_t pos,uint8_t count,void* buf) {
    assert(count==1 && pos<100); ++read_calls;
    if(mode==1){mode=0; return ERR_IO;}
    unsigned char old=sectors[pos];
    if (mode==4) {
        unsigned char concurrent[BLOCK_SIZE];
        mode=0;
        assert(block_read(dev,pos,1,concurrent)==0 && concurrent[0]==old);
    }
    if(mode==2 || mode==3){
        int saved=mode; mode=0;
        unsigned char fresh[BLOCK_SIZE]; memset(fresh,0x5a,sizeof fresh);
        assert(block_write(dev,pos,1,fresh)==0);
        if(saved==3) for(unsigned i=1;i<66;++i) assert(block_write(dev,i,1,fresh)==0);
    }
    memset(buf,old,BLOCK_SIZE);
    return ERR_OK;
}
static void reset(void) {
    memset(sectors,0,sizeof sectors); memset(block_cache,0,sizeof block_cache);
    mode=refuse_write=0; read_calls=write_calls=0;
}
int main(void) {
    block_dev_t dev={.read=mock_read,.write=mock_write};
    unsigned char data[BLOCK_SIZE];
    reset(); sectors[0]=0xab; mode=1;
    assert(block_read(&dev,0,1,data)==ERR_IO);
    assert(block_read(&dev,0,1,data)==0 && data[0]==0xab && read_calls==2);
    reset(); sectors[0]=0xac; mode=4;
    assert(block_read(&dev,0,1,data)==0 && data[0]==0xac && read_calls==2);
    reset(); mode=2;
    assert(block_read(&dev,0,1,data)==0 && data[0]==0x5a);
    reset(); mode=3;
    assert(block_read(&dev,0,1,data)==0 && data[0]==0);
    assert(block_read(&dev,0,1,data)==0 && data[0]==0x5a && read_calls==2);
    reset(); memset(data,0x97,sizeof data); assert(block_write(&dev,0,1,data)==0);
    refuse_write=1; assert(block_try_sync()==-1);
    assert(write_calls==1 && sectors[0]==0);
    refuse_write=0; assert(block_sync()==0 && write_calls==2 && sectors[0]==0x97);
    puts("PASS failed-fill, concurrent-read, concurrent-write, write+evict, and failed-writeback block gates");
}
