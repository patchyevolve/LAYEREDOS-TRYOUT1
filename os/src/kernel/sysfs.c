#include "opertur_version.h"
#include "kernel.h"
#include "sysfs.h"
#include "vfs.h"
#include "kmalloc.h"
#include "block.h"
#include "hal.h"
#include "smp.h"
#include "nic.h"
#include "e1000.h"
#include "eth.h"
#include "pci.h"
#include "loopback.h"

static int sfmt(char* buf, int sz, const char* f, ...) {
    __builtin_va_list ap;
    __builtin_va_start(ap, f);
    int n = kvsnprintf(buf, (size_t)sz, f, ap);
    __builtin_va_end(ap);
    return n;
}

enum sysfs_type {
    SYSFS_ROOT,
    SYSFS_BLOCK,
    SYSFS_BLOCK_DEV_DIR,
    SYSFS_BLOCK_DEV_SIZE,
    SYSFS_BLOCK_DEV_SECTOR_SIZE,
    SYSFS_BLOCK_DEV_BYTES,
    SYSFS_KERNEL,
    SYSFS_VERSION,
    SYSFS_UPTIME, SYSFS_OSTYPE, SYSFS_OSRELEASE,
    SYSFS_CLASS, SYSFS_NET, SYSFS_ETH0, SYSFS_LO,
    SYSFS_NET_ADDRESS, SYSFS_NET_OPERSTATE, SYSFS_NET_TYPE,
    SYSFS_NET_MTU, SYSFS_NET_IFINDEX, SYSFS_NET_FLAGS,
    SYSFS_DEVICES, SYSFS_PCI, SYSFS_PCIDEV, SYSFS_PCI_VENDOR,
    SYSFS_PCI_DEVICE, SYSFS_PCI_CLASS, SYSFS_PCI_IRQ,
    SYSFS_MODULE, SYSFS_TTY, SYSFS_TTY_PORT, SYSFS_TTY_NAME,
};

typedef struct {
    int type;
    int blk_idx;
} sysfs_info_t;

/* Root directory entries */
#define SYSFS_ROOT_ENTRIES 5
static const char* sysfs_root_names[SYSFS_ROOT_ENTRIES] = {
    "block", "kernel", "class", "devices", "module"
};
static const int sysfs_root_types[SYSFS_ROOT_ENTRIES] = {
    SYSFS_BLOCK, SYSFS_KERNEL, SYSFS_CLASS, SYSFS_DEVICES, SYSFS_MODULE
};

/* Block device subdirectory file entries */
#define SYSFS_BLOCK_DEV_FILES 3
static const char* sysfs_block_dev_fnames[SYSFS_BLOCK_DEV_FILES] = {
    "size", "sector_size", "size_bytes"
};
static const int sysfs_block_dev_ftypes[SYSFS_BLOCK_DEV_FILES] = {
    SYSFS_BLOCK_DEV_SIZE, SYSFS_BLOCK_DEV_SECTOR_SIZE, SYSFS_BLOCK_DEV_BYTES
};

/* Kernel subdirectory entries */
#define SYSFS_KERNEL_ENTRIES 4
static const char* sysfs_kernel_names[SYSFS_KERNEL_ENTRIES] = {
    "version", "uptime", "ostype", "osrelease"
};
static const int sysfs_kernel_types[SYSFS_KERNEL_ENTRIES] = {
    SYSFS_VERSION, SYSFS_UPTIME, SYSFS_OSTYPE, SYSFS_OSRELEASE
};

static vfs_node_t* sysfs_alloc_child(vfs_fs_t* fs, const char* name,
                                     int type, int blk_idx) {
    vfs_node_t* node = (vfs_node_t*)kmalloc(sizeof(vfs_node_t));
    if (!node) return NULL;
    kmemset(node, 0, sizeof(*node));
    kstrncpy(node->name, name, VFS_MAX_NAME - 1);
    node->name[VFS_MAX_NAME - 1] = 0;
    node->flags = (type == SYSFS_BLOCK || type == SYSFS_BLOCK_DEV_DIR ||
                   type == SYSFS_KERNEL || type == SYSFS_CLASS || type == SYSFS_NET ||
                   type == SYSFS_ETH0 || type == SYSFS_LO || type == SYSFS_DEVICES || type == SYSFS_PCI ||
                   type == SYSFS_PCIDEV || type == SYSFS_MODULE ||
                   type == SYSFS_TTY || type == SYSFS_TTY_PORT) ? OP_FILE_DIRECTORY : 0;
    node->fs = fs;
    /* Children are cached in dentry tree — no dynamic freeing */
    sysfs_info_t* info = (sysfs_info_t*)kmalloc(sizeof(sysfs_info_t));
    if (!info) { kfree(node); return NULL; }
    info->type = type;
    info->blk_idx = blk_idx;
    node->private_data = info;
    node->destructor = kfree;
    return node;
}

