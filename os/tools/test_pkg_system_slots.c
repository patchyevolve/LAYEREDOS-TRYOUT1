#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "pkg_system_store.h"

int main(void) {
    char old[PKG_SEL_BLOCK], next[PKG_SEL_BLOCK], torn[PKG_SEL_BLOCK];
    struct pkg_selection got;
    pkg_sys_encode(old,(struct pkg_selection){1,1,0});
    pkg_sys_encode(next,(struct pkg_selection){3,3,2});
    assert(!pkg_sys_decode(old,1,&got) && got.seq==1 && got.active==1);
    assert(!pkg_sys_decode(next,1,&got) && got.seq==3 && got.previous==2);
    assert(pkg_sys_decode(next,0,&got));
    for (unsigned cut=0;cut<PKG_SEL_BLOCK;cut++) {
        memcpy(torn,old,sizeof torn);
        memcpy(torn,next,cut);
        if (!pkg_sys_decode(torn,1,&got)) assert(got.seq==1);
    }
    next[101]=1;
    assert(pkg_sys_decode(next,1,&got));
    next[101]=0;
    assert(!pkg_sys_decode(next,1,&got) && got.seq==3);
    pkg_sys_encode(next,(struct pkg_selection){42017,42017,41980});
    assert(!pkg_sys_decode(next,1,&got) && got.seq==42017);
    puts("PASS: A/B selector parity, all partial overwrite prefixes, integrity and extended sequence");
    return 0;
}
