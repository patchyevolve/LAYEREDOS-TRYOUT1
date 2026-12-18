/* Signed system path generations. Include only in the maintained-crypto pkg. */
#include <pkg_system_store.h>

#define SYS_FILES 32
#define SYS_MANIFEST_MAX (SYS_FILES * (33 + 25 + 65 + PKG_PATH_CAP + 4) + 1)
#define SYS_GENERATIONS_PER_BOOT 24
struct system_row { char pkg[33], ver[25], hash[65], dest[PKG_PATH_CAP]; };
static struct system_row sys_old[SYS_FILES], sys_new[SYS_FILES];
static char sys_manifest[SYS_MANIFEST_MAX];
static unsigned char sys_payload[ARCHIVE_MAX + 1];
static struct pkg_selection sys_banks[2];

static int sys_join(char out[PKG_SYS_PATH], unsigned gen, const char* suffix) {
    char base[sizeof PKG_SYS_ROOT + 10];
    pkg_sys_generation(gen, base);
    int n = snprintf(out, PKG_SYS_PATH, "%s%s", base, suffix);
    return n < 0 || (unsigned)n >= PKG_SYS_PATH ? -1 : 0;
}

static int sys_store_file(const char* path, const void* data, size_t len, unsigned mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return -1;
    int bad = write_all(fd, data, len) || chmod(path, mode) || fsync(fd);
    return close(fd) || bad ? -1 : 0;
}

static int sys_dir(const char* path) {
    if (trusted_directory(path)) return 0;
    vfs_stat_t st;
    if (!file_lstat(path, &st) || errno != ENOENT || mkdir(path)) return -1;
    return trusted_directory(path) ? 0 : -1;
}

static int sys_read_legacy(struct pkg_selection* sel) {
    *sel = (struct pkg_selection){0};
    if (!trusted_directory("/var") || !trusted_directory("/var/pkg") ||
        !trusted_directory(PKG_SYS_ROOT)) return -1;
    vfs_stat_t st;
    if (file_lstat(PKG_SYS_SWITCH, &st)) return errno == ENOENT ? 0 : -1;
    if (!regular_root_file(PKG_SYS_SWITCH) || st.size > PKG_SEL_MAX * PKG_SEL_BLOCK) return -1;
    int fd = open(PKG_SYS_SWITCH, O_RDONLY);
    if (fd < 0) return -1;
    unsigned blocks = (unsigned)(st.size / PKG_SEL_BLOCK);
    int result = blocks <= 1 ? 0 : -1;
    for (unsigned skip = 0; skip < 2 && skip < blocks; skip++) {
        unsigned seq = blocks - skip;
        long offset = (long)(seq - 1) * PKG_SEL_BLOCK;
        struct pkg_selection rec;
        if (lseek(fd, offset, SEEK_SET) == offset &&
            read(fd, sys_payload, PKG_SEL_BLOCK) == PKG_SEL_BLOCK &&
            !pkg_sel_decode((char*)sys_payload, seq, &rec) &&
            rec.active != PKG_SEL_LEGACY && rec.previous != PKG_SEL_LEGACY) {
            *sel = rec;
            result = 0;
            break;
        }
    }
    return close(fd) ? -1 : result;
}

static int sys_read_selection(struct pkg_selection* sel) {
    *sel = (struct pkg_selection){0};
    sys_banks[0] = sys_banks[1] = *sel;
    if (!trusted_directory("/var") || !trusted_directory("/var/pkg") ||
        !trusted_directory(PKG_SYS_ROOT)) return -1;
    for (unsigned parity = 0; parity < 2; ++parity) {
        const char* path = pkg_sys_slot(parity);
        vfs_stat_t st;
        if (!regular_root_file(path) || file_lstat(path, &st) || st.size != PKG_SEL_BLOCK)
            continue;
        int fd=open(path,O_RDONLY);
        if (fd<0) continue;
        struct pkg_selection state;
        int bad=read(fd,sys_payload,PKG_SEL_BLOCK)!=PKG_SEL_BLOCK ||
                pkg_sys_decode((char*)sys_payload,parity,&state);
        if (close(fd) || bad) continue;
        sys_banks[parity]=state;
        if (state.seq>sel->seq) *sel=state;
    }
    if (!sel->seq) {
        int result=sys_read_legacy(sel);
        if (!result) sys_banks[sel->seq & 1U]=*sel;
        return result;
    }
    return 0;
}