static int sysfs_vfs_open(vfs_node_t* node) {
    (void)node;
    return 0;
}

static int sysfs_vfs_close(vfs_node_t* node) {
    (void)node;
    return 0;
}

static int write_uptime(char* buf, int sz) {
    uint64_t ns = hal_timer_get_ns();
    uint64_t secs = ns / 1000000000ULL;
    uint64_t frac = (ns % 1000000000ULL) / 10000000ULL; /* hundredths */
    return sfmt(buf, sz, "%lu.%02lu\n", (unsigned long)secs, (unsigned long)frac);
}

static int write_version(char* buf, int sz) {
    return sfmt(buf, sz, "OPERtur/TRY1 OS v" OPERTUR_VERSION " (%d CPU)\n", smp_nr_cpus());
}

static int write_block_size(char* buf, int sz, int blk_idx) {
    block_dev_t* dev = block_get(blk_idx);
    if (!dev) return sfmt(buf, sz, "0\n");
    return sfmt(buf, sz, "%lu\n", (unsigned long)dev->block_count);
}

static int write_block_sector_size(char* buf, int sz, int blk_idx) {
    block_dev_t* dev = block_get(blk_idx);
    if (!dev) return sfmt(buf, sz, "0\n");
    return sfmt(buf, sz, "%u\n", dev->block_size);
}

static int wire_online(void) {
    return nic.present && (nic_reg_read(E1000_STATUS) & E1000_STATUS_LU);
}

static void pci_name(char out[13], const pci_device_t* p) {
    const char hex[] = "0123456789abcdef";
    kmemcpy(out, "0000:00:00.0", 13);
    out[5] = hex[p->bus >> 4]; out[6] = hex[p->bus & 15];
    out[8] = hex[p->slot >> 4]; out[9] = hex[p->slot & 15];
    out[11] = hex[p->func & 15];
}

static int64_t sysfs_vfs_read(vfs_node_t* node, void* buf,
                              uint64_t count, uint64_t offset) {
    if (!node || !node->private_data || !buf) return -1;
    sysfs_info_t* info = (sysfs_info_t*)node->private_data;
    char tmp[256];
    int len = 0;

    switch (info->type) {
    case SYSFS_VERSION:
        len = write_version(tmp, sizeof(tmp));
        break;
    case SYSFS_OSTYPE: len = sfmt(tmp, sizeof(tmp), "OPERtur\n"); break;
    case SYSFS_OSRELEASE: len = sfmt(tmp, sizeof(tmp), OPERTUR_VERSION "\n"); break;
    case SYSFS_UPTIME:
        len = write_uptime(tmp, sizeof(tmp));
        break;
    case SYSFS_BLOCK_DEV_SIZE:
        len = write_block_size(tmp, sizeof(tmp), info->blk_idx);
        break;
    case SYSFS_BLOCK_DEV_BYTES: {
        block_dev_t* dev = block_get(info->blk_idx);
        if (!dev) return ERR_NOENT;
        len = sfmt(tmp, sizeof(tmp), "%lu\n", (unsigned long)(dev->block_count * dev->block_size));
        break;
    }
    case SYSFS_BLOCK_DEV_SECTOR_SIZE:
        len = write_block_sector_size(tmp, sizeof(tmp), info->blk_idx);
        break;
    case SYSFS_NET_ADDRESS: {
        static const char hex[] = "0123456789abcdef";
        if (info->blk_idx==1) { len=sfmt(tmp,sizeof tmp,"00:00:00:00:00:00\n"); break; }
        if (!nic.present) return 0;
        for (int i = 0; i < 6; ++i) {
            tmp[len++] = hex[nic.mac[i] >> 4];
            tmp[len++] = hex[nic.mac[i] & 15];
            tmp[len++] = i < 5 ? ':' : '\n';
        }
        break;
    }
    case SYSFS_NET_OPERSTATE:
        if (info->blk_idx==1) { len=sfmt(tmp,sizeof tmp,"%s\n",loopback_online()?"up":"down"); break; }
        if (!nic.present) return 0;
        len = sfmt(tmp, sizeof(tmp), "%s\n", wire_online() ? "up" : "down");
        break;
    case SYSFS_NET_TYPE:
        if (info->blk_idx==1) { len=sfmt(tmp,sizeof tmp,"772\n"); break; }
        if (!nic.present) return 0;
        len = sfmt(tmp, sizeof(tmp), "1\n"); /* Ethernet */
        break;
    case SYSFS_NET_MTU:
        if (info->blk_idx==1) { len=sfmt(tmp,sizeof tmp,"%u\n",LOOPBACK_MTU); break; }
        if (!nic.present) return ERR_NOENT;
        len = sfmt(tmp, sizeof(tmp), "%u\n", ETH_MTU);
        break;
    case SYSFS_NET_IFINDEX:
        if (info->blk_idx==1) { len=sfmt(tmp,sizeof tmp,"1\n"); break; }
        if (!nic.present) return ERR_NOENT;
        len = sfmt(tmp, sizeof(tmp), "2\n"); /* 1 reserved for loopback. */
        break;
    case SYSFS_NET_FLAGS:
        if (info->blk_idx==1) { len=sfmt(tmp,sizeof tmp,"%x\n",loopback_online()?0x49U:0x8U); break; }
        if (!nic.present) return ERR_NOENT;
        len = sfmt(tmp, sizeof(tmp), "%x\n", 0x1003U | (wire_online() ? 0x40U : 0U));
        break;
    case SYSFS_TTY_NAME:
        len = sfmt(tmp, sizeof(tmp), "ttyS0\n");
        break;
    case SYSFS_PCI_VENDOR: case SYSFS_PCI_DEVICE: case SYSFS_PCI_CLASS: case SYSFS_PCI_IRQ: {
        pci_device_t* d = pci_get_device(info->blk_idx);
        if (!d) return ERR_NOENT;
        if (info->type == SYSFS_PCI_VENDOR) len = sfmt(tmp, sizeof(tmp), "%x\n", (unsigned)d->vendor_id);
        else if (info->type == SYSFS_PCI_DEVICE) len = sfmt(tmp, sizeof(tmp), "%x\n", (unsigned)d->device_id);
        else if (info->type == SYSFS_PCI_CLASS)
            len = sfmt(tmp, sizeof(tmp), "%x\n", ((unsigned)d->class_code << 16) |
                       ((unsigned)d->subclass << 8) | d->prog_if);
        else len = sfmt(tmp, sizeof(tmp), "%u\n", (unsigned)d->irq_line);
        break;
    }
    default:
        return 0;
    }

    if (len < 0) return -1;
    if ((int64_t)offset >= len) return 0;
    uint64_t avail = (uint64_t)len - offset;
    if (count > avail) count = avail;
    kmemcpy(buf, tmp + offset, count);
    return (int64_t)count;
}

