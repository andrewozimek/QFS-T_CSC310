/*
** mkfs_qfs.c -- Format a disk image as a QFS-T (version 2) file system
**
** CSC310 Operating Systems -- Final Project: QFS-T (QFS version 2)
** Authors: Adam Parks, Andrew Ozimek, Abner Garza
** Date:    December 8, 2026
**
** Usage:   ./mkfs_qfs <image> [<label>]
**
** The image file must already exist; it is never created, truncated, or
** resized. For example:
**
**     dd if=/dev/zero of=test.img bs=1M count=1
**     ./mkfs_qfs test.img SAMPLE
**
** Formatting (spec, "Operations") writes exactly three things:
**   1. the superblock,
**   2. 8,160 zero bytes over the directory, and
**   3. the FAT: all zeros (every block free), except entry 0, which is
**      0xFFFE because block 0 is reserved.
** Data blocks aren't touched at all -- unlike version 1, a QFS-T data
** block has no flag byte to reset.
**
** Changes from the version 1 mkfs_qfs: the FAT size and block count come
** from qfst_geometry() (provided), the superblock has version 2 and
** fat_blocks, and step 3 writes the FAT instead of a flag byte in every
** block.
*/

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "qfst.h"

/* A label is at most 14 characters and contains no spaces. */
static int label_is_valid(const char *label)
{
    return strlen(label) <= QFST_MAX_LABEL && strchr(label, ' ') == NULL;
}

int main(int argc, char *argv[])
{
    if (argc < 2 || argc > 3) {
        fprintf(stderr, "Usage: %s <image> [<label>]\n", argv[0]);
        return 1;
    }
    const char *label = (argc == 3) ? argv[2] : "";
    if (!label_is_valid(label)) {
        fprintf(stderr, "Error: a label is at most %d characters and has "
                "no spaces\n", QFST_MAX_LABEL);
        return 1;
    }

    /* "rb+": read and write an existing file without truncating it. */
    FILE *fp = fopen(argv[1], "rb+");
    if (fp == NULL) {
        perror(argv[1]);
        return 1;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        perror(argv[1]);
        fclose(fp);
        return 1;
    }
    long size = ftell(fp);

    uint16_t B, F, N;
    int rc = qfst_geometry(size, &B, &F, &N);
    if (rc == -EFBIG) {
        fprintf(stderr, "Error: %s is %ld bytes; a QFS-T image is at most "
                "%ld bytes (120 MiB)\n", argv[1], size, QFST_MAX_IMAGE);
        fclose(fp);
        return 1;
    }
    if (rc < 0) {
        fprintf(stderr, "Error: %s is %ld bytes, too small for a QFS-T "
                "image\n", argv[1], size);
        fclose(fp);
        return 1;
    }

    /* Zero first so the reserved bytes and label padding are 0. */
    qfst_superblock sb;
    memset(&sb, 0, sizeof(sb));
    sb.fs_type = QFST_MAGIC;
    sb.total_blocks = N;
    sb.available_blocks = N - 1;            /* block 0 is reserved */
    sb.bytes_per_block = B;
    sb.total_direntries = QFST_NUM_ENTRIES;
    sb.available_direntries = QFST_NUM_ENTRIES;
    sb.version = QFST_VERSION;
    sb.fat_blocks = F;
    memcpy(sb.label, label, strlen(label));

    /* An empty directory is all zeros; so is the FAT except entry 0. */
    static const uint8_t directory[QFST_NUM_ENTRIES * sizeof(qfst_direntry)];
    uint16_t *fat = calloc(F, B);
    if (fat == NULL) {
        perror("calloc");
        fclose(fp);
        return 1;
    }
    fat[0] = QFST_FAT_RESERVED;

    /* The three regions are back to back, so one seek is enough. */
    int failed = fseek(fp, 0, SEEK_SET) != 0 ||
                 fwrite(&sb, sizeof(sb), 1, fp) != 1 ||
                 fwrite(directory, sizeof(directory), 1, fp) != 1 ||
                 fwrite(fat, B, F, fp) != F;
    free(fat);
    if (fclose(fp) != 0)
        failed = 1;
    if (failed) {
        fprintf(stderr, "Error: could not write %s\n", argv[1]);
        return 1;
    }
    return 0;
}
