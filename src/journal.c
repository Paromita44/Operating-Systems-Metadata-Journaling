#define _XOPEN_SOURCE 500
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FS_MAGIC 0x56534653U
#define JOURNAL_MAGIC 0x4A524E4C

#define BLOCK_SIZE        4096U
#define INODE_SIZE         128U
#define JOURNAL_BLOCK_IDX    1U
#define JOURNAL_BLOCKS      16U
#define INODE_BLOCKS         2U
#define DATA_BLOCKS         64U
#define INODE_BMAP_IDX     (JOURNAL_BLOCK_IDX + JOURNAL_BLOCKS)
#define DATA_BMAP_IDX      (INODE_BMAP_IDX + 1U)
#define INODE_START_IDX    (DATA_BMAP_IDX + 1U)
#define DATA_START_IDX     (INODE_START_IDX + INODE_BLOCKS)
#define TOTAL_BLOCKS       (DATA_START_IDX + DATA_BLOCKS)
#define DIRECT_POINTERS     8U
#define DEFAULT_IMAGE "vsfs.img"

#define REC_DATA   1
#define REC_COMMIT 2
#define NAME_LEN 28
#define JOURNAL_SIZE (JOURNAL_BLOCKS * BLOCK_SIZE)

struct superblock {
    uint32_t magic;
    uint32_t block_size;
    uint32_t total_blocks;
    uint32_t inode_count;
    uint32_t journal_block;
    uint32_t inode_bitmap;
    uint32_t data_bitmap;
    uint32_t inode_start;
    uint32_t data_start;
    uint8_t  _pad[128 - 9 * 4];
};

struct inode {
    uint16_t type;
    uint16_t links;
    uint32_t size;
    uint32_t direct[DIRECT_POINTERS];
    uint32_t ctime;
    uint32_t mtime;
    uint8_t _pad[128 - (2 + 2 + 4 + DIRECT_POINTERS * 4 + 4 + 4)];
};

struct dirent {
    uint32_t inode;
    char name[NAME_LEN];
};

struct journal_header {
    uint32_t magic;
    uint32_t nbytes_used;
};

struct rec_header {
    uint16_t type;
    uint16_t size;
};

struct data_record {
    struct rec_header hdr;
    uint32_t block_no;
    uint8_t  data[BLOCK_SIZE];
};

struct commit_record {
    struct rec_header hdr;
};

_Static_assert(sizeof(struct superblock) == 128, "superblock must be 128 bytes");
_Static_assert(sizeof(struct inode) == 128, "inode must be 128 bytes");
_Static_assert(sizeof(struct dirent) == 32, "dirent must be 32 bytes");
_Static_assert(sizeof(struct data_record) == 4104, "data record must be 4104 bytes");

static void die(const char *msg) {
    perror(msg);
    exit(EXIT_FAILURE);
}

static void pread_block(int fd, uint32_t block_index, void *buf) {
    off_t offset = (off_t)block_index * BLOCK_SIZE;
    ssize_t n = pread(fd, buf, BLOCK_SIZE, offset);
    if (n != (ssize_t)BLOCK_SIZE) {
        die("pread");
    }
}

static void pwrite_block(int fd, uint32_t block_index, const void *buf) {
    off_t offset = (off_t)block_index * BLOCK_SIZE;
    ssize_t n = pwrite(fd, buf, BLOCK_SIZE, offset);
    if (n != (ssize_t)BLOCK_SIZE) {
        die("pwrite");
    }
}

static int bitmap_test(const uint8_t *bitmap, uint32_t index) {
    return (bitmap[index / 8] >> (index % 8)) & 0x1;
}

static void bitmap_set(uint8_t *bitmap, uint32_t index) {
    bitmap[index / 8] |= (uint8_t)(1U << (index % 8));
}

static int find_free_inode(const uint8_t *inode_bitmap, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        if (!bitmap_test(inode_bitmap, i)) {
            return (int)i;
        }
    }
    return -1;
}

static int find_free_dirent(struct dirent *dirents, uint32_t max_entries) {
    for (uint32_t i = 0; i < max_entries; i++) {
        if (dirents[i].inode == 0 && dirents[i].name[0] == '\0') {
            return (int)i;
        }
    }
    return -1;
}

