#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <time.h>
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>

#include "fue.h"

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/* Version string is normally injected by the build (see Makefile). */
#ifndef FUE_VERSION
#define FUE_VERSION "unknown"
#endif

/* Fallback definitions for older header versions if necessary */
#ifndef AT_STATX_DONT_SYNC
#define AT_STATX_DONT_SYNC 0x4000
#endif

#ifndef AT_SYMLINK_NOFOLLOW
#define AT_SYMLINK_NOFOLLOW 0x0100
#endif

/* Worker thread count.  Traversal is dominated by statx() latency (an MDT
 * round-trip on Lustre), so a modest pool keeps several requests in flight
 * without flooding the metadata server. */
#define DEFAULT_THREADS 8
#define MAX_THREADS     256

/* Per-worker getdents64() buffer size (128 KiB avoids musl's tiny 2 KiB
 * readdir() buffer and reduces metadata RPCs on large directories). */
#define DIR_BUF_SIZE (128 * 1024)

/* Large flat-directory parallelization: once a single directory has more than
 * FLAT_BATCH_THRESHOLD non-directory entries and multiple threads are active,
 * remaining entries are dispatched in chunks of FLAT_BATCH_SIZE so all workers
 * issue statx() calls in parallel. */
#define FLAT_BATCH_THRESHOLD 256
#define FLAT_BATCH_SIZE      512

/* Progress throttling: flush thread-local counter every PROGRESS_BATCH entries
 * and redraw stderr at most once every PROGRESS_INTERVAL_NS (100 ms). */
#define PROGRESS_BATCH       100
#define PROGRESS_INTERVAL_NS 100000000LL

/* Deepest --depth accepted; no path that fits in PATH_MAX can be deeper. */
#define MAX_DEPTH (PATH_MAX / 2)

/* --top: largest files kept (each costs a path); the TUI keeps this many. */
#define MAX_TOP         1000000
#define DEFAULT_TUI_TOP 1000

/* Cache file format identity. Bump CACHE_VERSION whenever the on-disk layout or
 * the semantics of any cached field change, so older incompatible cache files
 * are rejected instead of silently misread under the new layout.
 *
 * v2 stores totals plus optional serialized dir_tree (for --depth / --tui) and
 * top_files (for --top / --tui), satisfying any query whose requested depth
 * and top count do not exceed what was cached. */
#define CACHE_MAGIC   0x46554543u   /* "FUEC" */
#define CACHE_VERSION 2u

struct cache_header {
    uint32_t magic;
    uint32_t version;
    char canonical_path[PATH_MAX];
    time_t timestamp;
    uint64_t total_size;
    uint64_t total_blocks;
    uint64_t reg_count;
    uint64_t dir_count;
    uint64_t sym_count;
    uint64_t other_count;
    uint64_t perm_denied_count;
    int32_t cached_max_depth;
    uint32_t reserved;
    uint64_t cached_top_cap;
    uint64_t node_count;
    uint64_t names_len;
    uint64_t top_count;
    uint64_t top_paths_len;
};

struct cache_dir_node {
    uint64_t name_off;
    uint64_t parent;
    int32_t depth;
    uint32_t reserved;
    struct stats s;
};

struct cache_big_file {
    uint64_t path_off;
    uint64_t size;
    uint64_t blocks;
};

/* Kernel ABI layout for SYS_getdents64 (stable on Linux since 2.4). */
struct linux_dirent64 {
    uint64_t d_ino;
    int64_t d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[];
};

/* --count-only: entries are classified from getdents64's d_type, with no
 * statx() per entry, so no sizes are known; the printers leave them out. */
static bool g_count_only = false;

/* 64-bit FNV-1a hash used only to derive a cache filename from the canonical
 * path.  This is a fast non-cryptographic hash; collisions are harmless because
 * the cache reader re-compares the full canonical path before trusting a hit. */
uint64_t fnv1a_64(const char *str) {
    uint64_t hash = 0xcbf29ce484222325ULL;
    while (*str) {
        hash ^= (unsigned char)*str++;
        hash *= 0x100000001b3ULL;
    }
    return hash;
}

