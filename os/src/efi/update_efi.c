/* Replaceable signed kernel slots; the firmware authenticates every PE image. */
#include "diag_efi.h"
#include "opertur_update_state.h"

typedef struct {
    u32 revision; handle parent; system_t* system; handle device;
    void* path; void* reserved; u32 options_size; void* options;
} loaded_t;
typedef struct {
    u32 id; u8 removable, present, logical, readonly, caching;
    u32 block_size, alignment; u64 last;
} media_t;
typedef struct block_io block_io;
struct block_io {
    u64 rev; media_t* media; void* reset;
    efi_status (*read)(block_io*,u32,u64,usize,void*);
    efi_status (*write)(block_io*,u32,u64,usize,const void*);
    efi_status (*flush)(block_io*);
};

static const guid_t global = {0x8be4df61,0x93ca,0x11d2,{0xaa,0x0d,0x00,0xe0,0x98,0x03,0x2b,0x8c}};
static const guid_t loaded_guid = {0x5b1b31a1,0x9562,0x11d2,{0x8e,0x3f,0x00,0xa0,0xc9,0x69,0x72,0x3b}};
static const guid_t block_guid = {0x964e5b21,0x6459,0x11d2,{0x8e,0x39,0x00,0xa0,0xc9,0x69,0x72,0x3b}};
static const guid_t path_guid = {0x09576e91,0x6d3f,0x11d2,{0x8e,0x39,0x00,0xa0,0xc9,0x69,0x72,0x3b}};
static op_update_state a __attribute__((aligned(4096))), b __attribute__((aligned(4096)));
static const u16 trial_a[] = L"OPERTUR_TRIAL_A", trial_b[] = L"OPERTUR_TRIAL_B";
#define HP(st) ((efi_status (*)(handle,const guid_t*,void**))(st)->boot->fn[16])
#define LOAD(st) ((efi_status (*)(u8,handle,void*,void*,usize,handle*))(st)->boot->fn[22])
#define START(st) ((efi_status (*)(handle,usize*,u16**))(st)->boot->fn[23])
#define UNLOAD(st) ((efi_status (*)(handle))(st)->boot->fn[25])
#define FREE_PAGES(st) ((efi_status (*)(u64,usize))(st)->boot->fn[3])

static void say(system_t* st,const u16* text) {
    if (st->output) st->output->print(st->output,text);
}
static int record(block_io* io, const op_update_state* old, unsigned phase) {
    op_update_state* out = old == &a ? &b : &a;
    u64 lba = old == &a ? OP_UP_META_1 : OP_UP_META_0;
    if (old->generation >= ~0ULL-1) return 0;
    /* A local freestanding copy also avoids host ABI/library dependencies. */
    for (usize i=0; i<sizeof(*old); i++)
        ((u8*)out)[i]=((const u8*)old)[i];
    out->generation++;
    out->phase=phase;
    out->crc=op_update_crc(out);
    const u32 crc = out->crc;
    const u32 id = io->media->id;
    return !io->write(io,id,lba,sizeof(*out),out) && !io->flush(io) &&
           !io->read(io,id,lba,sizeof(*out),out) && out->crc==crc && op_update_valid(out);
}
static efi_status boot_slot(handle self,system_t* st,block_io* io,void* path,
                            const op_update_state* s,unsigned slot,int trial) {
    usize bytes=s->size[slot], pages=(bytes+4095)/4096;
    if (!bytes || bytes>OP_UP_SLOT_MAX) return ERR(2);
    u64 buf=0;
    efi_status rv=ALLOC_PAGES(st)(0,2,pages,&buf);
    if (rv) return rv;
    rv=io->read(io,io->media->id,slot ? OP_UP_SLOT_B : OP_UP_SLOT_A,
                (bytes+511)&~(usize)511,(void*)buf);
    handle child=0;
    if (!rv) rv=LOAD(st)(0,self,path,(void*)buf,bytes,&child);
    FREE_PAGES(st)(buf,pages);
    if (rv || !child) {
        if (child) UNLOAD(st)(child);
        if (rv==ERR(26) || rv==ERR(15))
            say(st,L"OPERtur updater: firmware rejected slot signature.\r\n");
        else
            say(st,L"OPERtur updater: firmware could not load slot image.\r\n");
        return rv ? rv : ERR(1);
    }
    if (trial) {
        loaded_t* details=0;
        if (HP(st)(child,&loaded_guid,(void**)&details) || !details) {
            UNLOAD(st)(child);
            return ERR(1);
        }
        details->options=(void*)(slot ? trial_b : trial_a);
        details->options_size=sizeof(trial_a);
    }
    rv=START(st)(child,0,0);
    return rv ? rv : ERR(1);
}

efi_status efi_main(handle self,system_t* st);
static void* volatile reloc=(void*)&efi_main;
efi_status efi_main(handle self,system_t* st) {
    (void)reloc;
    u8 secure=0,setup=1;
    usize sz=1;
    if (GET_VAR(st)(L"SecureBoot",&global,0,&sz,&secure) || sz!=1 || secure!=1)
        return ERR(26);
    sz=1;
    if (GET_VAR(st)(L"SetupMode",&global,0,&sz,&setup) || sz!=1 || setup!=0)
        return ERR(26);
    loaded_t* ld=0;
    block_io* io=0;
    void* path=0;
    if (HP(st)(self,&loaded_guid,(void**)&ld) || !ld || !ld->device ||
        HP(st)(ld->device,&block_guid,(void**)&io) || !io || !io->media ||
        HP(st)(ld->device,&path_guid,&path) || !path ||
        !io->media->present || !io->media->logical || io->media->readonly ||
        io->media->block_size!=OP_UP_SECTOR || io->media->last!=OP_UP_ESP_SECTORS-1 ||
        io->media->alignment>4096)
        return ERR(3);
    u32 id = io->media->id;
    if (io->read(io,id,OP_UP_META_0,sizeof(a),&a)) a.magic=0;
    if (io->read(io,id,OP_UP_META_1,sizeof(b),&b)) b.magic=0;
    const op_update_state* s=op_update_latest(&a,&b);
    if (!s) {
        say(st,L"OPERtur updater: no valid boot state.\r\n");
        return ERR(2);
    }
    if (s->phase==OP_UP_ARMED && record(io,s,OP_UP_ATTEMPTED)) {
        say(st,L"OPERtur updater: starting one-shot trial.\r\n");
        (void)boot_slot(self,st,io,path,s,1-s->active,1);
        say(st,L"OPERtur updater: trial failed; booting previous slot.\r\n");
    } else if (s->phase==OP_UP_ATTEMPTED) {
        (void)record(io,s,OP_UP_STABLE);
        say(st,L"OPERtur updater: unconfirmed trial; booting previous slot.\r\n");
    }
    return boot_slot(self,st,io,path,s,s->active,0);
}
