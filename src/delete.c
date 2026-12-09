/* Safe, symlink-proof, parallel deletion of files and directories under a scan root.
 *
 * Every deletion is strictly confined inside the canonical root directory:
 * - Relative paths containing '/', empty components, '.' or '..' are rejected
 *   before opening any file descriptor.
 * - Intermediate directories and subdirectories are traversed solely via
 *   openat(..., O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC), so symlinks
 *   are never followed at any level (a symlink to a directory is unlinked as a
 *   symlink).
 * - Directory reads use direct SYS_getdents64 with a 128 KiB per-worker buffer
 *   and classify entries via d_type, skipping fstatat() for non-directories and
 *   falling back to fstatat(..., AT_SYMLINK_NOFOLLOW) only for DT_UNKNOWN.
 * - Subtrees and large flat-directory unlink batches run in parallel across up
 *   to -j worker threads with RLIMIT_NOFILE-bounded persistent parent fds and
 *   iterative post-order AT_REMOVEDIR cleanup (no recursion).
 * - No shell or external command is ever invoked. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "fue.h"

#ifndef NAME_MAX
#define NAME_MAX 255
#endif

#define DEL_DIR_BUF_SIZE         (128u * 1024u)
#define DEL_BATCH_THRESHOLD      64u
#define DEL_BATCH_SIZE           256u
#define DEL_PROGRESS_FLUSH_STEP  32u
#define DEL_PROGRESS_INTERVAL_NS 100000000LL /* 100 ms */
#define DEL_MAX_THREADS          256

/* Kernel ABI layout for SYS_getdents64 (stable on Linux since 2.4). */
struct del_linux_dirent64 {
    uint64_t d_ino;
    int64_t d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[];
};

struct del_node {
    struct del_node *parent; /* immutable after init; NULL for root of this deletion */
    char *name;              /* immutable after init; basename inside parent */
    int persistent_fd;       /* >= 0 if held open until pending_children == 0; else -1 */
    int scan_fd;             /* open fd used by scanner & unlink batches */
    bool owns_scan_fd;       /* true if scan_fd must be closed when pending_batches == 0 */
    atomic_size_t pending_batches;  /* in-flight unlink batches + 1 for scanner */
    atomic_size_t pending_children; /* unfinished child subdirs + 1 for scan+batches */
    atomic_bool had_error;
};

struct del_unlink_batch {
    struct del_node *node;
    int dfd;
    char *buf;    /* packed NUL-terminated basenames */
    size_t len;   /* bytes used */
    size_t cap;   /* bytes allocated */
    size_t count; /* number of entries */
};

struct del_ctx {
    int root_parent_fd;
    int nthreads;
    bool can_batch;
    size_t max_batches;
    size_t max_persistent_fds;
    atomic_size_t persistent_fds;

    atomic_uint_fast64_t removed_entries;
    atomic_uint_fast64_t failed_entries;
    atomic_int first_errno;

    pthread_mutex_t lock;
    pthread_cond_t work_cond;
    pthread_cond_t done_cond;
    bool done_cond_monotonic;

    /* LIFO stack of directories to scan (depth-first keeps open FDs and RAM bounded). */
    struct del_node **dir_stack;
    size_t dir_count;
    size_t dir_cap;

    /* Fixed-capacity ring buffer of non-dir unlink batches (prioritized over dirs). */
    struct del_unlink_batch *batches;
    size_t batch_head;
    size_t batch_tail;
    size_t batch_count;

    size_t active_workers;
    size_t waiters;
    bool done;

    /* Fallback inline progress callback (used only if thread creation fails). */
    delete_progress_fn inline_cb;
    void *inline_ctx;
    int64_t last_inline_ns;
};

static int64_t del_monotonic_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static void record_error(struct delete_result *out, int err) {
    out->failed_entries++;
    if (out->first_errno == 0) {
        out->first_errno = err ? err : EIO;
    }
}

static void record_error_atomic(struct del_ctx *ctx, int err) {
    atomic_fetch_add_explicit(&ctx->failed_entries, 1, memory_order_relaxed);
    int expected = 0;
    int val = err ? err : EIO;
    atomic_compare_exchange_strong_explicit(&ctx->first_errno, &expected, val,
                                            memory_order_relaxed, memory_order_relaxed);
}

