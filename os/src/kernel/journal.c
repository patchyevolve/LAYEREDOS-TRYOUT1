#include "kernel.h"
#include "journal.h"
#include "block.h"

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t seq;
    uint32_t head;
    uint32_t tail;
    uint32_t flags;
    uint8_t  pad[488];
    uint32_t checksum;
} jsb_t;

/* DATA entry descriptor. The full 512-byte copy of the target block is
 * stored in the raw slot immediately following this descriptor, so a DATA
 * entry consumes 2 journal slots. This journals the complete block (the old
 * in-entry data[496] payload silently dropped the last 16 bytes). */
typedef struct __attribute__((packed)) {
    uint32_t type;
    uint32_t seq;
    uint32_t block;
    uint8_t  pad[496];
    uint32_t checksum;
} jent_data_t;

typedef struct __attribute__((packed)) {
    uint32_t type;
    uint32_t seq;
    uint8_t  pad[500];
    uint32_t checksum;
} jent_commit_t;

#define JENT_DATA 2
#define JENT_COMMIT 3

static uint32_t journal_checksum(const uint32_t* p, int count) {
    uint32_t c = JOURNAL_CHECKSUM_SEED;
    for (int i = 0; i < count; i++) c ^= p[i];
    return c;
}

#define JENT_DATA_WORDS  (sizeof(jent_data_t) / 4 - 1)
#define JENT_COMMIT_WORDS (sizeof(jent_commit_t) / 4 - 1)
#define JSB_WORDS        (sizeof(jsb_t) / 4 - 1)

static int jent_next(int i) {
    return (i + 1) % JENT_COUNT;
}

static int jspace(jsb_t* jsb) {
    if (jsb->head == jsb->tail) return JENT_COUNT - 1;
    if (jsb->tail > jsb->head)
        return JENT_COUNT - 1 - (int)(jsb->tail - jsb->head);
    return (int)(jsb->head - jsb->tail) - 1;
}

err_t journal_init(block_dev_t* bdev, uint32_t start) {
    jsb_t jsb;
    kmemset(&jsb, 0, sizeof(jsb));
    jsb.magic = JOURNAL_MAGIC;
    jsb.seq = 1;
    jsb.head = 0;
    jsb.tail = 0;
    jsb.flags = 0;
    jsb.checksum = journal_checksum((const uint32_t*)&jsb, JSB_WORDS);
    err_t e = bdev->write(bdev, JSB_BLOCK(start), 1, &jsb);
    if (e) return e;
    kprintf("[JOURNAL] Initialised at block %u (%u slots)\n", start, JENT_COUNT);
    return ERR_OK;
}

err_t journal_recover(block_dev_t* bdev, uint32_t start, int* was_dirty) {
    jsb_t jsb;
    err_t e = bdev->read(bdev, JSB_BLOCK(start), 1, &jsb);
    if (e) return e;
    if (jsb.magic != JOURNAL_MAGIC) {
        kprintf("[JOURNAL] No valid JSB, skipping recovery\n");
        if (was_dirty) *was_dirty = 0;
        return ERR_OK;
    }

    /* Verify JSB checksum */
    {
        uint32_t stored_cs = jsb.checksum;
        jsb.checksum = 0;
        if (journal_checksum((const uint32_t*)&jsb, JSB_WORDS) != stored_cs) {
            kprintf("[JOURNAL] JSB checksum mismatch, journal may be corrupt\n");
            jsb.head = 0;
            jsb.tail = 0;
            jsb.checksum = stored_cs;
        }
        jsb.checksum = stored_cs;
    }

    int recovered = 0;
    int i = (int)jsb.head;
    while (i != (int)jsb.tail) {
        uint8_t buf[BLOCK_SIZE];
        e = bdev->read(bdev, JENT_BLOCK(start, i), 1, buf);
        if (e) return e;

        jent_data_t* de = (jent_data_t*)buf;
        uint32_t type = de->type;
        uint32_t seq = de->seq;

        /* Verify entry checksum */
        uint32_t stored_cs = de->checksum;
        de->checksum = 0;
        uint32_t calc_cs = 0;
        if (type == JENT_DATA) {
            calc_cs = journal_checksum((const uint32_t*)de, JENT_DATA_WORDS);
        } else if (type == JENT_COMMIT) {
            calc_cs = journal_checksum((const uint32_t*)de, JENT_COMMIT_WORDS);
        }
        de->checksum = stored_cs;

        if (calc_cs != stored_cs) {
            kprintf("[JOURNAL] Entry %d checksum mismatch (type=%u seq=%u), skipping\n", i, type, seq);
            i = jent_next(i);
            continue;
        }

        if (type == JENT_DATA) {
            /* DATA entries span 2 slots (descriptor + raw block copy) */
            i = jent_next(jent_next(i));
            continue;
        }

        if (type == JENT_COMMIT) {
            int scan = (int)jsb.head;
            while (scan != i) {
                uint8_t sbuf[BLOCK_SIZE];
                e = bdev->read(bdev, JENT_BLOCK(start, scan), 1, sbuf);
                if (e) return e;
                jent_data_t* sde = (jent_data_t*)sbuf;
                if (sde->type == JENT_DATA && sde->seq == seq) {
                    uint8_t dblk[BLOCK_SIZE];
                    e = bdev->read(bdev, JENT_BLOCK(start, jent_next(scan)), 1, dblk);
                    if (e) return e;
                    e = bdev->write(bdev, sde->block, 1, dblk);
                    if (e) return e;
                    recovered++;
                    scan = jent_next(jent_next(scan));
                } else {
                    scan = jent_next(scan);
                }
            }
        }
        i = jent_next(i);
    }

    /* Leave the original journal reachable if any replay I/O failed.
     * Committed full-sector copies can be replayed again on retry. */
    jsb.head = jsb.tail;
    jsb.checksum = 0;
    jsb.checksum = journal_checksum((const uint32_t*)&jsb, JSB_WORDS);
    e = bdev->write(bdev, JSB_BLOCK(start), 1, &jsb);
    if (e) return e;

    if (was_dirty) *was_dirty = recovered > 0;
    if (recovered > 0)
        kprintf("[JOURNAL] Recovered %d blocks\n", recovered);
    else
        kprintf("[JOURNAL] Empty, no recovery needed\n");
    return ERR_OK;
}