static int sysfs_vfs_readdir(vfs_node_t* node, uint32_t index, vfs_node_t** out) {
    if (!node || !node->private_data || !out) return ERR_NOENT;
    sysfs_info_t* info = (sysfs_info_t*)node->private_data;
    *out = NULL;

    switch (info->type) {
    case SYSFS_ROOT:
        if (index < (uint32_t)SYSFS_ROOT_ENTRIES) {
            *out = sysfs_alloc_child(node->fs, sysfs_root_names[index],
                                     sysfs_root_types[index], 0);
            return *out ? 0 : ERR_NOMEM;
        }
        return ERR_NOENT;

    case SYSFS_BLOCK: {
        int blk_idx = (int)index;
        block_dev_t* dev = block_get(blk_idx);
        if (!dev) return ERR_NOENT;
        *out = sysfs_alloc_child(node->fs, dev->name,
                                 SYSFS_BLOCK_DEV_DIR, blk_idx);
        return *out ? 0 : ERR_NOMEM;
    }

    case SYSFS_BLOCK_DEV_DIR:
        if (index < (uint32_t)SYSFS_BLOCK_DEV_FILES) {
            *out = sysfs_alloc_child(node->fs, sysfs_block_dev_fnames[index],
                                     sysfs_block_dev_ftypes[index], info->blk_idx);
            return *out ? 0 : ERR_NOMEM;
        }
        return ERR_NOENT;

    case SYSFS_KERNEL:
        if (index < (uint32_t)SYSFS_KERNEL_ENTRIES) {
            *out = sysfs_alloc_child(node->fs, sysfs_kernel_names[index],
                                     sysfs_kernel_types[index], 0);
            return *out ? 0 : ERR_NOMEM;
        }
        return ERR_NOENT;

    case SYSFS_CLASS: {
        static const char* names[] = {"net", "block", "tty"};
        static const int types[] = {SYSFS_NET, SYSFS_BLOCK, SYSFS_TTY};
        if (index >= sizeof(types) / sizeof(types[0])) return ERR_NOENT;
        *out = sysfs_alloc_child(node->fs, names[index], types[index], 0);
        return *out ? 0 : ERR_NOMEM;
    }
    case SYSFS_TTY:
        if (index) return ERR_NOENT;
        *out = sysfs_alloc_child(node->fs, "ttyS0", SYSFS_TTY_PORT, 0);
        return *out ? 0 : ERR_NOMEM;
    case SYSFS_TTY_PORT:
        if (index) return ERR_NOENT;
        *out = sysfs_alloc_child(node->fs, "name", SYSFS_TTY_NAME, 0);
        return *out ? 0 : ERR_NOMEM;
    case SYSFS_DEVICES:
        if (index) return ERR_NOENT;
        *out = sysfs_alloc_child(node->fs, "pci", SYSFS_PCI, 0);
        return *out ? 0 : ERR_NOMEM;
    case SYSFS_PCI: {
        pci_device_t* d = pci_get_device((int)index);
        if (!d) return ERR_NOENT;
        char name[13];
        pci_name(name, d);
        *out = sysfs_alloc_child(node->fs, name, SYSFS_PCIDEV, (int)index);
        return *out ? 0 : ERR_NOMEM;
    }
    case SYSFS_PCIDEV: {
        static const char* names[] = {"vendor", "device", "class", "irq"};
        static const int types[] = {SYSFS_PCI_VENDOR, SYSFS_PCI_DEVICE, SYSFS_PCI_CLASS, SYSFS_PCI_IRQ};
        if (index >= sizeof(types) / sizeof(types[0])) return ERR_NOENT;
        *out = sysfs_alloc_child(node->fs, names[index], types[index], info->blk_idx);
        return *out ? 0 : ERR_NOMEM;
    }
    case SYSFS_NET: {
        int lo=loopback_online();
        if (lo && index==0) *out=sysfs_alloc_child(node->fs,"lo",SYSFS_LO,1);
        else if (nic.present && index==(unsigned)lo) *out=sysfs_alloc_child(node->fs,"eth0",SYSFS_ETH0,0);
        else return ERR_NOENT;
        return *out ? 0 : ERR_NOMEM;
    }
    case SYSFS_ETH0: case SYSFS_LO: {
        static const char* entries[] = {"address", "operstate", "type", "mtu", "ifindex", "flags"};
        static const int kinds[] = {SYSFS_NET_ADDRESS, SYSFS_NET_OPERSTATE, SYSFS_NET_TYPE, SYSFS_NET_MTU, SYSFS_NET_IFINDEX, SYSFS_NET_FLAGS};
        if (index>=sizeof(entries)/sizeof(entries[0]) ||
            (info->type==SYSFS_ETH0 && !nic.present)) return ERR_NOENT;
        *out=sysfs_alloc_child(node->fs,entries[index],kinds[index],info->blk_idx);
        return *out ? 0 : ERR_NOMEM;
    }
    default:
        return ERR_NOENT;
    }
}

