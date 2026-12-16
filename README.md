# fue — Filesystem Usage Explorer

[![CI](https://github.com/amarchakitus/filesystem_usage_explorer/actions/workflows/ci.yml/badge.svg)](https://github.com/amarchakitus/filesystem_usage_explorer/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/amarchakitus/filesystem_usage_explorer)](https://github.com/amarchakitus/filesystem_usage_explorer/releases/latest)
[![Linux x86_64 | aarch64](https://img.shields.io/badge/Linux-x86__64%20%7C%20aarch64-lightgrey.svg)](https://github.com/amarchakitus/filesystem_usage_explorer/releases/latest)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE.txt)

**Fast, Lustre- and HPC-friendly Linux disk usage analyzer and interactive TUI, written in C.**

`fue` is a parallel, zero-dependency alternative to `du`, `ncdu`, `gdu`, and `dua` designed for local disks and large network/parallel filesystems such as [Lustre](https://wiki.lustre.org/) and NFS. Using `getdents64()` and `statx()` with `AT_STATX_DONT_SYNC` (*lazy size on MDT*), non-privileged users can analyze multi-million-file trees without stalling cluster metadata servers—and share atomic caches in `~/.cache/fue` across login nodes.

## Why `fue`?

| Capability | `fue` | `du` | `ncdu` | `gdu` / `dua` |
| --- | --- | --- | --- | --- |
| Parallel directory & flat-directory traversal | Yes (`getdents64` + `-j`) | No | No | Yes |
| Lustre lazy MDT sizes (`AT_STATX_DONT_SYNC`) | **Yes (default)** | No | No | No |
| Zero-`statx()` inode counting (`--count-only`) | **Yes (`d_type`)** | No | No | No |
| Shared atomic cross-node cache (`~/.cache/fue`) | **Yes (v2)** | No | Export only | No |
| Colored interactive TUI + in-place `r`/`R` rescan | **Yes** | No | Yes | Yes |
| Safe opt-in parallel deletion (`--allow-delete`) | **Yes (3-step, `O_NOFOLLOW`)** | No | Yes | Yes |
| Static musl binary + built-in self-update | **Yes (`fue update`)** | System | Dynamic | Static |

## Install

Static `x86_64` and `aarch64` Linux binaries are published on every [GitHub Release](https://github.com/amarchakitus/filesystem_usage_explorer/releases) (no root or runtime dependencies required).

**Installer** (verifies `SHA256SUMS` and installs to `~/.local/bin`):

```sh
curl -fsSL https://raw.githubusercontent.com/amarchakitus/filesystem_usage_explorer/main/install.sh | sh
# or: wget -qO- https://raw.githubusercontent.com/amarchakitus/filesystem_usage_explorer/main/install.sh | sh
```

**Manual download:**

```sh
mkdir -p ~/.local/bin
curl -fL -o ~/.local/bin/fue \
  https://github.com/amarchakitus/filesystem_usage_explorer/releases/latest/download/fue-linux-$(uname -m)
chmod +x ~/.local/bin/fue
```

**Self-update** (verifies `SHA256SUMS` and atomically replaces the binary):

```sh
fue update                 # upgrade to latest release
fue update --check         # check without installing
fue update --version 0.3.5 # install a specific release
fue update --force         # reinstall current version
```

## Usage

```
fue [options] <path>
fue --tui [options] [path]
fue update [--check] [--version VER] [--force]
```

`<path>` is required for CLI scans and optional with `--tui` (defaults to `.`).

| Option | Description |
| --- | --- |
| `-j`, `--threads N` | Parallel worker threads, `1–256` (default `8`; `-j 1` is serial). |
| `-d`, `--depth N` | Directory breakdown up to `N` levels deep. |
| `--top N` | List the `N` largest regular files by allocated size (`0` disables). |
| `--count-only` | Count entries from `d_type` only—no sizes, no per-file `statx()`. |
| `--tui` | Open interactive terminal browser (read-only by default; defaults to `.`). |
| `--allow-delete` | Enable mark-and-confirm deletion inside `--tui`. |
| `--sync-size` | Disable `AT_STATX_DONT_SYNC` for exact, OST-synchronized sizes. |
| `--no-cache` | Skip reading cached results (still refreshes the cache on completion). |
| `--csv` | Emit machine-parsable CSV output. |
| `--progress` | Show a live time-throttled entry counter on stderr. |
| `--version`, `-h` | Show version or help and exit. |

### Examples

```sh
fue /scratch/project                          # summary report
fue --tui -j 16 /scratch/project              # interactive browser (read-only)
fue --tui --allow-delete -j 16                # browse cwd with deletion enabled
fue --depth 2 --top 20 /scratch/project       # per-dir breakdown + 20 largest files
fue --count-only --depth 2 /scratch/project   # fast inode count (no per-file statx)
fue --no-cache --sync-size /scratch/project   # fresh OST-synchronized scan
fue --csv /scratch/project > usage.csv        # CSV output for scripting
```

## Output Modes

- **Summary** (default): reports canonical path, apparent size (`st_size`), allocated size (`st_blocks × 512`, matching disk quotas), entry counts by type, and permission-denied errors (traversal continues past unreadable entries).
- **Per-directory breakdown (`--depth N`)**: prints each directory up to `N` levels deep, sorted largest-first among siblings by allocated size (or entry count under `--count-only`).
- **Largest files (`--top N`)**: collects the `N` largest regular files in the same single traversal using per-thread min-heaps, breaking ties by path.
- **Count-only (`--count-only`)**: classifies entries directly from `getdents64()`'s `d_type`, avoiding per-file `statx()` round-trips on Lustre MDTs—ideal for diagnosing inode quotas. Cannot be combined with `--top`, and neither reads nor writes the cache.
- **CSV (`--csv`)**: emits quoted headers and rows:
  - Summary: `canonical_path,total_size_bytes,total_blocks,reg_files,directories,symlinks,other,perm_denied_errors`
  - Breakdown (`--depth`): `depth,path,total_size_bytes,total_blocks,reg_files,directories,symlinks,other,perm_denied_errors`
  - Largest files (`--top`): `file_path,total_size_bytes,total_blocks`
  - Under `--count-only`, size/block columns remain present and empty. Cache-hit notices go to stderr in `--csv` mode to keep stdout clean.

```
  Allocated     Apparent        Files        Dirs   Denied  Path
  ---------     --------        -----        ----   ------  ----
   1.42 TiB     1.42 TiB      284,913      15,022       12  /scratch/project
 912.07 GiB   910.55 GiB      201,377       9,411        0    alice/
 655.20 GiB   654.98 GiB      150,102       6,001        0      simulations/
```

## Interactive TUI

`fue --tui [path]` scans into a compact directory-name string arena (files inside a directory are listed lazily on open) and keeps the 1,000 largest files by default (`--top N` overrides; omitted with `--count-only`). Terminal colors adapt automatically to dark/light themes and respect `NO_COLOR`.

```
 fue v0.3.5  /scratch/project/alice
 Allocated 912.07 GiB  Apparent 910.55 GiB  Items 210,788  Denied 0  [sort: size]
   Allocated    Apparent  Share                  Items  Name
                                                        ..
  655.20 GiB  654.98 GiB  71.8% [##########]   156,103  simulations/
  256.87 GiB  255.57 GiB  28.2% [####      ]    54,684  analysis/
    4.00 KiB    1.21 KiB   0.0% [          ]            README.md
```

| Key | Action |
| --- | --- |
| `↑`/`↓`, `j`/`k`, `PgUp`/`PgDn`, `g`/`G` | Navigate list |
| `Enter`, `→`, `l` | Open directory or show file details |
| `←`, `Backspace`, `h` | Parent directory (or exit overlay) |
| `a` | Toggle allocated / apparent size |
| `s` / `n` / `c` | Sort by size / name / item count |
| `i` | Entry details (including allocated/apparent ratio) |
| `r` / `R` | Rescan highlighted directory / current directory in place (`-j` threads) |
| `L` | Largest files across the tree (`Enter` jumps to parent directory) |
| `W` | Toggle deletion mode (unlocking requires typing `yes`; locking clears marks) |
| `Space`, `d` | Mark / unmark entry for deletion |
| `M`, `Tab` | Open Marked review list (`C` clears all marks) |
| `D`, `Ctrl-R` | Permanently delete marked items (Marked view only; requires typing `yes`) |
| `?` / `q` | Help / quit (marked items are never deleted on quit) |

Row indicators: `!` unreadable descendants, `@` symlink, `*` marked, `+` under a marked directory.

### Safe Opt-In Deletion

`--tui` is strictly read-only unless `--allow-delete` is passed or `W` is unlocked:

1. **Mark** items with `Space`/`d` (staging only; quitting discards marks).
2. **Review** totals and paths in the Marked view (`M`/`Tab`).
3. **Confirm** with `D`/`Ctrl-R` and type `yes` + `Enter` (`Esc` cancels).

Deletions are confined under the scanned root using `openat(..., O_NOFOLLOW)`, `getdents64()` (`d_type`), and `unlinkat()`—symlinks are unlinked as links and never followed. Subtrees and large flat directories are removed in parallel across `-j` threads with a live status-bar counter.

## Caching

`fue` hashes the `realpath()` of the target (64-bit FNV-1a) to `<cache-dir>/fue_cache_<hash>.bin`, where `<cache-dir>` resolves in order:

1. `$FUE_CACHE_DIR`
2. `$XDG_CACHE_HOME/fue`
3. `$HOME/.cache/fue` (default, `0700`—shared automatically across HPC login nodes)
4. `$TMPDIR` (or `/tmp`) fallback

- Writes go to a per-host, per-PID hidden temp file (`0600`, `O_EXCL | O_NOFOLLOW`), check `close()` for NFS flush errors, and atomically `rename()` into place—safe across login nodes without file locking.
- Reads verify `O_NOFOLLOW`, bounds, and the full stored canonical path.
- Any query whose requested `--depth` and `--top` are covered by the cached scan is served immediately (including `--tui`).
- In-TUI deletions and `r`/`R` rescans update the cached tree on clean exit (or invalidate it on partial failure). `--count-only` never writes a cache.
- Caches do not expire automatically; pass `--no-cache` or remove `~/.cache/fue/fue_cache_*.bin` to force a rescan.

## Building from Source

Requires a C11 compiler, Linux 4.11+ / glibc 2.28+ (`statx`), and `ncursesw` (optional; pass `WITH_TUI=no` to omit `--tui`).

```sh
make                                    # build ./fue
make check                              # build and run pytest suite
make CC=clang CFLAGS='-O3 -march=native'
make install-strip prefix=$HOME/.local  # user-local install (honors DESTDIR)
```

Or using [`pixi`](https://pixi.sh/) / [`cvenv`](https://github.com/amarchakitus/cvenv) with [pixi.toml](pixi.toml):

```sh
pixi run test
```

## Notes

- Symlinks are counted and reported but never traversed.
- Default lazy-size mode reflects the Lustre MDT's cached view; pass `--sync-size` for exact OST-synchronized sizes.
- Paths exceeding `PATH_MAX` (4096) are skipped with a warning.
- On shared cluster filesystems, `-j 8` to `-j 16` usually saturates the metadata server without degrading service for other users.

## References & Credits

- [`statx(2)` manual page](https://man7.org/linux/man-pages/man2/statx.2.html) · [Lazy Size on MDS (LUG 2018)](https://wiki.lustre.org/images/4/4f/LUG2018-Lazy_Size_on_MDS-Xi.pdf)
- Forked from [CSCfi/filesystem_usage_explorer](https://github.com/CSCfi/filesystem_usage_explorer) by [CSC – IT Center for Science](https://www.csc.fi/) (Jaan Tollander de Balsch). Both are licensed under the MIT License ([LICENSE.txt](LICENSE.txt)).