#ifdef PKG_DEP_TEST
static int system_cut;
#endif
static int sys_publish(struct pkg_selection old, unsigned active) {
    if (old.seq >= 0xfffffffeU) return -1;
    unsigned seq=old.seq+1;
    const char* path=pkg_sys_slot(seq);
    vfs_stat_t st;
    int exists=!file_lstat(path,&st);
    if ((!exists && errno!=ENOENT) || (exists &&
        (!regular_root_file(path) || st.size>PKG_SEL_BLOCK))) return -1;
    int fd=open(path,O_WRONLY|(exists?0:O_CREAT|O_EXCL),0600);
    if (fd<0) return -1;
    int bad=lseek(fd,0,SEEK_SET)!=0;
    pkg_sys_encode((char*)sys_payload,(struct pkg_selection){seq,active,old.active});
#ifdef PKG_DEP_TEST
    if (!bad && system_cut == 2 && !write_all(fd, sys_payload, PKG_SEL_BLOCK / 2) && !fsync(fd)) {
        puts("SYSTEM-PKG CUT 2");
        for (;;) { const struct timespec t={0,250000000}; nanosleep(&t,NULL); }
    }
#endif
    if (!bad) bad = write_all(fd, sys_payload, PKG_SEL_BLOCK) || fsync(fd);
    return close(fd) || bad ? -1 : 0;
}

static int sys_marker(unsigned gen,const char* leaf,const char* token) {
    char path[PKG_SYS_PATH];
    unsigned char blob[64];
    size_t len=strlen(token);
    if (len>=sizeof blob || sys_join(path,gen,leaf) || !regular_root_file(path)) return 0;
    return read_bounded(path,blob,len+1)==len && !memcmp(blob,token,len);
}

#define SYS_OWNED_MAGIC "OPERtur system path workspace 1\n"
static int sys_generation_ready(unsigned gen) {
    char path[PKG_SYS_PATH];
    sys_join(path,gen,"");
    if (!trusted_directory(path) || !sys_marker(gen,"/ready",PKG_SYS_COMPLETE)) return 0;
    sys_join(path,gen,"/tree");
    return trusted_directory(path);
}

static int sys_take_field(char** p, const char* end, char* out, size_t cap, char sep) {
    char* s = *p;
    unsigned n = 0;
    while (s < end && *s != sep) {
        if ((unsigned char)*s < 33 || (unsigned char)*s > 126 || n + 1 >= cap)
            return -1;
        out[n++] = *s++;
    }
    if (!n || s == end) return -1;
    out[n] = 0;
    *p = s + 1;
    return 0;
}

static int sys_manifest_read(unsigned gen, struct system_row rows[SYS_FILES]) {
    char path[PKG_SYS_PATH];
    sys_join(path, gen, "/manifest");
    /* Generation zero is an explicitly empty view. */
    if (!sys_generation_ready(gen) || !regular_root_file(path)) return -1;
    size_t n = read_bounded(path, (unsigned char*)sys_manifest, sizeof sys_manifest);
    if (!n || sys_manifest[0] != '\n') return -1;
    unsigned count = 0;
    char* p = sys_manifest + 1;
    char* end = sys_manifest + n;
    while (p < end) {
        if (count == SYS_FILES) return -1;
        struct system_row* r = &rows[count];
        unsigned char hash[32];
        if (sys_take_field(&p, end, r->pkg, sizeof r->pkg, ' ') || !package_name(r->pkg) ||
            sys_take_field(&p, end, r->ver, sizeof r->ver, ' ') ||
            sys_take_field(&p, end, r->hash, sizeof r->hash, ' ') || parse_sha256(r->hash, hash) ||
            sys_take_field(&p, end, r->dest, sizeof r->dest, '\n') ||
            !pkg_path_destination((const unsigned char*)r->dest, strlen(r->dest))) return -1;
        for (unsigned i = 0; i < count; i++)
            if (pkg_path_conflict(rows[i].dest, r->dest) ||
                (!strcmp(rows[i].pkg, r->pkg) && strcmp(rows[i].ver, r->ver))) return -1;
        count++;
    }
    return (int)count;
}

