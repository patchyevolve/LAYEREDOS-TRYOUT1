/* Installed app closures. The only publication point is a durable, exclusive
 * link to the manifest; neither the loader nor shell discovers staging names. */
#define DEP_ROOT "/packages/.deps"
#define DEP_GRAPH 8
#define DEP_META 640
#define DEP_PATH 128

static void dep_slot(char out[DEP_PATH], const char *app, const char *leaf) {
    if (leaf) snprintf(out, DEP_PATH, DEP_ROOT "/%s/%s", app, leaf);
    else snprintf(out, DEP_PATH, DEP_ROOT "/%s", app);
}

static int dep_reserved(const char *name) {
    char path[DEP_PATH];
    vfs_stat_t st;
    dep_slot(path, name, NULL);
    return trusted_directory(DEP_ROOT) && !file_lstat(path, &st);
}

static void dep_soname(char out[64], const char *name, const char *version) {
    snprintf(out, 64, "%s-%s.so", name, version);
}

static uint64_t dep_u(const unsigned char *b, unsigned n) {
    uint64_t v = 0;
    while (n) v = (v << 8) | b[--n];
    return v;
}

static int dep_range(uint64_t offset, uint64_t amount, uint64_t size) {
    return offset <= size && amount <= size - offset;
}

/* Validate the ELF actually imports exactly the libraries named by signed
 * metadata. Resolve STRTAB only through a bounded file-backed LOAD segment. */
static int dep_binary(const struct package *pkg) {
    const unsigned char *e = pkg->payload;
    size_t z = pkg->size;
    if (z < 64 || memcmp(e, "\177ELF\2\1\1", 7) ||
        dep_u(e+18, 2) != 62 || dep_u(e+16, 2) != 3) return -1;
    uint64_t h = dep_u(e+32, 8), dyn = 0, dynlen = 0;
    unsigned count = (unsigned)dep_u(e+56, 2), interp = 0;
    if (!count || count > 32 || dep_u(e+54, 2) != 56 ||
        !dep_range(h, count * 56, z)) return -1;
    for (unsigned i = 0; i < count; ++i) {
        const unsigned char *p = e+h+i*56;
        uint64_t t = dep_u(p,4), off = dep_u(p+8,8), len = dep_u(p+32,8);
        if (!dep_range(off,len,z)) return -1;
        if (t == 2) {
            if (dynlen || !len || len % 16 || len > 4096) return -1;
            dyn = off; dynlen = len;
        } else if (t == 3) {
            if (++interp != 1 || len != 7 || memcmp(e+off, "/ld.so", 7)) return -1;
        }
    }
    if (!dynlen || interp != (unsigned)(pkg->managed == DEP_APP)) return -1;
    uint64_t strings = 0, strsz = 0, offs[DEP_MAX], soname = UINT64_MAX;
    unsigned needs = 0, ended = 0;
    for (uint64_t i = 0; i < dynlen; i += 16) {
        uint64_t tag = dep_u(e+dyn+i,8), value = dep_u(e+dyn+i+8,8);
        if (!tag) { ended = 1; break; }
        if (tag == 1) {
            if (needs == DEP_MAX) return -1;
            offs[needs++] = value;
        } else if (tag == 5) strings = value;
        else if (tag == 10) strsz = value;
        else if (tag == 14) soname = value;
        else if (tag == 15 || tag == 29) return -1;
    }
    if (!ended || needs != (unsigned)pkg->requires || !strings || !strsz) return -1;
    uint64_t strfile = 0; int mapped = 0;
    for (unsigned i = 0; i < count; ++i) {
        const unsigned char *p = e+h+i*56;
        uint64_t va = dep_u(p+16,8);
        if (dep_u(p,4) != 1 || strings < va ||
            !dep_range(strings-va,strsz,dep_u(p+32,8))) continue;
        strfile = dep_u(p+8,8) + strings-va;
        mapped = 1;
        break;
    }
    if (!mapped || !dep_range(strfile,strsz,z)) return -1;
    unsigned matched = 0;
    char want[64];
    for (unsigned i = 0; i < needs; ++i) {
        unsigned j;
        for (j = 0; j < needs; ++j) {
            dep_soname(want, pkg->need[j].name, pkg->need[j].version);
            size_t n = strlen(want)+1;
            if (!(matched & (1U<<j)) && dep_range(offs[i],n,strsz) &&
                !memcmp(e+strfile+offs[i],want,n)) { matched |= 1U<<j; break; }
        }
        if (j == needs) return -1;
    }
    if (pkg->managed == DEP_LIBRARY) {
        dep_soname(want, pkg->name, pkg->version);
        size_t n = strlen(want)+1;
        if (!dep_range(soname,n,strsz) || memcmp(e+strfile+soname,want,n)) return -1;
    }
    return 0;
}

