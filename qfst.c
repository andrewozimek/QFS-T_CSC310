/*
** qfst.c -- The QFS-T core library
**
** CSC310 Operating Systems -- Final Project: QFS-T (QFS version 2)
** Authors: Adam Parks, Andrew Ozimek, Abner Garza
** Date:    December 8, 2026
**
** See qfst.h for what each function does. The comments here explain how.
**
** PART 1 (provided with the starter code): geometry, names, opening
** and closing an image, loading and writing back the FAT, reading and
** writing directory entries and blocks, and finding a file by name.
**
** PART 2 (written by our group): the five functions at the end of this
** file -- qfst_chain, qfst_read_data, qfst_add, qfst_delete, and
** qfst_undelete. Each comment says what the function does and which spec
** section defines it.
** Section names in comments ("spec, Undelete") refer to the QFS-T
** specification.
*/

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "qfst.h"

/* ------------------------------------------------------------------ */
/* Geometry and small helpers                                          */
/* ------------------------------------------------------------------ */

int qfst_geometry(long size, uint16_t *B, uint16_t *F, uint16_t *N)
{
    uint16_t bs;
    if (size <= 31457280L)           /* up to 30 MiB  */
        bs = 512;
    else if (size <= 62914560L)      /* up to 60 MiB  */
        bs = 1024;
    else if (size <= QFST_MAX_IMAGE) /* up to 120 MiB */
        bs = 2048;
    else
        return -EFBIG;

    if (size < QFST_FAT_OFFSET)
        return -EINVAL;

    /*
    ** A = whole blocks after the first 8,192 bytes.
    ** F = ceil(2A / (B + 2)): each data block costs B bytes plus a
    **     2-byte FAT entry, so the FAT's share of the space is 2/(B+2).
    **     (x + d - 1) / d is integer division rounded up.
    ** N = A - F data blocks.
    */
    long A = (size - QFST_FAT_OFFSET) / bs;
    long fat = (2 * A + (bs + 2) - 1) / (bs + 2);
    long n = A - fat;
    if (n < 2)                       /* block 0 plus at least one more */
        return -EINVAL;

    *B = bs;
    *F = (uint16_t)fat;
    *N = (uint16_t)n;
    return 0;
}

uint32_t qfst_blocks_needed(const qfst *fs, uint32_t size)
{
    uint32_t B = fs->sb.bytes_per_block;
    return (size + B - 1) / B;
}

long qfst_block_offset(const qfst *fs, uint16_t b)
{
    return fs->data_offset + (long)b * fs->sb.bytes_per_block;
}

int qfst_name_valid(const char *name)
{
    size_t len = strlen(name);
    if (len < 1 || len > QFST_MAX_NAME)
        return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x21 || c > 0x7E || c == '/')
            return 0;
    }
    return 1;
}

void qfst_entry_name(const qfst_direntry *e, char *out)
{
    memcpy(out, e->filename, sizeof(e->filename));
    out[sizeof(e->filename)] = '\0';    /* in case the entry has no NUL */
    if ((unsigned char)out[0] == QFST_ENTRY_DELETED)
        out[0] = '?';
}

int qfst_entry_in_use(const qfst_direntry *e)
{
    unsigned char first = (unsigned char)e->filename[0];
    return first != QFST_ENTRY_UNUSED && first != QFST_ENTRY_DELETED;
}

const char *qfst_strerror(int rc)
{
    switch (rc) {
    case -EMEDIUMTYPE:
        return "not a QFS image";
    case -EPROTONOSUPPORT:
        return "not a QFS-T (version 2) image";
    case -EUCLEAN:
        return "the image is damaged (run check_qfs)";
    case -ENOSYS:
        return "not implemented yet (a TODO in qfst.c)";
    default:
        return strerror(-rc);
    }
}

/* ------------------------------------------------------------------ */
/* Opening and closing                                                 */
/* ------------------------------------------------------------------ */

