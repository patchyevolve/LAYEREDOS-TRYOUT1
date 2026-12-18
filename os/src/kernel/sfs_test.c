#include "kernel.h"
#include "test_framework.h"
#include "vfs.h"
#include "block.h"
#include "kmalloc.h"
#include "sfs.h"
#include "sched.h"
#include "smp.h"

#ifdef SFS_SELF_TEST

/* ============================================================
 * Test 1: Create file, write data, read it back
 *
 * Uses VFS API (vfs_create, vfs_open, vfs_write, vfs_read,
 * vfs_close) to create a test file on the mounted SFS
 * filesystem and verify data integrity.
 *
 * Note: vfs_create returns inode number (positive) on success.
 * vfs_open returns fd (>=0) on success.
 * ============================================================ */
static int test_sfs_create_write_read(void) {
    const char* path = "/__test_create.txt";
    const char* data = "SFS test data 12345";
    uint32_t dlen = 19;
    uint8_t rbuf[64];

    int inum = vfs_create(path, 0);
    ASSERT_TRUE(inum >= 0, "vfs_create");

    int fd = vfs_open(path, O_WRONLY);
    ASSERT_TRUE(fd >= 0, "vfs_open for write");

    int64_t written = vfs_write(fd, data, dlen);
    ASSERT_EQ(written, (int64_t)dlen, "vfs_write size");

    vfs_close(fd);

    fd = vfs_open(path, O_RDONLY);
    ASSERT_TRUE(fd >= 0, "vfs_open for read");

    kmemset(rbuf, 0, sizeof(rbuf));
    int64_t nread = vfs_read(fd, rbuf, sizeof(rbuf));
    ASSERT_EQ(nread, (int64_t)dlen, "vfs_read size");
    ASSERT_EQ(kmemcmp(rbuf, data, dlen), 0, "data mismatch");

    vfs_close(fd);
    vfs_unlink(path);

    kprintf("[TEST] sfs_create_write_read: PASS\n");
    return TEST_PASS;
}

/* ============================================================
 * Test 2: Create directory and file inside it
 *
 * Tests mkdir + file creation inside a subdirectory.
 * ============================================================ */
static int test_sfs_mkdir_and_file(void) {
    const char* dir = "/__testdir";
    const char* file = "/__testdir/hello.txt";
    const char* greet = "hello from subdir";
    uint8_t rbuf[32];

    int e = vfs_mkdir(dir);
    ASSERT_TRUE(e >= 0, "vfs_mkdir");

    e = vfs_create(file, 0);
    ASSERT_TRUE(e >= 0, "vfs_create inside dir");

    int fd = vfs_open(file, O_WRONLY);
    ASSERT_TRUE(fd >= 0, "vfs_open file in dir");
    vfs_write(fd, greet, 17);
    vfs_close(fd);

    fd = vfs_open(file, O_RDONLY);
    ASSERT_TRUE(fd >= 0, "vfs_open file in dir for read");
    kmemset(rbuf, 0, sizeof(rbuf));
    int64_t nr = vfs_read(fd, rbuf, sizeof(rbuf));
    ASSERT_EQ(nr, 17, "read size");
    ASSERT_EQ(kmemcmp(rbuf, greet, 17), 0, "data mismatch");
    vfs_close(fd);

    vfs_unlink(file);
    e = vfs_rmdir(dir);
    ASSERT_TRUE(e == 0, "vfs_rmdir");

    kprintf("[TEST] sfs_mkdir_and_file: PASS\n");
    return TEST_PASS;
}

/* ============================================================
 * Test 3: Rename a file
 *
 * Creates a file, writes data, renames, reads from new
 * name, verifies data, cleans up.
 * ============================================================ */
