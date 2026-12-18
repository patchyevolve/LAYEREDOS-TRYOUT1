#include "diag_efi.h"
#include "../include/boot_limits.h"

#define EFI_PLACEMENT_LIMIT (512ULL << 20)
#define MAP_CAP (64U << 10)
#define INFO_CAP 8192U
#define PAGE 4096U
#define SECURE_EFI __attribute__((sysv_abi))
extern const u8 payload_begin[], payload_end[];

typedef struct {
    u8 ident[16]; u16 type, machine; u32 ver;
    u64 entry, phoff, shoff; u32 flags;
    u16 ehsize, phentsize, phnum, shentsize, shnum, shidx;
} elf_t;
typedef struct { u32 type, flags; u64 off, vaddr, paddr, filesz, memsz, align; } ph_t;
typedef struct { u64 addr, len; u32 type, zero; } range_t;

static const guid_t global = {0x8be4df61,0x93ca,0x11d2,{0xaa,0x0d,0x00,0xe0,0x98,0x03,0x2b,0x8c}};
static const guid_t gop_id = {0x9042a9de,0x23dc,0x4a38,{0x96,0xfb,0x7a,0xde,0xd0,0x80,0x51,0x6a}};
static const guid_t acpi2 = {0x8868e871,0xe4f1,0x11d3,{0xbc,0x22,0x00,0x80,0xc7,0x3c,0x88,0x81}};
static const guid_t acpi1 = {0xeb9d2d30,0x2d88,0x11d3,{0x9a,0x16,0x00,0x90,0x27,0x3f,0xc1,0x4d}};
#if defined(EFI_INSTALL)
extern const u8 disk_begin[], disk_end[];
static const char command[] = "opertur.secure-nvme-install";
static const u16 ready[] = L"OPERtur: Secure Boot enforcement active; loading embedded installer.\r\n";
#elif defined(EFI_DISK)
static const char command[] = "opertur.secure-disk";
static const char trial_a[] = "opertur.secure-trial-a";
static const char trial_b[] = "opertur.secure-trial-b";
static const u16 option_a[] = L"OPERTUR_TRIAL_A", option_b[] = L"OPERTUR_TRIAL_B";
static const guid_t loaded_guid = {0x5b1b31a1,0x9562,0x11d2,{0x8e,0x3f,0x00,0xa0,0xc9,0x69,0x72,0x3b}};
typedef struct {
    u32 revision; handle parent; system_t* system; handle device;
    void* path; void* reserved; u32 options_size; void* options;
} loaded_t;
static const u16 ready[] = L"OPERtur: Secure Boot enforcement active; loading embedded installed kernel.\r\n";
#else
static const char command[] = "opertur.diag-secure";
static const u16 ready[] = L"OPERtur: Secure Boot enforcement active; loading embedded diagnostics.\r\n";
#endif
static u8* info;
static u32 used;

static void clear(void* data, usize n) { for (u8* p=data; n--; ) *p++=0; }
static void copy(void* dst, const void* src, usize n) {
    u8* d=dst; const u8* s=src; while (n--) *d++=*s++;
}
static int same(const void* a, const void* b, usize n) {
    const u8* x=a; const u8* y=b; while (n--) if (*x++ != *y++) return 0;
    return 1;
}
static void say(system_t* st, const u16* msg) {
    if (st->output) st->output->print(st->output,msg);
}

static u8* tag(u32 type, u32 size) {
    if (size < 8 || size > INFO_CAP-8 || used > INFO_CAP - ((size+7U)&~7U)) return 0;
    u8* pos = info + used;
    u32 aligned = (size+7U)&~7U;
    clear(pos, aligned);
    ((u32*)pos)[0]=type; ((u32*)pos)[1]=size;
    used += aligned;
    return pos;
}

static void add_gop(system_t* st) {
    gop_t* g = 0;
    if (LOCATE_PROTOCOL(st)(&gop_id,0,(void**)&g) || !g || !g->mode ||
        !g->mode->info || g->mode->info_size < sizeof(gop_info_t)) return;
    const gop_mode_t* mode=g->mode;
    const gop_info_t* in=mode->info;
    if (in->format > 1 || in->stride > 16384 || in->width > in->stride ||
        (u64)in->stride*4*in->height > mode->bytes) return;
    u8* t=tag(8,38);
    if (!t) return;
    ((u64*)t)[1]=mode->base;
    ((u32*)t)[4]=4U*in->stride;
    ((u32*)t)[5]=in->width;
    ((u32*)t)[6]=in->height;
    t[28]=32; t[29]=1;
    t[32]=in->format ? 16 : 0; t[33]=8;
    t[34]=8; t[35]=8;
    t[36]=in->format ? 0 : 16; t[37]=8;
}