int qfst_open(qfst *fs, const char *path, int writable)
{
    memset(fs, 0, sizeof(*fs));
    fs->writable = writable;
    fs->fp = fopen(path, writable ? "rb+" : "rb");
    if (fs->fp == NULL)
        return -errno;

    /* Find the image size, then read the superblock. */
    if (fseek(fs->fp, 0, SEEK_END) != 0)
        goto io_error;
    long size = ftell(fs->fp);
    if (fseek(fs->fp, 0, SEEK_SET) != 0 ||
        fread(&fs->sb, sizeof(fs->sb), 1, fs->fp) != 1) {
        fclose(fs->fp);
        fs->fp = NULL;
        return -EMEDIUMTYPE;        /* too short to be a QFS image */
    }

    if (fs->sb.fs_type != QFST_MAGIC) {
        fclose(fs->fp);
        fs->fp = NULL;
        return -EMEDIUMTYPE;
    }
    if (fs->sb.version != QFST_VERSION) {
        fclose(fs->fp);
        fs->fp = NULL;
        return -EPROTONOSUPPORT;
    }

    /*
    ** Check just enough that the arrays and offsets below are safe: a
    ** legal block size, a FAT that fits in the file and has an entry for
    ** every block, and a data region that fits in the file. A damaged
    ** image that fails these can't be used at all; check_qfs reports
    ** the details.
    */
    uint32_t B = fs->sb.bytes_per_block;
    uint32_t F = fs->sb.fat_blocks;
    uint32_t N = fs->sb.total_blocks;
    if ((B != 512 && B != 1024 && B != 2048) || F == 0 || N < 2)
        goto damaged;
    fs->fat_entries = F * B / 2;
    fs->data_offset = QFST_FAT_OFFSET + (long)F * B;
    if (N > fs->fat_entries || fs->data_offset + (long)N * B > size)
        goto damaged;

    /*
    ** Load the whole FAT. Entries are little-endian on disk, and the
    ** course VMs are little-endian, so fread() gives the right values.
    */
    fs->fat = malloc((size_t)F * B);
    if (fs->fat == NULL) {
        fclose(fs->fp);
        fs->fp = NULL;
        return -ENOMEM;
    }
    if (fseek(fs->fp, QFST_FAT_OFFSET, SEEK_SET) != 0 ||
        fread(fs->fat, B, F, fs->fp) != F)
        goto io_error;
    return 0;

damaged:
    fclose(fs->fp);
    fs->fp = NULL;
    return -EUCLEAN;
io_error:
    free(fs->fat);
    fs->fat = NULL;
    fclose(fs->fp);
    fs->fp = NULL;
    return -EIO;
}

int qfst_sync(qfst *fs)
{
    if (!fs->dirty || !fs->writable)
        return 0;
    uint32_t B = fs->sb.bytes_per_block;
    uint32_t F = fs->sb.fat_blocks;
    /*
    ** FAT first, then the superblock, then fflush() so the bytes reach
    ** the image file (the kernel) rather than sitting in stdio's buffer.
    */
    if (fseek(fs->fp, QFST_FAT_OFFSET, SEEK_SET) != 0 ||
        fwrite(fs->fat, B, F, fs->fp) != F ||
        fseek(fs->fp, 0, SEEK_SET) != 0 ||
        fwrite(&fs->sb, sizeof(fs->sb), 1, fs->fp) != 1 ||
        fflush(fs->fp) != 0)
        return -EIO;
    fs->dirty = 0;
    return 0;
}

int qfst_close(qfst *fs)
{
    if (fs->fp == NULL)
        return 0;
    int rc = qfst_sync(fs);
    if (fclose(fs->fp) != 0 && rc == 0)
        rc = -EIO;
    free(fs->fat);
    fs->fat = NULL;
    fs->fp = NULL;
    return rc;
}

/* ------------------------------------------------------------------ */
/* Directory entries and blocks                                        */
/* ------------------------------------------------------------------ */

int qfst_read_entry(qfst *fs, int i, qfst_direntry *e)
{
    long off = QFST_DIR_OFFSET + (long)i * sizeof(*e);
    if (fseek(fs->fp, off, SEEK_SET) != 0 ||
        fread(e, sizeof(*e), 1, fs->fp) != 1)
        return -EIO;
    return 0;
}

int qfst_write_entry(qfst *fs, int i, const qfst_direntry *e)
{
    long off = QFST_DIR_OFFSET + (long)i * sizeof(*e);
    if (fseek(fs->fp, off, SEEK_SET) != 0 ||
        fwrite(e, sizeof(*e), 1, fs->fp) != 1)
        return -EIO;
    return 0;
}

int qfst_find(qfst *fs, const char *name, qfst_direntry *e)
{
    for (int i = 0; i < QFST_NUM_ENTRIES; i++) {
        int rc = qfst_read_entry(fs, i, e);
        if (rc < 0)
            return rc;
        /*
        ** Only in-use entries can match. strncmp with the field size
        ** can't run past the end of a damaged entry with no NUL.
        */
        if (qfst_entry_in_use(e) &&
            strncmp(e->filename, name, sizeof(e->filename)) == 0)
            return i;
    }
    return -ENOENT;
}