struct dep_item { struct package pkg; unsigned char *data; int visiting; };
struct dep_graph {
    struct dep_item items[DEP_GRAPH];
    unsigned count;
    const struct pkg_repo_config *cfg;
    const unsigned char *index, *ca, *key;
    size_t index_len, ca_len, key_len;
    uint64_t now;
};

static int dep_resolve(struct dep_graph *g, unsigned parent) {
    struct dep_item *from = &g->items[parent];
    from->visiting = 1;
    for (int k = 0; k < from->pkg.requires; ++k) {
        const struct pkg_requirement *want = &from->pkg.need[k];
        unsigned n;
        for (n = 0; n < g->count; ++n)
            if (!strcmp(want->name, g->items[n].pkg.name)) break;
        if (n < g->count) {
            if (strcmp(want->version,g->items[n].pkg.version)) {
                printf("PKG: dependency version conflict: %s\n",want->name); return 1;
            }
            if (g->items[n].visiting) {
                printf("PKG: dependency cycle: %s\n",want->name); return 1;
            }
            continue;
        }
        if (g->count == DEP_GRAPH) { puts("PKG: dependency graph exceeds limit"); return 1; }
        struct pkg_repo_index e;
        if (pkg_repo_parse_index(g->index,g->index_len,want->name,g->now,&e) || !e.found) {
            printf("PKG: missing dependency: %s\n",want->name); return 1;
        }
        if (strcmp(e.version,want->version)) {
            printf("PKG: dependency version conflict: %s\n",want->name); return 1;
        }
        struct dep_item *item = &g->items[g->count++];
        item->data = malloc(e.size);
        if (!item->data || fetch_archive(g->cfg,e,g->ca,g->ca_len,g->key,g->key_len,item->data,&item->pkg))
            return 1;
        if (item->pkg.managed != DEP_LIBRARY || dep_binary(&item->pkg)) {
            printf("PKG: invalid dependency library: %s\n",want->name); return 1;
        }
        if (dep_resolve(g,n)) return 1;
    }
    from->visiting = 0;
    return 0;
}

static void dep_path(char out[DEP_PATH], const char *app, unsigned gen, const char *leaf) {
    if (gen==PKG_SEL_LEGACY || !gen) { dep_slot(out,app,leaf); return; }
    char dir[10];
    pkg_sel_dir(gen,dir);
    if (leaf) snprintf(out,DEP_PATH,DEP_ROOT "/%s/%s/%s",app,dir,leaf);
    else snprintf(out,DEP_PATH,DEP_ROOT "/%s/%s",app,dir);
}

/* Both current and previous are selected by a single journal record. Legacy
 * flat slots from the predecessor release remain usable and retainable. */
static int dep_select(const char *app, struct pkg_selection *sel) {
    char root[DEP_PATH], path[DEP_PATH];
    dep_slot(root,app,NULL);
    dep_slot(path,app,"switch.log");
    memset(sel,0,sizeof *sel);
    if (!trusted_directory(root)) return -1;
    vfs_stat_t st;
    if (!file_lstat(path,&st)) {
        if (!regular_root_file(path) || st.size>PKG_SEL_BLOCK*PKG_SEL_MAX) return -1;
        unsigned blocks=(unsigned)(st.size/PKG_SEL_BLOCK);
        if (blocks) {
            int fd=open(path,O_RDONLY);
            if (fd<0) return -1;
            char *data=malloc(PKG_SEL_BLOCK);
            if (!data) { close(fd); return -1; }
            int ok=0;
            for (unsigned i=0;i<2 && blocks>i;++i) {
                unsigned n=blocks-i;
                long offset=(long)(n-1)*PKG_SEL_BLOCK;
                int seek=lseek(fd,offset,SEEK_SET)==offset;
                int got=seek ? read(fd,data,PKG_SEL_BLOCK) : -1;
                if (got==PKG_SEL_BLOCK && !pkg_sel_decode(data,n,sel)) { ok=1; break; }
            }
            free(data);
            if (close(fd)) return -1;
            if (ok) return 0;
            if (blocks>1) return -1;
        }
    } else if (errno!=ENOENT) return -1;
    memset(sel,0,sizeof *sel);
    dep_slot(path,app,"ready");
    if (regular_root_file(path)) sel->active=PKG_SEL_LEGACY;
    return 0;
}