/* Format sizes in human-readable representations */
void format_size(uint64_t bytes, char *buf, size_t buf_size) {
    const char *units[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB", "EiB"};
    int unit_idx = 0;
    double size = (double)bytes;
    while (size >= 1024.0 && unit_idx < 6) {
        size /= 1024.0;
        unit_idx++;
    }
    if (unit_idx == 0) {
        snprintf(buf, buf_size, "%" PRIu64 " B", bytes);
    } else {
        snprintf(buf, buf_size, "%.2f %s", size, units[unit_idx]);
    }
}

/* Helper to format numbers with commas (e.g. 1000 -> 1,000) */
void format_commas(uint64_t val, char *buf, size_t buf_size) {
    char temp[32];
    int len = snprintf(temp, sizeof(temp), "%" PRIu64, val);
    if (len <= 0) {
        buf[0] = '\0';
        return;
    }
    int out_idx = 0;
    for (int i = 0; i < len; i++) {
        if (i > 0 && (len - i) % 3 == 0) {
            if (out_idx < (int)buf_size - 1) {
                buf[out_idx++] = ',';
            }
        }
        if (out_idx < (int)buf_size - 1) {
            buf[out_idx++] = temp[i];
        }
    }
    buf[out_idx] = '\0';
}

/* Format cache age in a readable string */
void format_age(double seconds, char *buf, size_t buf_size) {
    if (seconds < 0) {
        seconds = 0;
    }
    if (seconds < 60) {
        snprintf(buf, buf_size, "%.0f second(s)", seconds);
    } else if (seconds < 3600) {
        int minutes = (int)(seconds / 60);
        int secs = (int)seconds % 60;
        snprintf(buf, buf_size, "%d minute(s), %d second(s)", minutes, secs);
    } else {
        int hours = (int)(seconds / 3600);
        int minutes = ((int)seconds % 3600) / 60;
        snprintf(buf, buf_size, "%d hour(s), %d minute(s)", hours, minutes);
    }
}

/* Print results based on execution mode */
void print_results(const char *canonical_path, uint64_t total_size, uint64_t total_blocks,
                   uint64_t reg_count, uint64_t dir_count, uint64_t sym_count, uint64_t other_count,
                   uint64_t perm_denied, bool csv_mode) {
    if (csv_mode && g_count_only) {
        /* Same columns; sizes are not measured, so those fields are empty. */
        printf("canonical_path,total_size_bytes,total_blocks,reg_files,directories,symlinks,other,perm_denied_errors\n");
        printf("\"%s\",,,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n",
               canonical_path, reg_count, dir_count, sym_count, other_count, perm_denied);
    } else if (csv_mode) {
        printf("canonical_path,total_size_bytes,total_blocks,reg_files,directories,symlinks,other,perm_denied_errors\n");
        printf("\"%s\",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n",
               canonical_path,
               total_size,
               total_blocks,
               reg_count,
               dir_count,
               sym_count,
               other_count,
               perm_denied);
    } else {
        char size_buf[64];
        char blocks_buf[64];
        format_size(total_size, size_buf, sizeof(size_buf));
        format_size(total_blocks * 512, blocks_buf, sizeof(blocks_buf));

        printf("--------------------------------------------------\n");
        printf("Disk Usage Analysis Report\n");
        printf("--------------------------------------------------\n");
        printf("Canonical Path:           %s\n", canonical_path);
        if (g_count_only) {
            printf("Sizes:                    not measured (--count-only)\n");
            printf("Total Entries:            %" PRIu64 "\n",
                   reg_count + dir_count + sym_count + other_count);
        } else {
            printf("Total Apparent Size:      %s (%" PRIu64 " bytes)\n", size_buf, total_size);
            printf("Total Allocated Blocks:   %" PRIu64 " (allocated size: %s)\n", total_blocks, blocks_buf);
        }
        printf("Regular Files Count:      %" PRIu64 "\n", reg_count);
        printf("Directories Count:        %" PRIu64 "\n", dir_count);
        printf("Symbolic Links Count:     %" PRIu64 "\n", sym_count);
        printf("Other Files Count:        %" PRIu64 "\n", other_count);
        printf("Permission Denied Errors: %" PRIu64 "\n", perm_denied);
        printf("--------------------------------------------------\n");
    }
}

/* Add every counter in src into dst. */
static void stats_add(struct stats *dst, const struct stats *src) {
    dst->total_size += src->total_size;
    dst->total_blocks += src->total_blocks;
    dst->reg_count += src->reg_count;
    dst->dir_count += src->dir_count;
    dst->sym_count += src->sym_count;
    dst->other_count += src->other_count;
    dst->perm_denied_count += src->perm_denied_count;
    dst->total_processed += src->total_processed;
}

/* Make room for one more element in a growable array, doubling its capacity
 * when full.  Returns the (possibly moved) array, or NULL on allocation
 * failure, in which case the original array is left untouched. */
static void *grow_array(void *items, size_t *cap, size_t count, size_t elem_size) {
    if (count < *cap) {
        return items;
    }
    size_t new_cap = *cap == 0 ? 64 : *cap * 2;
    void *new_items = realloc(items, new_cap * elem_size);
    if (new_items) {
        *cap = new_cap;
    }
    return new_items;
}

/* A directory still to be visited. */
struct dir_item {
    char *path;  /* heap-owned */
    size_t node; /* breakdown node that this directory's contents count towards */
    int depth;   /* levels below the traversal root, which is depth 0 */
};

/* A growable LIFO stack of directories still to be visited. */
struct dir_stack {
    struct dir_item *items;
    size_t count;
    size_t cap;
};

static bool dir_stack_push(struct dir_stack *st, struct dir_item item) {
    struct dir_item *items = grow_array(st->items, &st->cap, st->count, sizeof(*items));
    if (!items) {
        return false;
    }
    st->items = items;
    st->items[st->count++] = item;
    return true;
}

static bool dir_stack_pop(struct dir_stack *st, struct dir_item *out) {
    if (st->count == 0) {
        return false;
    }
    *out = st->items[--st->count];
    return true;
}

/* Subdirectory buffered locally during scan_directory() so all discovered
 * subdirectories are inserted into dir_tree and work_queue under a single lock. */
struct pending_subdir {
    char *path;      /* heap-owned full path */
    size_t name_off; /* offset of basename inside path */
    size_t parent;   /* parent breakdown node */
    int depth;
    struct stats self;
};

struct pending_list {
    struct pending_subdir *items;
    size_t count;
    size_t cap;
};

static bool pending_list_push(struct pending_list *pl, struct pending_subdir sub) {
    struct pending_subdir *items = grow_array(pl->items, &pl->cap, pl->count, sizeof(*items));
    if (!items) {
        return false;
    }
    pl->items = items;
    pl->items[pl->count++] = sub;
    return true;
}

/* A batch of non-directory basenames from a large flat directory, processed in
 * parallel by worker threads. */
struct stat_batch {
    char *dir_path;   /* heap-owned copy of directory path (NULL when processed inline) */
    size_t node;      /* breakdown node to attribute stats to */
    char *names;      /* packed NUL-terminated basenames */
    size_t names_len;
    size_t names_cap;
    size_t count;
};

struct batch_stack {
    struct stat_batch *items;
    size_t count;
    size_t cap;
};

static bool batch_append_name(struct stat_batch *b, const char *name) {
    size_t len = strlen(name) + 1;
    if (b->names_len + len > b->names_cap) {
        size_t new_cap = b->names_cap ? b->names_cap * 2 : 8192;
        while (new_cap < b->names_len + len) {
            new_cap *= 2;
        }
        char *grown = realloc(b->names, new_cap);
        if (!grown) {
            return false;
        }
        b->names = grown;
        b->names_cap = new_cap;
    }
    memcpy(b->names + b->names_len, name, len);
    b->names_len += len;
    b->count++;
    return true;
}

static bool batch_stack_push(struct batch_stack *bs, struct stat_batch b) {
    struct stat_batch *items = grow_array(bs->items, &bs->cap, bs->count, sizeof(*items));
    if (!items) {
        return false;
    }
    bs->items = items;
    bs->items[bs->count++] = b;
    return true;
}

static bool batch_stack_pop(struct batch_stack *bs, struct stat_batch *out) {
    if (bs->count == 0) {
        return false;
    }
    *out = bs->items[--bs->count];
    return true;
}

/* Append a node storing `name` inside the contiguous `t->names` string arena.
 * Returns its index, or SIZE_MAX on allocation failure. */
size_t dir_tree_add(struct dir_tree *t, const char *name, size_t parent, int depth,
                    const struct stats *s) {
    struct dir_node *nodes = grow_array(t->nodes, &t->cap, t->count, sizeof(*nodes));
    if (!nodes) {
        return SIZE_MAX;
    }
    t->nodes = nodes;

    size_t len = strlen(name) + 1;
    if (t->names_len + len > t->names_cap) {
        size_t new_cap = t->names_cap == 0 ? 4096 : t->names_cap * 2;
        while (new_cap < t->names_len + len) {
            new_cap *= 2;
        }
        char *grown = realloc(t->names, new_cap);
        if (!grown) {
            return SIZE_MAX;
        }
        t->names = grown;
        t->names_cap = new_cap;
    }
    size_t off = t->names_len;
    memcpy(t->names + off, name, len);
    t->names_len += len;

    t->nodes[t->count] = (struct dir_node){
        .name_off = off,
        .parent = parent,
        .depth = depth,
        .s = *s,
        .deleted = false,
    };
    return t->count++;
}

/* Write the full path of node i into buf.  Nodes only store their own basename
 * in the string arena, so the path is rebuilt from node i up to the root. */
void dir_tree_path(const struct dir_tree *t, size_t i, char *buf, size_t size) {
    char tmp[PATH_MAX];
    size_t pos = sizeof(tmp) - 1;
    tmp[pos] = '\0';
    for (;;) {
        const char *name = dir_node_name(t, i);
        size_t len = strlen(name);
        if (len > pos) {
            break;
        }
        pos -= len;
        memcpy(tmp + pos, name, len);
        if (i == 0) {
            break;
        }
        i = t->nodes[i].parent;
        /* Avoid "//usr" when the root itself is "/". */
        const char *parent = dir_node_name(t, i);
        bool parent_ends_in_slash = i == 0 && parent[strlen(parent) - 1] == '/';
        if (!parent_ends_in_slash) {
            if (pos == 0) {
                break;
            }
            tmp[--pos] = '/';
        }
    }
    snprintf(buf, size, "%s", tmp + pos);
}

void dir_tree_free(struct dir_tree *t) {
    free(t->nodes);
    free(t->names);
    *t = (struct dir_tree){0};
}

/* ---- largest files ----------------------------------------------------------
 * Each worker keeps its own min-heap of the cap largest regular files it has
 * seen (by allocated blocks, what quotas count), so the hot path takes no
 * lock and builds a path only for a file that makes the list. The heaps are
 * merged once, when the workers finish. */
static bool big_less(const struct big_file *a, const struct big_file *b) {
    if (a->blocks != b->blocks) return a->blocks < b->blocks;
    if (a->size != b->size) return a->size < b->size;
    return strcmp(a->path, b->path) > 0;
}

static void heap_sift_down(struct big_file *h, size_t n, size_t i) {
    for (;;) {
        size_t l = 2 * i + 1, r = l + 1, m = i;
        if (l < n && big_less(&h[l], &h[m])) m = l;
        if (r < n && big_less(&h[r], &h[m])) m = r;
        if (m == i) return;
        struct big_file tmp = h[i]; h[i] = h[m]; h[m] = tmp;
        i = m;
    }
}

static void heap_sift_up(struct big_file *h, size_t i) {
    while (i > 0) {
        size_t p = (i - 1) / 2;
        if (!big_less(&h[i], &h[p])) return;
        struct big_file tmp = h[i]; h[i] = h[p]; h[p] = tmp;
        i = p;
    }
}

/* Offer a file; path is built (and owned) only if it is kept. */
static void top_files_offer(struct top_files *t, const char *dir, const char *name,
                            uint64_t size, uint64_t blocks) {
    if (t->cap == 0) {
        return;
    }
    struct big_file cand = {NULL, size, blocks};
    if (t->count == t->cap) {
        const struct big_file *min = &t->items[0];
        if (blocks < min->blocks || (blocks == min->blocks && size < min->size)) {
            return; /* smaller than the smallest kept: no path needed */
        }
    }
    if (!t->items) {
        t->items = calloc(t->cap, sizeof(*t->items));
        if (!t->items) {
            t->cap = 0;
            return;
        }
    }
    size_t dlen = strlen(dir);
    bool slash = dlen > 0 && dir[dlen - 1] == '/';
    size_t len = dlen + (slash ? 0 : 1) + strlen(name) + 1;
    cand.path = malloc(len);
    if (!cand.path) {
        return;
    }
    snprintf(cand.path, len, "%s%s%s", dir, slash ? "" : "/", name);
    if (t->count == t->cap && !big_less(&t->items[0], &cand)) {
        free(cand.path); /* a tie with the smallest kept, and it loses on path */
        return;
    }
    if (t->count < t->cap) {
        t->items[t->count] = cand;
        heap_sift_up(t->items, t->count++);
    } else {
        free(t->items[0].path);
        t->items[0] = cand;
        heap_sift_down(t->items, t->count, 0);
    }
}

/* Move every entry of src into dst (both heaps); src is left empty. */
static void top_files_merge(struct top_files *dst, struct top_files *src) {
    for (size_t i = 0; i < src->count; i++) {
        struct big_file *f = &src->items[i];
        if (dst->cap == 0) {
            free(f->path);
            continue;
        }
        if (!dst->items) {
            dst->items = calloc(dst->cap, sizeof(*dst->items));
            if (!dst->items) {
                dst->cap = 0;
                free(f->path);
                continue;
            }
        }
        if (dst->count < dst->cap) {
            dst->items[dst->count] = *f;
            heap_sift_up(dst->items, dst->count++);
        } else if (big_less(&dst->items[0], f)) {
            free(dst->items[0].path);
            dst->items[0] = *f;
            heap_sift_down(dst->items, dst->count, 0);
        } else {
            free(f->path);
        }
    }
    free(src->items);
    src->items = NULL;
    src->count = 0;
}

static int cmp_big_desc(const void *a, const void *b) {
    const struct big_file *x = a, *y = b;
    if (big_less(x, y)) return 1;
    if (big_less(y, x)) return -1;
    return strcmp(x->path, y->path);
}

void top_files_sort(struct top_files *t) {
    if (t->count > 1) {
        qsort(t->items, t->count, sizeof(*t->items), cmp_big_desc);
    }
}

/* Merge src into already-sorted dst, keeping up to dst->cap largest entries
 * sorted descending.  Takes ownership of src's entries and leaves src empty. */
void top_files_merge_sorted(struct top_files *dst, struct top_files *src) {
    if (!dst || !src || src->count == 0) {
        return;
    }
    if (dst->cap == 0) {
        top_files_free(src);
        return;
    }
    size_t combined = dst->count + src->count;
    struct big_file *all = malloc(combined * sizeof(*all));
    if (!all) {
        top_files_free(src);
        return;
    }
    if (dst->count > 0) {
        memcpy(all, dst->items, dst->count * sizeof(*all));
    }
    memcpy(all + dst->count, src->items, src->count * sizeof(*all));
    free(src->items);
    src->items = NULL;
    src->count = 0;

    if (combined > 1) {
        qsort(all, combined, sizeof(*all), cmp_big_desc);
    }
    size_t keep = combined < dst->cap ? combined : dst->cap;
    for (size_t i = keep; i < combined; i++) {
        free(all[i].path);
    }
    if (!dst->items) {
        dst->items = calloc(dst->cap, sizeof(*dst->items));
        if (!dst->items) {
            for (size_t i = 0; i < keep; i++) {
                free(all[i].path);
            }
            free(all);
            dst->count = 0;
            return;
        }
    }
    memcpy(dst->items, all, keep * sizeof(*all));
    dst->count = keep;
    free(all);
}

void top_files_free(struct top_files *t) {
    for (size_t i = 0; i < t->count; i++) {
        free(t->items[i].path);
    }
    free(t->items);
    t->items = NULL;
    t->count = 0;
    t->cap = 0;
}

static void print_top_files(const struct top_files *t, bool csv_mode) {
    if (csv_mode) {
        printf("file_path,total_size_bytes,total_blocks\n");
        for (size_t i = 0; i < t->count; i++) {
            printf("\"%s\",%" PRIu64 ",%" PRIu64 "\n", t->items[i].path, t->items[i].size,
                   t->items[i].blocks);
        }
        return;
    }
    printf("\nLargest %zu files (by allocated size):\n", t->count);
    printf("%11s  %11s  %s\n", "Allocated", "Apparent", "Path");
    printf("%11s  %11s  %s\n", "---------", "--------", "----");
    for (size_t i = 0; i < t->count; i++) {
        char alloc_buf[64], size_buf[64];
        format_size(t->items[i].blocks * 512, alloc_buf, sizeof(alloc_buf));
        format_size(t->items[i].size, size_buf, sizeof(size_buf));
        printf("%11s  %11s  %s\n", alloc_buf, size_buf, t->items[i].path);
    }
}

/* ---- parallel traversal --------------------------------------------------- */

/* State shared by all worker threads.  The traversal is finished once both
 * stack and batches are empty and no worker is active.  stack, batches, tree,
 * active and waiters are guarded by lock. */
struct work_queue {
    struct dir_stack stack;
    struct batch_stack batches;
    struct dir_tree tree;
    size_t active;                  /* workers currently scanning a dir or stat batch */
    size_t waiters;                 /* workers currently sleeping on cond */
    pthread_mutex_t lock;
    pthread_cond_t cond;
    pthread_cond_t done_cond;
    bool done_cond_monotonic;
    bool done;
    pthread_mutex_t progress_lock;
    int64_t last_progress_ns;       /* monotonic ns of last progress redraw */
    atomic_uint_fast64_t processed; /* global entry count, for --progress / TUI rescan */
    int nthreads;
    int flags_statx;
    bool show_progress;
    bool track_progress;            /* track processed count without printing to stderr */
    bool quiet;                     /* suppress stderr diagnostics (e.g. during TUI rescan) */
    int max_depth;
    struct top_files top;           /* merged largest files (cap 0 = off), guarded by lock */
    bool count_only;                /* classify by d_type, no statx() per entry */
};

static int64_t monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* Flush thread-local processed count into q->processed and redraw stderr at
 * most once every PROGRESS_INTERVAL_NS (always drawing on the first flush that
 * reaches PROGRESS_BATCH entries so short scans still show progress). */
static void progress_flush(struct work_queue *q, uint64_t *local) {
    if ((!q->show_progress && !q->track_progress) || *local == 0) {
        return;
    }
    uint64_t n = atomic_fetch_add_explicit(&q->processed, *local, memory_order_relaxed) + *local;
    *local = 0;
    if (!q->show_progress || n < PROGRESS_BATCH) {
        return;
    }
    if (pthread_mutex_trylock(&q->progress_lock) != 0) {
        return; /* another thread is already printing */
    }
    int64_t now = monotonic_ns();
    if (q->last_progress_ns == 0 || (now - q->last_progress_ns) >= PROGRESS_INTERVAL_NS) {
        q->last_progress_ns = now;
        char processed_str[32];
        format_commas(n, processed_str, sizeof(processed_str));
        fprintf(stderr, "\rProcessed: %s files/directories...", processed_str);
        fflush(stderr);
    }
    pthread_mutex_unlock(&q->progress_lock);
}

static inline void progress_tick(struct work_queue *q, uint64_t *local) {
    if ((q->show_progress || q->track_progress) && ++(*local) >= PROGRESS_BATCH) {
        progress_flush(q, local);
    }
}

/* Buffer subdirectory `name` locally (no lock taken); tree insertion and queue
 * push happen in a single batch once scan_directory() finishes. */
static void visit_subdir(struct work_queue *q, const struct dir_item *dir, const char *name,
                         const struct statx *stx, struct stats *s, struct pending_list *found) {
    struct stats self = {
        .total_size = stx->stx_size,
        .total_blocks = stx->stx_blocks,
        .dir_count = 1,
        .total_processed = 1,
    };

    size_t dlen = strlen(dir->path);
    bool slash = dlen > 0 && dir->path[dlen - 1] == '/';
    size_t nlen = strlen(name);
    size_t total_len = dlen + (slash ? 0 : 1) + nlen;
    if (total_len >= PATH_MAX) {
        if (!q->quiet) {
            fprintf(stderr, "Warning: Path too long, skipping subdirectory: %s/%s\n", dir->path,
                    name);
        }
        stats_add(s, &self);
        return;
    }

    char *subpath = malloc(total_len + 1);
    if (!subpath) {
        if (!q->quiet) {
            fprintf(stderr, "Memory allocation error\n");
        }
        stats_add(s, &self);
        return;
    }
    memcpy(subpath, dir->path, dlen);
    size_t name_off = dlen;
    if (!slash) {
        subpath[name_off++] = '/';
    }
    memcpy(subpath + name_off, name, nlen + 1);

    struct pending_subdir sub = {
        .path = subpath,
        .name_off = name_off,
        .parent = dir->node,
        .depth = dir->depth + 1,
        .self = self,
    };
    if (sub.depth > q->max_depth) {
        stats_add(s, &self);
        sub.self = (struct stats){0};
    }
    if (!pending_list_push(found, sub)) {
        if (!q->quiet) {
            fprintf(stderr, "Memory allocation error\n");
        }
        free(subpath);
        if (sub.depth <= q->max_depth) {
            stats_add(s, &self);
        }
    }
}

/* Stat a single non-directory entry (already known not to be a directory, or
 * fallback when d_type was DT_UNKNOWN). */
static void account_nondir_statx(struct work_queue *q, int dfd, const char *dir_path,
                                 const char *name, struct stats *s, struct top_files *top,
                                 uint64_t *local_progress) {
    struct statx stx;
    if (statx(dfd, name, AT_SYMLINK_NOFOLLOW | q->flags_statx,
              STATX_TYPE | STATX_SIZE | STATX_BLOCKS, &stx) != 0) {
        if (errno == EACCES) {
            s->perm_denied_count++;
        } else if (errno != ENOENT && !q->quiet) {
            fprintf(stderr, "Error querying %s/%s: %s\n", dir_path, name, strerror(errno));
        }
        return;
    }
    progress_tick(q, local_progress);

    s->total_size += stx.stx_size;
    s->total_blocks += stx.stx_blocks;
    s->total_processed++;

    if (S_ISREG(stx.stx_mode)) {
        s->reg_count++;
        top_files_offer(top, dir_path, name, stx.stx_size, stx.stx_blocks);
    } else if (S_ISLNK(stx.stx_mode)) {
        s->sym_count++;
    } else if (S_ISDIR(stx.stx_mode)) {
        s->dir_count++;
    } else {
        s->other_count++;
    }
}

/* Process a batch of non-directory entries using an already-open directory fd. */
static void run_stat_batch_fd(struct work_queue *q, int dfd, const char *dir_path,
                              const struct stat_batch *b, struct stats *s, struct top_files *top,
                              uint64_t *local_progress) {
    const char *p = b->names;
    const char *end = b->names + b->names_len;
    while (p < end) {
        account_nondir_statx(q, dfd, dir_path, p, s, top, local_progress);
        p += strlen(p) + 1;
    }
    progress_flush(q, local_progress);
}

/* Process an offloaded stat_batch by opening its directory once for all entries. */
static void process_stat_batch(struct work_queue *q, const struct stat_batch *b, struct stats *s,
                               struct top_files *top) {
    int dfd = open(b->dir_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) {
        if (errno == EACCES) {
            s->perm_denied_count++;
        } else if (errno != ENOENT && !q->quiet) {
            fprintf(stderr, "Error opening directory %s: %s\n", b->dir_path, strerror(errno));
        }
        return;
    }
    uint64_t local_progress = 0;
    run_stat_batch_fd(q, dfd, b->dir_path, b, s, top, &local_progress);
    close(dfd);
}

/* Hand off a full stat_batch to the shared queue if workers have room, else
 * execute it inline on the already-open dfd to bound memory usage. */
static void dispatch_stat_batch(struct work_queue *q, int dfd, const struct dir_item *dir,
                                struct stat_batch *batch, struct stats *s, struct top_files *top,
                                uint64_t *local_progress) {
    char *path_copy = strdup(dir->path);
    if (path_copy) {
        pthread_mutex_lock(&q->lock);
        bool queued = false;
        if (q->batches.count < (size_t)q->nthreads * 4) {
            struct stat_batch work = {
                .dir_path = path_copy,
                .node = dir->node,
                .names = batch->names,
                .names_len = batch->names_len,
                .names_cap = batch->names_cap,
                .count = batch->count,
            };
            if (batch_stack_push(&q->batches, work)) {
                queued = true;
                if (q->waiters > 0) {
                    pthread_cond_signal(&q->cond);
                }
            }
        }
        pthread_mutex_unlock(&q->lock);
        if (queued) {
            *batch = (struct stat_batch){0};
            return;
        }
        free(path_copy);
    }

    /* Queue saturated or allocation failed: run inline reusing dfd. */
    run_stat_batch_fd(q, dfd, dir->path, batch, s, top, local_progress);
    batch->names_len = 0;
    batch->count = 0;
}

/* Read one directory via direct getdents64() into the worker's 128 KiB buffer,
 * counting entries into s, offloading large flat-dir statx() batches when
 * running multi-threaded, and buffering subdirectories in found. */
static void scan_directory(struct work_queue *q, const struct dir_item *dir, char *dir_buf,
                           struct stats *s, struct pending_list *found, struct top_files *top) {
    int dfd = open(dir->path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) {
        if (errno == EACCES) {
            s->perm_denied_count++;
        } else if (!q->quiet) {
            fprintf(stderr, "Error opening directory %s: %s\n", dir->path, strerror(errno));
        }
        return;
    }

    uint64_t local_progress = 0;
    size_t nondir_seen = 0;
    bool can_batch = (q->nthreads > 1 && !q->count_only);
    struct stat_batch batch = {0};

    for (;;) {
        ssize_t nread = syscall(SYS_getdents64, dfd, dir_buf, DIR_BUF_SIZE);
        if (nread < 0) {
            if (errno == EACCES) {
                s->perm_denied_count++;
            } else if (!q->quiet) {
                fprintf(stderr, "Error reading directory %s: %s\n", dir->path, strerror(errno));
            }
            break;
        }
        if (nread == 0) {
            break;
        }

        for (ssize_t bpos = 0; bpos < nread;) {
            const struct linux_dirent64 *entry = (const struct linux_dirent64 *)(dir_buf + bpos);
            bpos += entry->d_reclen;

            const char *name = entry->d_name;
            if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
                continue;
            }

            unsigned char dtype = entry->d_type;

            /* --count-only: classify directly from d_type without statx(). */
            if (q->count_only && dtype != DT_UNKNOWN) {
                progress_tick(q, &local_progress);
                if (dtype == DT_DIR) {
                    const struct statx no_size = {0};
                    visit_subdir(q, dir, name, &no_size, s, found);
                    continue;
                }
                s->total_processed++;
                if (dtype == DT_REG) {
                    s->reg_count++;
                } else if (dtype == DT_LNK) {
                    s->sym_count++;
                } else {
                    s->other_count++;
                }
                continue;
            }

            /* Large flat-directory parallelization: once past the threshold,
             * batch non-directory entries with known d_type for worker threads. */
            if (can_batch && dtype != DT_DIR && dtype != DT_UNKNOWN) {
                nondir_seen++;
                if (nondir_seen > FLAT_BATCH_THRESHOLD) {
                    if (batch_append_name(&batch, name)) {
                        if (batch.count >= FLAT_BATCH_SIZE) {
                            dispatch_stat_batch(q, dfd, dir, &batch, s, top, &local_progress);
                        }
                        continue;
                    }
                    /* Fallback inline on OOM. */
                }
            }

            struct statx stx;
            if (statx(dfd, name, AT_SYMLINK_NOFOLLOW | q->flags_statx,
                      STATX_TYPE | STATX_SIZE | STATX_BLOCKS, &stx) != 0) {
                if (errno == EACCES) {
                    s->perm_denied_count++;
                } else if (!q->quiet) {
                    fprintf(stderr, "Error querying %s/%s: %s\n", dir->path, name, strerror(errno));
                }
                continue;
            }

            progress_tick(q, &local_progress);

            if (S_ISDIR(stx.stx_mode)) {
                if (q->count_only) {
                    stx.stx_size = 0;
                    stx.stx_blocks = 0;
                }
                visit_subdir(q, dir, name, &stx, s, found);
                continue;
            }

            if (!q->count_only) {
                s->total_size += stx.stx_size;
                s->total_blocks += stx.stx_blocks;
            }
            s->total_processed++;

            if (S_ISLNK(stx.stx_mode)) {
                s->sym_count++;
            } else if (S_ISREG(stx.stx_mode)) {
                s->reg_count++;
                top_files_offer(top, dir->path, name, stx.stx_size, stx.stx_blocks);
            } else {
                s->other_count++;
            }
        }
    }

    /* Finish any trailing partial batch right here while dfd is still open. */
    if (batch.count > 0) {
        run_stat_batch_fd(q, dfd, dir->path, &batch, s, top, &local_progress);
    }
    free(batch.names);
    progress_flush(q, &local_progress);
    close(dfd); /* Closed immediately to minimize concurrent FD usage */
}