int qfst_read_block(qfst *fs, uint16_t b, uint8_t *buf, uint32_t len)
{
    if (b >= fs->sb.total_blocks || len > fs->sb.bytes_per_block)
        return -EUCLEAN;
    if (fseek(fs->fp, qfst_block_offset(fs, b), SEEK_SET) != 0 ||
        fread(buf, 1, len, fs->fp) != len)
        return -EIO;
    return 0;
}

int qfst_write_block(qfst *fs, uint16_t b, const uint8_t *buf, uint32_t len)
{
    if (b == 0 || b >= fs->sb.total_blocks ||
        len > fs->sb.bytes_per_block)
        return -EUCLEAN;
    if (fseek(fs->fp, qfst_block_offset(fs, b), SEEK_SET) != 0 ||
        fwrite(buf, 1, len, fs->fp) != len)
        return -EIO;
    return 0;
}

/* ================================================================== */
/* PART 2: CHAINS, ADD, DELETE, AND UNDELETE                          */
/* ================================================================== */
/*
** These five functions do the work behind read_file, write_file,
** delete_file, and undelete_file. They use these pieces from Part 1:
**   fs->fat[b]                 the FAT entry of block b (in memory)
**   fs->sb                     the superblock (in memory)
**   fs->dirty = 1              "the FAT or superblock changed": qfst_sync
**                              and qfst_close write them back only if set
**   qfst_sync(fs)              write the FAT and superblock now
**   qfst_blocks_needed(fs, s)  ceil(s / B)
**   qfst_read_block / qfst_write_block / qfst_read_entry /
**   qfst_write_entry / qfst_find / qfst_name_valid / qfst_entry_in_use
** Return negative errno values exactly as qfst.h describes.
*/

/*
** \1 (spec "Storing a File"; used by read_file and
** delete_file, and the model for check_qfs).
** Starting at e->starting_block, follow the FAT for exactly
** n = ceil(file_size / B) blocks and store their numbers in a malloc'd
** array. Check every step and return -EUCLEAN if:
**   - a block number is 0 (reserved) or >= total_blocks,
**   - a block's FAT entry is 0x0000 (free),
**   - a block is visited twice (a loop), or
**   - 0xFFFF appears before the last block, or the last block's entry
**     isn't 0xFFFF.
** An empty file has n = 0: still malloc at least 1 entry so the caller
** can always free() it.
*/
int qfst_chain(qfst *fs, const qfst_direntry *e, uint16_t **blocks,
               uint32_t *n)
{
    uint32_t count = qfst_blocks_needed(fs, e->file_size);

    /* Block 0 is reserved, so a file can't use total_blocks blocks. */
    if (count >= fs->sb.total_blocks)
        return -EUCLEAN;

    /* At least one slot, so an empty file's array can still be freed. */
    uint16_t *list = malloc((count ? count : 1) * sizeof(*list));
    if (list == NULL)
        return -ENOMEM;

    uint16_t b = e->starting_block;
    for (uint32_t i = 0; i < count; i++) {
        /* An early 0xFFFF also fails the range check. */
        if (b == 0 || b >= fs->sb.total_blocks ||
            fs->fat[b] == QFST_FAT_FREE) {
            free(list);
            return -EUCLEAN;
        }
        list[i] = b;
        b = fs->fat[b];
    }

    /* A loop never reaches the end marker, so this catches it too. */
    if (count > 0 && b != QFST_FAT_END) {
        free(list);
        return -EUCLEAN;
    }

    *blocks = list;
    *n = count;
    return 0;
}

/*
** \1 (used by read_file, and by a FUSE read).
** Copy up to `size` bytes of the file, starting `offset` bytes in, into
** buf; return how many were copied (0 at or past the end of the file).
** Byte pos of the file is byte pos % B of block chain[pos / B]. Never
** copy past file_size.
*/
long qfst_read_data(qfst *fs, const qfst_direntry *e, uint32_t offset,
                    uint32_t size, uint8_t *buf)
{
    if (offset >= e->file_size)
        return 0;
    if (size > e->file_size - offset)
        size = e->file_size - offset;

    uint16_t *chain;
    uint32_t n;
    int rc = qfst_chain(fs, e, &chain, &n);
    if (rc < 0)
        return rc;

    uint32_t B = fs->sb.bytes_per_block;
    uint8_t block[2048];                /* the largest block size */
    uint32_t done = 0;

    while (done < size) {
        uint32_t pos = offset + done;
        uint32_t skip = pos % B;
        uint32_t len = B - skip;
        if (len > size - done)
            len = size - done;

        rc = qfst_read_block(fs, chain[pos / B], block, skip + len);
        if (rc < 0) {
            free(chain);
            return rc;
        }
        memcpy(buf + done, block + skip, len);
        done += len;
    }

    free(chain);
    return done;
}