#ifdef PKG_DEP_TEST
static int dep_cut;
static void dep_pause(int point);
#endif
static int dep_switch(const char *app, unsigned seq, unsigned active, unsigned previous) {
    if (seq>=PKG_SEL_MAX || (active && seq==PKG_SEL_MAX-1)) {
        puts("PKG: app selection journal full (final record reserved for removal)"); return 1;
    }
    char *record=malloc(PKG_SEL_BLOCK);
    if (!record) return 1;
    pkg_sel_encode(record,(struct pkg_selection){seq+1,active,previous});
    char path[DEP_PATH];
    dep_slot(path,app,"switch.log");
    vfs_stat_t st;
    int exists=file_lstat(path,&st)==0;
    if (exists && !regular_root_file(path)) { free(record); return 1; }
    int fd=open(path,O_WRONLY|(exists?0:O_CREAT|O_EXCL),0600);
    if (fd<0) { free(record); return 1; }
    long at=(long)seq*PKG_SEL_BLOCK;
    int bad=(exists && st.size!=(uint64_t)at && (ftruncate(fd,at) || fsync(fd))) ||
        lseek(fd,at,SEEK_SET)!=at;
#ifdef PKG_DEP_TEST
    if (!bad && dep_cut==3 && !write_all(fd,record,PKG_SEL_BLOCK/2) && !fsync(fd)) dep_pause(3);
#endif
    if (!bad) bad=write_all(fd,record,PKG_SEL_BLOCK) || fsync(fd);
    if (close(fd)) bad=1;
    free(record);
    return bad;
}

/* Read only complete, root-owned manifests. A filename alone never activates an app. */
static int dep_manifest(const char *app, unsigned gen, char buf[DEP_META], struct package *pkg) {
    if (!gen) return 1;
    char slot[DEP_PATH], ready[DEP_PATH];
    dep_path(slot,app,gen,NULL);
    dep_path(ready,app,gen,"ready");
    if (!trusted_directory(slot) || !regular_root_file(ready)) return -1;
    size_t len=read_bounded(ready,(unsigned char *)buf,DEP_META);
    if (!len) return -1;
    const unsigned char *s=(unsigned char *)buf,*end=s+len;
    memset(pkg,0,sizeof *pkg);
    if (field(&s,end,"app=",pkg->name,sizeof pkg->name,0) || strcmp(pkg->name,app) ||
        field(&s,end,"version=",pkg->version,sizeof pkg->version,1)) return -1;
    unsigned count=0;
    while (s!=end) {
        struct pkg_requirement req;
        if (++count>=DEP_GRAPH || field(&s,end,"require=",req.name,sizeof req.name,0) ||
            field(&s,end,"version=",req.version,sizeof req.version,1)) return -1;
    }
    buf[len]=0;
    return count ? 0 : -1;
}

static int dep_mentions(const char *app,unsigned gen,const char *wanted,unsigned *listed) {
    char raw[DEP_META];
    struct package pkg;
    int state=dep_manifest(app,gen,raw,&pkg);
    if (state<0) return -1;
    if (state>0) return 0;
    if (listed) { printf("PKG: installed app %s %s\n",pkg.name,pkg.version); ++*listed; }
    if (wanted) {
        char line[44];
        snprintf(line,sizeof line,"\nrequire=%s\n",wanted);
        for (size_t k=0;raw[k];++k) {
            size_t j=0;
            while (line[j] && raw[k+j] && raw[k+j]==line[j]) ++j;
            if (!line[j]) { printf("PKG: dependency %s is required by %s\n",wanted,app); return 1; }
        }
    }
    return 0;
}