static int test_sfs_rename(void) {
    const char* dir = "/__test_rename";
    const char* other = "/__test_rename_other";
    const char* oldpath = "/__test_rename/old";
    const char* occupied = "/__test_rename/occupied";
    const char* alias = "/__test_rename/alias";
    const char* newpath = "/__test_rename/new";
    const char* otherpath = "/__test_rename_other/new";
    ASSERT_TRUE(vfs_mkdir(dir) >= 0, "make source directory");
    ASSERT_TRUE(vfs_mkdir(other) >= 0, "make other directory");
    ASSERT_EQ(vfs_chmod(dir, 0700), ERR_OK, "private source directory");
    ASSERT_EQ(vfs_chmod(other, 0700), ERR_OK, "private other directory");
    ASSERT_TRUE(vfs_create(oldpath, 0) >= 0, "create source");
    ASSERT_TRUE(vfs_create(occupied, 0) >= 0, "create occupied target");
    const char* paths[] = { oldpath, occupied };
    const char* values[] = { "source", "target" };
    vfs_stat_t original[2], st;
    for (unsigned i = 0; i < 2; i++) {
        int fd = vfs_open(paths[i], O_WRONLY);
        ASSERT_TRUE(fd >= 0, "open fixture");
        int64_t count = vfs_write(fd, values[i], 6);
        vfs_close(fd);
        ASSERT_EQ(count, 6, "write fixture");
        ASSERT_EQ(vfs_stat(paths[i], &original[i]), ERR_OK, "stat fixture");
    }
    ASSERT_EQ(vfs_rename(oldpath, occupied), ERR_EXIST, "refuse overwrite");
    ASSERT_TRUE(vfs_find_nofollow(oldpath), "source still resolves after refusal");
    vfs_stat_t from_dir, to_dir;
    ASSERT_EQ(vfs_stat(dir, &from_dir), ERR_OK, "source directory still resolves");
    ASSERT_EQ(vfs_stat(other, &to_dir), ERR_OK, "destination directory still resolves");
    ASSERT_TRUE(from_dir.inode != to_dir.inode, "test uses different on-disk directories");
    ASSERT_EQ(vfs_rename(oldpath, otherpath), ERR_NOSYS, "refuse cross-directory");
    ASSERT_TRUE(!vfs_find_nofollow(otherpath), "cross-directory target not created");
    ASSERT_EQ(vfs_link(oldpath, alias), ERR_OK, "create source alias");
    ASSERT_EQ(vfs_rename(oldpath, alias), ERR_OK, "same inode is a no-op");
    ASSERT_EQ(vfs_stat(alias, &st), ERR_OK, "alias remains");
    ASSERT_EQ(st.inode, original[0].inode, "alias identity remains");
    for (unsigned i = 0; i < 2; i++) {
        ASSERT_EQ(vfs_stat(paths[i], &st), ERR_OK, "original name remains");
        ASSERT_EQ(st.inode, original[i].inode, "original inode remains");
        char bytes[6];
        int fd = vfs_open(paths[i], O_RDONLY);
        ASSERT_TRUE(fd >= 0, "open unaffected file");
        int64_t count = vfs_read(fd, bytes, sizeof(bytes));
        vfs_close(fd);
        ASSERT_EQ(count, sizeof(bytes), "unchanged length");
        ASSERT_EQ(kmemcmp(bytes, values[i], sizeof(bytes)), 0, "unchanged contents");
    }

    ASSERT_EQ(vfs_rename(oldpath, newpath), ERR_OK, "rename to unused local name");
    ASSERT_TRUE(!vfs_find_nofollow(oldpath), "previous name gone");
    ASSERT_EQ(vfs_stat(newpath, &st), ERR_OK, "new name visible");
    ASSERT_EQ(st.inode, original[0].inode, "rename preserves identity");
    ASSERT_EQ(vfs_unlink(newpath), ERR_OK, "remove renamed entry");
    ASSERT_EQ(vfs_unlink(alias), ERR_OK, "remove alias");
    ASSERT_EQ(vfs_unlink(occupied), ERR_OK, "remove target");
    ASSERT_EQ(vfs_rmdir(dir), ERR_OK, "remove source fixture directory");
    ASSERT_EQ(vfs_rmdir(other), ERR_OK, "remove other fixture directory");
    kprintf("[TEST] sfs_rename: PASS\n");
    return TEST_PASS;
}