/*
** \1 (spec "Operations: Add a file"; used by write_file).
** 1. Check everything first, changing nothing: the name is valid
**    (-EINVAL), not already in use (-EEXIST); there is a never-used
**    entry, or else a deleted one (-ENOSPC); and there are n free
**    blocks, lowest-numbered first, starting at block 1 (-ENOSPC).
** 2. Write in this order, so a crash can only leave lost blocks:
**    the data into the blocks (only the file's bytes in the last one),
**    then the chain in fs->fat with 0xFFFF at the end, update
**    available_blocks, set fs->dirty and qfst_sync(fs);
**    then the directory entry (permissions as given, owner and group 0,
**    starting block 0xFFFF for an empty file), then available_direntries.
** 3. Return the entry's index.
*/
int qfst_add(qfst *fs, const char *name, const uint8_t *data,
             uint32_t size, uint8_t permissions)
{
    // 1. Check everything first, changing nothing. 
    if (!qfst_name_valid(name))
        return -EINVAL;

    qfst_direntry e;
    int rc = qfst_find(fs, name, &e);
    if (rc >= 0)
        return -EEXIST;
    if (rc != -ENOENT)
        return rc;

    //The first never-used entry, or else the first deleted one. 
    int slot = -1, deleted = -1;
    for (int i = 0; i < QFST_NUM_ENTRIES && slot < 0; i++) {
        rc = qfst_read_entry(fs, i, &e);
        if (rc < 0)
            return rc;
        unsigned char first = (unsigned char)e.filename[0];
        if (first == QFST_ENTRY_UNUSED)
            slot = i;
        else if (first == QFST_ENTRY_DELETED && deleted < 0)
            deleted = i;
    }
    if (slot < 0)
        slot = deleted;
    if (slot < 0)
        return -ENOSPC;

    // The n lowest-numbered free blocks, starting at block 1.
    uint32_t n = qfst_blocks_needed(fs, size);
    if (n >= fs->sb.total_blocks)       /* block 0 is never available */
        return -ENOSPC;

    uint16_t *blocks = malloc((n ? n : 1) * sizeof(*blocks));
    if (blocks == NULL)
        return -ENOMEM;

    uint32_t found = 0;
    for (uint32_t b = 1; b < fs->sb.total_blocks && found < n; b++) {
        if (fs->fat[b] == QFST_FAT_FREE)
            blocks[found++] = (uint16_t)b;
    }
    if (found < n) {
        free(blocks);
        return -ENOSPC;
    }

    // 2a. The data, with only the file's bytes in the last block.
    uint32_t B = fs->sb.bytes_per_block;
    for (uint32_t k = 0; k < n; k++) {
        uint32_t off = k * B;
        uint32_t len = (size - off < B) ? size - off : B;
        rc = qfst_write_block(fs, blocks[k], data + off, len);
        if (rc < 0) {
            free(blocks);
            return rc;
        }
    }

    // 2b. The chain, ending in 0xFFFF, then the superblock count. 
    for (uint32_t k = 0; k < n; k++)
        fs->fat[blocks[k]] = (k + 1 < n) ? blocks[k + 1] : QFST_FAT_END;
    fs->sb.available_blocks -= n;
    fs->dirty = 1;
    rc = qfst_sync(fs);
    if (rc < 0) {
        free(blocks);
        return rc;
    }

    // 2c. The directory entry, then the entry count. 
    memset(&e, 0, sizeof(e));
    strncpy(e.filename, name, sizeof(e.filename) - 1);
    e.permissions = permissions;
    e.owner_id = 0;
    e.group_id = 0;
    e.starting_block = n ? blocks[0] : QFST_NO_BLOCK;
    e.file_size = size;
    free(blocks);

    rc = qfst_write_entry(fs, slot, &e);
    if (rc < 0)
        return rc;

    fs->sb.available_direntries -= 1;
    fs->dirty = 1;

    // 3. The entry's index.
    return slot;
}