err_t journal_start_txn(block_dev_t* bdev, uint32_t start, uint32_t* seq) {
    jsb_t jsb;
    err_t e = bdev->read(bdev, JSB_BLOCK(start), 1, &jsb);
    if (e) return e;
    *seq = jsb.seq;
    return ERR_OK;
}

err_t journal_log(block_dev_t* bdev, uint32_t start, uint32_t seq, uint32_t block, const void* data) {
    jsb_t jsb;
    err_t e = bdev->read(bdev, JSB_BLOCK(start), 1, &jsb);
    if (e) return e;

    /* A DATA entry uses 2 slots (descriptor + full block copy); the
       COMMIT entry that follows this txn needs 1 more. */
    if (jspace(&jsb) < 3) return ERR_NOSPACE;

    jent_data_t de;
    kmemset(&de, 0, sizeof(de));
    de.type = JENT_DATA;
    de.seq = seq;
    de.block = block;
    de.checksum = 0;
    de.checksum = journal_checksum((const uint32_t*)&de, JENT_DATA_WORDS);

    int slot = (int)jsb.tail;
    e = bdev->write(bdev, JENT_BLOCK(start, slot), 1, &de);
    if (e) return e;
    /* Raw copy of the full target block in the next slot */
    e = bdev->write(bdev, JENT_BLOCK(start, jent_next(slot)), 1, data);
    if (e) return e;

    /* Barrier: flush both journal entry slots before updating JSB */
    e = block_flush(bdev, JENT_BLOCK(start, slot), 1);
    if (e) return e;
    e = block_flush(bdev, JENT_BLOCK(start, jent_next(slot)), 1);
    if (e) return e;

    jsb.tail = (uint32_t)jent_next(jent_next((int)jsb.tail));
    jsb.checksum = 0;
    jsb.checksum = journal_checksum((const uint32_t*)&jsb, JSB_WORDS);
    e = bdev->write(bdev, JSB_BLOCK(start), 1, &jsb);
    if (e) return e;
    return ERR_OK;
}

err_t journal_commit(block_dev_t* bdev, uint32_t start, uint32_t seq) {
    jsb_t jsb;
    err_t e = bdev->read(bdev, JSB_BLOCK(start), 1, &jsb);
    if (e) return e;

    if (jspace(&jsb) < 1) return ERR_NOSPACE;

    jent_commit_t ce;
    kmemset(&ce, 0, sizeof(ce));
    ce.type = JENT_COMMIT;
    ce.seq = seq;
    ce.checksum = journal_checksum((const uint32_t*)&ce, JENT_COMMIT_WORDS);

    int slot = (int)jsb.tail;
    e = bdev->write(bdev, JENT_BLOCK(start, slot), 1, &ce);
    if (e) return e;

    /* Barrier: ensure commit entry is on storage before JSB update */
    e = block_flush(bdev, JENT_BLOCK(start, slot), 1);
    if (e) return e;

    jsb.tail = (uint32_t)jent_next((int)jsb.tail);
    jsb.seq = seq + 1;
    jsb.checksum = 0;
    jsb.checksum = journal_checksum((const uint32_t*)&jsb, JSB_WORDS);
    e = bdev->write(bdev, JSB_BLOCK(start), 1, &jsb);
    if (e) return e;
    return ERR_OK;
}

/* Unlike journal_log(), this does not advance tail for each DATA record.
 * All records plus the COMMIT become reachable in one superblock write.
 * Before publication, errors leave the original on-disk transaction intact
 * (unreachable journal slots can safely be reused). No home block is touched. */