static int sys_tree_path(char out[PKG_SYS_PATH], unsigned gen, const char* dest, int create) {
    char suffix[PKG_PATH_CAP + 6];
    int ret = snprintf(suffix, sizeof suffix, "/tree%s", dest + 4);
    if (ret < 0 || (unsigned)ret >= sizeof suffix || sys_join(out, gen, suffix)) return -1;
    size_t level = strlen(PKG_SYS_ROOT) + 10;
    for (char* p = out + level; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        int bad = create ? sys_dir(out) : !trusted_directory(out);
        *p = '/';
        if (bad) return -1;
    }
    return 0;
}

static int sys_sync_directory(const char* path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int bad = fsync(fd);
    return close(fd) || bad ? -1 : 0;
}

static int sys_start_generation(unsigned gen) {
    char path[PKG_SYS_PATH];
    sys_join(path, gen, "");
    if (mkdir(path) || !trusted_directory(path)) return -1;
    sys_join(path,gen,"/owned");
    if (sys_store_file(path,SYS_OWNED_MAGIC,sizeof SYS_OWNED_MAGIC-1,0444)) return -1;
    sys_join(path, gen, "/tree");
    return sys_dir(path);
}

static int sys_finish_generation(unsigned gen, const struct system_row rows[SYS_FILES], unsigned count) {
    size_t used = 1;
    sys_manifest[0] = '\n';
    for (unsigned i = 0; i < count; ++i) {
        const struct system_row* r = &rows[i];
        int n = snprintf(sys_manifest + used, sizeof sys_manifest - used, "%s %s %s %s\n",
                         r->pkg, r->ver, r->hash, r->dest);
        if (n <= 0 || (unsigned)n >= sizeof sys_manifest - used) return -1;
        used += (unsigned)n;
    }
    char path[PKG_SYS_PATH];
    sys_join(path, gen, "/manifest");
    if (sys_store_file(path, sys_manifest, used, 0444) || sys_sync_directory(PKG_SYS_ROOT))
        return -1;
    sys_join(path, gen, "/ready");
    if (sys_store_file(path, PKG_SYS_COMPLETE, sizeof PKG_SYS_COMPLETE - 1, 0444))
        return -1;
    return sys_sync_directory(PKG_SYS_ROOT);
}

/* Reclaim only unpublished candidates. Previously visible generations can
 * still have open files, so never unlink them while the system is running. */
static int sys_reclaim(const char* path, unsigned depth, unsigned* remaining, const char* marker) {
    if (!*remaining || depth > 10) return -1;
    --*remaining;
    if (regular_root_file(path)) return unlink(path);
    if (!trusted_directory(path)) return -1;
    for (;;) {
        int fd = open(path, O_RDONLY);
        if (fd < 0) return -1;
        char leaf[OP_DIR_NAME_CAP];
        int n = dir_name_at(fd, 0, leaf);
        if (!depth && marker && n>0 && !strcmp(leaf,marker)) {
            n=dir_name_at(fd,1,leaf);
            if (!n) { strcpy(leaf,marker); n=1; }
        }
        if (close(fd) || n < 0) return -1;
        if (!n) break;
        if (!pkg_path_component((unsigned char*)leaf, strlen(leaf))) return -1;
        char child[PKG_SYS_PATH];
        n = snprintf(child, sizeof child, "%s/%s", path, leaf);
        if (n < 0 || (unsigned)n >= sizeof child || sys_reclaim(child, depth + 1, remaining, NULL))
            return -1;
    }
    return rmdir(path);
}

static const char* sys_owned_generation(unsigned gen) {
    if (sys_marker(gen,"/owned",SYS_OWNED_MAGIC)) return "owned";
    if (sys_marker(gen,"/ready",PKG_SYS_COMPLETE)) return "ready";
    return NULL;
}

/* No effect on either recoverable bank or any tree that userspace may
 * have opened in this boot. The kernel supplies the verified cold fence. */