/* Wake idle workers without causing a thundering herd when only 1 item arrived. */
static void wake_waiters_locked(struct work_queue *q, size_t new_work) {
    if (q->active == 0 && q->stack.count == 0 && q->batches.count == 0) {
        q->done = true;
        if (q->waiters > 0) {
            pthread_cond_broadcast(&q->cond);
        }
        pthread_cond_broadcast(&q->done_cond);
        return;
    }
    if (q->waiters == 0) {
        return;
    }
    if (new_work == 1) {
        pthread_cond_signal(&q->cond);
    } else if (new_work > 1) {
        pthread_cond_broadcast(&q->cond);
    }
}

/* Worker loop: repeatedly take a stat batch or directory from the shared queue,
 * process it locally, then commit results and discovered subdirs in one batch. */
static void *traverse_worker(void *arg) {
    struct work_queue *q = arg;
    struct pending_list found = {0};
    struct top_files top = {.cap = q->top.cap};
    char *dir_buf = malloc(DIR_BUF_SIZE);
    if (!dir_buf) {
        if (!q->quiet) {
            fprintf(stderr, "Memory allocation error\n");
        }
        return NULL;
    }

    for (;;) {
        struct dir_item dir;
        struct stat_batch batch;
        bool is_batch = false;

        pthread_mutex_lock(&q->lock);
        while (q->batches.count == 0 && q->stack.count == 0 && q->active > 0) {
            q->waiters++;
            pthread_cond_wait(&q->cond, &q->lock);
            q->waiters--;
        }
        if (batch_stack_pop(&q->batches, &batch)) {
            is_batch = true;
            q->active++;
            pthread_mutex_unlock(&q->lock);
        } else if (dir_stack_pop(&q->stack, &dir)) {
            q->active++;
            pthread_mutex_unlock(&q->lock);
        } else {
            /* Nothing queued and nobody left to queue more: we are done. */
            q->done = true;
            pthread_cond_broadcast(&q->done_cond);
            pthread_mutex_unlock(&q->lock);
            break;
        }

        if (is_batch) {
            struct stats s = {0};
            process_stat_batch(q, &batch, &s, &top);
            free(batch.dir_path);
            free(batch.names);

            pthread_mutex_lock(&q->lock);
            stats_add(&q->tree.nodes[batch.node].s, &s);
            q->active--;
            wake_waiters_locked(q, 0);
            pthread_mutex_unlock(&q->lock);
            continue;
        }

        struct stats s = {0};
        scan_directory(q, &dir, dir_buf, &s, &found, &top);
        free(dir.path);

        pthread_mutex_lock(&q->lock);
        size_t new_work = 0;
        for (size_t i = 0; i < found.count; i++) {
            struct pending_subdir *p = &found.items[i];
            size_t sub_node = p->parent;
            if (p->depth <= q->max_depth) {
                size_t node = dir_tree_add(&q->tree, p->path + p->name_off, p->parent, p->depth,
                                           &p->self);
                if (node != SIZE_MAX) {
                    sub_node = node;
                } else {
                    if (!q->quiet) {
                        fprintf(stderr, "Memory allocation error\n");
                    }
                    stats_add(&s, &p->self);
                }
            }
            struct dir_item item = {.path = p->path, .node = sub_node, .depth = p->depth};
            if (!dir_stack_push(&q->stack, item)) {
                if (!q->quiet) {
                    fprintf(stderr, "Memory allocation error\n");
                }
                free(p->path);
            } else {
                new_work++;
            }
        }
        found.count = 0;
        stats_add(&q->tree.nodes[dir.node].s, &s);
        q->active--;
        wake_waiters_locked(q, new_work);
        pthread_mutex_unlock(&q->lock);
    }

    free(dir_buf);
    free(found.items);
    pthread_mutex_lock(&q->lock);
    top_files_merge(&q->top, &top);
    pthread_mutex_unlock(&q->lock);
    return NULL;
}