static int sysfs_vfs_stat(vfs_node_t* node, vfs_stat_t* st) {
    if (!node || !st) return -1;
    kmemset(st, 0, sizeof(*st));
    st->size = 0;
    st->mode = (node->flags & OP_FILE_DIRECTORY) ? ((2U << 16) | 0555) : ((1U << 16) | 0444);
    st->flags = node->flags;
    st->uid  = 0;
    st->gid  = 0;
    return 0;
}

static vfs_file_ops_t sysfs_ops = {
    .open    = sysfs_vfs_open,
    .close   = sysfs_vfs_close,
    .read    = sysfs_vfs_read,
    .readdir = sysfs_vfs_readdir,
    .stat    = sysfs_vfs_stat,
};

static vfs_fs_t* sysfs_fs = NULL;

err_t sysfs_mount(void) {
    vfs_fs_t* fs = (vfs_fs_t*)kmalloc(sizeof(vfs_fs_t));
    if (!fs) return ERR_NOMEM;
    kmemset(fs, 0, sizeof(*fs));
    kstrncpy(fs->name, "sysfs", sizeof(fs->name) - 1);
    fs->ops = &sysfs_ops;
    fs->read_only = 1;

    vfs_node_t* root = (vfs_node_t*)kmalloc(sizeof(vfs_node_t));
    if (!root) { kfree(fs); return ERR_NOMEM; }
    kmemset(root, 0, sizeof(*root));
    kstrncpy(root->name, "/", VFS_MAX_NAME - 1);
    root->flags = 1;
    root->fs = fs;
    root->dynamic = 1;
    sysfs_info_t* root_info = (sysfs_info_t*)kmalloc(sizeof(sysfs_info_t));
    if (!root_info) { kfree(root); kfree(fs); return ERR_NOMEM; }
    root_info->type = SYSFS_ROOT;
    root_info->blk_idx = 0;
    root->private_data = root_info;
    fs->root = root;

    err_t e = vfs_mount("/sys", fs);
    if (e != ERR_OK) {
        kfree(root_info);
        kfree(root);
        kfree(fs);
        return e;
    }
    sysfs_fs = fs;
    kprintf("[SYSFS] mounted at /sys\n");
    return ERR_OK;
}