err_t journal_publish_metadata(block_dev_t* bdev, uint32_t start,
                               const uint32_t* targets, const void* sectors,
                               uint32_t count) {
    if (!bdev || !bdev->read || !bdev->write || bdev->block_size != BLOCK_SIZE ||
        (uint64_t)start + JOURNAL_BLOCKS > bdev->block_count ||
        !targets || !sectors || !count || count > 2) return ERR_INVAL;
    for (uint32_t i = 0; i < count; i++) {
        if (targets[i] >= start || (i && targets[0] == targets[i])) return ERR_INVAL;
    }
    jsb_t jsb;
    err_t err = bdev->read(bdev, JSB_BLOCK(start), 1, &jsb);
    if (err) return err;
    if (jsb.magic != JOURNAL_MAGIC || jsb.head >= JENT_COUNT ||
        jsb.tail >= JENT_COUNT ||
        jsb.checksum != journal_checksum((const uint32_t*)&jsb, JSB_WORDS))
        return ERR_IO;
    if (jsb.head != jsb.tail) return ERR_BUSY;

    uint32_t slot = jsb.tail;
    for (uint32_t i = 0; i < count; i++) {
        jent_data_t entry;
        kmemset(&entry, 0, sizeof entry);
        entry.type = JENT_DATA;
        entry.seq = jsb.seq;
        entry.block = targets[i];
        entry.checksum = journal_checksum((const uint32_t*)&entry, JENT_DATA_WORDS);
        err = bdev->write(bdev, JENT_BLOCK(start, slot), 1, &entry);
        if (err) return err;
        slot = (uint32_t)jent_next((int)slot);
        err = bdev->write(bdev, JENT_BLOCK(start, slot), 1,
                          (const uint8_t*)sectors + i * BLOCK_SIZE);
        if (err) return err;
        slot = (uint32_t)jent_next((int)slot);
    }
    jent_commit_t commit;
    kmemset(&commit, 0, sizeof commit);
    commit.type = JENT_COMMIT;
    commit.seq = jsb.seq;
    commit.checksum = journal_checksum((const uint32_t*)&commit, JENT_COMMIT_WORDS);
    err = bdev->write(bdev, JENT_BLOCK(start, slot), 1, &commit);
    if (err) return err;
    jsb.tail = (uint32_t)jent_next((int)slot);
    jsb.seq++;
    jsb.checksum = journal_checksum((const uint32_t*)&jsb, JSB_WORDS);
    return bdev->write(bdev, JSB_BLOCK(start), 1, &jsb);
}

err_t journal_checkpoint(block_dev_t* bdev, uint32_t start) {
    jsb_t jsb;
    err_t e = bdev->read(bdev, JSB_BLOCK(start), 1, &jsb);
    if (e) return e;

    if (jsb.head == jsb.tail) return ERR_OK;

    /* Pass 1: find the slot after the last COMMIT entry.
     * DATA entries span 2 slots — never parse the raw data slot
     * as an entry (its bytes could alias any type value). */
    uint32_t scan = jsb.head;
    uint32_t last_commit = jsb.head;
    while (scan != jsb.tail) {
        uint8_t buf[BLOCK_SIZE];
        e = bdev->read(bdev, JENT_BLOCK(start, scan), 1, buf);
        if (e) return e;
        uint32_t* hdr = (uint32_t*)buf;
        if (hdr[0] == JENT_COMMIT) {
            last_commit = (uint32_t)jent_next((int)scan);
        }
        if (hdr[0] == JENT_DATA)
            scan = (uint32_t)jent_next(jent_next((int)scan));
        else
            scan = (uint32_t)jent_next((int)scan);
    }

    if (last_commit == jsb.head) return ERR_OK;

    /* Pass 2: replay every committed data entry to its final block
     * (full 512-byte copy from the raw slot) and force it to storage
     * BEFORE dropping the journal entry. Only advance head once the
     * replay is complete, so a crash mid-checkpoint leaves the journal
     * intact for recovery. */
    scan = jsb.head;
    while (scan != last_commit) {
        uint8_t buf[BLOCK_SIZE];
        e = bdev->read(bdev, JENT_BLOCK(start, scan), 1, buf);
        if (e) return e;
        uint32_t* hdr = (uint32_t*)buf;
        if (hdr[0] == JENT_DATA) {
            uint8_t dblk[BLOCK_SIZE];
            jent_data_t* de = (jent_data_t*)buf;
            e = bdev->read(bdev, JENT_BLOCK(start, jent_next((int)scan)), 1, dblk);
            if (e) return e;
            e = bdev->write(bdev, de->block, 1, dblk);
            if (e) return e;
            e = block_flush(bdev, de->block, 1);
            if (e) return e;
            scan = (uint32_t)jent_next(jent_next((int)scan));
        } else {
            scan = (uint32_t)jent_next((int)scan);
        }
    }

    jsb.head = last_commit;
    jsb.checksum = 0;
    jsb.checksum = journal_checksum((const uint32_t*)&jsb, JSB_WORDS);
    return bdev->write(bdev, JSB_BLOCK(start), 1, &jsb);
}