/* Parallel iterative traversal of the directory root_path, whose own inode is
 * already counted in s.  When progress_cb is non-NULL, nthreads worker threads
 * perform the scan while the calling thread wakes every 100 ms to invoke
 * progress_cb (keeping ncurses strictly single-threaded). */
static bool traverse_ex(const char *root_path, struct stats *s, int flags_statx, bool show_progress,
                        bool quiet, int nthreads, int max_depth, struct dir_tree *tree,
                        size_t top_n, struct top_files *top, bool count_only,
                        scan_progress_fn progress_cb, void *progress_ctx) {
    if (nthreads < 1) {
        nthreads = 1;
    } else if (nthreads > MAX_THREADS) {
        nthreads = MAX_THREADS;
    }

    struct work_queue q = {0};
    q.nthreads = nthreads;
    q.count_only = count_only;
    q.flags_statx = flags_statx;
    q.show_progress = show_progress && !quiet;
    q.track_progress = (progress_cb != NULL);
    q.quiet = quiet;
    q.max_depth = max_depth;
    q.top.cap = top_n;

    /* The root inode is already in s, so the root node starts empty. */
    const struct stats empty = {0};
    pthread_t *tids = calloc((size_t)nthreads, sizeof(*tids));
    struct dir_item root = {strdup(root_path), 0, 0};
    if (!tids || !root.path || dir_tree_add(&q.tree, root_path, 0, 0, &empty) == SIZE_MAX ||
        !dir_stack_push(&q.stack, root)) {
        if (!quiet) {
            fprintf(stderr, "Memory allocation error\n");
        }
        free(tids);
        free(root.path);
        free(q.stack.items);
        dir_tree_free(&q.tree);
        return false;
    }
    pthread_mutex_init(&q.lock, NULL);
    pthread_cond_init(&q.cond, NULL);
    pthread_condattr_t cattr;
    pthread_condattr_init(&cattr);
    if (pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC) == 0) {
        q.done_cond_monotonic = true;
    }
    pthread_cond_init(&q.done_cond, &cattr);
    pthread_condattr_destroy(&cattr);
    pthread_mutex_init(&q.progress_lock, NULL);
    atomic_init(&q.processed, s->total_processed);

    if (progress_cb != NULL) {
        int spawned = 0;
        for (int i = 0; i < nthreads; i++) {
            if (pthread_create(&tids[spawned], NULL, traverse_worker, &q) == 0) {
                spawned++;
            }
        }
        if (spawned > 0) {
            pthread_mutex_lock(&q.lock);
            while (!q.done) {
                struct timespec ts;
                clock_gettime(q.done_cond_monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME, &ts);
                ts.tv_nsec += PROGRESS_INTERVAL_NS;
                if (ts.tv_nsec >= 1000000000L) {
                    ts.tv_sec += 1;
                    ts.tv_nsec -= 1000000000L;
                }
                pthread_cond_timedwait(&q.done_cond, &q.lock, &ts);
                bool finished = q.done;
                pthread_mutex_unlock(&q.lock);
                if (!finished) {
                    progress_cb(atomic_load_explicit(&q.processed, memory_order_relaxed),
                                progress_ctx);
                }
                pthread_mutex_lock(&q.lock);
            }
            pthread_mutex_unlock(&q.lock);

            for (int i = 0; i < spawned; i++) {
                pthread_join(tids[i], NULL);
            }
        } else {
            traverse_worker(&q);
        }
    } else {
        /* Worker 0 runs on this thread; failing to spawn extras only costs speed. */
        int started = 1;
        for (; started < nthreads; started++) {
            int err = pthread_create(&tids[started], NULL, traverse_worker, &q);
            if (err != 0) {
                if (!quiet) {
                    fprintf(stderr, "Warning: Could only start %d of %d threads: %s\n",
                            started, nthreads, strerror(err));
                }
                break;
            }
        }
        traverse_worker(&q);
        for (int i = 1; i < started; i++) {
            pthread_join(tids[i], NULL);
        }
    }

    /* Roll every node up into its parent.  A node is always added after its
     * parent, so walking backwards completes each subtree before it is added. */
    for (size_t i = q.tree.count - 1; i > 0; i--) {
        stats_add(&q.tree.nodes[q.tree.nodes[i].parent].s, &q.tree.nodes[i].s);
    }
    stats_add(s, &q.tree.nodes[0].s);
    q.tree.nodes[0].s = *s;
    *tree = q.tree;
    top_files_sort(&q.top);
    *top = q.top;

    free(q.stack.items);
    free(q.batches.items);
    free(tids);
    pthread_mutex_destroy(&q.progress_lock);
    pthread_cond_destroy(&q.done_cond);
    pthread_cond_destroy(&q.cond);
    pthread_mutex_destroy(&q.lock);
    return true;
}

