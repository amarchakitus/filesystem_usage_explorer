/* Declarations shared between the scanner (main.c) and the interactive
 * browser (tui.c). */
#ifndef FUE_H
#define FUE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Statistics container */
struct stats {
    uint64_t total_size;
    uint64_t total_blocks;
    uint64_t reg_count;
    uint64_t dir_count;
    uint64_t sym_count;
    uint64_t other_count;
    uint64_t perm_denied_count;
    uint64_t total_processed;
};

/* One directory in the breakdown tree.  Every directory at most max_depth
 * levels below the root gets a node; anything deeper is counted towards its
 * nearest ancestor that has one.  Without --depth only the root has a node.
 * Basenames live in the contiguous `dir_tree.names` string arena so large
 * trees avoid one heap allocation per directory. */
struct dir_node {
    size_t name_off; /* byte offset into dir_tree.names */
    size_t parent;   /* index of the parent node (unused for the root, node 0) */
    int depth;
    struct stats s;  /* this directory's own entries, or its whole subtree once rolled up */
    bool deleted;    /* true after removal in the interactive browser */
};

struct dir_tree {
    struct dir_node *nodes;
    size_t count;
    size_t cap;
    char *names;     /* NUL-terminated string arena storing all node names */
    size_t names_len;
    size_t names_cap;
};

static inline const char *dir_node_name(const struct dir_tree *t, size_t i) {
    return t->names + t->nodes[i].name_off;
}

/* The children of every node, largest allocated size first: node i's children
 * are order[first[i]] .. order[first[i] + nchildren[i] - 1]. */
struct dir_index {
    size_t *order;
    size_t *first;
    size_t *nchildren;
};

void format_size(uint64_t bytes, char *buf, size_t buf_size);
void format_commas(uint64_t val, char *buf, size_t buf_size);

size_t dir_tree_add(struct dir_tree *t, const char *name, size_t parent, int depth,
                    const struct stats *s);
void dir_tree_path(const struct dir_tree *t, size_t i, char *buf, size_t size);
void dir_tree_free(struct dir_tree *t);
bool dir_index_build(const struct dir_tree *t, struct dir_index *ix);
void dir_index_free(struct dir_index *ix);

/* Browse a scanned tree interactively (tui.c).  flags_statx is used when
 * listing the files of a directory.  Returns false if the terminal could not
 * be set up. */
/* The largest regular files seen by a scan (by allocated size): a min-heap of
 * at most cap entries while scanning, sorted largest-first by top_files_sort(). */
struct big_file {
    char *path;      /* heap-owned, full path */
    uint64_t size;   /* apparent bytes */
    uint64_t blocks; /* 512-byte blocks */
};

struct top_files {
    struct big_file *items;
    size_t count;
    size_t cap;      /* 0 = not tracked */
};

void top_files_sort(struct top_files *t);
void top_files_merge_sorted(struct top_files *dst, struct top_files *src);
void top_files_free(struct top_files *t);

/* Optional progress callback invoked strictly on the calling thread while
 * rescan_directory_parallel() is running. */
typedef void (*scan_progress_fn)(uint64_t processed_entries, void *user_data);

/* Rescan an existing directory path in parallel, populating *tree and *top
 * (including the directory's own inode in tree->nodes[0].s).  Returns true on
 * success, or false with *err_out set to errno (e.g. ENOENT / ENOTDIR). */
bool rescan_directory_parallel(const char *path, int flags_statx, int nthreads,
                               bool count_only, size_t top_n,
                               scan_progress_fn progress_cb, void *progress_ctx,
                               struct dir_tree *tree, struct top_files *top, int *err_out);

/* Result of a safe deletion under the scan root (delete.c). */
struct delete_result {
    uint64_t removed_entries;
    uint64_t failed_entries;
    int first_errno;
};

/* Optional progress callback invoked strictly on the calling thread while
 * delete_under_root_parallel() is running. */
typedef void (*delete_progress_fn)(uint64_t removed_entries, uint64_t failed_entries,
                                   void *user_data);

bool delete_under_root(const char *root_path, const char *rel_path, struct delete_result *out);
bool delete_under_root_parallel(const char *root_path, const char *rel_path, int nthreads,
                                delete_progress_fn progress_cb, void *progress_ctx,
                                struct delete_result *out);

/* Browse a scanned tree interactively (tui.c).  flags_statx is used when
 * listing the files of a directory; nthreads controls parallel deletion.
 * Deletion is disabled unless allow_delete is true.  If the user deletes
 * entries, *modified is set to true (and tree totals are updated); if any
 * deletion failed partially, *dirty_cache is set to true so the on-disk cache
 * is invalidated. */
bool run_tui(struct dir_tree *t, struct top_files *top, int flags_statx, int nthreads,
             bool count_only, bool allow_delete, bool *modified, bool *dirty_cache);

/* Self-update from GitHub Releases (update.c). */
int run_update(int argc, char *argv[]);

#endif
