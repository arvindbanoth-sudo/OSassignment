#include "simplefs-ops.h"
#include <string.h>

extern struct filehandle_t file_handle_array[MAX_OPEN_FILES];

/* ---------- small internal helpers (no API change) ---------- */

static int find_inode_by_name(const char *name) {
    struct inode_t tmp;
    for (int i = 0; i < NUM_INODES; i++) {
        simplefs_readInode(i, &tmp);
        if (tmp.status == INODE_IN_USE && strcmp(tmp.name, name) == 0) {
            return i;
        }
    }
    return -1;
}

static int grab_free_handle(void) {
    for (int i = 0; i < MAX_OPEN_FILES; i++) {
        if (file_handle_array[i].inode_number == -1) return i;
    }
    return -1;
}

/* ---------- public ops (same signatures, same semantics) ---------- */

int simplefs_create(char *filename) {
    /* basic filename checks */
    if (!filename || strlen(filename) >= MAX_NAME_STRLEN) return -1;

    /* reject duplicates */
    if (find_inode_by_name(filename) != -1) return -1;

    /* get a fresh inode */
    int ino = simplefs_allocInode();
    if (ino == -1) return -1;

    /* set it up */
    struct inode_t node;
    node.status = INODE_IN_USE;
    strncpy(node.name, filename, MAX_NAME_STRLEN);
    node.file_size = 0;
    for (int k = 0; k < MAX_FILE_SIZE; k++) node.direct_blocks[k] = -1;

    /* persist */
    simplefs_writeInode(ino, &node);
    return ino;
}

void simplefs_delete(char *filename) {
    if (!filename) return;

    int ino = find_inode_by_name(filename);
    if (ino == -1) return;

    struct inode_t node;
    simplefs_readInode(ino, &node);

    /* release all direct blocks that were in use */
    for (int i = 0; i < MAX_FILE_SIZE; i++) {
        int bno = node.direct_blocks[i];
        if (bno != -1) simplefs_freeDataBlock(bno);
    }

    /* free the inode */
    simplefs_freeInode(ino);
}

int simplefs_open(char *filename) {
    if (!filename) return -1;

    int ino = find_inode_by_name(filename);
    if (ino == -1) return -1;

    int fh = grab_free_handle();
    if (fh == -1) return -1;

    file_handle_array[fh].inode_number = ino;
    file_handle_array[fh].offset = 0;
    return fh;
}

void simplefs_close(int file_handle) {
    if (file_handle < 0 || file_handle >= MAX_OPEN_FILES) return;

    file_handle_array[file_handle].inode_number = -1;
    file_handle_array[file_handle].offset = 0;
}

int simplefs_read(int file_handle, char *buf, int nbytes) {
    if (file_handle < 0 || file_handle >= MAX_OPEN_FILES || !buf || nbytes < 0) return -1;

    struct filehandle_t *fh = &file_handle_array[file_handle];
    if (fh->inode_number == -1) return -1;

    struct inode_t node;
    simplefs_readInode(fh->inode_number, &node);

    int start = fh->offset;

    /* do not read past EOF */
    if (start + nbytes > node.file_size) return -1;

    int copied = 0;
    while (copied < nbytes) {
        int abs_pos = start + copied;
        int blk_idx = abs_pos / BLOCKSIZE;
        int in_blk  = abs_pos % BLOCKSIZE;
        int can_take = BLOCKSIZE - in_blk;
        int want = nbytes - copied;
        int chunk = (can_take < want) ? can_take : want;

        if (blk_idx >= MAX_FILE_SIZE || node.direct_blocks[blk_idx] == -1) return -1;

        char scratch[BLOCKSIZE];
        simplefs_readDataBlock(node.direct_blocks[blk_idx], scratch);
        memcpy(buf + copied, scratch + in_blk, (size_t)chunk);
        copied += chunk;
    }

    /* Note: offset is intentionally NOT advanced (same behavior as the original) */
    return 0;
}

int simplefs_write(int file_handle, char *buf, int nbytes) {
    if (file_handle < 0 || file_handle >= MAX_OPEN_FILES || !buf || nbytes < 0) return -1;

    struct filehandle_t *fh = &file_handle_array[file_handle];
    if (fh->inode_number == -1) return -1;

    struct inode_t node;
    simplefs_readInode(fh->inode_number, &node);

    int start = fh->offset;

    /* capacity guard */
    if (start + nbytes > MAX_FILE_SIZE * BLOCKSIZE) return -1;

    int first_blk = start / BLOCKSIZE;
    int last_blk  = (start + nbytes - 1) / BLOCKSIZE;

    /* track which block indices we allocated this call for rollback */
    int new_block_slots[MAX_FILE_SIZE];
    int n_new = 0;
    for (int i = 0; i < MAX_FILE_SIZE; i++) new_block_slots[i] = -1;

    /* ensure blocks exist */
    for (int bi = first_blk; bi <= last_blk; bi++) {
        if (node.direct_blocks[bi] == -1) {
            int fresh = simplefs_allocDataBlock();
            if (fresh == -1) {
                /* rollback newly allocated blocks */
                for (int j = 0; j < n_new; j++) {
                    int slot = new_block_slots[j];
                    if (slot != -1) {
                        simplefs_freeDataBlock(node.direct_blocks[slot]);
                        node.direct_blocks[slot] = -1;
                    }
                }
                return -1;
            }
            node.direct_blocks[bi] = fresh;
            new_block_slots[n_new++] = bi;

            /* zero-fill the new block */
            char zeroes[BLOCKSIZE];
            memset(zeroes, 0, BLOCKSIZE);
            simplefs_writeDataBlock(fresh, zeroes);
        }
    }

    /* write loop */
    int pushed = 0;
    while (pushed < nbytes) {
        int abs_pos = start + pushed;
        int blk_idx = abs_pos / BLOCKSIZE;
        int in_blk  = abs_pos % BLOCKSIZE;
        int room    = BLOCKSIZE - in_blk;
        int remain  = nbytes - pushed;
        int span    = (room < remain) ? room : remain;

        char page[BLOCKSIZE];

        /* partial writes need a read-modify-write */
        if (in_blk != 0 || span != BLOCKSIZE) {
            simplefs_readDataBlock(node.direct_blocks[blk_idx], page);
        }

        memcpy(page + in_blk, buf + pushed, (size_t)span);
        simplefs_writeDataBlock(node.direct_blocks[blk_idx], page);

        pushed += span;
    }

    /* bump size if extended */
    if (start + nbytes > node.file_size) node.file_size = start + nbytes;

    simplefs_writeInode(fh->inode_number, &node);
    /* Note: offset is intentionally NOT advanced (same as original code) */
    return 0;
}

int simplefs_seek(int file_handle, int nseek) {
    if (file_handle < 0 || file_handle >= MAX_OPEN_FILES) return -1;

    struct filehandle_t *fh = &file_handle_array[file_handle];
    if (fh->inode_number == -1) return -1;

    struct inode_t node;
    simplefs_readInode(fh->inode_number, &node);

    int new_off = fh->offset + nseek;
    if (new_off < 0 || new_off > node.file_size) return -1;

    fh->offset = new_off;
    return 0;
}