/* ============================================================
 * Test 4: Hard link and symlink
 *
 * Creates an original file, creates a hard link and a
 * symlink, reads through each, verifies content matches.
 * ============================================================ */
static int test_sfs_links(void) {
    const char* orig = "/__test_orig.txt";
    const char* hard = "/__test_hard.txt";
    const char* soft = "/__test_soft.txt";
    const char* text = "link me please";
    uint8_t rbuf[32];
    char linkbuf[64];

    int e = vfs_create(orig, 0);
    ASSERT_TRUE(e >= 0, "vfs_create original");

    int fd = vfs_open(orig, O_WRONLY);
    ASSERT_TRUE(fd >= 0, "vfs_open original");
    vfs_write(fd, text, 14);
    vfs_close(fd);

    /* Hard link */
    e = vfs_link(orig, hard);
    ASSERT_TRUE(e == 0, "vfs_link (hard)");

    fd = vfs_open(hard, O_RDONLY);
    ASSERT_TRUE(fd >= 0, "vfs_open hard link");
    kmemset(rbuf, 0, sizeof(rbuf));
    vfs_read(fd, rbuf, sizeof(rbuf));
    ASSERT_EQ(kmemcmp(rbuf, text, 14), 0, "hard link data");
    vfs_close(fd);

    /* Symlink */
    e = vfs_symlink(orig, soft);
    ASSERT_TRUE(e == 0, "vfs_symlink");

    fd = vfs_open(soft, O_RDONLY);
    ASSERT_TRUE(fd >= 0, "vfs_open symlink");
    kmemset(rbuf, 0, sizeof(rbuf));
    vfs_read(fd, rbuf, sizeof(rbuf));
    ASSERT_EQ(kmemcmp(rbuf, text, 14), 0, "symlink data");
    vfs_close(fd);

    /* Read symlink target (SFS returns 0 on success, not length) */
    kmemset(linkbuf, 0, sizeof(linkbuf));
    int rl = vfs_readlink(soft, linkbuf, sizeof(linkbuf));
    ASSERT_TRUE(rl >= 0, "vfs_readlink");
    ASSERT_EQ(kstrncmp(linkbuf, orig, kstrlen(orig)), 0, "symlink target mismatch");

    vfs_unlink(soft);
    vfs_unlink(hard);
    vfs_unlink(orig);

    kprintf("[TEST] sfs_links: PASS\n");
    return TEST_PASS;
}

/* ============================================================
 * Test 5: stat a file
 *
 * Creates a file, writes data, stats it, verifies size.
 * ============================================================ */
static int test_sfs_stat(void) {
    const char* path = "/__test_stat.txt";
    const char* text = "size check";
    vfs_stat_t st;

    int e = vfs_create(path, 0);
    ASSERT_TRUE(e >= 0, "vfs_create for stat");

    int fd = vfs_open(path, O_WRONLY);
    ASSERT_TRUE(fd >= 0, "vfs_open for stat");
    vfs_write(fd, text, 10);
    vfs_close(fd);

    kmemset(&st, 0, sizeof(st));
    e = vfs_stat(path, &st);
    ASSERT_TRUE(e == 0, "vfs_stat");
    ASSERT_EQ(st.size, (uint64_t)10, "stat size mismatch");

    vfs_unlink(path);

    kprintf("[TEST] sfs_stat: PASS\n");
    return TEST_PASS;
}

/* ============================================================
 * Test 6: VFS/SFS error paths
 *
 * Tests error handling: open nonexistent file, stat
 * nonexistent path, readlink on non-symlink, link to
 * nonexistent. Guards error-propagation correctness.
 * ============================================================ */
