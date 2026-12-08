/*
** list_information.c -- Print a QFS-T image's superblock and directory
**
** CSC310 Operating Systems -- Final Project: QFS-T (QFS version 2)
** Authors: Adam Parks, Andrew Ozimek, Abner Garza
** Date:    December 8, 2026
**
** Usage:   ./list_information <image>
**
** The format is the version 1 format with two more superblock lines
** (Version, FAT blocks) and, when there are any deleted entries, a
** second table listing them. A deleted entry's lost first character is
** shown as '?':
**
**     Label:                  SAMPLE
**     Version:                2
**     Block size:             512 bytes
**     Total blocks:           2024
**     FAT blocks:             8
**     Free blocks:            2020
**     Directory entries:      255
**     Free directory entries: 253
**
**     Name                         Size  Start
**     notes.txt                     510      4
**     a.txt                         600      1
**
**     Deleted                      Size  Start
**     ?est.png                     1256      1
**
** Values are printed as stored in the superblock, and entries in table
** order. An empty file's Start is "-".
*/

#include <stdio.h>
#include <string.h>
#include "qfst.h"

/* Print one table row. Start is a string so that it can be "-". */
static void print_row(const qfst_direntry *e)
{
    char name[24], start[8];
    qfst_entry_name(e, name);
    if (e->starting_block == QFST_NO_BLOCK)
        strcpy(start, "-");
    else
        snprintf(start, sizeof(start), "%u", e->starting_block);
    printf("%-22s %10u %6s\n", name, e->file_size, start);
}

int main(int argc, char *argv[])
{
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <image>\n", argv[0]);
        return 1;
    }

    qfst fs;
    int rc = qfst_open(&fs, argv[1], 0);       /* read-only */
    if (rc < 0) {
        fprintf(stderr, "Error: %s: %s\n", argv[1], qfst_strerror(rc));
        return 1;
    }

    char label[sizeof(fs.sb.label) + 1];
    memcpy(label, fs.sb.label, sizeof(fs.sb.label));
    label[sizeof(fs.sb.label)] = '\0';

    printf("%-24s%s\n", "Label:", label);
    printf("%-24s%u\n", "Version:", fs.sb.version);
    printf("%-24s%u bytes\n", "Block size:", fs.sb.bytes_per_block);
    printf("%-24s%u\n", "Total blocks:", fs.sb.total_blocks);
    printf("%-24s%u\n", "FAT blocks:", fs.sb.fat_blocks);
    printf("%-24s%u\n", "Free blocks:", fs.sb.available_blocks);
    printf("%-24s%u\n", "Directory entries:", fs.sb.total_direntries);
    printf("%-24s%u\n", "Free directory entries:",
           fs.sb.available_direntries);

    qfst_direntry e;
    int deleted = 0;
    printf("\n%-22s %10s %6s\n", "Name", "Size", "Start");
    for (int i = 0; i < QFST_NUM_ENTRIES; i++) {
        rc = qfst_read_entry(&fs, i, &e);
        if (rc < 0)
            break;
        if (qfst_entry_in_use(&e))
            print_row(&e);
        else if ((unsigned char)e.filename[0] == QFST_ENTRY_DELETED)
            deleted++;
    }

    if (rc == 0 && deleted > 0) {
        printf("\n%-22s %10s %6s\n", "Deleted", "Size", "Start");
        for (int i = 0; i < QFST_NUM_ENTRIES; i++) {
            rc = qfst_read_entry(&fs, i, &e);
            if (rc < 0)
                break;
            if ((unsigned char)e.filename[0] == QFST_ENTRY_DELETED)
                print_row(&e);
        }
    }

    if (rc < 0)
        fprintf(stderr, "Error: %s: %s\n", argv[1], qfst_strerror(rc));
    qfst_close(&fs);
    return (rc < 0) ? 1 : 0;
}