static void add_acpi(system_t* st) {
    const void* old=0;
    for (usize i=0; i<st->count; i++) {
        cfg_t* entry=&st->config[i];
        if (same(&entry->id,&acpi2,16)) {
            u8* p=tag(15,44);
            if (p) copy(p+8,entry->table,36);
            return;
        }
        if (same(&entry->id,&acpi1,16)) old=entry->table;
    }
    if (old) {
        u8* p=tag(14,28);
        if (p) copy(p+8,old,20);
    }
}

static int add_map(const u8* map, usize bytes, usize stride) {
    if (stride < sizeof(desc_t) || bytes % stride) return 0;
    range_t ranges[32];
    u32 count=0;
    for (usize i=0; i<bytes; i+=stride) {
        const desc_t* m=(const desc_t*)(map+i);
        const u64 start=m->start;
        if (start>=OPERTUR_BOOT_DIRECT_LIMIT || !m->pages) continue;
        const u64 room=OPERTUR_BOOT_DIRECT_LIMIT-start;
        const u64 len=m->pages>room/PAGE?room:m->pages*PAGE;
        const u32 type=(m->type==3 || m->type==4 || m->type==7) && !(m->attrs>>63) ? 1 : 2;
        if (count && ranges[count-1].type==type &&
            ranges[count-1].addr+ranges[count-1].len==start) {
            ranges[count-1].len+=len;
        } else {
            if (count==32) return 0;
            ranges[count++]=(range_t){start,len,type,0};
        }
    }
    u8* p=tag(6,16+count*sizeof(range_t));
    if (!count || !p) return 0;
    ((u32*)p)[2]=sizeof(range_t);
    copy(p+16,ranges,count*sizeof(range_t));
    return 1;
}

static efi_status load_kernel(system_t* st) {
    usize n=payload_end-payload_begin;
    if (n<sizeof(elf_t)) return ERR(1);
    const elf_t* e=(const elf_t*)payload_begin;
    const u8 magic[]={0x7f,'E','L','F',2,1,1};
    if (!same(e->ident,magic,sizeof(magic)) || e->type!=2 || e->machine!=62 ||
        e->phentsize!=sizeof(ph_t) || !e->phnum || e->phoff>n ||
        (u64)e->phnum*sizeof(ph_t)>n-e->phoff) return ERR(1);
    const ph_t* ph=(const ph_t*)(payload_begin+e->phoff);
    u64 start=EFI_PLACEMENT_LIMIT, end=0;
    int bridge_ok=0;
    for (u16 i=0; i<e->phnum; i++) {
        const ph_t* p=&ph[i];
        if (p->type!=1 || !p->memsz) continue;
        if (p->paddr<0x100000 || p->paddr>=EFI_PLACEMENT_LIMIT || p->memsz>EFI_PLACEMENT_LIMIT-p->paddr ||
            p->off>n || p->filesz>n-p->off || p->filesz>p->memsz) return ERR(1);
        if (p->paddr<start) start=p->paddr;
        if (p->paddr+p->memsz>end) end=p->paddr+p->memsz;
        if ((p->flags&1) && EFI_BRIDGE>=p->paddr && EFI_BRIDGE-p->paddr<p->filesz) bridge_ok=1;
    }
    if (!bridge_ok || end<=start) return ERR(1);
    start &= ~(u64)(PAGE-1);
    end=(end+PAGE-1)&~(u64)(PAGE-1);
    u64 base=start;
    efi_status status=ALLOC_PAGES(st)(2,1,(end-start)/PAGE,&base);
    if (status || base!=start) return status ? status : ERR(1);
    clear((void*)start,end-start);
    for (u16 i=0; i<e->phnum; i++)
        if (ph[i].type==1 && ph[i].filesz)
            copy((void*)ph[i].paddr,payload_begin+ph[i].off,ph[i].filesz);
    return 0;
}

efi_status efi_main(handle image, system_t* st);
/* Force a base relocation for firmware that cannot use the PE preferred VA. */
static void* volatile anchor = (void*)&efi_main;