static int test_sfs_error_paths(void) {
    int fd = vfs_open("/__nonexistent_file_xyz", O_RDONLY);
    ASSERT_TRUE(fd < 0, "vfs_open nonexistent should fail");

    vfs_stat_t st;
    int e = vfs_stat("/__nonexistent_file_xyz", &st);
    ASSERT_NE(e, 0, "vfs_stat nonexistent should fail");

    char linkbuf[64];
    kmemset(linkbuf, 0, sizeof(linkbuf));
    e = vfs_readlink("/__nonexistent_file_xyz", linkbuf, sizeof(linkbuf));
    ASSERT_NE(e, 0, "vfs_readlink nonexistent should fail");

    /* Readlink on a regular file (not a symlink) should fail */
    const char* path = "/__test_regfile.txt";
    e = vfs_create(path, 0);
    ASSERT_TRUE(e >= 0, "vfs_create for error test");
    e = vfs_readlink(path, linkbuf, sizeof(linkbuf));
    ASSERT_NE(e, 0, "vfs_readlink on non-symlink should fail");
    vfs_unlink(path);

    /* Link to nonexistent target should fail */
    e = vfs_link("/__nonexistent_target", "/__nonexistent_link");
    ASSERT_NE(e, 0, "vfs_link to nonexistent target should fail");

    kprintf("[TEST] sfs_error_paths: PASS\n");
    return TEST_PASS;
}

/* Entry 7 crosses a 512-byte sector (7 * 68 = 476). */
static int test_sfs_readdir_cross_block(void) {
    const char* dir_path = "/__test_list";
    char path[] = "/__test_list/file0";
    ASSERT_TRUE(vfs_mkdir(dir_path) >= 0, "create listing directory");
    for (unsigned i = 0; i < 9; i++) {
        path[sizeof(path) - 2] = '0' + i;
        ASSERT_TRUE(vfs_create(path, 0) >= 0, "create listing entry");
        int fd = vfs_open(path, O_WRONLY);
        ASSERT_TRUE(fd >= 0, "open listing entry");
        ASSERT_EQ(vfs_write(fd, "123456789", i + 1), i + 1, "write listing entry");
        vfs_close(fd);
    }
    vfs_node_t* dir = vfs_find(dir_path);
    ASSERT_TRUE(dir && dir->fs && dir->fs->ops && dir->fs->ops->readdir, "find listing directory");
    for (unsigned i = 0; i < 9; i++) {
        vfs_node_t* child = NULL;
        ASSERT_EQ(dir->fs->ops->readdir(dir, i, &child), 0, "read entry");
        ASSERT_TRUE(child != NULL, "listing child exists");
        char expected[] = "file0";
        expected[4] = '0' + i;
        ASSERT_EQ(kstrcmp(child->name, expected), 0, "listing name");
        ASSERT_EQ(child->size, i + 1, "listing size");
        if (child->destructor) child->destructor(child->private_data);
        kfree(child);
    }
    vfs_node_t* child = NULL;
    ASSERT_NE(dir->fs->ops->readdir(dir, 9, &child), 0, "listing end");
    for (unsigned i = 0; i < 9; i++) {
        path[sizeof(path) - 2] = '0' + i;
        ASSERT_EQ(vfs_unlink(path), 0, "remove listing entry");
    }
    ASSERT_EQ(vfs_rmdir(dir_path), 0, "remove listing directory");
    kprintf("[TEST] sfs_readdir_cross_block: PASS\n");
    return TEST_PASS;
}