bool traverse(const char *root_path, struct stats *s, int flags_statx, bool show_progress,
              int nthreads, int max_depth, struct dir_tree *tree, size_t top_n, struct top_files *top,
              bool count_only) {
    return traverse_ex(root_path, s, flags_statx, show_progress, false, nthreads, max_depth, tree,
                       top_n, top, count_only, NULL, NULL);
}

bool rescan_directory_parallel(const char *path, int flags_statx, int nthreads, bool count_only,
                               size_t top_n, scan_progress_fn progress_cb, void *progress_ctx,
                               struct dir_tree *tree, struct top_files *top, int *err_out) {
    if (err_out) *err_out = 0;
    *tree = (struct dir_tree){0};
    *top = (struct top_files){0};

    struct statx stx;
    if (statx(AT_FDCWD, path, AT_SYMLINK_NOFOLLOW | flags_statx,
              STATX_TYPE | STATX_SIZE | STATX_BLOCKS, &stx) != 0) {
        if (err_out) *err_out = errno;
        return false;
    }
    if (!S_ISDIR(stx.stx_mode)) {
        if (err_out) *err_out = ENOTDIR;
        return false;
    }

    struct stats s = {0};
    s.dir_count = 1;
    s.total_processed = 1;
    if (!count_only) {
        s.total_size = stx.stx_size;
        s.total_blocks = stx.stx_blocks;
    }

    if (!traverse_ex(path, &s, flags_statx, false, true, nthreads, MAX_DEPTH, tree,
                     count_only ? 0 : top_n, top, count_only, progress_cb, progress_ctx)) {
        if (err_out) *err_out = ENOMEM;
        return false;
    }
    return true;
}

/* ---- tree indexing & breakdown output ------------------------------------- */

/* qsort() has no context argument, so cmp_nodes() reads the tree from here. */
static const struct dir_tree *sort_tree;

static int cmp_nodes(const void *a, const void *b) {
    size_t ia = *(const size_t *)a;
    size_t ib = *(const size_t *)b;
    const struct dir_node *x = &sort_tree->nodes[ia];
    const struct dir_node *y = &sort_tree->nodes[ib];
    if (x->parent != y->parent) {
        return x->parent < y->parent ? -1 : 1;
    }
    if (g_count_only) {
        uint64_t nx = x->s.reg_count + x->s.dir_count + x->s.sym_count + x->s.other_count;
        uint64_t ny = y->s.reg_count + y->s.dir_count + y->s.sym_count + y->s.other_count;
        if (nx != ny) {
            return nx > ny ? -1 : 1;
        }
    }
    if (x->s.total_blocks != y->s.total_blocks) {
        return x->s.total_blocks > y->s.total_blocks ? -1 : 1;
    }
    return strcmp(dir_node_name(sort_tree, ia), dir_node_name(sort_tree, ib));
}

/* Index the children of every non-deleted node in t. */
bool dir_index_build(const struct dir_tree *t, struct dir_index *ix) {
    size_t n = t->count;
    ix->order = malloc(n * sizeof(*ix->order)); /* non-root nodes, sorted */
    ix->first = calloc(n, sizeof(*ix->first));
    ix->nchildren = calloc(n, sizeof(*ix->nchildren));
    if (!ix->order || !ix->first || !ix->nchildren) {
        dir_index_free(ix);
        return false;
    }

    size_t m = 0;
    for (size_t i = 1; i < n; i++) {
        if (!t->nodes[i].deleted) {
            ix->order[m++] = i;
        }
    }
    sort_tree = t;
    if (m > 1) {
        qsort(ix->order, m, sizeof(*ix->order), cmp_nodes);
    }
    for (size_t k = 0; k < m; k++) {
        size_t parent = t->nodes[ix->order[k]].parent;
        if (ix->nchildren[parent]++ == 0) {
            ix->first[parent] = k;
        }
    }
    return true;
}

void dir_index_free(struct dir_index *ix) {
    free(ix->order);
    free(ix->first);
    free(ix->nchildren);
    *ix = (struct dir_index){0};
}

