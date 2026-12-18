#ifndef OPERTUR_PKG_SELECTION_H
#define OPERTUR_PKG_SELECTION_H

/* Each selector change occupies a fresh filesystem block. Files are root
 * controlled; the checksum detects incomplete or torn writes, not forgery. */
#define PKG_SEL_BLOCK 4096U
#define PKG_SEL_MAX 128U
#define PKG_SEL_LEGACY 0xffffffffU
struct pkg_selection { unsigned seq, active, previous; };

static inline void pkg_sel_hex(unsigned v, char out[8]) {
    static const char digits[]="0123456789abcdef";
    for (int i=7;i>=0;--i) { out[i]=digits[v&15U]; v>>=4; }
}

static inline int pkg_sel_unhex(const char s[8], unsigned *v) {
    *v=0;
    for (unsigned i=0;i<8;++i) {
        unsigned char c=(unsigned char)s[i];
        if (c>='0' && c<='9') c-='0';
        else if (c>='a' && c<='f') c=(unsigned char)(c-'a'+10);
        else return -1;
        *v=(*v<<4)|c;
    }
    return 0;
}

static inline unsigned pkg_sel_check(const char *p) {
    unsigned h=2166136261U;
    for (unsigned i=0;i<32;++i) h=(h^(unsigned char)p[i])*16777619U;
    return h;
}

static inline void pkg_sel_encode(char *p, struct pkg_selection s) {
    for (unsigned i=0;i<PKG_SEL_BLOCK;++i) p[i]=0;
    p[0]='O'; p[1]='P'; p[2]='G'; p[3]='1';
    pkg_sel_hex(s.seq,p+4);
    pkg_sel_hex(s.active,p+12);
    pkg_sel_hex(s.previous,p+20);
    pkg_sel_hex(pkg_sel_check(p),p+32);
}

static inline int pkg_sel_decode(const char *p, unsigned seq, struct pkg_selection *s) {
    unsigned sum;
    if (p[0]!='O'||p[1]!='P'||p[2]!='G'||p[3]!='1' || pkg_sel_unhex(p+4,&s->seq) ||
        pkg_sel_unhex(p+12,&s->active) || pkg_sel_unhex(p+20,&s->previous) ||
        pkg_sel_unhex(p+32,&sum) || sum!=pkg_sel_check(p) || s->seq!=seq ||
        (s->active>seq && s->active!=PKG_SEL_LEGACY) ||
        (s->previous>seq && s->previous!=PKG_SEL_LEGACY) ||
        (s->previous && (!s->active || s->active==s->previous))) return -1;
    for (unsigned i=28;i<32;++i) if (p[i]) return -1;
    for (unsigned i=40;i<PKG_SEL_BLOCK;++i) if (p[i]) return -1;
    return 0;
}

static inline void pkg_sel_dir(unsigned generation, char out[10]) {
    out[0]='g'; pkg_sel_hex(generation,out+1); out[9]=0;
}
#endif