static int test_sfs_inode_owner_layout(void) {
    uint8_t sector[SFS_BLOCK_SIZE], legacy[SFS_BLOCK_SIZE];
    kmemset(sector, 0xa5, sizeof(sector));
    kmemcpy(legacy, sector, sizeof(legacy));
    sfs_inode_t inode = {.type = SFS_TYPE_FILE, .mode = 0600, .size = 42,
                         .uid = 0x12345678, .gid = 0x90abcdef};
    sfs_inode_t loaded;
    sfs_inode_encode(SFS_MAGIC_OWNERS, sector, SFS_INODES_PER_BLOCK - 1, &inode);
    sfs_inode_encode(SFS_MAGIC, legacy, SFS_INODES_PER_BLOCK - 1, &inode);
    ASSERT_EQ(kmemcmp(sector, legacy, SFS_OWNER_TABLE_OFFSET), 0, "legacy inode bytes");
    ASSERT_EQ(sector[SFS_OWNER_TABLE_OFFSET + (SFS_INODES_PER_BLOCK - 1) * 8 - 1], 0xa5,
              "previous owner is untouched");
    ASSERT_EQ(sector[SFS_OWNER_TABLE_OFFSET + SFS_INODES_PER_BLOCK * 8], 0xa5,
              "unused padding is untouched");
    sfs_inode_decode(SFS_MAGIC_OWNERS, sector, SFS_INODES_PER_BLOCK - 1, &loaded);
    ASSERT_EQ(loaded.uid, inode.uid, "v3 UID round-trip");
    ASSERT_EQ(loaded.gid, inode.gid, "v3 GID round-trip");
    ASSERT_EQ(loaded.size, inode.size, "size round-trip");
    sfs_inode_decode(SFS_MAGIC, sector, SFS_INODES_PER_BLOCK - 1, &loaded);
    ASSERT_EQ(loaded.uid | loaded.gid, 0, "v2 ignores padding");
    sfs_inode_decode(SFS_MAGIC_V1, sector, SFS_INODES_PER_BLOCK - 1, &loaded);
    ASSERT_EQ(loaded.uid | loaded.gid, 0, "v1 ignores padding");
    kprintf("[TEST] sfs_inode_owner_layout: PASS\n");
    return TEST_PASS;
}

/* Distinct inodes share journal and bitmap sectors. Start their writers
 * together and check each complete stream after closing all write handles. */
#define SFS_WRITER_ROUNDS 8
#define SFS_WRITER_CHUNK 128
static unsigned writer_gate;
static const char* writer_paths[] = {
    "/__journal-writer-0", "/__journal-writer-1",
    "/__journal-writer-2", "/__journal-writer-3",
};
static uint8_t writer_byte(unsigned who, unsigned round, unsigned pos) {
    return (uint8_t)(19 * who + 13 * round + pos);
}
static void sfs_journal_writer(void* arg) {
    unsigned who = (unsigned)(uintptr_t)arg;
    while (!__atomic_load_n(&writer_gate, __ATOMIC_ACQUIRE))
        thread_yield();
    uint8_t data[SFS_WRITER_CHUNK];
    int fd = vfs_open(writer_paths[who], O_WRONLY);
    if (fd < 0) thread_exit(1);
    for (unsigned i = 0; i < SFS_WRITER_ROUNDS; i++) {
        for (unsigned j = 0; j < sizeof data; j++)
            data[j] = writer_byte(who, i, j);
        if (vfs_write(fd, data, sizeof data) != (int64_t)sizeof data) {
            vfs_close(fd);
            thread_exit(1);
        }
        thread_yield();
    }
    vfs_close(fd);
    thread_exit(0);
}

static int test_sfs_concurrent_journal(void) {
    unsigned cpus = smp_enabled ? smp_nr_cpus() : 1;
    enum { WRITERS = sizeof writer_paths / sizeof writer_paths[0] };
    thread_completion_t* handles[WRITERS] = {0};
    unsigned made = 0, files = 0;
    int ok = 1;
    __atomic_store_n(&writer_gate, 0, __ATOMIC_RELAXED);
    for (; files < WRITERS; files++) {
        if (vfs_create(writer_paths[files], 0) < 0) { ok = 0; break; }
    }
    if (ok) {
        for (; made < WRITERS; made++) {
            thread_t* t = thread_create_joinable(sfs_journal_writer, (void*)(uintptr_t)made,
                                                 THREAD_DEF_PRIO, "sfs-journal-w", &handles[made]);
            if (!t) { ok = 0; break; }
            if (cpus > 1) sched_set_thread_affinity(t, 1ULL << (made % cpus));
            sched_add_thread(t);
        }
    }
    __atomic_store_n(&writer_gate, 1, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < made; i++) {
        int exit_code = -1;
        if (thread_join(&handles[i], &exit_code) || exit_code) ok = 0;
        thread_join_discard(&handles[i]);
    }
    for (unsigned i = 0; i < files; i++) {
        int fd = vfs_open(writer_paths[i], O_RDONLY);
        if (fd >= 0) {
            uint8_t data[SFS_WRITER_CHUNK];
            for (unsigned r = 0; r < SFS_WRITER_ROUNDS; r++) {
                if (vfs_read(fd, data, sizeof data) != (int64_t)sizeof data) {
                    ok = 0;
                    break;
                }
                for (unsigned j = 0; j < sizeof data; j++)
                    if (data[j] != writer_byte(i, r, j)) ok = 0;
            }
            if (vfs_read(fd, data, 1) != 0) ok = 0;
            vfs_close(fd);
        } else ok = 0;
        if (vfs_unlink(writer_paths[i])) ok = 0;
    }
    kprintf("[TEST] sfs_concurrent_journal: %s (%u CPU(s), %u writers)\n",
            ok ? "PASS" : "FAIL", cpus, made);
    return ok ? TEST_PASS : TEST_FAIL;
}