static int find_name(const struct dirent *dirents, uint32_t max_entries, const char *name) {
    for (uint32_t i = 0; i < max_entries; i++) {
        if (dirents[i].name[0] != '\0' && strncmp(dirents[i].name, name, NAME_LEN) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static void sync_image(int fd) {
    if (fsync(fd) != 0) {
        die("fsync");
    }
}

static void read_journal(int fd, uint8_t *journal) {
    for (uint32_t i = 0; i < JOURNAL_BLOCKS; i++) {
        pread_block(fd, JOURNAL_BLOCK_IDX + i, journal + i * BLOCK_SIZE);
    }
}

/* The header lives in the first journal block, so that block is written last:
 * the new records only become visible once they are all on disk. */
static void write_journal(int fd, const uint8_t *journal) {
    for (uint32_t i = 1; i < JOURNAL_BLOCKS; i++) {
        pwrite_block(fd, JOURNAL_BLOCK_IDX + i, journal + i * BLOCK_SIZE);
    }
    sync_image(fd);
    pwrite_block(fd, JOURNAL_BLOCK_IDX, journal);
    sync_image(fd);
}

/* Walk the journal and return the offset just after the last COMMIT record.
 * Everything beyond that offset is an unfinished transaction and is ignored. */
static uint32_t find_committed_end(const uint8_t *journal, uint32_t nbytes_used, int *txn_count) {
    uint32_t pos = sizeof(struct journal_header);
    uint32_t committed_end = pos;
    *txn_count = 0;

    while (pos + sizeof(struct rec_header) <= nbytes_used) {
        const struct rec_header *rhdr = (const struct rec_header *)(journal + pos);

        if (rhdr->type == REC_DATA && rhdr->size == sizeof(struct data_record)) {
            if (pos + sizeof(struct data_record) > nbytes_used) {
                break;
            }
            const struct data_record *drec = (const struct data_record *)rhdr;
            if (drec->block_no < INODE_BMAP_IDX || drec->block_no >= TOTAL_BLOCKS) {
                break;
            }
            pos += sizeof(struct data_record);
        } else if (rhdr->type == REC_COMMIT && rhdr->size == sizeof(struct commit_record)) {
            pos += sizeof(struct commit_record);
            committed_end = pos;
            (*txn_count)++;
        } else {
            break;
        }
    }
    return committed_end;
}

/* Read a block as it will look after 'install': the home copy, replaced by the
 * newest committed image of that block in the journal, if there is one. */
static void read_latest_block(int fd, const uint8_t *journal, uint32_t committed_end,
                              uint32_t block_no, void *buf) {
    pread_block(fd, block_no, buf);

    uint32_t pos = sizeof(struct journal_header);
    while (pos < committed_end) {
        const struct rec_header *rhdr = (const struct rec_header *)(journal + pos);
        if (rhdr->type == REC_DATA) {
            const struct data_record *drec = (const struct data_record *)rhdr;
            if (drec->block_no == block_no) {
                memcpy(buf, drec->data, BLOCK_SIZE);
            }
        }
        pos += rhdr->size;
    }
}

static void append_data_record(uint8_t *journal, uint32_t *nbytes_used,
                               uint32_t block_no, const void *block_data) {
    struct data_record *drec = (struct data_record *)(journal + *nbytes_used);
    drec->hdr.type = REC_DATA;
    drec->hdr.size = sizeof(struct data_record);
    drec->block_no = block_no;
    memcpy(drec->data, block_data, BLOCK_SIZE);
    *nbytes_used += sizeof(struct data_record);
}

static void append_commit_record(uint8_t *journal, uint32_t *nbytes_used) {
    struct commit_record *crec = (struct commit_record *)(journal + *nbytes_used);
    crec->hdr.type = REC_COMMIT;
    crec->hdr.size = sizeof(struct commit_record);
    *nbytes_used += sizeof(struct commit_record);
}

static int journal_create(int fd, const char *name) {
    if (name[0] == '\0' || strlen(name) >= NAME_LEN || strchr(name, '/') != NULL) {
        fprintf(stderr, "Invalid name: use 1 to %d characters, without '/'\n", NAME_LEN - 1);
        return 1;
    }

    /* A disk block is 4096 bytes, so read it into a full block-sized buffer. */
    _Alignas(8) uint8_t sb_block[BLOCK_SIZE];
    pread_block(fd, 0, sb_block);
    const struct superblock *sb = (const struct superblock *)sb_block;
    if (sb->magic != FS_MAGIC || sb->inode_count != INODE_BLOCKS * (BLOCK_SIZE / INODE_SIZE)) {
        fprintf(stderr, "'%s' is not a valid VSFS image\n", DEFAULT_IMAGE);
        return 1;
    }

    _Alignas(8) uint8_t journal[JOURNAL_SIZE];
    read_journal(fd, journal);
    struct journal_header *jhdr = (struct journal_header *)journal;
    if (jhdr->magic != JOURNAL_MAGIC) {
        jhdr->magic = JOURNAL_MAGIC;
        jhdr->nbytes_used = sizeof(struct journal_header);
    }
    if (jhdr->nbytes_used < sizeof(struct journal_header) || jhdr->nbytes_used > JOURNAL_SIZE) {
        fprintf(stderr, "Journal header is corrupted\n");
        return 1;
    }

    /* Drop any unfinished tail so the new transaction follows the last COMMIT. */
    int txn_count;
    uint32_t committed_end = find_committed_end(journal, jhdr->nbytes_used, &txn_count);
    jhdr->nbytes_used = committed_end;

    _Alignas(8) uint8_t inode_bitmap[BLOCK_SIZE];
    _Alignas(8) uint8_t root_inode_block[BLOCK_SIZE];
    _Alignas(8) uint8_t other_inode_block[BLOCK_SIZE];
    _Alignas(8) uint8_t root_dir_block[BLOCK_SIZE];
    read_latest_block(fd, journal, committed_end, INODE_BMAP_IDX, inode_bitmap);
    read_latest_block(fd, journal, committed_end, INODE_START_IDX, root_inode_block);
    read_latest_block(fd, journal, committed_end, DATA_START_IDX, root_dir_block);

    struct dirent *root_dirents = (struct dirent *)root_dir_block;
    uint32_t max_dirents = BLOCK_SIZE / sizeof(struct dirent);
    if (find_name(root_dirents, max_dirents, name) >= 0) {
        fprintf(stderr, "'%s' already exists\n", name);
        return 1;
    }

    int inode_num = find_free_inode(inode_bitmap, sb->inode_count);
    if (inode_num < 0) {
        fprintf(stderr, "No free inodes available\n");
        return 1;
    }
    int slot = find_free_dirent(root_dirents, max_dirents);
    if (slot < 0) {
        fprintf(stderr, "Root directory is full\n");
        return 1;
    }

    /* The new inode is either in the same table block as the root inode, or in
     * the second one, which then has to be logged as well. */
    uint32_t inodes_per_block = BLOCK_SIZE / INODE_SIZE;
    uint32_t inode_block_no = INODE_START_IDX + (uint32_t)inode_num / inodes_per_block;
    int needs_other_block = inode_block_no != INODE_START_IDX;

    uint32_t data_records = needs_other_block ? 4 : 3;
    uint32_t txn_size = data_records * sizeof(struct data_record) + sizeof(struct commit_record);
    if (jhdr->nbytes_used + txn_size > JOURNAL_SIZE) {
        fprintf(stderr, "Journal full. Please run 'install' first.\n");
        return 1;
    }

    uint8_t *new_inode_block = root_inode_block;
    if (needs_other_block) {
        read_latest_block(fd, journal, committed_end, inode_block_no, other_inode_block);
        new_inode_block = other_inode_block;
    }

    /* Build the new metadata in memory only. */
    uint32_t now = (uint32_t)time(NULL);
    bitmap_set(inode_bitmap, (uint32_t)inode_num);

    struct inode *root_inode = (struct inode *)root_inode_block;
    root_inode->size += sizeof(struct dirent);
    root_inode->mtime = now;

    struct inode *new_inode = (struct inode *)new_inode_block + (uint32_t)inode_num % inodes_per_block;
    memset(new_inode, 0, sizeof(*new_inode));
    new_inode->type = 1;
    new_inode->links = 1;
    new_inode->ctime = now;
    new_inode->mtime = now;

    memset(&root_dirents[slot], 0, sizeof(struct dirent));
    root_dirents[slot].inode = (uint32_t)inode_num;
    memcpy(root_dirents[slot].name, name, strlen(name));

    /* Log the changed blocks, then seal the transaction with COMMIT. */
    append_data_record(journal, &jhdr->nbytes_used, INODE_BMAP_IDX, inode_bitmap);
    append_data_record(journal, &jhdr->nbytes_used, INODE_START_IDX, root_inode_block);
    if (needs_other_block) {
        append_data_record(journal, &jhdr->nbytes_used, inode_block_no, other_inode_block);
    }
    append_data_record(journal, &jhdr->nbytes_used, DATA_START_IDX, root_dir_block);
    append_commit_record(journal, &jhdr->nbytes_used);
    write_journal(fd, journal);

    printf("Created file '%s' with inode %d (logged to journal)\n", name, inode_num);
    return 0;
}

static int journal_install(int fd) {
    _Alignas(8) uint8_t journal[JOURNAL_SIZE];
    read_journal(fd, journal);
    struct journal_header *jhdr = (struct journal_header *)journal;

    if (jhdr->magic != JOURNAL_MAGIC) {
        fprintf(stderr, "Journal does not exist. Nothing to install.\n");
        return 1;
    }
    if (jhdr->nbytes_used < sizeof(struct journal_header) || jhdr->nbytes_used > JOURNAL_SIZE) {
        fprintf(stderr, "Journal header is corrupted\n");
        return 1;
    }
    if (jhdr->nbytes_used == sizeof(struct journal_header)) {
        printf("Journal is empty. Nothing to install.\n");
        return 0;
    }

    /* Find the last COMMIT first; nothing after it may reach the home blocks. */
    int txn_count;
    uint32_t committed_end = find_committed_end(journal, jhdr->nbytes_used, &txn_count);
    if (committed_end < jhdr->nbytes_used) {
        fprintf(stderr, "Uncommitted records at end of journal, discarding tail\n");
    }

    int block_count = 0;
    uint32_t pos = sizeof(struct journal_header);
    while (pos < committed_end) {
        const struct rec_header *rhdr = (const struct rec_header *)(journal + pos);
        if (rhdr->type == REC_DATA) {
            const struct data_record *drec = (const struct data_record *)rhdr;
            pwrite_block(fd, drec->block_no, drec->data);
            block_count++;
        }
        pos += rhdr->size;
    }
    /* The home blocks must be on disk before the journal is cleared. */
    sync_image(fd);
    printf("Installed %d transaction(s), wrote %d block(s)\n", txn_count, block_count);

    /* Empty the header first: a crash while clearing must not leave a header
     * that points at half-erased records. */
    memset(journal, 0, sizeof(journal));
    jhdr->magic = JOURNAL_MAGIC;
    jhdr->nbytes_used = sizeof(struct journal_header);
    pwrite_block(fd, JOURNAL_BLOCK_IDX, journal);
    sync_image(fd);
    for (uint32_t i = 1; i < JOURNAL_BLOCKS; i++) {
        pwrite_block(fd, JOURNAL_BLOCK_IDX + i, journal + i * BLOCK_SIZE);
    }
    sync_image(fd);

    printf("Journal cleared (checkpointed)\n");
    return 0;
}

int main(int argc, char *argv[]) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <create|install> [name]\n", argv[0]);
        fprintf(stderr, "  create <name>  - Create a file entry (log to journal)\n");
        fprintf(stderr, "  install        - Apply journaled changes to disk\n");
        return 1;
    }

    const char *command = argv[1];

    int fd = open(DEFAULT_IMAGE, O_RDWR);
    if (fd < 0) {
        die("open");
    }

    int ret = 0;

    if (strcmp(command, "create") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: %s create <name>\n", argv[0]);
            close(fd);
            return 1;
        }
        const char *name = argv[2];
        ret = journal_create(fd, name);

    } else if (strcmp(command, "install") == 0) {
        ret = journal_install(fd);

    } else {
        fprintf(stderr, "Unknown command: %s\n", command);
        fprintf(stderr, "Valid commands: create, install\n");
        ret = 1;
    }

    close(fd);
    return ret;
}