/* Print the --depth breakdown up to `max_depth` levels below the root. */
void print_breakdown(const struct dir_tree *t, int max_depth, bool csv_mode) {
    struct dir_index ix;
    size_t *stack = malloc(t->count * sizeof(*stack));
    if (!stack || !dir_index_build(t, &ix)) {
        fprintf(stderr, "Memory allocation error\n");
        free(stack);
        return;
    }

    if (csv_mode) {
        printf("depth,path,total_size_bytes,total_blocks,reg_files,directories,symlinks,other,perm_denied_errors\n");
    } else if (g_count_only) {
        printf("%13s  %11s  %10s  %7s  %s\n", "Entries", "Files", "Dirs", "Denied", "Path");
        printf("%13s  %11s  %10s  %7s  %s\n", "-------", "-----", "----", "------", "----");
    } else {
        printf("%11s  %11s  %11s  %10s  %7s  %s\n",
               "Allocated", "Apparent", "Files", "Dirs", "Denied", "Path");
        printf("%11s  %11s  %11s  %10s  %7s  %s\n",
               "---------", "--------", "-----", "----", "------", "----");
    }

    /* Depth-first walk; push children in reverse so the largest pops first. */
    size_t top = 0;
    stack[top++] = 0;
    while (top > 0) {
        size_t i = stack[--top];
        const struct dir_node *d = &t->nodes[i];
        if (d->depth < max_depth) {
            for (size_t c = ix.nchildren[i]; c-- > 0;) {
                stack[top++] = ix.order[ix.first[i] + c];
            }
        }

        if (csv_mode) {
            char path[PATH_MAX];
            dir_tree_path(t, i, path, sizeof(path));
            if (g_count_only) {
                printf("%d,\"%s\",,,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n",
                       d->depth, path, d->s.reg_count, d->s.dir_count, d->s.sym_count,
                       d->s.other_count, d->s.perm_denied_count);
            } else {
                printf("%d,\"%s\",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n",
                       d->depth, path, d->s.total_size, d->s.total_blocks, d->s.reg_count,
                       d->s.dir_count, d->s.sym_count, d->s.other_count, d->s.perm_denied_count);
            }
            continue;
        }
        const char *name = dir_node_name(t, i);
        if (g_count_only) {
            char entries_buf[32], files_buf[32], dirs_buf[32], denied_buf[32];
            format_commas(d->s.reg_count + d->s.dir_count + d->s.sym_count + d->s.other_count,
                          entries_buf, sizeof(entries_buf));
            format_commas(d->s.reg_count, files_buf, sizeof(files_buf));
            format_commas(d->s.dir_count, dirs_buf, sizeof(dirs_buf));
            format_commas(d->s.perm_denied_count, denied_buf, sizeof(denied_buf));
            printf("%13s  %11s  %10s  %7s  %*s%s%s\n", entries_buf, files_buf, dirs_buf, denied_buf,
                   2 * d->depth, "", name, d->depth > 0 ? "/" : "");
            continue;
        }

        char alloc_buf[64], size_buf[64], files_buf[32], dirs_buf[32], denied_buf[32];
        format_size(d->s.total_blocks * 512, alloc_buf, sizeof(alloc_buf));
        format_size(d->s.total_size, size_buf, sizeof(size_buf));
        format_commas(d->s.reg_count, files_buf, sizeof(files_buf));
        format_commas(d->s.dir_count, dirs_buf, sizeof(dirs_buf));
        format_commas(d->s.perm_denied_count, denied_buf, sizeof(denied_buf));
        printf("%11s  %11s  %11s  %10s  %7s  %*s%s%s\n",
               alloc_buf, size_buf, files_buf, dirs_buf, denied_buf,
               2 * d->depth, "", name, d->depth > 0 ? "/" : "");
    }

    if (!csv_mode && t->nodes[0].s.perm_denied_count > 0) {
        printf("\nDenied counts entries that could not be read (permission denied);\n"
               "totals that include them are undercounts.\n");
    }

    dir_index_free(&ix);
    free(stack);
}

/* ---- v2 cache serialization (totals + optional dir_tree + top_files) ------ */

static bool read_all(int fd, void *buf, size_t len) {
    uint8_t *p = buf;
    size_t left = len;
    while (left > 0) {
        ssize_t n = read(fd, p, left);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        p += (size_t)n;
        left -= (size_t)n;
    }
    return true;
}

static bool write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = buf;
    size_t left = len;
    while (left > 0) {
        ssize_t n = write(fd, p, left);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        p += (size_t)n;
        left -= (size_t)n;
    }
    return true;
}

/* Attempt to load a v2 cache file that satisfies (req_depth, req_top).
 * Returns true on a validated cache hit, populating s, tree (when req_depth > 0),
 * top (when req_top > 0), and age_seconds. */
static bool cache_load(const char *cache_filepath, const char *canonical_path, int req_depth,
                       size_t req_top, struct stats *s, struct dir_tree *tree,
                       struct top_files *top, double *age_seconds) {
    int fd = open(cache_filepath, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        return false;
    }

    struct stat fst;
    struct cache_header hdr;
    if (fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode) ||
        !read_all(fd, &hdr, sizeof(hdr))) {
        close(fd);
        return false;
    }

    if (hdr.magic != CACHE_MAGIC || hdr.version != CACHE_VERSION ||
        hdr.canonical_path[PATH_MAX - 1] != '\0' ||
        strcmp(hdr.canonical_path, canonical_path) != 0) {
        close(fd);
        return false;
    }

    if (hdr.cached_max_depth < req_depth || hdr.cached_top_cap < (uint64_t)req_top) {
        close(fd);
        return false;
    }

    /* Validate total file size against header counts (overflow-safe). */
    uint64_t expected_size = sizeof(hdr);
    if (hdr.node_count > SIZE_MAX / sizeof(struct cache_dir_node) ||
        hdr.top_count > SIZE_MAX / sizeof(struct cache_big_file)) {
        close(fd);
        return false;
    }
    uint64_t nodes_bytes = hdr.node_count * sizeof(struct cache_dir_node);
    uint64_t tops_bytes = hdr.top_count * sizeof(struct cache_big_file);
    if (nodes_bytes > UINT64_MAX - expected_size) { close(fd); return false; }
    expected_size += nodes_bytes;
    if (hdr.names_len > UINT64_MAX - expected_size) { close(fd); return false; }
    expected_size += hdr.names_len;
    if (tops_bytes > UINT64_MAX - expected_size) { close(fd); return false; }
    expected_size += tops_bytes;
    if (hdr.top_paths_len > UINT64_MAX - expected_size) { close(fd); return false; }
    expected_size += hdr.top_paths_len;

    if ((uint64_t)fst.st_size != expected_size) {
        close(fd);
        return false;
    }

    /* Deserialize directory tree if needed by --depth or --tui. */
    if (req_depth > 0) {
        if (hdr.node_count == 0 || hdr.names_len == 0) {
            close(fd);
            return false;
        }
        struct cache_dir_node *raw_nodes = malloc((size_t)nodes_bytes);
        struct dir_node *nodes = malloc((size_t)hdr.node_count * sizeof(*nodes));
        char *names = malloc((size_t)hdr.names_len);
        if (!raw_nodes || !nodes || !names ||
            !read_all(fd, raw_nodes, (size_t)nodes_bytes) ||
            !read_all(fd, names, (size_t)hdr.names_len) ||
            names[hdr.names_len - 1] != '\0') {
            free(raw_nodes);
            free(nodes);
            free(names);
            close(fd);
            return false;
        }
        bool valid = true;
        for (size_t i = 0; i < (size_t)hdr.node_count; i++) {
            if (raw_nodes[i].name_off >= hdr.names_len || raw_nodes[i].depth < 0 ||
                (i > 0 && raw_nodes[i].parent >= i)) {
                valid = false;
                break;
            }
            nodes[i] = (struct dir_node){
                .name_off = (size_t)raw_nodes[i].name_off,
                .parent = (size_t)raw_nodes[i].parent,
                .depth = raw_nodes[i].depth,
                .s = raw_nodes[i].s,
                .deleted = false,
            };
        }
        free(raw_nodes);
        if (!valid) {
            free(nodes);
            free(names);
            close(fd);
            return false;
        }
        *tree = (struct dir_tree){
            .nodes = nodes,
            .count = (size_t)hdr.node_count,
            .cap = (size_t)hdr.node_count,
            .names = names,
            .names_len = (size_t)hdr.names_len,
            .names_cap = (size_t)hdr.names_len,
        };
    } else if (nodes_bytes + hdr.names_len > 0) {
        if (lseek(fd, (off_t)(nodes_bytes + hdr.names_len), SEEK_CUR) < 0) {
            close(fd);
            return false;
        }
    }

    /* Deserialize largest-files list if needed by --top or --tui. */
    if (req_top > 0 && hdr.top_count > 0) {
        if (hdr.top_paths_len == 0) {
            dir_tree_free(tree);
            close(fd);
            return false;
        }
        struct cache_big_file *raw_top = malloc((size_t)tops_bytes);
        char *paths = malloc((size_t)hdr.top_paths_len);
        if (!raw_top || !paths ||
            !read_all(fd, raw_top, (size_t)tops_bytes) ||
            !read_all(fd, paths, (size_t)hdr.top_paths_len) ||
            paths[hdr.top_paths_len - 1] != '\0') {
            free(raw_top);
            free(paths);
            dir_tree_free(tree);
            close(fd);
            return false;
        }
        size_t take = (size_t)hdr.top_count < req_top ? (size_t)hdr.top_count : req_top;
        struct big_file *items = calloc(take, sizeof(*items));
        bool valid = (items != NULL);
        for (size_t i = 0; valid && i < take; i++) {
            if (raw_top[i].path_off >= hdr.top_paths_len) {
                valid = false;
                break;
            }
            items[i].path = strdup(paths + raw_top[i].path_off);
            if (!items[i].path) {
                valid = false;
                break;
            }
            items[i].size = raw_top[i].size;
            items[i].blocks = raw_top[i].blocks;
        }
        free(raw_top);
        free(paths);
        if (!valid) {
            if (items) {
                for (size_t i = 0; i < take; i++) {
                    free(items[i].path);
                }
                free(items);
            }
            dir_tree_free(tree);
            close(fd);
            return false;
        }
        *top = (struct top_files){.items = items, .count = take, .cap = take};
    }

    close(fd);
    *s = (struct stats){
        .total_size = hdr.total_size,
        .total_blocks = hdr.total_blocks,
        .reg_count = hdr.reg_count,
        .dir_count = hdr.dir_count,
        .sym_count = hdr.sym_count,
        .other_count = hdr.other_count,
        .perm_denied_count = hdr.perm_denied_count,
    };
    *age_seconds = difftime(time(NULL), hdr.timestamp);
    return true;
}

