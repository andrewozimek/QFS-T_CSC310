# QFS-T — CSC310 Final Project

The Quinnipiac File System with a Table (QFS version 2), Fall 2026.

## Group Members and Contributions

| Member | Contributions |
|---|---|
| Adam Parks | `check_qfs.c`: all five groups of consistency checks (SUPERBLOCK, FAT, DIRECTORY, CHAIN/CROSSLINK, LOST/COUNT); testing `check_qfs` against damaged images and the round-trip tests; source-file headers; this README |
| Andrew Ozimek | Repository setup; `list_information.c`; `mkfs_qfs.c`; `qfst_chain` and `qfst_read_data` (`read_file`); `qfst_undelete` (`undelete_file`) |
| Abner Garza | `qfst_add` (`write_file`); `qfst_delete` (`delete_file`) |

## Building and Running

```
make                      # builds all seven programs
make clean                # removes the programs and any d_*.img test images
```

| Program | Usage |
|---|---|
| `mkfs_qfs` | `./mkfs_qfs <image> [<label>]` |
| `list_information` | `./list_information <image>` |
| `read_file` | `./read_file <image> <stored_name> <local_name>` |
| `write_file` | `./write_file <image> <local_name>` |
| `delete_file` | `./delete_file <image> <stored_name>` |
| `undelete_file` | `./undelete_file <image> <name>` |
| `check_qfs` | `./check_qfs <image>` |

## How the Code Is Organized

Every program is built from its own `.c` file plus `qfst.c`, a shared
library declared in `qfst.h`. `qfst_open()` reads the superblock and the
whole FAT into memory; operations work on that copy, and `qfst_sync()` /
`qfst_close()` write it back. The command-line programs mostly handle
arguments and messages, and the library functions do the file-system work:

- `qfst_chain` follows a file's chain through the FAT, checking every step,
  and returns `-EUCLEAN` if the chain is damaged.
- `qfst_read_data` copies bytes out of a file at any offset.
- `qfst_add`, `qfst_delete`, and `qfst_undelete` follow the spec's
  "Operations" and "Undelete" rules exactly. Each one does all of its checks
  before its first write, then writes in an order chosen so that a crash
  part-way can only leave lost blocks, never a file that points at free
  blocks (add: data, then FAT, then directory entry; delete: directory
  entry first, then FAT; undelete: FAT, then directory entry).

`check_qfs` doesn't use `qfst_open()`, because `qfst_open()` refuses images
with a damaged superblock, which are exactly the images `check_qfs` has to
examine. It reads the superblock, FAT, and directory itself, range-checks
every block number before using it, and stops following a chain at its
first problem. It keeps an `owner[]` array (which file's chain reached each
block) to find cross-linked and lost blocks, and a separate per-walk
`seen[]` array to find loops, so a chain that runs into another file's
loop can't make it walk forever.

## When Undelete Can Be Trusted

Deleting a file clears its FAT entries, so its chain is lost, and undelete
has to guess that the file's blocks were contiguous (start, start+1, ...).
Undelete can be trusted when the file was stored contiguously — which is
always true for a file written when every block after its first free block
was free, such as on a freshly formatted image — and none of its blocks
have been reused since it was deleted. If the file was fragmented (written
into gaps left by earlier deletions), undelete can still succeed and
return the wrong data from its second block on, and nothing in the image
can detect that.

## Testing

- `./list_information images/sample.img | diff - images/sample-listing.txt`
  prints nothing.
- The spec's worked example (Section 13) produces the expected FAT, counts,
  and listing at every step, matching the handout's sample output.
- `tests/roundtrip.sh`: files of 0, 1, 511, 512, 513, 1536, and 20000 bytes
  are written, read back, deleted, undeleted, and read back again, with
  `check_qfs` reporting no problems after every step.
- `tests/damage.sh`: all six damaged images produce exactly the expected
  set of tags. We also tested other kinds of damage (bad pointers, loops,
  bad and duplicate names, a non-zero never-used entry, wrong superblock
  geometry, a version 1 image) and 1,500 randomly damaged images, none of
  which crashed or hung `check_qfs`.
- `mkfs_qfs` was checked at every block-size boundary (30 MiB, 30 MiB +
  4 KiB, 60 MiB, 120 MiB), and `check_qfs` finds no problems on each.

## Extra Credit

We did not attempt the FUSE extra credit.

## Known Issues

None known. All seven programs are complete.

## AI Usage Statement

<!-- TODO: write the AI Usage Statement here, following the course AI usage policy. -->