static void maybe_inline_progress(struct del_ctx *ctx) {
    if (!ctx->inline_cb) {
        return;
    }
    int64_t now = del_monotonic_ns();
    if (now - ctx->last_inline_ns >= DEL_PROGRESS_INTERVAL_NS) {
        ctx->last_inline_ns = now;
        ctx->inline_cb(atomic_load_explicit(&ctx->removed_entries, memory_order_relaxed),
                       atomic_load_explicit(&ctx->failed_entries, memory_order_relaxed),
                       ctx->inline_ctx);
    }
}

static void flush_removed(struct del_ctx *ctx, uint64_t *local_removed) {
    if (*local_removed > 0) {
        atomic_fetch_add_explicit(&ctx->removed_entries, *local_removed, memory_order_relaxed);
        *local_removed = 0;
        maybe_inline_progress(ctx);
    }
}

/* Reject any relative path that is empty, absolute, has empty segments (e.g.
 * "a//b" or trailing "/"), or contains "." or ".." components. */
static bool validate_rel_path(const char *rel) {
    if (!rel || *rel == '\0' || *rel == '/') {
        return false;
    }
    const char *p = rel;
    while (*p) {
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        if (len == 0 || len > NAME_MAX) {
            return false;
        }
        if ((len == 1 && p[0] == '.') || (len == 2 && p[0] == '.' && p[1] == '.')) {
            return false;
        }
        if (!slash) {
            break;
        }
        p = slash + 1;
        if (*p == '\0') {
            return false; /* trailing slash */
        }
    }
    return true;
}

/* Open the immediate parent directory of rel_path under root_path without
 * following symlinks, and set *leaf_out to point at the final basename within
 * rel_path.  Returns a directory fd >= 0, or -1 with errno set on failure. */