/* Write a v2 cache file with strict 0600 permissions and O_NOFOLLOW.
 * Compacts out any nodes deleted during a --tui session so parent indices stay
 * dense and valid. */
static void cache_save(const char *cache_filepath, const char *canonical_path,
                       const struct stats *s, int max_depth, const struct dir_tree *tree,
                       size_t top_cap, const struct top_files *top) {
    /* Never replace a symlink or non-regular file already at cache_filepath. */
    struct stat existing;
    if (lstat(cache_filepath, &existing) == 0 && !S_ISREG(existing.st_mode)) {
        return;
    }

    struct cache_dir_node *out_nodes = NULL;
    size_t out_node_count = 0;
    const char *names_ptr = NULL;
    size_t names_len = 0;

    if (max_depth > 0 && tree && tree->count > 0) {
        size_t *remap = malloc(tree->count * sizeof(*remap));
        out_nodes = malloc(tree->count * sizeof(*out_nodes));
        if (!remap || !out_nodes) {
            free(remap);
            free(out_nodes);
            return;
        }
        for (size_t i = 0; i < tree->count; i++) {
            if (tree->nodes[i].deleted) {
                remap[i] = SIZE_MAX;
                continue;
            }
            size_t new_idx = out_node_count++;
            remap[i] = new_idx;
            size_t new_parent = i == 0 ? 0 : remap[tree->nodes[i].parent];
            out_nodes[new_idx] = (struct cache_dir_node){
                .name_off = tree->nodes[i].name_off,
                .parent = new_parent,
                .depth = tree->nodes[i].depth,
                .reserved = 0,
                .s = tree->nodes[i].s,
            };
        }
        free(remap);
        names_ptr = tree->names;
        names_len = tree->names_len;
    }

    struct cache_big_file *out_top = NULL;
    char *top_paths = NULL;
    size_t out_top_count = 0;
    size_t top_paths_len = 0;

    if (top_cap > 0 && top && top->count > 0) {
        out_top_count = top->count;
        for (size_t i = 0; i < out_top_count; i++) {
            top_paths_len += strlen(top->items[i].path) + 1;
        }
        out_top = malloc(out_top_count * sizeof(*out_top));
        top_paths = malloc(top_paths_len);
        if (!out_top || !top_paths) {
            free(out_nodes);
            free(out_top);
            free(top_paths);
            return;
        }
        size_t off = 0;
        for (size_t i = 0; i < out_top_count; i++) {
            size_t len = strlen(top->items[i].path) + 1;
            memcpy(top_paths + off, top->items[i].path, len);
            out_top[i] = (struct cache_big_file){
                .path_off = off,
                .size = top->items[i].size,
                .blocks = top->items[i].blocks,
            };
            off += len;
        }
    }

    struct cache_header hdr = {0};
    hdr.magic = CACHE_MAGIC;
    hdr.version = CACHE_VERSION;
    size_t clen = strlen(canonical_path);
    if (clen >= sizeof(hdr.canonical_path)) {
        clen = sizeof(hdr.canonical_path) - 1;
    }
    memcpy(hdr.canonical_path, canonical_path, clen);
    hdr.canonical_path[clen] = '\0';
    hdr.timestamp = time(NULL);
    hdr.total_size = s->total_size;
    hdr.total_blocks = s->total_blocks;
    hdr.reg_count = s->reg_count;
    hdr.dir_count = s->dir_count;
    hdr.sym_count = s->sym_count;
    hdr.other_count = s->other_count;
    hdr.perm_denied_count = s->perm_denied_count;
    hdr.cached_max_depth = out_node_count > 0 ? max_depth : 0;
    hdr.cached_top_cap = top_cap;
    hdr.node_count = out_node_count;
    hdr.names_len = names_len;
    hdr.top_count = out_top_count;
    hdr.top_paths_len = top_paths_len;

    /* Write to a unique hidden temp file in the same directory and rename()
     * atomically so concurrent readers/writers across shared-home login nodes
     * never observe torn or truncated cache files without needing file locks. */
    char host[64] = "host";
    if (gethostname(host, sizeof(host)) != 0) {
        snprintf(host, sizeof(host), "host");
    }
    host[sizeof(host) - 1] = '\0';
    for (char *p = host; *p; p++) {
        if (*p == '/' || *p == ' ' || *p == '\t') {
            *p = '_';
        }
    }

    const char *slash = strrchr(cache_filepath, '/');
    size_t dir_len = slash ? (size_t)(slash - cache_filepath) : 0;
    const char *base_name = slash ? slash + 1 : cache_filepath;

    struct timespec ts = {0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t nonce =
        ((uint64_t)ts.tv_sec << 32) ^ (uint64_t)ts.tv_nsec ^ (uint64_t)(uintptr_t)&hdr;

    char tmp_path[PATH_MAX];
    int cache_fd = -1;
    for (unsigned attempt = 0; attempt < 16; attempt++) {
        int n;
        if (slash) {
            n = snprintf(tmp_path, sizeof(tmp_path), "%.*s/.%s.%.32s.%ld.%08x.tmp", (int)dir_len,
                         cache_filepath, base_name, host, (long)getpid(),
                         (unsigned)((nonce + attempt) & 0xffffffffu));
        } else {
            n = snprintf(tmp_path, sizeof(tmp_path), ".%s.%.32s.%ld.%08x.tmp", base_name, host,
                         (long)getpid(), (unsigned)((nonce + attempt) & 0xffffffffu));
        }
        if (n < 0 || (size_t)n >= sizeof(tmp_path)) {
            break;
        }
        cache_fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (cache_fd >= 0 || errno != EEXIST) {
            break;
        }
    }
    if (cache_fd >= 0) {
        bool ok = write_all(cache_fd, &hdr, sizeof(hdr));
        if (ok && out_node_count > 0) {
            ok = write_all(cache_fd, out_nodes, out_node_count * sizeof(*out_nodes)) &&
                 write_all(cache_fd, names_ptr, names_len);
        }
        if (ok && out_top_count > 0) {
            ok = write_all(cache_fd, out_top, out_top_count * sizeof(*out_top)) &&
                 write_all(cache_fd, top_paths, top_paths_len);
        }
        /* Check close() return value: NFS flushes dirty data on close() and
         * reports quota/ENOSPC errors there. */
        if (close(cache_fd) != 0) {
            ok = false;
        }
        if (ok && rename(tmp_path, cache_filepath) != 0) {
            ok = false;
        }
        if (!ok) {
            fprintf(stderr, "Warning: Failed to successfully write cache to file.\n");
            unlink(tmp_path);
        }
    }

    free(out_nodes);
    free(out_top);
    free(top_paths);
}

/* Create directory `path` and any missing parent components with mode `mode`.
 * Returns true if `path` exists as a directory afterwards. */
static bool ensure_dir_exists(const char *path, mode_t mode) {
    if (!path || path[0] == '\0') {
        return false;
    }
    struct stat st;
    if (stat(path, &st) == 0) {
        return S_ISDIR(st.st_mode);
    }
    char buf[PATH_MAX];
    size_t len = strlen(path);
    if (len >= sizeof(buf)) {
        return false;
    }
    memcpy(buf, path, len + 1);
    while (len > 1 && buf[len - 1] == '/') {
        buf[--len] = '\0';
    }
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(buf, mode) != 0 && errno != EEXIST) {
                return false;
            }
            *p = '/';
        }
    }
    if (mkdir(buf, mode) != 0 && errno != EEXIST) {
        return false;
    }
    return stat(buf, &st) == 0 && S_ISDIR(st.st_mode);
}

/* Resolve the cache directory:
 *   1. $FUE_CACHE_DIR (explicit override)
 *   2. $XDG_CACHE_HOME/fue
 *   3. $HOME/.cache/fue (shared across login nodes on HPC clusters)
 *   4. $TMPDIR (or /tmp) fallback if none of the above is available/writable. */
static void resolve_cache_dir(char *out, size_t out_size) {
    const char *fue_cache = getenv("FUE_CACHE_DIR");
    if (fue_cache && fue_cache[0] != '\0') {
        if (snprintf(out, out_size, "%s", fue_cache) < (int)out_size &&
            ensure_dir_exists(out, 0700)) {
            return;
        }
    }

    const char *xdg = getenv("XDG_CACHE_HOME");
    if (xdg && xdg[0] != '\0') {
        if (snprintf(out, out_size, "%s/fue", xdg) < (int)out_size &&
            ensure_dir_exists(out, 0700)) {
            return;
        }
    }

    const char *home = getenv("HOME");
    if (home && home[0] != '\0') {
        if (snprintf(out, out_size, "%s/.cache/fue", home) < (int)out_size &&
            ensure_dir_exists(out, 0700)) {
            return;
        }
    }

    const char *tmpdir = getenv("TMPDIR");
    if (!tmpdir || tmpdir[0] == '\0') {
        tmpdir = "/tmp";
    }
    snprintf(out, out_size, "%s", tmpdir);
}

/* Parse an integer option argument.  Returns false unless it is an integer in
 * [min, max]. */
static bool parse_int_option(const char *arg, long min, long max, int *out) {
    char *end;
    errno = 0;
    long val = strtol(arg, &end, 10);
    if (errno != 0 || end == arg || *end != '\0' || val < min || val > max) {
        return false;
    }
    *out = (int)val;
    return true;
}

