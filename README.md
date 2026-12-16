# fue — Filesystem Usage Explorer

[![CI](https://github.com/amarchakitus/filesystem_usage_explorer/actions/workflows/ci.yml/badge.svg)](https://github.com/amarchakitus/filesystem_usage_explorer/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/amarchakitus/filesystem_usage_explorer)](https://github.com/amarchakitus/filesystem_usage_explorer/releases/latest)
[![Platform: Linux x86_64 | aarch64](https://img.shields.io/badge/Linux-x86__64%20%7C%20aarch64-lightgrey.svg)](https://github.com/amarchakitus/filesystem_usage_explorer/releases/latest)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE.txt)

**A fast, Lustre- and HPC-friendly Linux disk usage analyzer and interactive TUI — written in C.**

`fue` is a parallel, zero-dependency alternative to `du`, `ncdu`, `gdu`, and `dua`
built for both local disks and large HPC/network filesystems like
[Lustre](https://wiki.lustre.org/) and NFS. It reports apparent size, allocated
blocks, largest files, and inode/file-type counts using Linux's `getdents64()`
and `statx()` (`AT_STATX_DONT_SYNC` "lazy size on MDT") so ordinary,
non-privileged users can analyze multi-million-file trees without stalling
cluster metadata servers. Results are cached atomically in `~/.cache/fue` so
repeated queries — even across separate HPC login nodes — return instantly.

## Why `fue`?

| Capability | `fue` | `du` | `ncdu` | `gdu` / `dua` |
| --- | --- | --- | --- | --- |
| Parallel directory & flat-dir traversal | Yes (`getdents64` + `-j`) | No | No | Yes |
| Lustre lazy MDT sizes (`AT_STATX_DONT_SYNC`) | **Yes (default)** | No | No | No |
| Zero-`statx()` inode counting (`--count-only`) | **Yes (`d_type`)** | No | No | No |
| Persistent cross-node cache (`~/.cache/fue`) | **Yes (atomic v2)** | No | Export only | No |
| Interactive colored TUI + in-place `r`/`R` rescan | **Yes** | No | Yes | Yes |
| Safe opt-in parallel deletion (`--allow-delete`) | **Yes (3-step, `O_NOFOLLOW`)** | No | Yes | Yes |
| Single static musl binary + self-update | **Yes (`fue update`)** | System | Dynamic | Static |

## Features

- **Lustre-aware** — uses `statx()` with the `AT_STATX_DONT_SYNC` flag to read
  cached (approximate) sizes from the Lustre MDT, avoiding expensive
  synchronization with OSTs. Use `--sync-size` when you need exact values.
- **Non-privileged** — runs as any user; permission-denied errors are counted
  and reported rather than aborting the traversal.
- **Parallel traversal** — a pool of worker threads (8 by default, `-j` to
  change) reads directories via `getdents64()` (128 KiB buffers) and parallelizes
  both subdirectory walks and large flat directories, keeping several metadata
  requests in flight at once. On network filesystems, where each `statx()` is a
  server round-trip, this is several times faster than a serial walk.
- **Iterative traversal** — directories are walked with an explicit heap stack,
  so arbitrarily deep trees won't overflow the call stack. Symlinks are not
  followed; `.` and `..` are skipped.
- **Shared atomic caching** — results (totals, directory trees for `--depth`/`--tui`,
  and largest-files lists for `--top`) are cached per canonical path in
  `~/.cache/fue` (overridable via `$FUE_CACHE_DIR` / `$XDG_CACHE_HOME`) using
  lock-free atomic temp-file + `rename()` writes so HPC login nodes share caches
  safely. A cache hit reports how old the cached result is.
- **Human-readable or CSV output** — readable report by default, or
  machine-parsable CSV with `--csv`.
- **Per-directory breakdown** — `--depth N` reports usage for every directory
  up to `N` levels below the target, from a single traversal.
- **Interactive colored TUI** — `fue --tui` (defaulting to `.`) scans once, then
  lets you browse the tree in a dua/gdu-style terminal UI with in-place `r`/`R`
  subtree rescanning and `NO_COLOR` support. It is read-only by default; pass
  `--allow-delete` (or press `W` and type `yes`) to opt in to a three-step
  parallel deletion workflow (mark, review in the Marked list, and confirm by
  typing `yes`).
- **Largest files** — `--top N` also lists the `N` largest regular files
  anywhere in the tree, by allocated size (what quotas count), from the same
  single traversal: each worker keeps a small heap, so only files that make the
  list ever have a path built. Ties are broken by path, so the list is the same
  every run. `--tui` keeps the 1000 largest by default; press `L` there to see
  them and Enter to jump to a file's directory.
- **Count-only mode** — `--count-only` counts files, directories and links
  per directory from the directory listings alone (`d_type`), with no
  `statx()` per entry. On Lustre that removes one metadata-server round trip
  per file, so it is several times faster and far lighter on the MDT — the
  tool for inode quotas. Sizes are not measured (CSV keeps its columns with
  the size fields empty); the TUI then sorts and draws bars by item count.
- **Live progress** — optional time-throttled progress counter on stderr.

## Download

Every [release](https://github.com/amarchakitus/filesystem_usage_explorer/releases)
has prebuilt, fully static binaries for x86_64 and aarch64 Linux. They run on old and
new distributions alike, including HPC systems where you cannot install packages.

The quickest way is the install script, which picks the binary for your
machine, checks it against the release's `SHA256SUMS` and installs it into
`~/.local/bin` (no root needed):

```sh
curl -fsSL https://raw.githubusercontent.com/amarchakitus/filesystem_usage_explorer/main/install.sh | sh
```
or
```sh
wget -qO- https://raw.githubusercontent.com/amarchakitus/filesystem_usage_explorer/main/install.sh | sh
```
Or download a binary by hand:

```sh
mkdir -p ~/.local/bin
curl -fL -o ~/.local/bin/fue \
  https://github.com/amarchakitus/filesystem_usage_explorer/releases/latest/download/fue-linux-$(uname -m)
chmod +x ~/.local/bin/fue
fue --version
```

Each release also has a `SHA256SUMS` file to check the download against
(`sha256sum -c --ignore-missing SHA256SUMS` in the download directory).

### Updating

Once installed, `fue` can update itself in place from GitHub Releases (verifying
the release's `SHA256SUMS` and atomically replacing the running binary):

```sh
fue update                 # upgrade to the latest release if newer
fue update --check         # check for a newer release without installing
fue update --version 0.2.0 # install a specific release
fue update --force         # reinstall even if already on the target version
```

## Usage

```
fue [options] <path>
fue update [--check] [--version VER] [--force]
```

| Option               | Description                                                              |
| -------------------- | ------------------------------------------------------------------------ |
| `--csv`              | Output in parsable CSV format.                                           |
| `--sync-size`        | Turn off `AT_STATX_DONT_SYNC` to get exact (synchronized) sizes.         |
| `--no-cache`         | Do not read an existing cache. The cache is still written afterwards.    |
| `--progress`         | Show a live counter of processed entries (updated every 100), on stderr. |
| `-j`, `--threads N`  | Scan with `N` parallel threads, 1–256 (default 8). `-j 1` is serial.     |
| `-d`, `--depth N`    | Break usage down by directory, `N` levels deep (see below).              |
| `--count-only`       | Count entries only (no sizes, no per-file `statx()`); fast on Lustre.    |
| `--top N`            | Also list the `N` largest files (by allocated size); 0 turns it off.     |
| `--tui`              | Browse the results interactively (read-only by default; see below).      |
| `--allow-delete`     | Enable mark-and-confirm deletion inside `--tui`.                         |
| `-h`, `--help`       | Show usage and exit.                                                     |

Exactly one target path is required (optional with `--tui`, which defaults to `.`).

### Examples

```sh
# Analyze a directory tree (human-readable)
fue /scratch/project_2001234

# Force fresh results, ignoring any cache, with progress
fue --no-cache --progress /scratch/project_2001234

# Usage of each project directory and one level below it
fue --depth 2 /scratch/project_2001234

# Scan, then browse the tree interactively (read-only by default)
fue --tui -j 16 /scratch/project_2001234

# Browse interactively with mark-and-confirm deletion enabled
fue --tui --allow-delete -j 16 /scratch/project_2001234

# Use more threads on a large tree (or -j 1 for a gentle serial scan)
fue -j 16 /scratch/project_2001234

# Machine-parsable output for scripting
fue --csv /scratch/project_2001234 > usage.csv

# Exact sizes synchronized from the OSTs (slower on Lustre)
fue --sync-size /scratch/project_2001234

# Where are the files? Count entries only -- no sizes, but no per-file
# metadata request either, so it is fast and light on Lustre (inode quotas)
fue --count-only --depth 2 /scratch/project_2001234

# The 20 largest files anywhere in the tree
fue --top 20 /scratch/project_2001234
```

### Output

The default report looks like:

```
--------------------------------------------------
Disk Usage Analysis Report
--------------------------------------------------
Canonical Path:           /scratch/project_2001234
Total Apparent Size:      1.42 TiB (1561893203968 bytes)
Total Allocated Blocks:   3050573056 (allocated size: 1.42 TiB)
Regular Files Count:      284913
Directories Count:        15022
Symbolic Links Count:     431
Other Files Count:        7
Permission Denied Errors: 12
--------------------------------------------------
```

- **Total Apparent Size** is the sum of `st_size` over all entries (the logical
  file size).
- **Total Allocated Blocks** is the sum of `st_blocks` (512-byte units); the
  "allocated size" shown alongside is `blocks × 512`, reflecting actual space
  consumed.
- **Permission Denied Errors** counts entries that could not be read; the
  traversal continues past them.

In `--csv` mode the same data is emitted as a header row plus one data row, with
the canonical path quoted:

```
canonical_path,total_size_bytes,total_blocks,reg_files,directories,symlinks,other,perm_denied_errors
"/scratch/project_2001234",1561893203968,3050573056,284913,15022,431,7,12
```

When a cache is hit, the cache age is reported. In default mode this prints to
stdout (`Cache loaded. Cache age: ...`); in `--csv` mode it is written to stderr
(`Cache hit. Cache age: ...`) to keep stdout clean for parsing.

### Per-directory breakdown

With `--depth N`, `fue` instead prints one row per directory up to `N` levels
below the target, indented under its parent and sorted largest first (by
allocated size, or by entry count with `--count-only`) among its siblings. Each row covers that directory's whole
subtree, and the first row is the grand total:

```
  Allocated     Apparent        Files        Dirs   Denied  Path
  ---------     --------        -----        ----   ------  ----
   1.42 TiB     1.42 TiB      284,913      15,022       12  /scratch/project_2001234
 912.07 GiB   910.55 GiB      201,377       9,411        0    alice/
 655.20 GiB   654.98 GiB      150,102       6,001        0      simulations/
 256.87 GiB   255.57 GiB       51,275       3,409        0      analysis/
 541.71 GiB   541.10 GiB       83,536       5,610       12    bob/
 ...
```

`Files` counts regular files; `Dirs` includes the directory itself. With
`--csv` the breakdown is one row per directory, in the same order:
`depth,path,total_size_bytes,total_blocks,reg_files,directories,symlinks,other,perm_denied_errors`.
If a cached scan already covers at least depth `N` (for example from a prior
`--depth` or `--tui` run), `--depth N` is served from the cache unless
`--no-cache` is given.

### Largest files

`--top N` adds a list of the `N` largest regular files anywhere under the
target, by allocated size, after the report (or the breakdown):

```
Largest 3 files (by allocated size):
  Allocated     Apparent  Path
  ---------     --------  ----
  63.80 GiB    63.80 GiB  /scratch/project_2001234/alice/simulations/run_017.zarr.zip
  12.41 GiB    12.41 GiB  /scratch/project_2001234/bob/checkpoints/epoch_90.pt
   9.02 GiB     9.02 GiB  /scratch/project_2001234/alice/analysis/era5_2020.nc
```

With `--csv` the list follows as its own block: `file_path,total_size_bytes,total_blocks`.
It comes from the same single traversal (each thread keeps a small heap of its
largest files), so it costs no extra metadata requests. Files of equal size are
ordered by path, so the list is the same every run. If a cached scan already
kept at least `N` largest files, `--top N` is served from the cache unless
`--no-cache` is given.

### Count-only mode

`--count-only` answers "where are the files?" (an inode quota) without asking
for any file's size. Each entry's type comes with the directory listing
(`d_type`), so there is no `statx()` per entry -- on Lustre, no metadata-server
round trip per file -- which makes it several times faster and much lighter on
a shared MDT. `statx()` is used only where the file system does not report the
type. Counts are identical to a full scan.

The report and `--depth` breakdown then show counts only, the breakdown sorted
by entry count:

```
      Entries        Files        Dirs   Denied  Path
      -------        -----        ----   ------  ----
   13,702,415   13,611,290      91,002        0  /scratch/project_2001234
   12,904,377   12,850,114      54,201        0    alice/
      ...
```

`--csv` keeps its usual columns, with `total_size_bytes` and `total_blocks`
left empty. `--count-only` cannot be combined with `--top` (which needs sizes),
and it neither reads nor writes the cache.

### Interactive browser

`fue --tui [path]` scans the tree (defaulting to `.`, showing progress), then opens a browser in
the terminal. Each row shows an entry's allocated and apparent size, its share
of the current directory, a bar relative to the largest entry, and (for
directories) how many entries it contains:

```
 fue v0.3.0  /scratch/project_2001234/alice
 Allocated 912.07 GiB  Apparent 910.55 GiB  Items 210,788  Denied 0  [sort: size]
   Allocated    Apparent  Share                  Items  Name
                                                        ..
  655.20 GiB  654.98 GiB  71.8% [##########]   156,103  simulations/
  256.87 GiB  255.57 GiB  28.2% [####      ]    54,684  analysis/
    4.00 KiB    1.21 KiB   0.0% [          ]            README.md
```

| Key                  | Action                                                 |
| -------------------- | ------------------------------------------------------ |
| Up/Down, `j`/`k`     | Move                                                   |
| PgUp/PgDn, `g`/`G`   | Move a page / to the top or bottom                     |
| Enter, Right, `l`    | Open a directory (or show a file's details)            |
| Left, Backspace, `h` | Go to the parent directory                             |
| `a`                  | Toggle allocated / apparent size for bars and sorting  |
| `s` / `n` / `c`      | Sort by size / name / item count                       |
| `i`                  | Show details, including the allocated / apparent ratio |
| `r` / `R`            | Rescan highlighted directory / current directory in place (`-j` threads) |
| `L`                  | Largest files in the tree; Enter goes to its folder    |
| `W`                  | Toggle deletion mode (unlocking asks to type `yes`; locking clears marks) |
| `Space`, `d`         | Mark / unmark an entry for deletion (staging only)     |
| `M`, `Tab`           | Open the Marked review list (`C` clears all marks)     |
| `D`, `Ctrl-R`        | Delete marked items (only in Marked view; requires typing `yes`) |
| `?`                  | Help                                                   |
| `q`                  | Quit (marked items are never deleted on quit)          |

`!` marks directories containing entries that could not be read (their totals
are undercounts), `@` marks symbolic links, `*` marks entries staged for
deletion, and `+` marks entries covered by a marked parent directory. Color is
enabled automatically on color terminals (adapting to your terminal background)
and disabled when `NO_COLOR` is set.

By default `--tui` is strictly read-only: nothing can be deleted or changed.
Pass `--allow-delete` alongside `--tui` — or press `W` during an active TUI
session and type `yes` to unlock — to enable a three-step deletion workflow
inspired by `dua-cli`:

1. **Mark** entries with `Space` or `d` while browsing (or in `L` largest files).
   Nothing is touched on disk while marking, and quitting discards all marks.
2. **Review** all staged entries and total reclaimable space in the Marked view
   (`M` or `Tab`), unmarking anything you want to keep.
3. **Confirm** by pressing `D` or `Ctrl-R` inside the Marked view and typing
   `yes` + `Enter` (`Esc` or any other input cancels).

All deletions are strictly confined under the scanned root directory and use
`openat(..., O_NOFOLLOW)`, `getdents64()` (`d_type`), and `unlinkat()`, so
symbolic links are unlinked as links and never followed. Directory trees and
large flat directories are deleted in parallel across `-j` threads with a live
removed-entry counter in the status bar.

With `--count-only` the size columns are left out; rows are sorted by item
count and the share and bars are by item count too:

```
 Items 210,788  Denied 0  [sort: items]  (--count-only: no sizes)
  Share                  Items  Name
  74.1% [##########]   156,103  simulations/
  25.9% [###       ]    54,684  analysis/
   0.0% [          ]            README.md
```

To keep memory small on very large trees, the scan stores totals for every
directory in a compact string arena (not individual files); a directory's files
are listed the first time you open it. The one exception is the list behind `L`:
the 1000 largest files by default (`--top N` changes that; not with
`--count-only`). `--tui` cannot be combined with `--csv`, and reuses a cached
full-tree scan when available (pass `--no-cache` to force a fresh scan).

## Caching

On each run `fue` resolves the target to its canonical path (`realpath()`) and
derives a cache filename from a 64-bit FNV-1a hash of that path:

```
<cache-dir>/fue_cache_<16-hex-hash>.bin
```

`<cache-dir>` is resolved in order:

1. `$FUE_CACHE_DIR` (if set)
2. `$XDG_CACHE_HOME/fue` (if set)
3. `$HOME/.cache/fue` (default — automatically shared across login nodes on HPC
   clusters with a shared home directory, created with `0700` permissions)
4. `$TMPDIR` (or `/tmp`) fallback if none of the above is available/writable

Cache files are written atomically to a unique per-host/per-PID hidden temporary
file (`0600`, `O_EXCL | O_NOFOLLOW`) in the same directory and moved into place
with `rename()` after verifying `close()`, so concurrent readers and writers
across login nodes never observe truncated or corrupt cache files without
requiring NFS/Lustre file locking. Cache reads also use `O_NOFOLLOW` and
re-compare the full canonical path stored in the header, so hash collisions are
harmless — a mismatch is simply treated as a cache miss.

- A successful run writes the cache (storing totals, plus the directory tree
  when `--depth`/`--tui` is used and the largest-files list when `--top`/`--tui`
  is used).
- A subsequent run hits the cache whenever the cached depth and largest-files
  count cover the current request, returning immediately and reporting the cache
  age.
- `--no-cache` skips reading the cache but still refreshes it.
- Deletions and `r`/`R` rescans made inside `--tui` update the cached tree on
  exit (or invalidate the cache if a partial failure occurred).
- `--count-only` neither reads nor writes the cache, since it has no sizes.

Caches do not expire automatically; delete the `fue_cache_*.bin` files (or use
`--no-cache`) to force a recomputation.

## Notes & limitations

- Symbolic links are reported and counted but never traversed.
- With the default lazy-size mode, sizes reflect the MDT's possibly-stale view;
  use `--sync-size` for authoritative numbers at the cost of performance.
- Individual paths longer than `PATH_MAX` (4096) are skipped with a warning.
- Speedup from threads levels off once the metadata server (or local disk) is
  saturated, typically somewhere around 8–16 threads. On shared systems, keep
  `-j` modest so a scan doesn't overload the metadata server for other users.
- With multiple threads, error and warning messages may appear in any order.
- `--count-only` trusts the type the directory listing reports; on a file
  system that reports none (`DT_UNKNOWN`) it falls back to `statx()` for those
  entries, so it is never wrong, only slower there.

## Building

The build uses standard GNU Makefile conventions and depends on a C11
compiler, a Linux kernel/glibc with `statx()` support (Linux 4.11+,
glibc 2.28+) and, for `--tui`, the ncursesw library and headers. On systems
without ncurses, build with `make WITH_TUI=no` to leave the browser out.

```sh
make            # build ./fue
make check      # build and run the pytest test suite (alias: make test)
```

Or with [`pixi`](https://pixi.sh/) / [`cvenv`](https://github.com/amarchakitus/cvenv) using the included [pixi.toml](pixi.toml):

```sh
pixi run test   # builds ./fue with the env's C toolchain + ncurses and runs pytest
```

Build flags can be overridden on the command line, for example:

```sh
make CC=clang CFLAGS='-O3 -march=native'
```

### Installation

Installs to `/usr/local` by default, honoring `prefix` and `DESTDIR`:

```sh
make install prefix=$HOME/.local        # user-local install
make install-strip prefix=$HOME/.local  # install with symbols stripped
```

## References

- [`statx(2)` manual page](https://man7.org/linux/man-pages/man2/statx.2.html)
- [Lazy Size on MDS (LUG 2018)](https://wiki.lustre.org/images/4/4f/LUG2018-Lazy_Size_on_MDS-Xi.pdf)

## Credits

`fue` was created by [CSC – IT Center for Science](https://www.csc.fi/)
(written by Jaan Tollander de Balsch) as
[CSCfi/filesystem_usage_explorer](https://github.com/CSCfi/filesystem_usage_explorer):
the `statx()`-based, Lustre-aware scanner with lazy sizes, result caching and
CSV output. This repository is a fork of it that adds parallel `getdents64()`/`statx()`
traversal, the `--depth` breakdown, the colored interactive TUI (`--tui`) with
in-place rescanning and safe opt-in parallel deletion (`--allow-delete`), the
largest-files list (`--top`), count-only mode (`--count-only`), shared atomic
v2 caching (`~/.cache/fue`), self-update (`fue update`), and prebuilt static
musl binaries.

Both are released under the MIT License; the original copyright notice is kept
in [LICENSE.txt](LICENSE.txt).