static int test_sfs_rename_local(void) {
    static const char dir[] = "/__rename-safe";
    char path[] = "/__rename-safe/item0";
    ASSERT_TRUE(vfs_mkdir(dir) >= 0, "rename fixture directory");
    /* Exercise the real mkdir mode before the explicitly private cases.
     * V2 installer filesystems create this directory with on-disk 0644. */
    ASSERT_TRUE(vfs_create("/__rename-safe/created", 0) >= 0, "create in fresh directory");
    ASSERT_EQ(vfs_rename_local(dir, "created", "item0"), 0, "rename in fresh directory");
    ASSERT_TRUE(!vfs_find_nofollow("/__rename-safe/created"), "fresh rename removes old name");
    ASSERT_EQ(vfs_chmod(dir, 0400), 0, "non-writable directory");
    ASSERT_EQ(vfs_rename_local(dir, "missing", "new"), ERR_PERM, "refuse non-writable directory");
    ASSERT_EQ(vfs_chmod(dir, 0700), 0, "private rename directory");
    for (unsigned i = 1; i < 8; i++) {
        path[sizeof(path)-2] = (char)('0'+i);
        ASSERT_TRUE(vfs_create(path, 0) >= 0, "eight live identical-size directory entries");
    }
    /* Entry 7 starts at byte 476 and its name straddles the two sectors. */
    int fd = vfs_open(path, O_RDWR);
    ASSERT_TRUE(fd >= 0, "open source before renaming");
    ASSERT_EQ(vfs_write(fd, "unchanged", 9), 9, "write source");
    ASSERT_EQ(vfs_lseek(fd, 0, 0), 0, "seek source");
    vfs_stat_t opened, moved;
    ASSERT_EQ(vfs_stat(path, &opened), 0, "stat original inode");
    ASSERT_EQ(vfs_rename_local(dir, "item7", "item0"), ERR_EXIST, "no clobber");
    ASSERT_EQ(vfs_symlink("/__does-not-exist", "/__rename-safe/dangling"), 0, "dangling target");
    ASSERT_EQ(vfs_rename_local(dir, "item7", "dangling"), ERR_EXIST, "no clobber dangling link");
    ASSERT_EQ(vfs_rename_local(dir, "dangling", "never"), ERR_INVAL, "refuse symlink source");
    ASSERT_EQ(vfs_rename_local(dir, "item7", "../escape"), ERR_INVAL, "refuse path");
    ASSERT_TRUE(vfs_mkdir("/__rename-safe/sub") >= 0, "child directory");
    ASSERT_EQ(vfs_rename_local(dir, "sub", "newdir"), ERR_INVAL, "refuse directory");
    ASSERT_EQ(vfs_chmod(dir, 0777), 0, "shared directory");
    ASSERT_EQ(vfs_rename_local(dir, "item7", "no"), ERR_PERM, "refuse shared directory");
    ASSERT_EQ(vfs_chmod(dir, 0700), 0, "restore private directory");
    ASSERT_EQ(vfs_rename_local(dir, "item7",
              "replacement-name-longer-than-the-first-sector"), 0, "rename two-sector name");
    ASSERT_TRUE(!vfs_find_nofollow(path), "invalidate cached old name");
    const char* new_path = "/__rename-safe/replacement-name-longer-than-the-first-sector";
    ASSERT_EQ(vfs_stat(new_path, &moved), 0, "new path");
    ASSERT_EQ(opened.inode, moved.inode, "same inode");
    char value[9];
    ASSERT_EQ(vfs_read(fd, value, sizeof value), (int64_t)sizeof value, "old descriptor read");
    ASSERT_EQ(kmemcmp(value, "unchanged", sizeof value), 0, "unchanged bytes");
    vfs_close(fd);
    for (unsigned i = 0; i < 7; i++) {
        path[sizeof(path)-2] = (char)('0'+i);
        ASSERT_EQ(vfs_unlink(path), 0, "sibling intact");
    }
    ASSERT_EQ(vfs_unlink(new_path), 0, "remove moved");
    ASSERT_EQ(vfs_unlink("/__rename-safe/dangling"), 0, "remove test link");
    ASSERT_EQ(vfs_rmdir("/__rename-safe/sub"), 0, "remove child");
    ASSERT_EQ(vfs_rmdir(dir), 0, "remove fixture");
    kprintf("[TEST] sfs_rename_local: PASS\n");
    return TEST_PASS;
}