/*
** \1 (spec "Operations: Delete a file"; used by
** delete_file).
** Find the in-use file (-ENOENT if none) and get its chain (return the
** error if it's damaged, changing nothing). Write 0xE5 over the FIRST
** BYTE ONLY of its entry and write the entry FIRST; then set each block's
** FAT entry to 0x0000, add n to available_blocks and 1 to
** available_direntries, and set fs->dirty. Data blocks are not touched.
*/
int qfst_delete(qfst *fs, const char *name)
{
    qfst_direntry e;
    uint16_t *blocks;
    uint32_t n;

    // 1. The in-use file (-ENOENT if none).
    int i = qfst_find(fs, name, &e);
    if (i < 0)
        return i;

    // 2. Its chain; a damaged one returns the error, changing nothing.
    int rc = qfst_chain(fs, &e, &blocks, &n);
    if (rc < 0)
        return rc;

    /* 3. 0xE5 over the first byte only, and write the entry first. */
    e.filename[0] = (char)QFST_ENTRY_DELETED;
    rc = qfst_write_entry(fs, i, &e);
    if (rc < 0) {
        free(blocks);
        return rc;
    }

    // 4. Free each block in the FAT; the data blocks are not touched.
    for (uint32_t k = 0; k < n; k++)
        fs->fat[blocks[k]] = QFST_FAT_FREE;
    free(blocks);

    // 5. Update the counts and mark the FAT/superblock for write-back.
    fs->sb.available_blocks += n;
    fs->sb.available_direntries += 1;
    fs->dirty = 1;
    return 0;
}

/*
** \1 (spec "Undelete"; used by undelete_file).
** 1. -EINVAL if the name isn't valid; -EEXIST if it's in use.
** 2. In table order, look at deleted entries (first byte 0xE5) whose
**    name is the same length as `name` and matches it after the first
**    character.
** 3. One can be undeleted if its file is empty, or if blocks s .. s+n-1
**    (s = starting block, n = ceil(size / B)) are all >= 1, below
**    total_blocks, and free in the FAT.
** 4. For the first that can: link s -> s+1 -> ... -> 0xFFFF in the FAT,
**    update available_blocks, set fs->dirty and qfst_sync(fs); then
**    restore the first character and write the entry; then update
**    available_direntries. Return the entry's index.
** 5. Otherwise return -EBUSY if some entry matched, else -ENOENT.
*/
/* A deleted file is assumed to have used consecutive blocks. */
static int blocks_are_free(const qfst *fs, const qfst_direntry *e)
{
    uint32_t n = qfst_blocks_needed(fs, e->file_size);
    uint32_t s = e->starting_block;

    if (n == 0)
        return 1;
    if (s < 1 || s >= fs->sb.total_blocks || n > fs->sb.total_blocks - s)
        return 0;
    for (uint32_t b = s; b < s + n; b++) {
        if (fs->fat[b] != QFST_FAT_FREE)
            return 0;
    }
    return 1;
}

/* Rebuild the chain, then bring back entry i. */
static int restore_entry(qfst *fs, int i, qfst_direntry *e, char first)
{
    uint32_t n = qfst_blocks_needed(fs, e->file_size);
    uint32_t s = e->starting_block;

    /* FAT first, so the file never points at free blocks. */
    for (uint32_t k = 0; k < n; k++)
        fs->fat[s + k] = (k + 1 < n) ? (uint16_t)(s + k + 1) : QFST_FAT_END;
    fs->sb.available_blocks -= n;
    fs->dirty = 1;
    int rc = qfst_sync(fs);
    if (rc < 0)
        return rc;

    e->filename[0] = first;
    rc = qfst_write_entry(fs, i, e);
    if (rc < 0)
        return rc;

    fs->sb.available_direntries -= 1;
    fs->dirty = 1;
    return i;
}

int qfst_undelete(qfst *fs, const char *name)
{
    if (!qfst_name_valid(name))
        return -EINVAL;

    qfst_direntry e;
    int rc = qfst_find(fs, name, &e);
    if (rc >= 0)
        return -EEXIST;
    if (rc != -ENOENT)
        return rc;

    size_t len = strlen(name);
    int matched = 0;

    for (int i = 0; i < QFST_NUM_ENTRIES; i++) {
        rc = qfst_read_entry(fs, i, &e);
        if (rc < 0)
            return rc;

        /* The first character was overwritten, so compare the rest. */
        if ((unsigned char)e.filename[0] != QFST_ENTRY_DELETED ||
            strnlen(e.filename, sizeof(e.filename)) != len ||
            memcmp(e.filename + 1, name + 1, len - 1) != 0)
            continue;

        matched = 1;
        if (blocks_are_free(fs, &e))
            return restore_entry(fs, i, &e, name[0]);
    }

    return matched ? -EBUSY : -ENOENT;
}
