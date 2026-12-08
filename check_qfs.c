/*
** check_qfs.c -- Check a QFS-T image for consistency (like fsck)
**
** CSC310 Operating Systems -- Final Project: QFS-T (QFS version 2)
** Authors: Adam Parks, Andrew Ozimek, Abner Garza
** Date:    December 8, 2026
**
** Usage:   ./check_qfs <image>
**
** Tests every rule in the spec's "Consistency" section and prints one line
** per problem found, starting with a tag that says which kind it is:
**
**     SUPERBLOCK   a superblock field disagrees with the image size
**     FAT          a FAT entry holds a value it can't hold (bad pointer)
**     DIRECTORY    an invalid or duplicate name, or a damaged unused entry
**     CHAIN        a file's chain is wrong: bad block, free block, loop,
**                  or a length that doesn't match the file's size
**     CROSSLINK    two files' chains share a block
**     LOST         blocks in use that belong to no file ("lost clusters")
**     COUNT        available_blocks or available_direntries is wrong
**
** The last line is "No problems found" or "<n> problem(s) found".
** Exit status: 0 = consistent, 1 = problems found, 2 = couldn't check.
**
** The checks run in five groups, in this order: SUPERBLOCK, FAT,
** DIRECTORY, CHAIN/CROSSLINK, and LOST/COUNT. One fault can cause several
** kinds of problem (a single wrong FAT entry can cross-link two files,
** lengthen a chain, and lose a block), and each is reported under its own
** tag. Every block number read from the image is range-checked before it
** is used as an array index, so a damaged image can't crash the checker.
**
** check_qfs never changes the image: it opens it read-only. It also can't
** use qfst_open() from the library, because qfst_open() refuses images
** whose superblock is damaged -- exactly the images check_qfs must
** examine. So it reads the superblock, FAT, and directory itself.
*/

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "qfst.h"

static int problems = 0;

/*
** Report one problem, printf-style, with the tag first. The format
** attribute lets gcc check the arguments as it does for printf.
*/
__attribute__((format(printf, 2, 3)))
static void report(const char *tag, const char *fmt, ...)
{
    va_list ap;
    printf("%s: ", tag);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    problems++;
}

/* Is `b` a legal next-block value: a real block other than block 0? */
static int valid_block(uint32_t b, uint32_t N)
{
    return b >= 1 && b < N;
}

