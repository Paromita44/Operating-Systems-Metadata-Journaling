# Operating Systems: Metadata Journaling for a Small File System

A write-ahead (redo) journal in C for VSFS, a small teaching file system stored in a disk image. Creating a file changes several metadata blocks. If the system crashes halfway through, the file system can be left inconsistent. The journal prevents this: changes are logged first, sealed with a COMMIT record, and only then copied to their real locations.

Term project for an Operating Systems course.

## How it works

| Command | What it does |
|---|---|
| `./journal create <name>` | Builds the new metadata in memory and appends it to the journal as one transaction. The real metadata blocks are not touched. |
| `./journal install` | Copies every committed transaction to its home blocks, ignores any transaction without a COMMIT, then clears the journal. |

One transaction in the journal:

```
[ header ][ DATA: inode bitmap ][ DATA: inode table ][ DATA: root directory ][ COMMIT ]
```

Each DATA record holds a full 4 KB block image and its target block number. A fourth DATA record is added when the new inode is in the second inode table block.

### Disk layout (85 blocks of 4 KB)

| Blocks | Content |
|---|---|
| 0 | Superblock |
| 1-16 | Journal |
| 17 | Inode bitmap |
| 18 | Data bitmap |
| 19-20 | Inode table (64 inodes) |
| 21-84 | Data blocks (block 21 is the root directory) |

### Design points

- **Several creates before one install:** `create` reads the newest committed version of each block from the journal, so pending files are not overwritten.
- **Crash recovery:** `install` finds the last COMMIT before it writes anything, so an unfinished transaction never reaches the home blocks.
- **Write order:** `fsync` is used so that records reach the disk before the journal header, and home blocks before the journal is cleared.

## Run it

Needs Linux (or WSL on Windows), `gcc` and `make`.

```bash
make                      # build mkfs, validator and journal
./mkfs                    # create a new vsfs.img
./journal create a.txt
./journal create b.txt
./journal install
./validator               # check that the image is consistent
```

## Tests

```bash
make test
```

The 21 checks cover normal use, several creates before one install, a simulated crash before COMMIT, a full journal, invalid and duplicate names, and using all 64 inodes. A crash is simulated by cutting the COMMIT record off the journal.

## Limitations

- Only metadata is journaled. Files are created empty, and there is no write or delete.
- All files are in the root directory.
- The journal holds up to 5 pending transactions; then `install` must be run.
- Records have no checksum, so a damaged record that still has a COMMIT is not detected.

## Project structure

```
src/journal.c          the journal (this project's work)
provided/mkfs.c        creates the disk image (course-provided)
provided/validator.c   checks consistency (course-provided)
tests/run_tests.sh     automated tests
```

`mkfs.c` and `validator.c` were provided by the course and are included unchanged so that the project can be built. This version of `journal.c` was revised after the course submission.

## Author

Paromita Paul Katha ([@Paromita44](https://github.com/Paromita44))