static int sys_collect(void) {
    for (unsigned pass=0;pass<64;pass++) {
        int fd=open(PKG_SYS_ROOT,O_RDONLY);
        if (fd<0) return -1;
        unsigned candidate=0;
        for (unsigned i=0;i<256;i++) {
            char leaf[OP_DIR_NAME_CAP];
            int n=dir_name_at(fd,i,leaf);
            if (n<0) { close(fd); return -1; }
            if (!n) break;
            unsigned gen;
            if (strlen(leaf)!=9 || leaf[0]!='g' || pkg_sel_unhex(leaf+1,&gen) || !gen)
                continue;
            if (gen==sys_banks[0].active || gen==sys_banks[0].previous ||
                gen==sys_banks[1].active || gen==sys_banks[1].previous) continue;
            if (__syscall2(SYS_PKG_WRITER,PKG_WRITER_CAN_PRUNE,gen)==1 &&
                sys_owned_generation(gen)) {
                candidate=gen;
                break;
            }
        }
        if (close(fd)) return -1;
        if (!candidate) return 0;
        char path[PKG_SYS_PATH];
        unsigned budget=SYS_FILES*6+12;
        sys_join(path,candidate,"");
        if (sys_reclaim(path,0,&budget,sys_owned_generation(candidate))) return -1;
    }
    return 0;
}

static int sys_clear_unpublished(unsigned gen) {
    char path[PKG_SYS_PATH];
    vfs_stat_t st;
    sys_join(path, gen, "");
    if (file_lstat(path, &st)) return errno == ENOENT ? 0 : -1;
    /* A record can be corrupted during a boot after applications already
     * resolved it. Do not recycle such a tree merely because we fell back. */
    if (gen && __syscall2(SYS_PKG_WRITER,PKG_WRITER_CAN_REUSE,gen)!=1) return -1;
    unsigned budget = SYS_FILES * 6 + 12;
    const char* marker=sys_owned_generation(gen);
    if (!marker) return trusted_directory(path)?rmdir(path):-1;
    return sys_reclaim(path,0,&budget,marker);
}

static int sys_layout(void);

static int sys_bootstrap(void) {
    vfs_stat_t st;
    int existing = !file_lstat("/usr", &st);
    if (!existing && errno != ENOENT) return -1;
    if (existing) {
        char at[sizeof PKG_SYS_ACTIVE];
        int n = readlink("/usr", at, sizeof at);
        if (st.uid || !(st.flags & OP_FILE_SYMLINK) || n != sizeof at - 1 ||
            memcmp(at, PKG_SYS_ACTIVE, sizeof at - 1)) return -1;
    }
    if (!trusted_directory("/") || !trusted_directory(PKG_SYS_VIEW) ||
        sys_dir("/var") || sys_dir("/var/pkg") || sys_dir(PKG_SYS_ROOT) || sys_layout()) return -1;
    if (!sys_generation_ready(0)) {
        if (existing || sys_clear_unpublished(0) || sys_start_generation(0) ||
            sys_finish_generation(0, NULL, 0)) return -1;
    }
    if (!existing && (symlink(PKG_SYS_ACTIVE, "/usr") || sys_sync_directory("/")))
        return -1;
    return 0;
}

static int sys_layout(void) {
    static const char mark[]="OPERtur package store 1\n";
    static const char path[]=PKG_SYS_ROOT "/layout";
    vfs_stat_t st;
    if (!file_lstat(path, &st))
        return regular_root_file(path) &&
            read_bounded(path,sys_payload,sizeof mark) == sizeof mark - 1 &&
            !memcmp(mark,sys_payload,sizeof mark - 1) ? 0 : -1;
    if (errno != ENOENT) return -1;
    int fd = open(PKG_SYS_ROOT,O_RDONLY);
    if (fd < 0) return -1;
    char name[OP_DIR_NAME_CAP];
    int n = dir_name_at(fd,0,name);
    if (close(fd) || n != 0) return -1;
    return sys_store_file(path,mark,sizeof mark - 1,0444);
}

static int sys_store_member(unsigned target, const struct system_row* row,
                            const void* bytes, size_t length) {
    char path[PKG_SYS_PATH];
    if (sys_tree_path(path,target,row->dest,1) ||
        sys_store_file(path,bytes,length,!strncmp(row->dest,"/usr/bin/",9)?0555:0444))
        return -1;
    char check[65];
    size_t n = read_bounded(path,sys_payload,sizeof sys_payload);
    if (n != length) return -1;
    digest_text(sys_payload,n,check);
    return strcmp(check,row->hash) ? -1 : 0;
}