int sfs_test_mutation_finish_error(void);

/* A mode update should preserve the inode, ownership, timestamps and data. */
static int test_sfs_chmod_preserves_inode(void) {
    const char* path = "/__chmod-inode.txt";
    const char payload[] = "data survives two mode changes";
    ASSERT_TRUE(vfs_create(path, 0) >= 0, "create chmod fixture");
    int fd = vfs_open(path, O_WRONLY);
    ASSERT_TRUE(fd >= 0, "open chmod fixture");
    int64_t written = vfs_write(fd, payload, sizeof(payload));
    vfs_close(fd);
    ASSERT_EQ(written, sizeof(payload), "write chmod fixture");

    vfs_stat_t before, after;
    ASSERT_EQ(vfs_stat(path, &before), ERR_OK, "stat original inode");
    static const uint32_t modes[] = { 0600, 0444 };
    for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        ASSERT_EQ(vfs_chmod(path, modes[i]), ERR_OK, "apply new mode");
        ASSERT_EQ(vfs_stat(path, &after), ERR_OK, "stat updated inode");
        ASSERT_EQ(after.mode, (before.mode & ~0xFFFFU) | modes[i], "only permission mode changed");
        ASSERT_EQ(after.inode, before.inode, "same inode");
        ASSERT_EQ(after.size, before.size, "same size");
        ASSERT_EQ(after.uid, before.uid, "same owner");
        ASSERT_EQ(after.gid, before.gid, "same group");
        ASSERT_EQ(after.fs_flags, before.fs_flags, "same fs flags");
        ASSERT_EQ(after.mtime, before.mtime, "same contents timestamp");
    }
    char bytes[sizeof(payload)];
    fd = vfs_open(path, O_RDONLY);
    ASSERT_TRUE(fd >= 0, "read-only open after chmod");
    int64_t received = vfs_read(fd, bytes, sizeof(bytes));
    vfs_close(fd);
    ASSERT_EQ(received, sizeof(payload), "same byte count");
    ASSERT_EQ(kmemcmp(bytes, payload, sizeof(bytes)), 0, "same bytes");
    ASSERT_EQ(vfs_unlink(path), ERR_OK, "remove chmod fixture");
    kprintf("[TEST] sfs_chmod_preserves_inode: PASS\n");
    return TEST_PASS;
}