static int dep_lookup(const char *wanted,unsigned *listed) {
    vfs_stat_t st;
    if (file_lstat(DEP_ROOT,&st)) return errno==ENOENT ? 0 : -1;
    if (!trusted_directory(DEP_ROOT)) return -1;
    int fd=open(DEP_ROOT,O_RDONLY),result=-1;
    if (fd<0) return -1;
    for (unsigned i=0;i<256;++i) {
        char name[OP_DIR_NAME_CAP];
        int n=dir_name_at(fd,i,name);
        if (n<=0) { result=n; break; }
        if (!strcmp(name,".") || !strcmp(name,"..")) continue;
        if (!package_name(name)) break;
        struct pkg_selection sel;
        if (dep_select(name,&sel)) break;
        int noted=dep_mentions(name,sel.active,wanted,listed);
        if (!noted && wanted) noted=dep_mentions(name,sel.previous,wanted,NULL);
        if (noted) { result=noted; break; }
    }
    if (close(fd)) return -1;
    return result;
}
static int dep_list(unsigned *count) { return dep_lookup(NULL,count); }

static int dep_generated(const char *s,unsigned *gen) {
    return strlen(s)==9 && s[0]=='g' && !pkg_sel_unhex(s+1,gen) &&
        *gen && *gen<=PKG_SEL_MAX;
}

static int dep_leaf(const char *name) {
    if (!strcmp(name,"app.elf") || !strcmp(name,"manifest") || !strcmp(name,"ready")) return 1;
    size_t n=strlen(name);
    if (n<5 || n>60 || strcmp(name+n-3,".so") || name[0]=='.') return 0;
    for (size_t k=0;k<n;++k) {
        char c=name[k];
        if (!((c>='0' && c<='9') || (c>='a' && c<='z') || c=='.' || c=='-')) return 0;
    }
    return 1;
}

static int dep_clean(const char *app,unsigned gen) {
    char slot[DEP_PATH],path[DEP_PATH],leaf[DEP_GRAPH+2][64];
    dep_path(slot,app,gen,NULL);
    if (!trusted_directory(slot)) return 1;
    int fd=open(slot,O_RDONLY),done=0;
    if (fd<0) return 1;
    unsigned count=0;
    for (unsigned i=0;i<32;++i) {
        char name[OP_DIR_NAME_CAP]; unsigned recorded;
        int n=dir_name_at(fd,i,name);
        if (n<=0) { done=n==0; break; }
        if (!strcmp(name,".") || !strcmp(name,"..")) continue;
        if (gen==PKG_SEL_LEGACY &&
            (!strcmp(name,"switch.log") || dep_generated(name,&recorded))) continue;
        if (!dep_leaf(name) || count==DEP_GRAPH+2) break;
        dep_path(path,app,gen,name);
        if (!regular_root_file(path)) break;
        strcpy(leaf[count++],name);
    }
    if (close(fd) || !done) return 1;
    for (unsigned i=0;i<count;++i) {
        dep_path(path,app,gen,leaf[i]);
        if (unlink(path)) return 1;
    }
    if (gen!=PKG_SEL_LEGACY && rmdir(slot)) return 1;
    sync();
    return 0;
}

/* Preserve both referenced generations. Never recycle a live generation's
 * pathname. An interrupted attempt can have left an unreferenced directory. */
static int dep_gc(const char *app,struct pkg_selection sel) {
    char root[DEP_PATH];
    dep_slot(root,app,NULL);
    int fd=open(root,O_RDONLY);
    if (fd<0) return 1;
    unsigned doomed[8],count=0;
    int done=0;
    for (unsigned i=0;i<32;++i) {
        char name[OP_DIR_NAME_CAP]; unsigned gen;
        int n=dir_name_at(fd,i,name);
        if (n<=0) { done=n==0; break; }
        if (!dep_generated(name,&gen) || gen==sel.active || gen==sel.previous) continue;
        if (count==sizeof doomed/sizeof doomed[0]) break;
        doomed[count++]=gen;
    }
    if (close(fd) || !done) return 1;
    for (unsigned i=0;i<count;++i)
        if (dep_clean(app,doomed[i])) return 1;
    if (sel.active!=PKG_SEL_LEGACY && sel.previous!=PKG_SEL_LEGACY &&
        dep_clean(app,PKG_SEL_LEGACY)) return 1;
    return 0;
}