int main(int argc, char *argv[])
{
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <image>\n", argv[0]);
        return 2;
    }
    FILE *fp = fopen(argv[1], "rb");
    if (fp == NULL) {
        perror(argv[1]);
        return 2;
    }
    fseek(fp, 0, SEEK_END);
    long size = ftell(fp);

    /* ---------------- 1. Superblock ---------------- */
    qfst_superblock sb;
    if (fseek(fp, 0, SEEK_SET) != 0 || fread(&sb, sizeof(sb), 1, fp) != 1 ||
        sb.fs_type != QFST_MAGIC) {
        fprintf(stderr, "Error: %s is not a QFS image\n", argv[1]);
        fclose(fp);
        return 2;
    }
    if (sb.version != QFST_VERSION) {
        fprintf(stderr, "Error: %s is QFS version %u, not 2\n", argv[1],
                sb.version);
        fclose(fp);
        return 2;
    }

    uint16_t eB, eF, eN;                   /* expected from the size */
    int geom_ok = (qfst_geometry(size, &eB, &eF, &eN) == 0);

    /*
    ** SUPERBLOCK: the geometry fields must be exactly what the spec's
    ** formulas give for this image size, since every program computes
    ** the data offset from them. If the size itself is illegal there is
    ** nothing to compare against, so that is the one problem reported.
    */
    if (!geom_ok) {
        report("SUPERBLOCK", "the image is %ld bytes, which is not a legal "
               "QFS-T size", size);
    } else {
        if (sb.bytes_per_block != eB)
            report("SUPERBLOCK", "bytes_per_block is %u, but an image of "
                   "%ld bytes needs %u", sb.bytes_per_block, size, eB);
        if (sb.fat_blocks != eF)
            report("SUPERBLOCK", "fat_blocks is %u, but an image of %ld "
                   "bytes needs %u", sb.fat_blocks, size, eF);
        if (sb.total_blocks != eN)
            report("SUPERBLOCK", "total_blocks is %u, but an image of %ld "
                   "bytes has %u", sb.total_blocks, size, eN);
    }
    if (sb.total_direntries != QFST_NUM_ENTRIES)
        report("SUPERBLOCK", "total_direntries is %u, not %d",
               sb.total_direntries, QFST_NUM_ENTRIES);

    /*
    ** Decide which geometry to check the rest with. Use the superblock's
    ** if it is usable (legal block size, FAT and data fit in the file);
    ** otherwise fall back to the values computed from the image size.
    */
    uint32_t B = sb.bytes_per_block, F = sb.fat_blocks, N = sb.total_blocks;
    int usable = (B == 512 || B == 1024 || B == 2048) && F > 0 && N >= 2 &&
                 N <= F * B / 2 &&
                 QFST_FAT_OFFSET + (long)(F + N) * B <= size;
    if (!usable) {
        if (!geom_ok) {
            printf("%d problem(s) found\n", problems);
            fclose(fp);
            return 1;                       /* nothing more can be checked */
        }
        B = eB;
        F = eF;
        N = eN;
        printf("(checking the rest using the geometry computed from the "
               "image size)\n");
    }

    /* ---------------- 2. FAT values ---------------- */
    uint32_t fat_entries = F * B / 2;
    uint16_t *fat = malloc((size_t)F * B);
    if (fat == NULL || fseek(fp, QFST_FAT_OFFSET, SEEK_SET) != 0 ||
        fread(fat, B, F, fp) != F) {
        fprintf(stderr, "Error: can't read the FAT\n");
        free(fat);
        fclose(fp);
        return 2;
    }

    /*
    ** FAT: entry 0 marks the reserved block 0. Entries 1 .. N-1 may be
    ** free, end of chain, or a real next block; anything else (0xFFFE, or
    ** a number >= N) is a bad pointer. Entries past N describe no block,
    ** so they must be 0. Bad entries past N are counted and reported once
    ** so a trashed tail of the FAT doesn't print hundreds of lines.
    */
    if (fat[0] != QFST_FAT_RESERVED)
        report("FAT", "entry 0 is 0x%04X, not 0xFFFE (block 0 is reserved)",
               fat[0]);
    for (uint32_t b = 1; b < N; b++) {
        uint16_t v = fat[b];
        if (v != QFST_FAT_FREE && v != QFST_FAT_END && !valid_block(v, N))
            report("FAT", "entry %u holds 0x%04X, which is not a valid "
                   "block number (bad pointer)", b, v);
    }
    uint32_t tail_bad = 0, first_bad = 0;
    for (uint32_t b = N; b < fat_entries; b++) {
        if (fat[b] != 0 && tail_bad++ == 0)
            first_bad = b;
    }
    if (tail_bad > 0)
        report("FAT", "%u entr%s past the last block (from entry %u) %s not "
               "0", tail_bad, tail_bad == 1 ? "y" : "ies", first_bad,
               tail_bad == 1 ? "is" : "are");

    /* ---------------- 6. Directory names ---------------- */
    qfst_direntry dir[QFST_NUM_ENTRIES];
    if (fseek(fp, QFST_DIR_OFFSET, SEEK_SET) != 0 ||
        fread(dir, sizeof(qfst_direntry), QFST_NUM_ENTRIES, fp) !=
            QFST_NUM_ENTRIES) {
        fprintf(stderr, "Error: can't read the directory\n");
        free(fat);
        fclose(fp);
        return 2;
    }

    int in_use[QFST_NUM_ENTRIES];
    uint32_t free_entries = 0;
    for (int i = 0; i < QFST_NUM_ENTRIES; i++) {
        const qfst_direntry *e = &dir[i];
        unsigned char first = (unsigned char)e->filename[0];
        in_use[i] = 0;
        if (first == QFST_ENTRY_UNUSED) {
            free_entries++;
            /* A never-used entry must be all 32 bytes zero. */
            static const qfst_direntry zero;
            if (memcmp(e, &zero, sizeof(zero)) != 0)
                report("DIRECTORY", "entry %d is marked never used but is "
                       "not all zeros", i);
            continue;
        }
        if (first == QFST_ENTRY_DELETED) {
            /* Deleted entries are only checked by their first byte. */
            free_entries++;
            continue;
        }
        in_use[i] = 1;

        /*
        ** The name must end with a NUL inside its 23 bytes (otherwise it
        ** isn't a C string and can't be validated) and follow the naming
        ** rules. Names are compared with strncmp bounded by the field size
        ** so a name without a NUL can't make us read past the entry.
        */
        if (memchr(e->filename, '\0', sizeof(e->filename)) == NULL) {
            report("DIRECTORY", "entry %d: its name has no terminating NUL",
                   i);
        } else if (!qfst_name_valid(e->filename)) {
            report("DIRECTORY", "entry %d: \"%s\" is not a valid name", i,
                   e->filename);
        }
        for (int j = 0; j < i; j++) {
            if (in_use[j] && strncmp(dir[j].filename, e->filename,
                                     sizeof(e->filename)) == 0) {
                char name[24];
                qfst_entry_name(e, name);
                report("DIRECTORY", "entries %d and %d both use the name "
                       "\"%s\"", j, i, name);
                break;                  /* one report per duplicate entry */
            }
        }
    }

    /* ---------------- 3 and 4. Chains and ownership ---------------- */
    /*
    ** owner[b] is the index of the entry whose chain includes block b,
    ** or -1. Walking each chain fills it in; a block that already has a
    ** different owner is cross-linked.
    */
    int *owner = malloc(N * sizeof(int));
    /*
    ** seen[b] == i + 1 means entry i's walk has already visited block b.
    ** It is separate from owner[] because a chain that runs into another
    ** file's blocks keeps going (cross-link) and could otherwise circle
    ** forever inside that file's loop without ever revisiting a block
    ** that it owns itself.
    */
    int *seen = calloc(N, sizeof(int));
    if (owner == NULL || seen == NULL) {
        perror("malloc");
        free(owner);
        free(seen);
        free(fat);
        fclose(fp);
        return 2;
    }
    for (uint32_t b = 0; b < N; b++)
        owner[b] = -1;

    /*
    ** CHAIN and CROSSLINK: walk each in-use file's chain for exactly the
    ** n = ceil(file_size / B) blocks its size needs. Every block number is
    ** checked before it is used as an index, and the walk stops at the
    ** first chain problem, since past that point the "chain" is garbage.
    ** A block another file already owns is a cross-link; that is reported
    ** but the walk continues, so the rest of this chain is still checked.
    */
    for (int i = 0; i < QFST_NUM_ENTRIES; i++) {
        if (!in_use[i])
            continue;
        const qfst_direntry *e = &dir[i];
        char name[24];
        qfst_entry_name(e, name);
        uint32_t n = (e->file_size + B - 1) / B;

        if (n == 0) {
            if (e->starting_block != QFST_NO_BLOCK)
                report("CHAIN", "%s: it is empty, but its starting block is "
                       "%u, not 0xFFFF", name, e->starting_block);
            continue;
        }

        uint32_t b = e->starting_block;
        for (uint32_t k = 0; k < n; k++) {
            if (!valid_block(b, N)) {
                if (k > 0 && b == QFST_FAT_END)
                    report("CHAIN", "%s: its chain ends after %u block(s), "
                           "but its size needs %u", name, k, n);
                else if (k == 0)
                    report("CHAIN", "%s: its starting block %u is not a "
                           "valid block", name, b);
                else
                    report("CHAIN", "%s: block %u of its chain is %u, not a "
                           "valid block", name, k + 1, b);
                break;
            }
            if (fat[b] == QFST_FAT_FREE) {
                report("CHAIN", "%s: its chain reaches block %u, which the "
                       "FAT marks free", name, b);
                break;
            }
            if (seen[b] == i + 1) {
                report("CHAIN", "%s: its chain loops back to block %u", name,
                       b);
                break;
            }
            seen[b] = i + 1;

            if (owner[b] == -1) {
                owner[b] = i;
            } else if (owner[b] != i) {
                char other[24];
                qfst_entry_name(&dir[owner[b]], other);
                report("CROSSLINK", "%s and %s both use block %u", other,
                       name, b);
            }

            if (k + 1 == n) {
                /* The last block the size needs must end the chain. */
                if (fat[b] != QFST_FAT_END)
                    report("CHAIN", "%s: its chain continues past the %u "
                           "block(s) its size needs", name, n);
            } else {
                b = fat[b];
            }
        }
    }

    /*
    ** LOST and COUNT: a block with a nonzero FAT entry that no chain
    ** reached is lost (in use, but in no file). Lost blocks are reported
    ** in one line with the count and the first few block numbers. Then
    ** the superblock's free counts must match what is actually free.
    */
    uint32_t free_blocks = 0, lost = 0;
    char lost_list[64] = "";
    size_t used = 0;
    for (uint32_t b = 1; b < N; b++) {
        if (fat[b] == QFST_FAT_FREE) {
            free_blocks++;
        } else if (owner[b] == -1) {
            lost++;
            if (lost <= 5)
                used += snprintf(lost_list + used, sizeof(lost_list) - used,
                                 "%s%u", lost > 1 ? " " : "", b);
            else if (lost == 6)
                snprintf(lost_list + used, sizeof(lost_list) - used, " ...");
        }
    }
    if (lost > 0)
        report("LOST", "%u block(s) are in use but belong to no file (%s)",
               lost, lost_list);
    if (sb.available_blocks != free_blocks)
        report("COUNT", "available_blocks is %u, but %u blocks are free",
               sb.available_blocks, free_blocks);
    if (sb.available_direntries != free_entries)
        report("COUNT", "available_direntries is %u, but %u entries are "
               "free", sb.available_direntries, free_entries);

    if (problems == 0)
        printf("No problems found\n");
    else
        printf("%d problem(s) found\n", problems);

    free(seen);
    free(owner);
    free(fat);
    fclose(fp);
    return problems ? 1 : 0;
}