efi_status efi_main(handle image, system_t* st) {
    (void)anchor;
    u8 sb=0, setup=1;
    usize n=1;
    if (GET_VAR(st)(L"SecureBoot",&global,0,&n,&sb) || n!=1 || sb!=1) goto untrusted;
    n=1;
    if (GET_VAR(st)(L"SetupMode",&global,0,&n,&setup) || n!=1 || setup!=0) goto untrusted;
    say(st,ready);
    u64 cr4;
    __asm__ volatile("mov %%cr4,%0":"=r"(cr4));
    if (cr4&(1U<<12)) goto unsupported;
    if (load_kernel(st)) goto unsupported;

    u64 arena=EFI_PLACEMENT_LIMIT-1;
    if (ALLOC_PAGES(st)(1,2,(INFO_CAP+MAP_CAP)/PAGE,&arena)) goto unsupported;
    info=(u8*)arena;
    u8* map=info+INFO_CAP;
    used=8;
    const char* text=command;
    usize len=sizeof(command);
#if defined(EFI_DISK)
    loaded_t* ld=0;
    if (!((efi_status (*)(handle,const guid_t*,void**))st->boot->fn[16])
            (image,&loaded_guid,(void**)&ld) && ld && ld->options &&
            ld->options_size==sizeof(option_a)) {
        if (same(ld->options,option_a,sizeof(option_a))) { text=trial_a; len=sizeof(trial_a); }
        if (same(ld->options,option_b,sizeof(option_b))) { text=trial_b; len=sizeof(trial_b); }
    }
#endif
    u8* cmd=tag(1,8+len);
    if (!cmd) goto unsupported;
    copy(cmd+8,text,len);
    u8* efi=tag(12,16);
    if (!efi) goto unsupported;
    ((u64*)efi)[1]=(u64)st;
#if defined(EFI_INSTALL)
    /* Expand the signed sparse 64 MiB disk template into reclaimed
     * BootServicesData. The kernel PMM reserves it as a boot module. */
    static const char module_name[] = "opertur.install-image";
    const usize disk_size = 64U << 20;
    u64 disk = EFI_PLACEMENT_LIMIT - 1;
    if (ALLOC_PAGES(st)(1,4,disk_size/PAGE,&disk)) goto unsupported;
    clear((void*)disk,disk_size);
    const u8 *run = disk_begin;
    usize prev_end = 0;
    while (run != disk_end) {
        u32 offset, length;
        if ((usize)(disk_end-run) < 8) goto unsupported;
        copy(&offset,run,4);
        copy(&length,run+4,4);
        run += 8;
        if (!length || offset < prev_end || offset >= disk_size ||
            length > disk_size-offset || length > (usize)(disk_end-run) ||
            (offset|length) % PAGE) goto unsupported;
        copy((void*)(disk+offset),run,length);
        prev_end=(usize)offset+length;
        run+=length;
    }
    if (!prev_end) goto unsupported;
    u8* module = tag(3,16+sizeof(module_name));
    if (!module) goto unsupported;
    ((u32*)module)[2] = (u32)disk;
    ((u32*)module)[3] = (u32)(disk+disk_size);
    copy(module+16,module_name,sizeof(module_name));
#endif
    add_gop(st);
    add_acpi(st);

    const u32 base=used;
    /* After the first ExitBootServices attempt, do not call a console or
     * allocate memory; only obtain a new map and retry the handoff. */
    for (unsigned try_count=0; try_count<4; try_count++) {
        usize size=MAP_CAP,key=0,stride=0;
        u32 ver=0;
        if (MEMORY_MAP(st)(&size,map,&key,&stride,&ver)) break;
        used=base;
        if (!add_map(map,size,stride) || !tag(0,8)) break;
        ((u32*)info)[0]=used;
        ((u32*)info)[1]=0;
        efi_status r=EXIT_BOOT(st)(image,key);
        if (!r) {
            void (SECURE_EFI *entry)(u64)=(void*)EFI_BRIDGE;
            entry(arena);
            for (;;) __asm__ volatile("cli; hlt");
        }
        if (r!=ERR(2)) return r;
    }
    return ERR(1);
untrusted:
    say(st,L"OPERtur: refusing to boot without Secure Boot in User Mode.\r\n");
    return ERR(26);
unsupported:
    say(st,L"OPERtur: cannot prepare embedded boot payload on this firmware.\r\n");
    return ERR(3);
}