static int dep_query(const char *name,int remove) {
    if (!package_name(name) || !package_dir() || (remove && geteuid())) return -1;
    vfs_stat_t st;
    if (file_lstat(DEP_ROOT,&st) && errno==ENOENT) return -1;
    if (!trusted_directory(DEP_ROOT)) { puts("PKG: unsafe dependency directory"); return 1; }
    int lock=-1,result=1;
    if (remove) {
        lock=open(REPO_LOCK,O_WRONLY|O_CREAT|O_EXCL,0600);
        if (lock<0) { puts("PKG: dependency operation busy"); return 1; }
    }
    if (!dep_reserved(name)) {
        int used=dep_lookup(name,NULL);
        if (used<0) puts("PKG: dependency index is incomplete");
        result=used ? 1 : -1;
    } else {
        char raw[DEP_META];
        struct package pkg;
        struct pkg_selection sel;
        if (!dep_select(name,&sel)) {
            if (!remove && !dep_manifest(name,sel.active,raw,&pkg)) {
                printf("PKG: installed app %s %s\n",pkg.name,pkg.version); result=0;
            } else if (remove) {
                if ((!sel.active || !dep_switch(name,sel.seq,0,0)) &&
                    !dep_gc(name,(struct pkg_selection){0,0,0})) {
                    /* No generation is left. Remove the tombstone only now,
                     * so loss of a partially cleaned slot cannot revive it. */
                    char log[DEP_PATH],root[DEP_PATH];
                    dep_slot(log,name,"switch.log");
                    dep_slot(root,name,NULL);
                    if ((!unlink(log) || errno==ENOENT) && !rmdir(root)) {
                        sync();
                        printf("PKG: removed app %s\n",name); result=0;
                    }
                }
            }
        }
        if (result) puts("PKG: app unavailable or cleanup needs inspection");
    }
    if (lock>=0) { int err=close(lock); if (unlink(REPO_LOCK)||err) return 1; }
    return result;
}

static int dep_rollback(const char *name) {
    if (geteuid() || !package_name(name) || !package_dir() || !dep_reserved(name)) {
        puts("PKG: no installed dependency app to roll back"); return 1;
    }
    int fd=open(REPO_LOCK,O_WRONLY|O_CREAT|O_EXCL,0600);
    if (fd<0) { puts("PKG: dependency operation busy"); return 1; }
    struct pkg_selection sel;
    struct package previous,current;
    char raw[DEP_META];
    int failed=dep_select(name,&sel) || !sel.previous ||
        dep_manifest(name,sel.previous,raw,&previous) ||
        dep_manifest(name,sel.active,raw,&current) ||
        dep_switch(name,sel.seq,sel.previous,sel.active);
    int closed=close(fd),unlinked=unlink(REPO_LOCK);
    if (failed || closed || unlinked) { puts("PKG: rollback unavailable or switch not confirmed"); return 1; }
    printf("PKG: rolled back app %s to %s\n",name,previous.version);
    return 0;
}

static int dep_write(const char *path,const void *data,size_t n,unsigned mode) {
    int fd=open(path,O_WRONLY|O_CREAT|O_EXCL,0600);
    if (fd<0) return 1;
    int bad=write_all(fd,data,n) || chmod(path,mode) || fsync(fd);
    return close(fd) || bad;
}

static int dep_version(const char *s,unsigned v[4]) {
    for (unsigned i=0;i<4;++i) v[i]=0;
    for (unsigned i=0;i<4;++i) {
        if (*s<'0' || *s>'9' || (*s=='0' && s[1]>='0' && s[1]<='9')) return 0;
        do { v[i]=10*v[i]+(unsigned)(*s++-'0'); if (v[i]>999999) return 0; }
        while (*s>='0' && *s<='9');
        if (!*s) return 1;
        if (*s++!='.') return 0;
    }
    return 0;
}

static int dep_newer(const char *a,const char *b) {
    unsigned x[4],y[4];
    if (!dep_version(a,x) || !dep_version(b,y)) return 0;
    for (unsigned i=0;i<4;++i) if (x[i]!=y[i]) return x[i]>y[i];
    return 0;
}

#ifdef PKG_DEP_TEST
static void dep_pause(int point) {
    if (point!=dep_cut) return;
    printf("PKG DEP CUT %d\n",point);
    for (;;) sleep(1);
}
#endif

