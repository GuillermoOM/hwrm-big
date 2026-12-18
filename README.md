# hwrm-big

A small command-line tool to list, read and extract files from the `.big` archives of
**Homeworld Remastered** (Relic `_ARCHIVE` version 2), including mod archives.

- Reads the archives the way the game does: the root-index MD5 is checked, compressed entries are inflated, and when several sources
  hold the same path the later one wins, so you can see what the game would see with a mod on top.
- Wildcard patterns, directories, one archive or a whole `Data` directory at once.
- Streams each file to disk, so a 400 MB speech archive does not need 400 MB of memory.
- Refuses paths that climb out of the output directory.

It reads archives you already own; this repository contains no game data.

## Build

Needs a C++20 compiler, CMake 3.20+ and zlib.

```sh
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build     # set HWRM_RETAIL_DATA to the game's Data directory to run it against a retail archive
```

The binary is `build/hwrm_big`.

## Use

```sh
hwrm_big list    [SOURCES] [PATTERN...]          # names; -l adds size, compression and the archive each came from
hwrm_big extract [SOURCES] [PATTERN...] -o DIR   # writes the files below DIR, keeping their paths
hwrm_big cat     [SOURCES] PATH                  # one file to stdout
hwrm_big info    [SOURCES]                       # version, file count, size, and whether the index hash verifies
```

### Sources

| Option | Mounts |
|---|---|
| `-a FILE` (or a bare `FILE.big`) | One archive |
| `--data DIR` | Every `*.big` in `DIR`, by name; later names win |
| `--loose DIR` | A directory of loose files, such as a mod's data folder |
| none given | `HWRM_RETAIL_DATA`, else `HWRM_ROOT/Data` |

Sources layer in the order given, later over earlier. To look at one archive alone, give only that archive.

### Patterns

A path inside the archives, a directory (everything below it), or a wildcard: `*` matches any run including `/`, `?` one byte.
Case does not matter. Quote wildcards so the shell leaves them alone. No pattern means everything.

```sh
H=/path/to/HomeworldRM/Data
hwrm_big list    -a $H/HW2Ships.big -l 'ship/hgn_*/*.ship'
hwrm_big extract -a $H/Homeworld2.big 'leveldata/*' 'scripts/*.lua' -o out/hw2
hwrm_big cat     --data $H ship/hgn_scout/hgn_scout.ship
hwrm_big info    --data $H
```

## Notes

- **Paths come out lowercase**, with `/` separators: every path is normalized, as the game does when it looks a file up. The archive's
  own casing is not kept.
- Exit status: 0 success, 1 nothing matched or a file failed, 2 bad command line.
- Archives with an appended key block are decoded (`OpenOptions::allow_key_block`); only plaintext retail archives have been tried.
- Only version 2 archives are read.

## Origin

The reader (`src/BigArchive.cpp`, `src/VFS.cpp`) is the archive layer of the hwrm-modern engine project, copied here so the tool stands
alone. One retail file (`ship/hgn_scout/hgn_scout.hod` from `HW2Ships.big`) was extracted with this tool and with an independent
Python reader and compared: the bytes are identical.

Released under the [MIT License](LICENSE).

Homeworld is a trademark of its owners. This project is not affiliated with them.