static int sys_copy_member(unsigned src,unsigned target,const struct system_row* row) {
    char path[PKG_SYS_PATH], check[65];
    if (sys_tree_path(path,src,row->dest,0) || !regular_root_file(path)) return -1;
    size_t len = read_bounded(path,sys_payload,sizeof sys_payload);
    if (!len) return -1;
    digest_text(sys_payload,len,check);
    if (strcmp(check,row->hash)) return -1;
    return sys_store_member(target,row,sys_payload,len);
}

static int sys_lock(unsigned op) {
    return (int)__syscall1(SYS_PKG_WRITER,op);
}

static int sys_install_locked(const struct package* pkg, const char* name, int update) {
    struct pkg_selection sel;
    if (sys_bootstrap() || sys_read_selection(&sel) || sel.seq >= 0xfffffffeU) {
        puts("PKG: system path store unavailable, occupied, or full");
        return 1;
    }
    long cold=__syscall2(SYS_PKG_WRITER,PKG_WRITER_BOOT_SEQ,0);
    if (cold<0 || sel.seq<(unsigned)cold || sel.seq-(unsigned)cold>=SYS_GENERATIONS_PER_BOOT) {
        puts("PKG: system generation budget reached; cold boot before staging more packages");
        return 1;
    }
    unsigned candidate = sel.seq + 1;
    int count = sys_manifest_read(sel.active,sys_old);
    if (count < 0) { puts("PKG: system ownership manifest invalid"); return 1; }
    if (pkg) {
        unsigned parts[4];
        if (!dep_version(pkg->version,parts)) {
            puts("PKG: system package needs a numeric version");
            return 1;
        }
        for (int i=0;update && i<count;i++)
            if (!strcmp(sys_old[i].pkg,name) && !dep_newer(pkg->version,sys_old[i].ver)) {
                puts("PKG: system upgrade must be newer than the active version");
                return 1;
            }
        if (update && sel.previous) {
            int previous=sys_manifest_read(sel.previous,sys_new);
            if (previous<0) return 1;
            for (int i=0;i<previous;i++)
                if (!strcmp(sys_new[i].pkg,name) && !dep_newer(pkg->version,sys_new[i].ver)) {
                    puts("PKG: system upgrade must be newer than the previous version");
                    return 1;
                }
        }
    }
    unsigned found=0, retained=0, total=0;
    for (int i=0; i<count; i++) {
        if (!strcmp(sys_old[i].pkg,name)) found++;
        else sys_new[retained++]=sys_old[i];
    }
    total=retained;
    if ((!found && (update || !pkg)) || (found && pkg && !update)) {
        puts(found ? "PKG: system package already installed" : "PKG: system package not installed");
        return 1;
    }
    static struct pkg_path_entry plan[PKG_PATH_FILES];
    if (pkg) {
        int rows=pkg_path_metadata(pkg->path_plan,pkg->path_plan+pkg->path_plan_len,plan);
        if (rows<=0 || total+(unsigned)rows>SYS_FILES) return 1;
        for (int i=0;i<rows;i++) {
            for (unsigned j=0;j<total;j++) {
                if (pkg_path_conflict(plan[i].dest,sys_new[j].dest)) {
                    printf("PKG: destination %s owned by %s\n",plan[i].dest,sys_new[j].pkg);
                    return 1;
                }
            }
            unsigned f;
            for (f=0;f<(unsigned)pkg->count;f++) if (!strcmp(pkg->files[f].name,plan[i].source)) break;
            if (f==(unsigned)pkg->count) return 1;
            struct system_row* r=&sys_new[total++];
            strcpy(r->pkg,name); strcpy(r->ver,pkg->version); strcpy(r->dest,plan[i].dest);
            digest_text(pkg->files[f].data,pkg->files[f].size,r->hash);
        }
    }
    if (sys_collect() || sys_clear_unpublished(candidate) || sys_start_generation(candidate)) {
        puts("PKG: could not prepare a clean candidate; current view unchanged");
        return 1;
    }
    for (unsigned i=0;i<retained;i++)
        if (sys_copy_member(sel.active,candidate,&sys_new[i])) {
            printf("PKG: could not preserve %s; current view unchanged\n",sys_new[i].dest);
            return 1;
        }
    if (pkg) for (unsigned i=retained; i<total; i++) {
        int j=(int)(i-retained), f=0;
        for (;f<pkg->count;f++) if (!strcmp(pkg->files[f].name,plan[j].source)) break;
        if (f==pkg->count || sys_store_member(candidate,&sys_new[i],pkg->files[f].data,pkg->files[f].size)) {
            printf("PKG: could not stage %s; current view unchanged\n",sys_new[i].dest);
            return 1;
        }
    }
    if (sys_finish_generation(candidate,sys_new,total)) {
        puts("PKG: could not sync candidate; current view unchanged");
        return 1;
    }
#ifdef PKG_DEP_TEST
    if (system_cut==1) {
        puts("SYSTEM-PKG CUT 1");
        for (;;) { const struct timespec t={0,250000000}; nanosleep(&t,NULL); }
    }
#endif
    if (sys_publish(sel,candidate)) {
        puts("PKG: publication unconfirmed; inspect the selected generation before retry");
        return 1;
    }
#ifdef PKG_DEP_TEST
    if (system_cut==3) {
        puts("SYSTEM-PKG CUT 3");
        for (;;) { const struct timespec t={0,250000000}; nanosleep(&t,NULL); }
    }
#endif
    printf("PKG: %s system package %s (generation %u)\n",
           !pkg?"removed":(update?"upgraded":"installed"),name,candidate);
    return 0;
}