int main(int argc, char *argv[]) {
    if (argc >= 2 && strcmp(argv[1], "update") == 0) {
        return run_update(argc, argv);
    }

    bool csv_mode = false;
    bool sync_size = false;
    bool no_cache = false;
    bool show_progress = false;
    int nthreads = DEFAULT_THREADS;
    int max_depth = 0;
    bool tui_mode = false;
    bool allow_delete = false;
    int top_n = -1;   /* -1 = not given */
    const char *input_path = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--csv") == 0) {
            csv_mode = true;
        } else if (strcmp(argv[i], "--sync-size") == 0) {
            sync_size = true;
        } else if (strcmp(argv[i], "--no-cache") == 0) {
            no_cache = true;
        } else if (strcmp(argv[i], "--progress") == 0) {
            show_progress = true;
        } else if (strcmp(argv[i], "-j") == 0 || strcmp(argv[i], "--threads") == 0) {
            if (i + 1 >= argc || !parse_int_option(argv[i + 1], 1, MAX_THREADS, &nthreads)) {
                fprintf(stderr, "Error: %s requires a thread count from 1 to %d.\n",
                        argv[i], MAX_THREADS);
                return 1;
            }
            i++;
        } else if (strcmp(argv[i], "-d") == 0 || strcmp(argv[i], "--depth") == 0) {
            if (i + 1 >= argc || !parse_int_option(argv[i + 1], 1, MAX_DEPTH, &max_depth)) {
                fprintf(stderr, "Error: %s requires a depth from 1 to %d.\n", argv[i], MAX_DEPTH);
                return 1;
            }
            i++;
        } else if (strcmp(argv[i], "--count-only") == 0) {
            g_count_only = true;
        } else if (strcmp(argv[i], "--top") == 0) {
            if (i + 1 >= argc || !parse_int_option(argv[i + 1], 0, MAX_TOP, &top_n)) {
                fprintf(stderr, "Error: --top requires a file count from 0 to %d.\n", MAX_TOP);
                return 1;
            }
            i++;
        } else if (strcmp(argv[i], "--tui") == 0) {
            tui_mode = true;
        } else if (strcmp(argv[i], "--allow-delete") == 0) {
            allow_delete = true;
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("fue %s\n", FUE_VERSION);
            return 0;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Disk Usage Analyzer (optimized via statx)\n");
            printf("Usage: %s [options] <path>\n", argv[0]);
            printf("       %s update [--check] [--version VER] [--force]\n\n", argv[0]);
            printf("Options:\n");
            printf("  --csv            Output in parsable CSV format\n");
            printf("  --sync-size      Toggle AT_STATX_DONT_SYNC off for accurate synchronization\n");
            printf("  --no-cache       Do not read cache files\n");
            printf("  --progress       Display a live file counter\n");
            printf("  -j, --threads N  Scan with N parallel threads (default %d)\n", DEFAULT_THREADS);
            printf("  -d, --depth N    Break usage down by directory, N levels deep\n");
            printf("  --count-only     Count entries only, from the directory listings: no\n");
            printf("                   per-file metadata request, so far faster on Lustre, but no sizes\n");
            printf("  --top N          Also list the N largest files (by allocated size)\n");
            printf("  --tui            Browse the results interactively (defaults to '.', read-only\n");
            printf("                   unless --allow-delete is given; keeps the %d largest files)\n",
                   DEFAULT_TUI_TOP);
            printf("  --allow-delete   Enable mark-and-confirm deletion inside --tui\n");
            printf("  --version        Show version information\n");
            printf("  -h, --help       Show this message\n");
            return 0;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return 1;
        } else {
            if (input_path != NULL) {
                fprintf(stderr, "Error: Multiple target paths are not supported.\n");
                return 1;
            }
            input_path = argv[i];
        }
    }

    if (!input_path) {
        if (tui_mode) {
            input_path = ".";
        } else {
            fprintf(stderr, "Error: Missing target path parameter.\n");
            return 1;
        }
    }
    if (g_count_only && top_n > 0) {
        fprintf(stderr, "Error: --top needs file sizes, which --count-only does not measure.\n");
        return 1;
    }
    if (allow_delete && !tui_mode) {
        fprintf(stderr, "Error: --allow-delete can only be used with --tui.\n");
        return 1;
    }

    if (tui_mode) {
#ifdef FUE_NO_TUI
        fprintf(stderr, "Error: This fue was built without --tui support.\n");
        return 1;
#else
        if (csv_mode) {
            fprintf(stderr, "Error: --tui cannot be combined with --csv.\n");
            return 1;
        }
        if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
            fprintf(stderr, "Error: --tui needs an interactive terminal.\n");
            return 1;
        }
        /* The browser can descend anywhere, so keep every directory, and show
         * progress during what may be a long scan. */
        max_depth = MAX_DEPTH;
        show_progress = isatty(STDERR_FILENO);
        if (top_n < 0) {
            top_n = g_count_only ? 0 : DEFAULT_TUI_TOP;
        }
#endif
    }

    /* Standardize path format using realpath() */
    char canonical_path[PATH_MAX];
    if (realpath(input_path, canonical_path) == NULL) {
        fprintf(stderr, "Error resolving path '%s': %s\n", input_path, strerror(errno));
        return 1;
    }

    /* Establish statx control flags */
    int flags_statx = 0;
    if (!sync_size) {
        flags_statx |= AT_STATX_DONT_SYNC;
    }

    /* Cache path derivation */
    char cache_dir[PATH_MAX - 64];
    resolve_cache_dir(cache_dir, sizeof(cache_dir));
    size_t cdir_len = strlen(cache_dir);
    while (cdir_len > 1 && cache_dir[cdir_len - 1] == '/') {
        cache_dir[--cdir_len] = '\0';
    }
    uint64_t path_hash = fnv1a_64(canonical_path);
    char cache_filepath[PATH_MAX];
    snprintf(cache_filepath, sizeof(cache_filepath), "%s/fue_cache_%016llx.bin", cache_dir,
             (unsigned long long)path_hash);

    if (top_n < 0) {
        top_n = 0;
    }

    struct stats s = {0};
    struct dir_tree tree = {0};
    struct top_files top = {0};
    bool cache_hit = false;

    if (!no_cache && !g_count_only) {
        double age_seconds = 0.0;
        if (cache_load(cache_filepath, canonical_path, max_depth, (size_t)top_n, &s, &tree, &top,
                       &age_seconds)) {
            cache_hit = true;
            char age_str[128];
            format_age(age_seconds, age_str, sizeof(age_str));
            if (csv_mode || tui_mode) {
                fprintf(stderr, "Cache hit. Cache age: %s\n", age_str);
            } else {
                printf("Cache loaded. Cache age: %s\n", age_str);
            }
        }
    }

    if (!cache_hit) {
        /* Traversal Execution */
        struct statx target_stx;
        if (statx(AT_FDCWD, canonical_path, AT_SYMLINK_NOFOLLOW | flags_statx,
                  STATX_TYPE | STATX_SIZE | STATX_BLOCKS, &target_stx) != 0) {
            if (errno == EACCES) {
                s.perm_denied_count++;
                print_results(canonical_path, 0, 0, 0, 0, 0, 0, s.perm_denied_count, csv_mode);
                return 0;
            } else {
                fprintf(stderr, "Error reading target path: %s\n", strerror(errno));
                return 1;
            }
        }

        if (!g_count_only) {
            s.total_size += target_stx.stx_size;
            s.total_blocks += target_stx.stx_blocks;
        }
        s.total_processed++;

        if (S_ISLNK(target_stx.stx_mode)) {
            s.sym_count++;
        } else if (S_ISREG(target_stx.stx_mode)) {
            s.reg_count++;
        } else if (S_ISDIR(target_stx.stx_mode)) {
            s.dir_count++;
            if (!traverse(canonical_path, &s, flags_statx, show_progress, nthreads, max_depth,
                          &tree, (size_t)top_n, &top, g_count_only)) {
                return 1;
            }
        } else {
            s.other_count++;
        }

        if (show_progress) {
            /* Erase the progress status line cleanly in stderr */
            fprintf(stderr, "\r\033[K");
            fflush(stderr);
        }
    }

    /* Output Final Results */
    bool tui_modified = false;
    bool dirty_cache = false;
    if (tui_mode && tree.count > 0) {
#ifndef FUE_NO_TUI
        if (!run_tui(&tree, &top, flags_statx, nthreads, g_count_only, allow_delete,
                     &tui_modified, &dirty_cache)) {
            fprintf(stderr, "Error: Could not start the terminal interface.\n");
            dir_tree_free(&tree);
            top_files_free(&top);
            return 1;
        }
        if (tui_modified) {
            s = tree.nodes[0].s;
        }
#endif
    } else {
        if (max_depth > 0 && tree.count > 0) {
            print_breakdown(&tree, max_depth, csv_mode);
        } else {
            print_results(canonical_path, s.total_size, s.total_blocks, s.reg_count,
                          s.dir_count, s.sym_count, s.other_count, s.perm_denied_count, csv_mode);
        }
        if (top_n > 0) {
            print_top_files(&top, csv_mode);
        }
    }

    /* Write or invalidate cache before freeing tree and top. */
    if (dirty_cache) {
        unlink(cache_filepath);
    } else if (g_count_only) {
        if (tui_modified) {
            unlink(cache_filepath);
        }
    } else if (!cache_hit || tui_modified) {
        cache_save(cache_filepath, canonical_path, &s, max_depth, &tree, (size_t)top_n, &top);
    }

    dir_tree_free(&tree);
    top_files_free(&top);
    return 0;
}
