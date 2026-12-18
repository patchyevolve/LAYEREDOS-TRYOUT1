#include <assert.h>
#include <pkg_selection.h>

int main(void) {
    char block[PKG_SEL_BLOCK];
    struct pkg_selection out;
    struct pkg_selection cases[]={
        {1,1,0},{2,2,1},{3,1,2},{4,0,0},{1,1,PKG_SEL_LEGACY},
        {2,PKG_SEL_LEGACY,1}
    };
    for (unsigned i=0;i<sizeof cases/sizeof cases[0];++i) {
        struct pkg_selection s=cases[i];
        pkg_sel_encode(block,s);
        assert(!pkg_sel_decode(block,s.seq,&out));
        assert(out.seq==s.seq && out.active==s.active && out.previous==s.previous);
        assert(pkg_sel_decode(block,s.seq+1,&out));
        block[12]^=1;
        assert(pkg_sel_decode(block,s.seq,&out));
        pkg_sel_encode(block,s);
        block[PKG_SEL_BLOCK-1]=1;
        assert(pkg_sel_decode(block,s.seq,&out));
    }
    pkg_sel_encode(block,(struct pkg_selection){3,1,1}); assert(pkg_sel_decode(block,3,&out));
    pkg_sel_encode(block,(struct pkg_selection){3,0,1}); assert(pkg_sel_decode(block,3,&out));
    pkg_sel_encode(block,(struct pkg_selection){3,4,0}); assert(pkg_sel_decode(block,3,&out));
    return 0;
}