static int open_parent_nofollow(const char *root_path, const char *rel_path,
                                const char **leaf_out) {
    int cur_fd = open(root_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (cur_fd < 0) {
        return -1;
    }

    const char *p = rel_path;
    for (;;) {
        const char *slash = strchr(p, '/');
        if (!slash) {
            *leaf_out = p;
            return cur_fd;
        }
        size_t len = (size_t)(slash - p);
        char comp[NAME_MAX + 1];
        memcpy(comp, p, len);
        comp[len] = '\0';

        int next_fd = openat(cur_fd, comp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int saved = errno;
        close(cur_fd);
        if (next_fd < 0) {
            errno = saved;
            return -1;
        }
        cur_fd = next_fd;
        p = slash + 1;
    }
}

/* Open `node` as an O_DIRECTORY | O_NOFOLLOW fd by starting from the nearest
 * ancestor that holds a persistent_fd (usually node->parent, i.e. 1 openat). */
static int open_node_nofollow(int root_parent_fd, const struct del_node *node) {
    if (!node) {
        errno = EINVAL;
        return -1;
    }

    const char *stack_comps[64];
    const char **comps = stack_comps;
    size_t cap = sizeof(stack_comps) / sizeof(stack_comps[0]);
    size_t depth = 0;

    int start_fd = root_parent_fd;
    const struct del_node *cur = node;
    while (cur != NULL) {
        if (depth == cap) {
            size_t new_cap = cap * 2;
            const char **grown;
            if (comps == stack_comps) {
                grown = malloc(new_cap * sizeof(*grown));
                if (grown) {
                    memcpy(grown, stack_comps, depth * sizeof(*grown));
                }
            } else {
                grown = realloc(comps, new_cap * sizeof(*grown));
            }
            if (!grown) {
                if (comps != stack_comps) {
                    free(comps);
                }
                errno = ENOMEM;
                return -1;
            }
            comps = grown;
            cap = new_cap;
        }
        comps[depth++] = cur->name;
        if (cur->parent == NULL) {
            start_fd = root_parent_fd;
            break;
        }
        if (cur->parent->persistent_fd >= 0) {
            start_fd = cur->parent->persistent_fd;
            break;
        }
        cur = cur->parent;
    }

    int cur_fd = start_fd;
    for (size_t i = depth; i > 0; i--) {
        int next_fd = openat(cur_fd, comps[i - 1], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int saved = errno;
        if (cur_fd != start_fd) {
            close(cur_fd);
        }
        if (next_fd < 0) {
            if (comps != stack_comps) {
                free(comps);
            }
            errno = saved;
            return -1;
        }
        cur_fd = next_fd;
    }

    if (comps != stack_comps) {
        free(comps);
    }
    return cur_fd;
}

/* Complete one pending_children reference on `d` and iteratively unlink/free
 * any ancestor directories whose pending_children count drops to 0. */
static void del_node_complete_one(struct del_ctx *ctx, struct del_node *d) {
    uint64_t local_removed = 0;
    while (d != NULL) {
        if (atomic_fetch_sub_explicit(&d->pending_children, 1, memory_order_acq_rel) != 1) {
            break;
        }

        /* Every scan, unlink batch, and descendant of d is finished. */
        if (d->persistent_fd >= 0) {
            close(d->persistent_fd);
            d->persistent_fd = -1;
            atomic_fetch_sub_explicit(&ctx->persistent_fds, 1, memory_order_relaxed);
        }

        struct del_node *parent = d->parent;
        bool err = atomic_load_explicit(&d->had_error, memory_order_acquire);
        if (err) {
            if (parent) {
                atomic_store_explicit(&parent->had_error, true, memory_order_release);
            }
        } else {
            int pfd = -1;
            bool close_pfd = false;
            if (parent == NULL) {
                pfd = ctx->root_parent_fd;
            } else if (parent->persistent_fd >= 0) {
                pfd = parent->persistent_fd;
            } else {
                pfd = open_node_nofollow(ctx->root_parent_fd, parent);
                close_pfd = (pfd >= 0);
            }

            if (pfd < 0) {
                record_error_atomic(ctx, errno);
                if (parent) {
                    atomic_store_explicit(&parent->had_error, true, memory_order_release);
                }
            } else {
                if (unlinkat(pfd, d->name, AT_REMOVEDIR) != 0) {
                    record_error_atomic(ctx, errno);
                    if (parent) {
                        atomic_store_explicit(&parent->had_error, true, memory_order_release);
                    }
                } else {
                    local_removed++;
                    if (local_removed >= DEL_PROGRESS_FLUSH_STEP) {
                        flush_removed(ctx, &local_removed);
                    }
                }
                if (close_pfd) {
                    close(pfd);
                }
            }
        }

        free(d->name);
        free(d);
        d = parent;
    }
    flush_removed(ctx, &local_removed);
}

/* Release one scan/unlink-batch reference on `node`.  When the last reference
 * drops, close temporary scan_fd (if owned) and release the node's own
 * pending_children reference. */
static void del_release_scan_batch(struct del_ctx *ctx, struct del_node *node) {
    if (atomic_fetch_sub_explicit(&node->pending_batches, 1, memory_order_acq_rel) == 1) {
        if (node->owns_scan_fd && node->scan_fd >= 0) {
            close(node->scan_fd);
            node->scan_fd = -1;
        }
        del_node_complete_one(ctx, node);
    }
}

static bool del_push_subdir(struct del_ctx *ctx, struct del_node *parent, const char *name) {
    struct del_node *child = calloc(1, sizeof(*child));
    char *name_copy = strdup(name);
    if (!child || !name_copy) {
        free(child);
        free(name_copy);
        record_error_atomic(ctx, ENOMEM);
        atomic_store_explicit(&parent->had_error, true, memory_order_release);
        return false;
    }
    child->parent = parent;
    child->name = name_copy;
    child->persistent_fd = -1;
    child->scan_fd = -1;
    child->owns_scan_fd = false;
    atomic_init(&child->pending_batches, 1);
    atomic_init(&child->pending_children, 1);
    atomic_init(&child->had_error, false);

    atomic_fetch_add_explicit(&parent->pending_children, 1, memory_order_relaxed);

    pthread_mutex_lock(&ctx->lock);
    if (ctx->dir_count == ctx->dir_cap) {
        size_t new_cap = ctx->dir_cap ? ctx->dir_cap * 2 : 64;
        struct del_node **grown = realloc(ctx->dir_stack, new_cap * sizeof(*grown));
        if (!grown) {
            pthread_mutex_unlock(&ctx->lock);
            atomic_fetch_sub_explicit(&parent->pending_children, 1, memory_order_acq_rel);
            record_error_atomic(ctx, ENOMEM);
            atomic_store_explicit(&parent->had_error, true, memory_order_release);
            free(child->name);
            free(child);
            return false;
        }
        ctx->dir_stack = grown;
        ctx->dir_cap = new_cap;
    }
    ctx->dir_stack[ctx->dir_count++] = child;
    if (ctx->waiters > 0) {
        pthread_cond_signal(&ctx->work_cond);
    }
    pthread_mutex_unlock(&ctx->lock);
    return true;
}

static void del_unlink_one(struct del_ctx *ctx, struct del_node *node, int dfd, const char *name,
                           uint64_t *local_removed) {
    if (unlinkat(dfd, name, 0) == 0) {
        (*local_removed)++;
        if (*local_removed >= DEL_PROGRESS_FLUSH_STEP) {
            flush_removed(ctx, local_removed);
        }
    } else if (errno == EISDIR) {
        /* File was concurrently replaced with a directory; traverse it safely. */
        del_push_subdir(ctx, node, name);
    } else {
        record_error_atomic(ctx, errno);
        atomic_store_explicit(&node->had_error, true, memory_order_release);
    }
}

static void del_exec_batch_entries(struct del_ctx *ctx, struct del_node *node, int dfd,
                                   const char *buf, size_t count, uint64_t *local_removed) {
    const char *p = buf;
    for (size_t i = 0; i < count; i++) {
        size_t slen = strlen(p);
        del_unlink_one(ctx, node, dfd, p, local_removed);
        p += slen + 1;
    }
}

static bool del_batch_append(struct del_unlink_batch *b, const char *name) {
    size_t slen = strlen(name) + 1;
    if (b->len + slen > b->cap) {
        size_t new_cap = b->cap ? b->cap * 2 : 4096;
        while (new_cap < b->len + slen) {
            if (new_cap > SIZE_MAX / 2) {
                return false;
            }
            new_cap *= 2;
        }
        char *grown = realloc(b->buf, new_cap);
        if (!grown) {
            return false;
        }
        b->buf = grown;
        b->cap = new_cap;
    }
    memcpy(b->buf + b->len, name, slen);
    b->len += slen;
    b->count++;
    return true;
}

/* Dispatch a batch of non-dir unlinks to the shared queue if room is available;
 * otherwise execute it inline on the calling worker (backpressure). */
static void del_batch_flush(struct del_ctx *ctx, struct del_node *node, int dfd,
                            struct del_unlink_batch *b, uint64_t *local_removed) {
    if (b->count == 0) {
        return;
    }
    if (ctx->can_batch && ctx->batches != NULL) {
        pthread_mutex_lock(&ctx->lock);
        if (ctx->batch_count < ctx->max_batches) {
            atomic_fetch_add_explicit(&node->pending_batches, 1, memory_order_relaxed);
            b->node = node;
            b->dfd = dfd;
            ctx->batches[ctx->batch_tail] = *b;
            ctx->batch_tail = (ctx->batch_tail + 1) % ctx->max_batches;
            ctx->batch_count++;
            if (ctx->waiters > 0) {
                pthread_cond_signal(&ctx->work_cond);
            }
            pthread_mutex_unlock(&ctx->lock);
            *b = (struct del_unlink_batch){0};
            return;
        }
        pthread_mutex_unlock(&ctx->lock);
    }

    del_exec_batch_entries(ctx, node, dfd, b->buf, b->count, local_removed);
    b->len = 0;
    b->count = 0;
}

static void del_scan_dir(struct del_ctx *ctx, struct del_node *node, char *dir_buf) {
    int dfd = open_node_nofollow(ctx->root_parent_fd, node);
    if (dfd < 0) {
        record_error_atomic(ctx, errno);
        atomic_store_explicit(&node->had_error, true, memory_order_release);
        del_node_complete_one(ctx, node);
        return;
    }

    bool is_persistent = false;
    if (ctx->max_persistent_fds > 0) {
        size_t cur = atomic_fetch_add_explicit(&ctx->persistent_fds, 1, memory_order_relaxed);
        if (cur < ctx->max_persistent_fds) {
            node->persistent_fd = dfd;
            is_persistent = true;
        } else {
            atomic_fetch_sub_explicit(&ctx->persistent_fds, 1, memory_order_relaxed);
        }
    }
    node->scan_fd = dfd;
    node->owns_scan_fd = !is_persistent;

    uint64_t local_removed = 0;
    size_t nondir_seen = 0;
    struct del_unlink_batch batch = {0};

    for (;;) {
        ssize_t nread = syscall(SYS_getdents64, dfd, dir_buf, DEL_DIR_BUF_SIZE);
        if (nread < 0) {
            record_error_atomic(ctx, errno);
            atomic_store_explicit(&node->had_error, true, memory_order_release);
            break;
        }
        if (nread == 0) {
            break;
        }

        for (ssize_t bpos = 0; bpos < nread;) {
            const struct del_linux_dirent64 *de =
                (const struct del_linux_dirent64 *)(dir_buf + bpos);
            bpos += de->d_reclen;

            const char *name = de->d_name;
            if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
                continue;
            }

            unsigned char dtype = de->d_type;
            if (dtype == DT_UNKNOWN) {
                struct stat st;
                if (fstatat(dfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                    record_error_atomic(ctx, errno);
                    atomic_store_explicit(&node->had_error, true, memory_order_release);
                    continue;
                }
                dtype = S_ISDIR(st.st_mode) ? DT_DIR : DT_REG;
            }

            if (dtype == DT_DIR) {
                del_push_subdir(ctx, node, name);
                continue;
            }

            /* Non-directory (regular file, symlink, fifo, socket, device):
             * skip fstatat() and unlink directly (batched in large flat dirs). */
            nondir_seen++;
            if (ctx->can_batch && nondir_seen > DEL_BATCH_THRESHOLD) {
                if (!del_batch_append(&batch, name)) {
                    del_batch_flush(ctx, node, dfd, &batch, &local_removed);
                    del_unlink_one(ctx, node, dfd, name, &local_removed);
                } else if (batch.count >= DEL_BATCH_SIZE) {
                    del_batch_flush(ctx, node, dfd, &batch, &local_removed);
                }
            } else {
                del_unlink_one(ctx, node, dfd, name, &local_removed);
            }
        }
    }

    del_batch_flush(ctx, node, dfd, &batch, &local_removed);
    free(batch.buf);
    flush_removed(ctx, &local_removed);
    del_release_scan_batch(ctx, node);
}

static void *del_worker_main(void *arg) {
    struct del_ctx *ctx = arg;
    char *dir_buf = malloc(DEL_DIR_BUF_SIZE);
    if (!dir_buf) {
        record_error_atomic(ctx, ENOMEM);
        /* Still participate in draining work if another buffer allocation succeeds
         * or signal errors cleanly; without dir_buf we cannot scan directories. */
    }

    for (;;) {
        bool have_batch = false;
        struct del_unlink_batch batch = {0};
        struct del_node *dir = NULL;

        pthread_mutex_lock(&ctx->lock);
        while (!ctx->done && ctx->batch_count == 0 && ctx->dir_count == 0) {
            if (ctx->active_workers == 0) {
                ctx->done = true;
                pthread_cond_broadcast(&ctx->work_cond);
                pthread_cond_broadcast(&ctx->done_cond);
                break;
            }
            ctx->waiters++;
            pthread_cond_wait(&ctx->work_cond, &ctx->lock);
            ctx->waiters--;
        }
        if (ctx->done) {
            pthread_mutex_unlock(&ctx->lock);
            break;
        }

        /* Prioritize unlink batches to release open directory fds quickly;
         * pop directories LIFO so workers finish deep subtrees depth-first. */
        if (ctx->batch_count > 0) {
            batch = ctx->batches[ctx->batch_head];
            ctx->batch_head = (ctx->batch_head + 1) % ctx->max_batches;
            ctx->batch_count--;
            have_batch = true;
        } else {
            dir = ctx->dir_stack[--ctx->dir_count];
        }
        ctx->active_workers++;
        pthread_mutex_unlock(&ctx->lock);

        if (have_batch) {
            uint64_t local_removed = 0;
            del_exec_batch_entries(ctx, batch.node, batch.dfd, batch.buf, batch.count,
                                   &local_removed);
            free(batch.buf);
            flush_removed(ctx, &local_removed);
            del_release_scan_batch(ctx, batch.node);
        } else if (dir_buf) {
            del_scan_dir(ctx, dir, dir_buf);
        } else {
            atomic_store_explicit(&dir->had_error, true, memory_order_release);
            del_node_complete_one(ctx, dir);
        }

        pthread_mutex_lock(&ctx->lock);
        ctx->active_workers--;
        if (ctx->dir_count == 0 && ctx->batch_count == 0 && ctx->active_workers == 0) {
            ctx->done = true;
            pthread_cond_broadcast(&ctx->work_cond);
            pthread_cond_broadcast(&ctx->done_cond);
        }
        pthread_mutex_unlock(&ctx->lock);
    }

    free(dir_buf);
    return NULL;
}

static void remove_dir_parallel(int parent_fd, const char *leaf, int nthreads,
                                delete_progress_fn progress_cb, void *progress_ctx,
                                struct delete_result *out) {
    if (nthreads < 1) {
        nthreads = 1;
    } else if (nthreads > DEL_MAX_THREADS) {
        nthreads = DEL_MAX_THREADS;
    }

    struct del_node *root = calloc(1, sizeof(*root));
    char *leaf_copy = strdup(leaf);
    if (!root || !leaf_copy) {
        free(root);
        free(leaf_copy);
        record_error(out, ENOMEM);
        return;
    }
    root->parent = NULL;
    root->name = leaf_copy;
    root->persistent_fd = -1;
    root->scan_fd = -1;
    root->owns_scan_fd = false;
    atomic_init(&root->pending_batches, 1);
    atomic_init(&root->pending_children, 1);
    atomic_init(&root->had_error, false);

    struct del_ctx ctx = {0};
    ctx.root_parent_fd = parent_fd;
    ctx.nthreads = nthreads;
    atomic_init(&ctx.persistent_fds, 0);
    atomic_init(&ctx.removed_entries, 0);
    atomic_init(&ctx.failed_entries, 0);
    atomic_init(&ctx.first_errno, 0);

    /* Derive FD budget from RLIMIT_NOFILE so deep or wide parallel trees never
     * exhaust the process file descriptor limit. */
    size_t reserved = (size_t)nthreads * 4u + 32u;
    ctx.max_persistent_fds = 128;
    bool allow_batch = (nthreads > 1);
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
        if (rl.rlim_cur > reserved) {
            size_t avail = (size_t)(rl.rlim_cur - reserved) / 2u;
            ctx.max_persistent_fds = avail > 512u ? 512u : avail;
        } else {
            ctx.max_persistent_fds = 0;
            allow_batch = false;
        }
    }

    ctx.max_batches = (size_t)nthreads * 4u;
    if (allow_batch) {
        ctx.batches = calloc(ctx.max_batches, sizeof(*ctx.batches));
        ctx.can_batch = (ctx.batches != NULL);
    }

    ctx.dir_cap = 64;
    ctx.dir_stack = malloc(ctx.dir_cap * sizeof(*ctx.dir_stack));
    if (!ctx.dir_stack) {
        free(ctx.batches);
        free(root->name);
        free(root);
        record_error(out, ENOMEM);
        return;
    }
    ctx.dir_stack[ctx.dir_count++] = root;

    pthread_mutex_init(&ctx.lock, NULL);
    pthread_cond_init(&ctx.work_cond, NULL);

    pthread_condattr_t cattr;
    pthread_condattr_init(&cattr);
    if (pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC) == 0) {
        ctx.done_cond_monotonic = true;
    }
    pthread_cond_init(&ctx.done_cond, &cattr);
    pthread_condattr_destroy(&cattr);

    if (progress_cb != NULL) {
        /* Keep the calling (UI) thread dedicated to 100 ms progress callbacks
         * so ncurses is only ever touched from the main thread. */
        pthread_t *threads = calloc((size_t)nthreads, sizeof(*threads));
        int spawned = 0;
        if (threads) {
            for (int i = 0; i < nthreads; i++) {
                if (pthread_create(&threads[spawned], NULL, del_worker_main, &ctx) == 0) {
                    spawned++;
                }
            }
        }

        if (spawned > 0) {
            pthread_mutex_lock(&ctx.lock);
            while (!ctx.done) {
                struct timespec ts;
                clock_gettime(ctx.done_cond_monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME, &ts);
                ts.tv_nsec += DEL_PROGRESS_INTERVAL_NS;
                if (ts.tv_nsec >= 1000000000L) {
                    ts.tv_sec += 1;
                    ts.tv_nsec -= 1000000000L;
                }
                pthread_cond_timedwait(&ctx.done_cond, &ctx.lock, &ts);
                bool finished = ctx.done;
                pthread_mutex_unlock(&ctx.lock);
                if (!finished) {
                    progress_cb(
                        atomic_load_explicit(&ctx.removed_entries, memory_order_relaxed),
                        atomic_load_explicit(&ctx.failed_entries, memory_order_relaxed),
                        progress_ctx);
                }
                pthread_mutex_lock(&ctx.lock);
            }
            pthread_mutex_unlock(&ctx.lock);

            for (int i = 0; i < spawned; i++) {
                pthread_join(threads[i], NULL);
            }
        } else {
            ctx.inline_cb = progress_cb;
            ctx.inline_ctx = progress_ctx;
            ctx.last_inline_ns = del_monotonic_ns();
            del_worker_main(&ctx);
        }
        free(threads);
    } else {
        int extra = nthreads - 1;
        pthread_t *threads = extra > 0 ? calloc((size_t)extra, sizeof(*threads)) : NULL;
        int spawned = 0;
        if (threads) {
            for (int i = 0; i < extra; i++) {
                if (pthread_create(&threads[spawned], NULL, del_worker_main, &ctx) == 0) {
                    spawned++;
                }
            }
        }
        del_worker_main(&ctx);
        for (int i = 0; i < spawned; i++) {
            pthread_join(threads[i], NULL);
        }
        free(threads);
    }

    pthread_cond_destroy(&ctx.done_cond);
    pthread_cond_destroy(&ctx.work_cond);
    pthread_mutex_destroy(&ctx.lock);
    free(ctx.batches);
    free(ctx.dir_stack);

    out->removed_entries += atomic_load_explicit(&ctx.removed_entries, memory_order_relaxed);
    out->failed_entries += atomic_load_explicit(&ctx.failed_entries, memory_order_relaxed);
    int err = atomic_load_explicit(&ctx.first_errno, memory_order_relaxed);
    if (out->first_errno == 0 && err != 0) {
        out->first_errno = err;
    }
}

bool delete_under_root_parallel(const char *root_path, const char *rel_path, int nthreads,
                                delete_progress_fn progress_cb, void *progress_ctx,
                                struct delete_result *out) {
    struct delete_result local = {0};
    if (!out) {
        out = &local;
    } else {
        *out = local;
    }

    if (!root_path || root_path[0] != '/' || !validate_rel_path(rel_path)) {
        record_error(out, EINVAL);
        return false;
    }

    const char *leaf = NULL;
    int parent_fd = open_parent_nofollow(root_path, rel_path, &leaf);
    if (parent_fd < 0) {
        record_error(out, errno);
        return false;
    }

    struct stat st;
    if (fstatat(parent_fd, leaf, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        record_error(out, errno);
        close(parent_fd);
        return false;
    }

    if (S_ISDIR(st.st_mode)) {
        remove_dir_parallel(parent_fd, leaf, nthreads, progress_cb, progress_ctx, out);
    } else {
        if (unlinkat(parent_fd, leaf, 0) != 0) {
            record_error(out, errno);
        } else {
            out->removed_entries++;
        }
    }

    close(parent_fd);
    return out->failed_entries == 0 && out->removed_entries > 0;
}

bool delete_under_root(const char *root_path, const char *rel_path, struct delete_result *out) {
    return delete_under_root_parallel(root_path, rel_path, 1, NULL, NULL, out);
}