static int dep_publish(struct dep_graph *g,int update) {
    const struct package *app=&g->items[0].pkg;
    const char *name=app->name;
    char slot[DEP_PATH],path[DEP_PATH],ready[DEP_PATH];
    struct paths legacy;
    vfs_stat_t st;
    paths_for(name,&legacy);
    if (!file_lstat(legacy.payload,&st) || !file_lstat(legacy.receipt,&st)) {
        puts("PKG: app name already installed as a standalone package"); return 1;
    }
    if (!trusted_directory(DEP_ROOT)) {
        if (__syscall1(SYS_MKDIR,(long)DEP_ROOT) || chmod(DEP_ROOT,0755) ||
            !trusted_directory(DEP_ROOT)) return 1;
    }
    dep_slot(slot,name,NULL);
    if (file_lstat(slot,&st) && (__syscall1(SYS_MKDIR,(long)slot) || chmod(slot,0755))) return 1;
    struct pkg_selection sel;
    if (dep_select(name,&sel) || sel.seq>=PKG_SEL_MAX-1) {
        puts("PKG: app selection journal unavailable or full"); return 1;
    }
    if (!!sel.active!=!!update) {
        puts(update?"PKG: no managed app installed":"PKG: app already installed; use upgrade"); return 1;
    }
    if (update) {
        char raw[DEP_META];
        struct package current,previous;
        if (dep_manifest(name,sel.active,raw,&current) || !dep_newer(app->version,current.version) ||
            (sel.previous && (dep_manifest(name,sel.previous,raw,&previous) ||
                              !dep_newer(app->version,previous.version)))) {
            puts("PKG: upgrade must be a newer numeric version than both retained versions"); return 1;
        }
    }
    if (dep_gc(name,sel)) { puts("PKG: inactive app staging needs inspection"); return 1; }
    unsigned gen=sel.seq+1;
    dep_path(slot,name,gen,NULL);
    if (__syscall1(SYS_MKDIR,(long)slot) || chmod(slot,0755) || !trusted_directory(slot)) return 1;
    char manifest[DEP_META];
    int n=snprintf(manifest,sizeof manifest,"app=%s\nversion=%s\n",name,app->version);
    if (n<0 || (size_t)n>=sizeof manifest) goto fail;
    size_t used=(size_t)n;
    for (unsigned i=1;i<g->count;++i) {
        const struct package *p=&g->items[i].pkg;
        char leaf[64];
        dep_soname(leaf,p->name,p->version);
        dep_path(path,name,gen,leaf);
        if (dep_write(path,p->payload,p->size,0644)) goto fail;
        n=snprintf(manifest+used,sizeof manifest-used,"require=%s\nversion=%s\n",p->name,p->version);
        if (n<0 || (size_t)n>=sizeof manifest-used) goto fail;
        used+=(size_t)n;
    }
    dep_path(path,name,gen,"app.elf");
    if (dep_write(path,app->payload,app->size,0755)) goto fail;
    dep_path(ready,name,gen,"ready");
    if (dep_write(ready,manifest,used,0644)) goto fail;
    sync();
#ifdef PKG_DEP_TEST
    dep_pause(1);
#endif
    if (dep_switch(name,sel.seq,gen,sel.active)) {
        /* The write may have committed despite a late I/O error. Never delete
         * the new slot here: readers recover the last valid full record. */
        puts("PKG: app switch not confirmed; inspect active version before retry"); return 1;
    }
#ifdef PKG_DEP_TEST
    dep_pause(2);
#endif
    printf("PKG: %s app %s %s with %u verified libraries\n",update?"upgraded":"installed",name,app->version,g->count-1);
    if (sel.previous && dep_clean(name,sel.previous)) puts("PKG: inactive old generation awaits cleanup");
    return 0;
fail:
    if (dep_clean(name,gen)) puts("PKG: inactive app staging needs inspection");
    puts("PKG: dependency transaction not published");
    return 1;
}

static int dep_install(const struct pkg_repo_config *cfg,const unsigned char *index,
                       size_t index_len,uint64_t now,struct pkg_repo_index entry,
                       const struct package *app,const unsigned char *ca,size_t ca_len,
                       const unsigned char *key,size_t key_len,int update) {
    if (app->managed!=DEP_APP || dep_binary(app)) {
        puts("PKG: invalid dependency app or undeclared ELF library"); return 1;
    }
    struct dep_graph *g=calloc(1,sizeof *g);
    if (!g) return 1;
    g->items[0].pkg=*app;
    g->count=1; g->cfg=cfg; g->index=index; g->index_len=index_len;
    g->now=now; g->ca=ca; g->ca_len=ca_len; g->key=key; g->key_len=key_len;
    int failed=dep_resolve(g,0);
    if (!failed) {
        if (repo_clock(&now) || now >= entry.expires) {
            puts("PKG: repository index expired during dependency resolution"); failed=1;
        } else failed=dep_publish(g,update);
    }
    for (unsigned i=1;i<g->count;++i) free(g->items[i].data);
    free(g);
    return failed;
}