/* Regular-file descriptions share position and status, not descriptor flags. */
static int test_sfs_regular_dup(void) {
    const char* path = "/__test_regular_dup";
    int primary = vfs_open(path, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC);
    ASSERT_TRUE(primary >= 0, "open regular test file");
    ASSERT_EQ(vfs_write(primary, "abcd", 4), 4, "write test file");
    ASSERT_EQ(vfs_lseek(primary, 0, VFS_SEEK_SET), 0, "rewind shared position");
    int peer = vfs_dup_fd(primary, -1, 0);
    int independent = vfs_open(path, O_RDONLY);
    ASSERT_TRUE(peer >= 0 && independent >= 0, "dup and independent open");
    ASSERT_EQ(vfs_fcntl_fd(primary, 1, 0), VFS_FD_CLOEXEC, "original CLOEXEC");
    ASSERT_EQ(vfs_fcntl_fd(peer, 1, 0), 0, "dup clears CLOEXEC");
    ASSERT_EQ(vfs_dup_fd(primary, primary, 0), primary, "self dup2 is no-op");
    ASSERT_EQ(vfs_fcntl_fd(primary, 1, 0), VFS_FD_CLOEXEC, "self dup2 keeps CLOEXEC");
    ASSERT_EQ(vfs_fcntl_fd(peer, 4, O_APPEND | O_NONBLOCK), 0, "change shared status");
    ASSERT_EQ(vfs_fcntl_fd(primary, 3, 0) & (O_APPEND | O_NONBLOCK),
              O_APPEND | O_NONBLOCK, "original sees status");
    ASSERT_EQ(vfs_fcntl_fd(independent, 3, 0) & (O_APPEND | O_NONBLOCK), 0, "independent status");
    char byte = 0;
    ASSERT_EQ(vfs_read(primary, &byte, 1), 1, "read first byte");
    ASSERT_EQ(byte, 'a', "first byte");
    ASSERT_EQ(vfs_read(peer, &byte, 1), 1, "read through dup");
    ASSERT_EQ(byte, 'b', "dup advances position");
    ASSERT_EQ(vfs_read(independent, &byte, 1), 1, "read independent open");
    ASSERT_EQ(byte, 'a', "independent position");
    uint64_t old_cookie = vfs_poll_cookie(independent, NULL);
    ASSERT_TRUE(old_cookie != 0, "original slot generation");
    ASSERT_EQ(vfs_dup_fd(peer, independent, 0), independent, "dup2 replaces other description");
    ASSERT_TRUE(!vfs_poll_matches(independent, old_cookie), "replacement generation differs");
    ASSERT_EQ(vfs_close(primary), ERR_OK, "close original descriptor");
    ASSERT_EQ(vfs_close(peer), ERR_OK, "close first alias");
    ASSERT_EQ(vfs_read(independent, &byte, 1), 1, "final alias still live");
    ASSERT_EQ(byte, 'c', "final alias keeps position");
    ASSERT_EQ(vfs_close(independent), ERR_OK, "close final alias");
    ASSERT_EQ(vfs_unlink(path), ERR_OK, "remove fixture");
    kprintf("[TEST] sfs_regular_dup: PASS\n");
    return TEST_PASS;
}

void sfs_self_test(void) {
    kprintf("[TEST] === SFS self-tests ===\n");

    int pass = 0, fail = 0;
    if (test_sfs_create_write_read() == TEST_PASS) pass++; else fail++;
    if (test_sfs_mkdir_and_file() == TEST_PASS) pass++; else fail++;
    if (test_sfs_rename() == TEST_PASS) pass++; else fail++;
    if (test_sfs_links() == TEST_PASS) pass++; else fail++;
    if (test_sfs_stat() == TEST_PASS) pass++; else fail++;
    if (test_sfs_error_paths() == TEST_PASS) pass++; else fail++;

    if (test_sfs_readdir_cross_block() == TEST_PASS) pass++; else fail++;
    if (test_sfs_inode_owner_layout() == TEST_PASS) pass++; else fail++;
    if (test_sfs_concurrent_journal() == TEST_PASS) pass++; else fail++;
    if (test_sfs_rename_local() == TEST_PASS) pass++; else fail++;
    if (sfs_test_mutation_finish_error() == TEST_PASS) pass++; else fail++;
    if (test_sfs_chmod_preserves_inode() == TEST_PASS) pass++; else fail++;
    if (test_sfs_regular_dup() == TEST_PASS) pass++; else fail++;

    kprintf("[TEST] === Results: %d pass, %d fail ===\n", pass, fail);
}

#endif /* SFS_SELF_TEST */