static int sys_install(const struct package* pkg, const char* name, int update) {
    if (geteuid() || !package_name(name) || sys_lock(PKG_WRITER_ACQUIRE)) return 1;
    int result=sys_install_locked(pkg,name,update);
    if (sys_lock(PKG_WRITER_RELEASE)) return 1;
    return result;
}

static int sys_lookup(const char* name, int action) {
    vfs_stat_t st;
    if (file_lstat(PKG_SYS_ROOT "/layout",&st)) return errno==ENOENT?-1:1;
    if (action && sys_lock(PKG_WRITER_ACQUIRE)) return 1;
    struct pkg_selection sel;
    int result=1;
    if (sys_layout() || sys_read_selection(&sel)) goto out;
    int n=sys_manifest_read(sel.active,sys_old);
    if (n<0) goto out;
    if (!action && !name) {
        for (int i=0;i<n;i++) {
            int seen=0;
            for (int j=0;j<i;j++) if (!strcmp(sys_old[i].pkg,sys_old[j].pkg)) seen=1;
            if (!seen) printf("PKG: system package %s %s\n",sys_old[i].pkg,sys_old[i].ver);
        }
        result=0;
        goto out;
    }
    int present=0;
    for (int i=0;i<n;i++) if (!strcmp(sys_old[i].pkg,name)) present=1;
    if (action==2) {
        if (!sel.seq || (!sel.previous && !present)) { result=-1; goto out; }
        int previous=sys_manifest_read(sel.previous,sys_new);
        if (previous<0) goto out;
        int change=0;
        for (int side=0;side<2;side++) {
            struct system_row* left=side?sys_new:sys_old;
            struct system_row* right=side?sys_old:sys_new;
            for (int i=0;i<(side?previous:n);i++) {
                int same=0;
                for (int j=0;j<(side?n:previous);j++)
                    if (!strcmp(left[i].pkg,right[j].pkg) && !strcmp(left[i].ver,right[j].ver) &&
                        !strcmp(left[i].dest,right[j].dest) && !strcmp(left[i].hash,right[j].hash)) same=1;
                if (!same && strcmp(left[i].pkg,name)) { result=present?1:-1; goto out; }
                if (!same) change=1;
            }
        }
        if (!change) { result=present?1:-1; goto out; }
        if (!sel.previous) {
            /* Keep the empty tree at g0, but no redo for the first installation. */
            sel.active=0;
        }
        result=sys_publish(sel,sel.previous)?1:0;
        if (!result) printf("PKG: rolled back system package %s\n",name);
    } else if (!present) result=-1;
    else if (action==1) result=sys_install_locked(NULL,name,0);
    else {
        for (int i=0;i<n;i++) if (!strcmp(sys_old[i].pkg,name))
            printf("PKG: %s %s %s %s\n",name,sys_old[i].ver,sys_old[i].hash,sys_old[i].dest);
        result=0;
    }
out:
    if (action && sys_lock(PKG_WRITER_RELEASE)) return 1;
    return result;
}
