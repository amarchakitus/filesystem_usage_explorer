/* Interactive browser for a scanned tree (fue --tui).
 *
 * Directory totals come from the scan.  Files are not kept during the scan
 * (on a filesystem with tens of millions of files that would cost gigabytes);
 * instead a directory's files are listed the first time it is opened.  The one
 * exception is the scan's list of the largest files in the whole tree (fue
 * --top, 1000 by default here), shown with L.
 *
 * Deletion follows a three-step safety workflow inspired by dua-cli:
 *   1. Mark entries with Space or d (purely in-memory staging; no disk writes).
 *   2. Review every marked entry in the Marked view (M or Tab).
 *   3. Press D or Ctrl-R in the Marked view and type 'yes' + Enter to confirm.
 * Actual removal is performed by delete_under_root() using openat(O_NOFOLLOW)
 * and unlinkat(), strictly confined under the canonical scan root. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef NCURSES_WIDECHAR
#define NCURSES_WIDECHAR 1
#endif

#include <curses.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <wchar.h>

#include "fue.h"

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#ifndef FUE_VERSION
#define FUE_VERSION "unknown"
#endif

#define BAR_WIDTH 10
#define KEY_CTRL_R 18

enum entry_type { ENTRY_PARENT, ENTRY_DIR, ENTRY_FILE, ENTRY_LINK, ENTRY_OTHER };

/* One row of a listing (directory, largest files, or marked items). */
struct entry {
    const char *name;     /* owned by the tree (dirs), file_list (files), topf, or marks */
    size_t node;          /* tree node of a directory or "..", else SIZE_MAX */
    enum entry_type type;
    uint64_t size;        /* apparent bytes */
    uint64_t blocks;      /* 512-byte blocks */
};

/* The non-directory entries of one directory, read when it is first opened. */
struct file_list {
    struct entry *items;  /* names are heap-owned */
    size_t count;
    size_t cap;
    uint64_t unreadable;  /* entries statx() could not read */
    int error;            /* errno if the directory itself could not be read, else 0 */
};

/* One entry staged for deletion (never deleted until reviewed & confirmed). */
struct mark_entry {
    char *rel_path;       /* relative to scan root, no leading/trailing '/' */
    size_t node;          /* tree node if ENTRY_DIR, else SIZE_MAX */
    size_t parent_node;   /* containing directory node */
    enum entry_type type;
    uint64_t size;        /* apparent bytes */
    uint64_t blocks;      /* 512-byte blocks */
    uint64_t items;       /* subtree total entries (incl. self) for dir, else 1 */
};

enum sort_key { SORT_SIZE, SORT_NAME, SORT_ITEMS };
enum view_mode { VIEW_DIR, VIEW_TOP, VIEW_MARKED };

struct tui {
    struct dir_tree *t;
    struct dir_index ix;
    struct file_list **files; /* per node, NULL until the directory is first opened */
    int flags_statx;
    int nthreads;

    size_t cur;               /* node being listed */
    struct entry *rows;
    size_t nrows;
    size_t sel;               /* selected row */
    size_t top;               /* first visible row */

    bool apparent;            /* measure by apparent size instead of allocated */
    enum sort_key sort;

    bool count_only;          /* --count-only: no sizes; measure by item count */
    bool allow_delete;        /* --allow-delete: opt-in to mark & confirmed delete */
    struct top_files *topf;   /* largest files of the scan (may be empty) */
    enum view_mode view;
    size_t back_node;         /* directory to return to from VIEW_TOP / VIEW_MARKED */
    char *back_name;          /* heap-owned name to reselect when returning */

    struct mark_entry *marks;
    size_t nmarks;
    size_t marks_cap;

    char notice[256];         /* transient status-bar feedback, cleared on next key */
    bool modified;            /* true if any file/dir was deleted on disk */
    bool dirty_cache;         /* true if a partial deletion failure occurred */
};

static uint64_t entry_items(const struct tui *ui, const struct entry *e);

static uint64_t entry_bytes(const struct tui *ui, const struct entry *e) {
    if (ui->count_only) {
        /* No sizes: weigh entries by how many inodes they stand for. */
        return e->type == ENTRY_DIR ? entry_items(ui, e) + 1 : e->type == ENTRY_PARENT ? 0 : 1;
    }
    return ui->apparent ? e->size : e->blocks * 512;
}

/* Number of entries below a directory row (0 for anything else). */
static uint64_t entry_items(const struct tui *ui, const struct entry *e) {
    if (e->type != ENTRY_DIR || e->node == SIZE_MAX) {
        return 0;
    }
    const struct stats *s = &ui->t->nodes[e->node].s;
    uint64_t total = s->reg_count + s->dir_count + s->sym_count + s->other_count;
    return total > 0 ? total - 1 : 0;
}

static uint64_t entry_denied(const struct tui *ui, const struct entry *e) {
    return (e->type == ENTRY_DIR && e->node != SIZE_MAX)
               ? ui->t->nodes[e->node].s.perm_denied_count
               : 0;
}

/* Saturating subtraction so disk-vs-scan size drift can never underflow. */
static uint64_t sat_sub(uint64_t a, uint64_t b) {
    return a >= b ? a - b : 0;
}

static void stats_sub(struct stats *dst, const struct stats *src) {
    dst->total_size = sat_sub(dst->total_size, src->total_size);
    dst->total_blocks = sat_sub(dst->total_blocks, src->total_blocks);
    dst->reg_count = sat_sub(dst->reg_count, src->reg_count);
    dst->dir_count = sat_sub(dst->dir_count, src->dir_count);
    dst->sym_count = sat_sub(dst->sym_count, src->sym_count);
    dst->other_count = sat_sub(dst->other_count, src->other_count);
    dst->perm_denied_count = sat_sub(dst->perm_denied_count, src->perm_denied_count);
    dst->total_processed = sat_sub(dst->total_processed, src->total_processed);
}

static void stats_add_tui(struct stats *dst, const struct stats *src) {
    dst->total_size += src->total_size;
    dst->total_blocks += src->total_blocks;
    dst->reg_count += src->reg_count;
    dst->dir_count += src->dir_count;
    dst->sym_count += src->sym_count;
    dst->other_count += src->other_count;
    dst->perm_denied_count += src->perm_denied_count;
    dst->total_processed += src->total_processed;
}

/* List the files of node's directory, or return the copy read earlier.
 * Returns NULL only on allocation failure. */
static struct file_list *load_files(struct tui *ui, size_t node) {
    if (ui->files[node]) {
        return ui->files[node];
    }
    struct file_list *fl = calloc(1, sizeof(*fl));
    if (!fl) {
        return NULL;
    }
    ui->files[node] = fl;

    char path[PATH_MAX];
    dir_tree_path(ui->t, node, path, sizeof(path));
    DIR *dir = opendir(path);
    if (!dir) {
        fl->error = errno;
        return fl;
    }

    int dfd = dirfd(dir);
    size_t seen = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        if (++seen % 1000 == 0) {
            mvprintw(LINES - 1, 0, " Reading directory: %zu entries...", seen);
            clrtoeol();
            refresh();
        }
        /* Subdirectories come from the scan, so skip them without a statx(). */
        if (de->d_type == DT_DIR) {
            continue;
        }
        if (ui->count_only && de->d_type != DT_UNKNOWN) {
            if (fl->count == fl->cap) {
                size_t new_cap = fl->cap ? fl->cap * 2 : 64;
                struct entry *items = realloc(fl->items, new_cap * sizeof(*items));
                if (!items) {
                    break;
                }
                fl->items = items;
                fl->cap = new_cap;
            }
            char *name = strdup(de->d_name);
            if (!name) {
                break;
            }
            enum entry_type type = de->d_type == DT_REG ? ENTRY_FILE
                                 : de->d_type == DT_LNK ? ENTRY_LINK : ENTRY_OTHER;
            fl->items[fl->count++] = (struct entry){name, SIZE_MAX, type, 0, 0};
            continue;
        }

        struct statx stx;
        if (statx(dfd, de->d_name, AT_SYMLINK_NOFOLLOW | ui->flags_statx,
                  STATX_TYPE | STATX_SIZE | STATX_BLOCKS, &stx) != 0) {
            fl->unreadable++;
            continue;
        }
        if (S_ISDIR(stx.stx_mode)) {
            continue;
        }

        if (fl->count == fl->cap) {
            size_t new_cap = fl->cap ? fl->cap * 2 : 64;
            struct entry *items = realloc(fl->items, new_cap * sizeof(*items));
            if (!items) {
                break;
            }
            fl->items = items;
            fl->cap = new_cap;
        }
        char *name = strdup(de->d_name);
        if (!name) {
            break;
        }
        enum entry_type type = S_ISREG(stx.stx_mode) ? ENTRY_FILE
                             : S_ISLNK(stx.stx_mode) ? ENTRY_LINK : ENTRY_OTHER;
        fl->items[fl->count++] = (struct entry){name, SIZE_MAX, type, stx.stx_size, stx.stx_blocks};
    }
    closedir(dir);
    return fl;
}

static void free_file_list(struct file_list *fl) {
    if (!fl) {
        return;
    }
    for (size_t i = 0; i < fl->count; i++) {
        free((char *)fl->items[i].name);
    }
    free(fl->items);
    free(fl);
}

/* qsort() has no context argument, so cmp_rows() reads the settings from here. */
static const struct tui *sort_ui;

static int cmp_rows(const void *a, const void *b) {
    const struct entry *x = a;
    const struct entry *y = b;
    if (sort_ui->sort == SORT_NAME) {
        return strcmp(x->name, y->name);
    }
    if (sort_ui->sort == SORT_ITEMS) {
        uint64_t ix = entry_items(sort_ui, x);
        uint64_t iy = entry_items(sort_ui, y);
        if (ix != iy) {
            return ix > iy ? -1 : 1;
        }
    }
    uint64_t bx = entry_bytes(sort_ui, x);
    uint64_t by = entry_bytes(sort_ui, y);
    if (bx != by) {
        return bx > by ? -1 : 1;
    }
    return strcmp(x->name, y->name);
}

/* Sort the rows (keeping ".." first) and keep the same entry selected. */
static void sort_rows(struct tui *ui) {
    const char *selected = ui->nrows > 0 ? ui->rows[ui->sel].name : NULL;
    size_t skip = ui->nrows > 0 && ui->rows[0].type == ENTRY_PARENT ? 1 : 0;
    sort_ui = ui;
    if (ui->nrows > skip + 1) {
        qsort(ui->rows + skip, ui->nrows - skip, sizeof(*ui->rows), cmp_rows);
    }
    for (size_t i = 0; i < ui->nrows; i++) {
        if (ui->rows[i].name == selected) {
            ui->sel = i;
            break;
        }
    }
}

/* Path of `node` relative to the scan root ("" for root node 0). */
static void node_rel_path(const struct dir_tree *t, size_t node, char *buf, size_t size) {
    if (node == 0) {
        if (size > 0) {
            buf[0] = '\0';
        }
        return;
    }
    char tmp[PATH_MAX];
    size_t pos = sizeof(tmp) - 1;
    tmp[pos] = '\0';
    for (size_t i = node; i != 0; i = t->nodes[i].parent) {
        const char *name = dir_node_name(t, i);
        size_t len = strlen(name);
        if (len > pos) {
            break;
        }
        pos -= len;
        memcpy(tmp + pos, name, len);
        if (t->nodes[i].parent != 0) {
            if (pos == 0) {
                break;
            }
            tmp[--pos] = '/';
        }
    }
    snprintf(buf, size, "%s", tmp + pos);
}

/* A path relative to the root (returns pointer inside `path`). */
static const char *top_rel_path(const struct tui *ui, const char *path) {
    const char *root = dir_node_name(ui->t, 0);
    size_t n = strlen(root);
    if (strncmp(path, root, n) == 0) {
        path += n;
        while (*path == '/') {
            path++;
        }
    }
    return path;
}

/* Relative path of a visible row `e`.  Returns false for ".." or if the path
 * would be truncated (a truncated path must never be marked or deleted). */
static bool entry_rel_path(const struct tui *ui, const struct entry *e, char *buf, size_t size) {
    if (size == 0) {
        return false;
    }
    buf[0] = '\0';
    if (e->type == ENTRY_PARENT) {
        return false;
    }
    int n;
    if (ui->view == VIEW_TOP || ui->view == VIEW_MARKED || ui->cur == 0) {
        n = snprintf(buf, size, "%s", e->name);
    } else {
        char dir_rel[PATH_MAX];
        node_rel_path(ui->t, ui->cur, dir_rel, sizeof(dir_rel));
        size_t dlen = strlen(dir_rel);
        size_t elen = strlen(e->name);
        if (dlen + 1 + elen >= size) {
            return false;
        }
        memcpy(buf, dir_rel, dlen);
        buf[dlen] = '/';
        memcpy(buf + dlen + 1, e->name, elen + 1);
        return true;
    }
    if (n < 0 || (size_t)n >= size) {
        buf[0] = '\0';
        return false;
    }
    return true;
}

/* True if `child` lies strictly inside directory `parent_dir`. */
static bool rel_is_under(const char *child, const char *parent_dir) {
    size_t plen = strlen(parent_dir);
    return plen > 0 && strncmp(child, parent_dir, plen) == 0 && child[plen] == '/';
}

/* ---- marked items for deletion ------------------------------------------- */

static size_t mark_find(const struct tui *ui, const char *rel) {
    for (size_t i = 0; i < ui->nmarks; i++) {
        if (strcmp(ui->marks[i].rel_path, rel) == 0) {
            return i;
        }
    }
    return SIZE_MAX;
}

static bool mark_covered_by_ancestor(const struct tui *ui, const char *rel) {
    for (size_t i = 0; i < ui->nmarks; i++) {
        if (ui->marks[i].type == ENTRY_DIR && rel_is_under(rel, ui->marks[i].rel_path)) {
            return true;
        }
    }
    return false;
}

static void mark_remove_at(struct tui *ui, size_t idx) {
    free(ui->marks[idx].rel_path);
    for (size_t i = idx + 1; i < ui->nmarks; i++) {
        ui->marks[i - 1] = ui->marks[i];
    }
    ui->nmarks--;
}

static void clear_all_marks(struct tui *ui) {
    for (size_t i = 0; i < ui->nmarks; i++) {
        free(ui->marks[i].rel_path);
    }
    ui->nmarks = 0;
}

static void marks_totals(const struct tui *ui, uint64_t *blocks, uint64_t *size, uint64_t *items) {
    uint64_t b = 0, s = 0, it = 0;
    for (size_t i = 0; i < ui->nmarks; i++) {
        b += ui->marks[i].blocks;
        s += ui->marks[i].size;
        it += ui->marks[i].items;
    }
    if (blocks) *blocks = b;
    if (size) *size = s;
    if (items) *items = it;
}

/* Node of the directory rel (a path relative to the root, "" for the root
 * itself), or SIZE_MAX if the scan has no such directory. */
static size_t find_dir_node(const struct tui *ui, const char *rel) {
    size_t node = 0;
    for (const char *p = rel; *p;) {
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        if (len > 0) {
            size_t found = SIZE_MAX;
            for (size_t c = 0; c < ui->ix.nchildren[node]; c++) {
                size_t child = ui->ix.order[ui->ix.first[node] + c];
                const char *name = dir_node_name(ui->t, child);
                if (strlen(name) == len && strncmp(name, p, len) == 0) {
                    found = child;
                    break;
                }
            }
            if (found == SIZE_MAX) {
                return SIZE_MAX;
            }
            node = found;
        }
        if (!slash) {
            break;
        }
        p = slash + 1;
    }
    return node;
}

/* Save current browsing position before switching into VIEW_TOP / VIEW_MARKED. */
static void save_back_position(struct tui *ui) {
    if (ui->view != VIEW_DIR) {
        return;
    }
    ui->back_node = ui->cur;
    free(ui->back_name);
    ui->back_name = (ui->nrows > 0) ? strdup(ui->rows[ui->sel].name) : NULL;
}

/* Show node's directory, selecting the row for child node select (if any). */
static void open_node(struct tui *ui, size_t node, size_t select) {
    const struct dir_index *ix = &ui->ix;
    struct file_list *fl = load_files(ui, node);
    size_t nfiles = fl ? fl->count : 0;
    struct entry *rows = malloc((1 + ix->nchildren[node] + nfiles) * sizeof(*rows));
    if (!rows) {
        return; /* stay where we are */
    }

    size_t n = 0;
    if (node != 0) {
        rows[n++] = (struct entry){"..", ui->t->nodes[node].parent, ENTRY_PARENT, 0, 0};
    }
    for (size_t c = 0; c < ix->nchildren[node]; c++) {
        size_t child = ix->order[ix->first[node] + c];
        const struct dir_node *d = &ui->t->nodes[child];
        rows[n++] = (struct entry){dir_node_name(ui->t, child), child, ENTRY_DIR, d->s.total_size,
                                   d->s.total_blocks};
    }
    for (size_t f = 0; f < nfiles; f++) {
        rows[n++] = fl->items[f];
    }

    free(ui->rows);
    ui->rows = rows;
    ui->nrows = n;
    ui->cur = node;
    ui->sel = 0;
    ui->top = 0;
    ui->view = VIEW_DIR;
    sort_rows(ui);
    /* sort_rows keeps the selection on the same entry; a fresh listing starts
     * at the top of the sorted order instead (they differ under name/item sort). */
    ui->sel = 0;
    for (size_t i = 0; i < n; i++) {
        if (rows[i].type == ENTRY_DIR && rows[i].node == select) {
            ui->sel = i;
            break;
        }
    }
}

/* Select the row named name, if there is one. */
static void select_name(struct tui *ui, const char *name) {
    for (size_t i = 0; i < ui->nrows; i++) {
        if (strcmp(ui->rows[i].name, name) == 0) {
            ui->sel = i;
            return;
        }
    }
}

/* List the scan's largest files, all of them below the root. */
static void open_top_view(struct tui *ui) {
    size_t n = ui->topf ? ui->topf->count : 0;
    struct entry *rows = malloc((n ? n : 1) * sizeof(*rows));
    if (!rows) {
        return;
    }
    save_back_position(ui);
    for (size_t i = 0; i < n; i++) {
        const struct big_file *f = &ui->topf->items[i];
        rows[i] = (struct entry){top_rel_path(ui, f->path), SIZE_MAX, ENTRY_FILE, f->size, f->blocks};
    }
    free(ui->rows);
    ui->rows = rows;
    ui->nrows = n;
    ui->cur = 0;
    ui->sel = 0;
    ui->top = 0;
    ui->view = VIEW_TOP;
    sort_rows(ui);
    ui->sel = 0;
}

/* List all entries currently marked for deletion. */
static void open_marked_view(struct tui *ui, bool keep_selection) {
    if (!ui->allow_delete) {
        return;
    }
    size_t prev_sel = ui->sel;
    size_t n = ui->nmarks;
    struct entry *rows = malloc((n ? n : 1) * sizeof(*rows));
    if (!rows) {
        return;
    }
    save_back_position(ui);
    for (size_t i = 0; i < n; i++) {
        const struct mark_entry *m = &ui->marks[i];
        rows[i] = (struct entry){m->rel_path, m->node, m->type, m->size, m->blocks};
    }
    free(ui->rows);
    ui->rows = rows;
    ui->nrows = n;
    ui->cur = 0;
    ui->sel = 0;
    ui->top = 0;
    ui->view = VIEW_MARKED;
    sort_rows(ui);
    if (keep_selection && n > 0) {
        ui->sel = prev_sel < n ? prev_sel : n - 1;
    } else {
        ui->sel = 0;
    }
}

/* Return to the directory from which VIEW_TOP or VIEW_MARKED was opened. */
static void return_to_dir_view(struct tui *ui) {
    size_t target = ui->back_node;
    while (target != 0 && ui->t->nodes[target].deleted) {
        target = ui->t->nodes[target].parent;
    }
    open_node(ui, target, SIZE_MAX);
    if (target == ui->back_node && ui->back_name) {
        select_name(ui, ui->back_name);
    }
}

/* Open the directory of a relative path (used by Enter in VIEW_TOP / VIEW_MARKED). */
static void jump_to_rel_path(struct tui *ui, const char *rel) {
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", rel);
    char *slash = strrchr(dir, '/');
    const char *base = rel;
    if (slash) {
        *slash = '\0';
        base = rel + (slash - dir) + 1;
    } else {
        dir[0] = '\0';
    }
    size_t node = find_dir_node(ui, dir);
    if (node == SIZE_MAX) {
        return;
    }
    char name[PATH_MAX];
    snprintf(name, sizeof(name), "%s", base);
    open_node(ui, node, SIZE_MAX);
    select_name(ui, name);
}

static void go_up(struct tui *ui) {
    if (ui->view != VIEW_DIR) {
        return_to_dir_view(ui);
    } else if (ui->cur != 0) {
        open_node(ui, ui->t->nodes[ui->cur].parent, ui->cur);
    }
}

/* Toggle the mark on the currently selected entry (never marks ".."). */
static void toggle_mark_selected(struct tui *ui) {
    if (!ui->allow_delete || ui->nrows == 0) {
        return;
    }
    const struct entry *e = &ui->rows[ui->sel];
    if (e->type == ENTRY_PARENT) {
        snprintf(ui->notice, sizeof(ui->notice), " Cannot mark '..' (parent directory)");
        return;
    }

    char rel[PATH_MAX];
    if (!entry_rel_path(ui, e, rel, sizeof(rel)) || rel[0] == '\0') {
        snprintf(ui->notice, sizeof(ui->notice), " Path is too long to mark safely.");
        return;
    }

    size_t existing = mark_find(ui, rel);
    if (existing != SIZE_MAX) {
        mark_remove_at(ui, existing);
        if (ui->view == VIEW_MARKED) {
            open_marked_view(ui, true);
        }
        return;
    }

    if (mark_covered_by_ancestor(ui, rel)) {
        snprintf(ui->notice, sizeof(ui->notice),
                 " Already covered by a marked parent directory (press M to review)");
        return;
    }

    /* Resolve parent directory node for post-deletion accounting. */
    size_t parent_node = ui->cur;
    if (ui->view == VIEW_TOP) {
        char dir[PATH_MAX];
        snprintf(dir, sizeof(dir), "%s", rel);
        char *slash = strrchr(dir, '/');
        if (slash) {
            *slash = '\0';
        } else {
            dir[0] = '\0';
        }
        parent_node = find_dir_node(ui, dir);
        if (parent_node == SIZE_MAX) {
            return;
        }
    }

    /* Marking a directory subsumes any already-marked descendants inside it. */
    if (e->type == ENTRY_DIR) {
        size_t out = 0;
        for (size_t i = 0; i < ui->nmarks; i++) {
            if (rel_is_under(ui->marks[i].rel_path, rel)) {
                free(ui->marks[i].rel_path);
            } else {
                ui->marks[out++] = ui->marks[i];
            }
        }
        ui->nmarks = out;
    }

    if (ui->nmarks == ui->marks_cap) {
        size_t new_cap = ui->marks_cap ? ui->marks_cap * 2 : 32;
        struct mark_entry *grown = realloc(ui->marks, new_cap * sizeof(*grown));
        if (!grown) {
            return;
        }
        ui->marks = grown;
        ui->marks_cap = new_cap;
    }

    char *copy = strdup(rel);
    if (!copy) {
        return;
    }
    uint64_t items = (e->type == ENTRY_DIR && e->node != SIZE_MAX) ? entry_items(ui, e) + 1 : 1;
    ui->marks[ui->nmarks++] = (struct mark_entry){
        .rel_path = copy,
        .node = e->node,
        .parent_node = parent_node,
        .type = e->type,
        .size = e->size,
        .blocks = e->blocks,
        .items = items,
    };

    if (ui->sel + 1 < ui->nrows) {
        ui->sel++;
    }
}

/* Draw str at (y, x) in at most width columns.  If it does not fit it is cut
 * short with '~', at the end or, with keep_tail (for paths), at the start.
 * Bytes that are not valid in the locale are shown as '?'. */
static void draw_text_ex(WINDOW *win, int y, int x, const char *str, int width, bool keep_tail) {
    wchar_t buf[PATH_MAX];
    size_t n = 0;
    int total = 0;
    mbstate_t st = {0};
    size_t left = strlen(str);
    for (const char *p = str; left > 0 && n < PATH_MAX;) {
        wchar_t wc;
        size_t len = mbrtowc(&wc, p, left, &st);
        if (len == (size_t)-1 || len == (size_t)-2 || len == 0) {
            wc = L'?';
            len = 1;
            memset(&st, 0, sizeof(st));
        }
        int w = wcwidth(wc);
        if (w < 0) {
            wc = L'?';
            w = 1;
        }
        buf[n++] = wc;
        total += w;
        p += len;
        left -= len;
    }

    wmove(win, y, x);
    if (width <= 0) {
        return;
    }
    size_t start = 0;
    int budget = width;
    if (total > width) {
        budget = width - 1;
        if (keep_tail) {
            /* Skip leading characters until the rest fits after the '~'. */
            int skipped = 0;
            while (start < n && total - skipped > budget) {
                skipped += wcwidth(buf[start++]);
            }
            waddch(win, '~');
        }
    }
    int used = 0;
    for (size_t i = start; i < n; i++) {
        int w = wcwidth(buf[i]);
        if (used + w > budget) {
            break;
        }
        waddnwstr(win, &buf[i], 1);
        used += w;
    }
    if (total > width && !keep_tail) {
        waddch(win, '~');
    }
}

static void draw_text(WINDOW *win, int y, int x, const char *str, int width) {
    draw_text_ex(win, y, x, str, width, false);
}

/* ---- color palette (dua/gdu style; disabled on NO_COLOR or mono terms) ---- */

enum color_id {
    CP_NONE = 0,
    CP_HEADER = 1,        /* title / status hints bar */
    CP_HEADER_DANGER = 2, /* Marked review / active deletion bar */
    CP_NOTICE = 3,        /* transient notice / active rescan bar */
    CP_DIR = 4,           /* directory names, sort tag, info border */
    CP_LINK = 5,          /* symlinks and '@' flag */
    CP_SIZE = 6,          /* allocated / apparent sizes */
    CP_BAR_LOW = 7,       /* usage bar < 40% */
    CP_BAR_MID = 8,       /* usage bar 40%..74% */
    CP_BAR_HIGH = 9,      /* usage bar >= 75% */
    CP_MARK = 10,         /* marked entries, '*'/'+' gutter, danger border */
    CP_WARN = 11,         /* '!' flag, Denied > 0, warnings */
};

static bool g_use_color = false;

static void init_tui_colors(void) {
    g_use_color = false;
    const char *no_color = getenv("NO_COLOR");
    if (no_color && no_color[0] != '\0') {
        return;
    }
    if (!has_colors() || start_color() == ERR) {
        return;
    }
    short bg = (use_default_colors() == OK) ? -1 : COLOR_BLACK;
    init_pair(CP_HEADER, COLOR_BLACK, COLOR_CYAN);
    init_pair(CP_HEADER_DANGER, COLOR_WHITE, COLOR_RED);
    init_pair(CP_NOTICE, COLOR_BLACK, COLOR_YELLOW);
    init_pair(CP_DIR, COLOR_CYAN, bg);
    init_pair(CP_LINK, COLOR_MAGENTA, bg);
    init_pair(CP_SIZE, COLOR_GREEN, bg);
    init_pair(CP_BAR_LOW, COLOR_GREEN, bg);
    init_pair(CP_BAR_MID, COLOR_YELLOW, bg);
    init_pair(CP_BAR_HIGH, COLOR_RED, bg);
    init_pair(CP_MARK, COLOR_RED, bg);
    init_pair(CP_WARN, COLOR_YELLOW, bg);
    g_use_color = true;
}

static attr_t cp_attr(enum color_id id) {
    return g_use_color ? COLOR_PAIR(id) : 0;
}

static short cp_id(enum color_id id) {
    return g_use_color ? (short)id : 0;
}

static attr_t bar_band_attr(enum color_id id) {
    return g_use_color ? (COLOR_PAIR(id) | A_BOLD) : A_REVERSE;
}

static enum color_id usage_bar_color(int filled) {
    if (filled >= 8) {
        return CP_BAR_HIGH;
    }
    if (filled >= 4) {
        return CP_BAR_MID;
    }
    return CP_BAR_LOW;
}

/* Draw an ASCII summary segment at (y, *cur_x), clipping cleanly at COLS. */
static void draw_seg(int y, int *cur_x, attr_t attr, const char *s) {
    if (!s || *s == '\0' || *cur_x >= COLS) {
        return;
    }
    int avail = COLS - *cur_x;
    if (attr) {
        attron(attr);
    }
    draw_text(stdscr, y, *cur_x, s, avail);
    if (attr) {
        attroff(attr);
    }
    size_t len = strlen(s);
    *cur_x += (int)len > avail ? avail : (int)len;
}

static void draw(struct tui *ui) {
    const struct dir_node *cur = &ui->t->nodes[ui->cur];
    char path[PATH_MAX], buf[320], alloc_buf[32], size_buf[32], items_buf[32], denied_buf[32];
    char mark_info[96] = "";
    erase();

    uint64_t m_blocks = 0, m_size = 0, m_items = 0;
    marks_totals(ui, &m_blocks, &m_size, &m_items);
    if (ui->nmarks > 0) {
        if (ui->count_only) {
            char mi[32];
            format_commas(m_items, mi, sizeof(mi));
            snprintf(mark_info, sizeof(mark_info), "  [marked: %zu (%s items)]", ui->nmarks, mi);
        } else {
            char ms[32];
            format_size(ui->apparent ? m_size : m_blocks * 512, ms, sizeof(ms));
            snprintf(mark_info, sizeof(mark_info), "  [marked: %zu (%s)]", ui->nmarks, ms);
        }
    }

    /* Title bar: the directory or view being shown. */
    dir_tree_path(ui->t, ui->cur, path, sizeof(path));
    attr_t title_attr = bar_band_attr(ui->view == VIEW_MARKED ? CP_HEADER_DANGER : CP_HEADER);
    attron(title_attr);
    mvhline(0, 0, ' ', COLS);
    mvprintw(0, 1, "fue %s  ", FUE_VERSION);
    if (ui->view == VIEW_TOP) {
        printw("Largest files under ");
    } else if (ui->view == VIEW_MARKED) {
        printw("Marked for deletion under ");
    }
    draw_text_ex(stdscr, 0, getcurx(stdscr), path, COLS - getcurx(stdscr) - 1, true);
    attroff(title_attr);

    /* Totals for this directory (or marked set). */
    uint64_t cur_entries = cur->s.reg_count + cur->s.dir_count + cur->s.sym_count + cur->s.other_count;
    format_size(cur->s.total_blocks * 512, alloc_buf, sizeof(alloc_buf));
    format_size(cur->s.total_size, size_buf, sizeof(size_buf));
    format_commas(cur_entries > 0 ? cur_entries - 1 : 0, items_buf, sizeof(items_buf));
    format_commas(cur->s.perm_denied_count, denied_buf, sizeof(denied_buf));
    static const char *sort_names[] = {"size", "name", "items"};
    char sort_tag[32];
    snprintf(sort_tag, sizeof(sort_tag), "  [sort: %s]", sort_names[ui->sort]);

    int sx = 0;
    if (!ui->count_only) {
        draw_seg(1, &sx, 0, " Allocated ");
        draw_seg(1, &sx, cp_attr(CP_SIZE) | (ui->apparent ? 0 : A_BOLD), alloc_buf);
        draw_seg(1, &sx, 0, "  Apparent ");
        draw_seg(1, &sx, cp_attr(CP_SIZE) | (ui->apparent ? A_BOLD : 0), size_buf);
        draw_seg(1, &sx, 0, "  Items ");
    } else {
        draw_seg(1, &sx, 0, " Items ");
    }
    draw_seg(1, &sx, A_BOLD, items_buf);
    draw_seg(1, &sx, 0, "  Denied ");
    draw_seg(1, &sx, cur->s.perm_denied_count > 0 ? (cp_attr(CP_WARN) | A_BOLD) : 0, denied_buf);
    draw_seg(1, &sx, cp_attr(CP_DIR), sort_tag);
    if (mark_info[0] != '\0') {
        draw_seg(1, &sx, cp_attr(CP_MARK) | A_BOLD, mark_info);
    }
    if (ui->count_only) {
        draw_seg(1, &sx, cp_attr(CP_WARN), "  (--count-only: no sizes)");
    } else if (ui->view == VIEW_TOP) {
        draw_seg(1, &sx, A_DIM, "  [largest files; share is of the whole tree]");
    } else if (ui->view == VIEW_MARKED) {
        draw_seg(1, &sx, cp_attr(CP_WARN), "  [review before deleting; D/Ctrl-R confirms]");
    }

    /* Column headings; the metric that bars and shares are based on is bold. */
    mvprintw(2, 0, " ");
    if (!ui->count_only) {
        attron(A_UNDERLINE | (ui->apparent ? 0 : A_BOLD));
        printw("%11s", "Allocated");
        attroff(A_UNDERLINE | A_BOLD);
        printw(" ");
        attron(A_UNDERLINE | (ui->apparent ? A_BOLD : 0));
        printw("%11s", "Apparent");
        attroff(A_UNDERLINE | A_BOLD);
        printw(" ");
    }
    attron(A_UNDERLINE);
    printw("%6s", "Share");
    attroff(A_UNDERLINE);
    printw(" %-*s ", BAR_WIDTH + 2, "");
    attron(A_UNDERLINE | (ui->count_only ? A_BOLD : 0));
    printw("%9s", "Items");
    attroff(A_UNDERLINE | A_BOLD);
    printw("  ");
    attron(A_UNDERLINE);
    printw("Name");
    attroff(A_UNDERLINE);

    int list_top = 3;
    int view = LINES - list_top - 1;
    if (view < 1) {
        view = 1;
    }
    if (ui->sel < ui->top) {
        ui->top = ui->sel;
    } else if (ui->sel >= ui->top + (size_t)view) {
        ui->top = ui->sel - (size_t)view + 1;
    }

    uint64_t largest = 0;
    for (size_t i = 0; i < ui->nrows; i++) {
        if (ui->rows[i].type != ENTRY_PARENT && entry_bytes(ui, &ui->rows[i]) > largest) {
            largest = entry_bytes(ui, &ui->rows[i]);
        }
    }
    uint64_t total = ui->count_only
        ? (cur_entries > 0 ? cur_entries - 1 : 0)
        : ui->apparent ? cur->s.total_size : cur->s.total_blocks * 512;

    if (ui->nrows == 0) {
        const char *empty_msg =
            ui->view == VIEW_TOP
                ? "(no largest-files list: the scan kept none; see fue --top)"
                : ui->view == VIEW_MARKED
                      ? "(no items marked for deletion; press Space or d while browsing to mark)"
                      : "(empty directory)";
        attron(A_DIM);
        mvprintw(list_top, 1, "%s", empty_msg);
        attroff(A_DIM);
    }
    for (int r = 0; r < view && ui->top + (size_t)r < ui->nrows; r++) {
        size_t i = ui->top + (size_t)r;
        const struct entry *e = &ui->rows[i];
        int y = list_top + r;

        char mark_ch = ' ';
        if (e->type != ENTRY_PARENT && ui->nmarks > 0) {
            if (ui->view == VIEW_MARKED) {
                mark_ch = '*';
            } else {
                char rel[PATH_MAX];
                if (entry_rel_path(ui, e, rel, sizeof(rel))) {
                    if (mark_find(ui, rel) != SIZE_MAX) {
                        mark_ch = '*';
                    } else if (mark_covered_by_ancestor(ui, rel)) {
                        mark_ch = '+';
                    }
                }
            }
        }
        bool is_marked = (mark_ch == '*' || mark_ch == '+');
        if (is_marked) {
            attron(cp_attr(CP_MARK) | A_BOLD);
        }
        mvaddch(y, 0, mark_ch);
        if (is_marked) {
            attroff(cp_attr(CP_MARK) | A_BOLD);
        }

        if (e->type == ENTRY_PARENT) {
            if (ui->count_only) {
                mvprintw(y, 1, "%6s %-*s %9s  ", "", BAR_WIDTH + 2, "", "");
            } else {
                mvprintw(y, 1, "%11s %11s %6s %-*s %9s  ", "", "", "", BAR_WIDTH + 2, "", "");
            }
        } else {
            uint64_t bytes = entry_bytes(ui, e);
            char share[16], bar_fill[BAR_WIDTH + 1], bar_pad[BAR_WIDTH + 1];
            format_size(e->blocks * 512, alloc_buf, sizeof(alloc_buf));
            format_size(e->size, size_buf, sizeof(size_buf));
            snprintf(share, sizeof(share), "%5.1f%%", total ? 100.0 * (double)bytes / (double)total : 0.0);
            int filled = largest ? (int)((double)bytes / (double)largest * BAR_WIDTH + 0.5) : 0;
            if (filled > BAR_WIDTH) {
                filled = BAR_WIDTH;
            }
            memset(bar_fill, '#', (size_t)filled);
            bar_fill[filled] = '\0';
            memset(bar_pad, ' ', (size_t)(BAR_WIDTH - filled));
            bar_pad[BAR_WIDTH - filled] = '\0';
            if (e->type == ENTRY_DIR) {
                format_commas(entry_items(ui, e), items_buf, sizeof(items_buf));
            } else {
                items_buf[0] = '\0';
            }
            char flag = entry_denied(ui, e) > 0 ? '!' : e->type == ENTRY_LINK ? '@' : ' ';
            enum color_id bcol = usage_bar_color(filled);

            move(y, 1);
            if (!ui->count_only) {
                attr_t a_attr = cp_attr(CP_SIZE) | (ui->apparent ? 0 : A_BOLD);
                attr_t s_attr = cp_attr(CP_SIZE) | (ui->apparent ? A_BOLD : 0);
                attron(a_attr);
                printw("%11s", alloc_buf);
                attroff(a_attr);
                addch(' ');
                attron(s_attr);
                printw("%11s", size_buf);
                attroff(s_attr);
                addch(' ');
            }
            attr_t share_attr = filled > 0 ? cp_attr(bcol) : A_DIM;
            attron(share_attr);
            printw("%6s", share);
            attroff(share_attr);
            addch(' ');
            attron(A_DIM);
            addch('[');
            attroff(A_DIM);
            if (filled > 0) {
                attron(cp_attr(bcol) | (bcol == CP_BAR_HIGH ? A_BOLD : 0));
                addstr(bar_fill);
                attroff(cp_attr(bcol) | (bcol == CP_BAR_HIGH ? A_BOLD : 0));
            }
            if (filled < BAR_WIDTH) {
                addstr(bar_pad);
            }
            attron(A_DIM);
            addch(']');
            attroff(A_DIM);
            addch(' ');
            if (ui->count_only && e->type == ENTRY_DIR) {
                attron(A_BOLD);
                printw("%9s", items_buf);
                attroff(A_BOLD);
            } else {
                printw("%9s", items_buf);
            }
            addch(' ');
            if (flag == '!') {
                attron(cp_attr(CP_WARN) | A_BOLD);
                addch(flag);
                attroff(cp_attr(CP_WARN) | A_BOLD);
            } else if (flag == '@') {
                attron(cp_attr(CP_LINK) | A_BOLD);
                addch(flag);
                attroff(cp_attr(CP_LINK) | A_BOLD);
            } else {
                addch(flag);
            }
        }

        int name_x = getcurx(stdscr);
        bool is_dir = e->type == ENTRY_DIR || e->type == ENTRY_PARENT;
        attr_t name_attr = 0;
        if (is_marked) {
            name_attr = cp_attr(CP_MARK) | (is_dir ? A_BOLD : 0);
        } else if (is_dir) {
            name_attr = cp_attr(CP_DIR) | A_BOLD;
        } else if (e->type == ENTRY_LINK) {
            name_attr = cp_attr(CP_LINK);
        }
        if (name_attr) {
            attron(name_attr);
        }
        snprintf(path, sizeof(path), "%s%s", e->name, e->type == ENTRY_DIR ? "/" : "");
        draw_text(stdscr, y, name_x, path, COLS - name_x - 1);
        if (name_attr) {
            attroff(name_attr);
        }
        if (i == ui->sel) {
            short sel_pair = is_marked ? cp_id(CP_MARK)
                                       : is_dir ? cp_id(CP_DIR)
                                                : e->type == ENTRY_LINK ? cp_id(CP_LINK) : 0;
            mvchgat(y, 0, -1, A_REVERSE | ((is_dir || is_marked) ? A_BOLD : 0), sel_pair, NULL);
        }
    }

    /* Status line: transient notice, directory error, or key hints. */
    const struct file_list *fl = ui->view == VIEW_DIR ? ui->files[ui->cur] : NULL;
    enum color_id status_col = CP_HEADER;
    if (ui->notice[0] != '\0') {
        snprintf(buf, sizeof(buf), "%s", ui->notice);
        status_col = CP_NOTICE;
    } else if (ui->view == VIEW_MARKED) {
        snprintf(buf, sizeof(buf),
                 " D/Ctrl-R delete marked  Space unmark  C clear  Enter go to folder  "
                 "M/Left back  ? help  q quit");
        status_col = CP_HEADER_DANGER;
    } else if (ui->view == VIEW_TOP) {
        if (ui->allow_delete) {
            snprintf(buf, sizeof(buf),
                     " Enter go to folder  Space mark  M marked (%zu)  Left/L back  "
                     "a size  s/n sort  ? help  q quit",
                     ui->nmarks);
        } else {
            snprintf(buf, sizeof(buf),
                     " Enter go to file's directory  Left/L back  a toggle size  "
                     "s/n sort  i info  ? help  q quit");
        }
    } else if (fl && fl->error) {
        snprintf(buf, sizeof(buf), " Could not list the files here: %s", strerror(fl->error));
        status_col = CP_NOTICE;
    } else if (fl && fl->unreadable) {
        snprintf(buf, sizeof(buf), " %" PRIu64 " entries here could not be read", fl->unreadable);
        status_col = CP_NOTICE;
    } else if (ui->allow_delete && ui->nmarks > 0) {
        snprintf(buf, sizeof(buf),
                 " Enter open  Left back  Space mark  M review marked (%zu)  "
                 "s/n/c sort  ? help  q quit",
                 ui->nmarks);
    } else if (ui->allow_delete) {
        snprintf(buf, sizeof(buf),
                 ui->count_only
                     ? " Enter open  Left back  r rescan  Space mark  M marked  n/c sort  ? help  q quit"
                     : " Enter open  Left back  r rescan  Space mark  M marked  a size  s/n/c sort  "
                       "? help  q quit");
    } else {
        snprintf(buf, sizeof(buf),
                 ui->count_only
                     ? " Enter open  Left back  r rescan  n/c sort  i info  ? help  q quit"
                     : " Enter open  Left back  r rescan  a size  s/n/c sort  "
                       "L largest  i info  ? help  q quit");
    }
    attr_t status_attr = bar_band_attr(status_col);
    attron(status_attr);
    mvhline(LINES - 1, 0, ' ', COLS);
    draw_text(stdscr, LINES - 1, 0, buf, COLS);
    attroff(status_attr);
    refresh();
}

/* Show lines in a box in the middle of the screen until a key is pressed.
 * Line tail_line (or -1 for none) keeps its end when it is too long. */
static void popup(const char *title, const char **lines, int nlines, int tail_line, bool danger) {
    int width = (int)strlen(title) + 6;
    for (int i = 0; i < nlines; i++) {
        int len = (int)strlen(lines[i]);
        width = len > width ? len : width;
    }
    width += 4;
    if (width > COLS - 2) {
        width = COLS - 2;
    }
    int height = nlines + 4;
    if (height > LINES) {
        height = LINES;
    }
    if (width < 10 || height < 5) {
        return;
    }

    WINDOW *win = newwin(height, width, (LINES - height) / 2, (COLS - width) / 2);
    if (!win) {
        return;
    }
    attr_t border_attr = cp_attr(danger ? CP_MARK : CP_DIR) | (danger ? A_BOLD : 0);
    if (border_attr) {
        wattron(win, border_attr);
    }
    box(win, 0, 0);
    wattron(win, A_BOLD);
    mvwprintw(win, 0, 2, " %s ", title);
    wattroff(win, A_BOLD);
    if (border_attr) {
        wattroff(win, border_attr);
    }
    for (int i = 0; i < nlines && i < height - 4; i++) {
        draw_text_ex(win, i + 2, 2, lines[i], width - 4, i == tail_line);
    }
    wattron(win, A_DIM);
    mvwprintw(win, height - 1, width - 22 > 2 ? width - 22 : 2, " press any key ");
    wattroff(win, A_DIM);
    wrefresh(win);
    wgetch(win);
    delwin(win);
    touchwin(stdscr);
}

/* Modal dialog that requires typing exact 'yes' + Enter to proceed.
 * Esc, empty Enter, or any other input cancels safely and returns false.
 * Lines starting at tail_from (or -1 for none) keep their trailing characters
 * if truncated. */
static bool confirm_typed_yes(const char *title, const char **lines, int nlines,
                              int bold_lines, int tail_from, const char *prompt_prefix,
                              bool danger) {
    int width = (int)strlen(title) + 6;
    int plen = (int)strlen(prompt_prefix) + 12;
    if (plen > width) width = plen;
    for (int i = 0; i < nlines; i++) {
        int len = (int)strlen(lines[i]);
        if (len > width) width = len;
    }
    width += 4;
    if (width > COLS - 2) {
        width = COLS - 2;
    }
    int height = nlines + 6; /* borders + top pad + blank + prompt + bottom pad */
    if (height > LINES) {
        height = LINES;
    }
    if (width < 24 || height < 8) {
        return false; /* terminal too small to display confirmation safely */
    }

    WINDOW *win = newwin(height, width, (LINES - height) / 2, (COLS - width) / 2);
    if (!win) {
        return false;
    }
    keypad(win, TRUE);

    char input[16] = "";
    size_t ilen = 0;
    bool confirmed = false;
    curs_set(1);

    attr_t border_attr = cp_attr(danger ? CP_MARK : CP_WARN) | A_BOLD;
    for (;;) {
        werase(win);
        wattron(win, border_attr);
        box(win, 0, 0);
        mvwprintw(win, 0, 2, " %s ", title);
        wattroff(win, border_attr);
        int y = 2;
        for (int i = 0; i < nlines && y < height - 3; i++) {
            attr_t lattr = 0;
            if (i < bold_lines) {
                lattr = A_BOLD | (danger ? cp_attr(i == 0 ? CP_MARK : CP_WARN) : cp_attr(CP_WARN));
            }
            if (lattr) {
                wattron(win, lattr);
            }
            bool keep_tail = (tail_from >= 0 && i >= tail_from);
            draw_text_ex(win, y++, 2, lines[i], width - 4, keep_tail);
            if (lattr) {
                wattroff(win, lattr);
            }
        }
        int prompt_y = height - 2;
        char prompt_full[160];
        snprintf(prompt_full, sizeof(prompt_full), "%s%s", prompt_prefix, input);
        wattron(win, A_BOLD);
        draw_text(win, prompt_y, 2, prompt_full, width - 4);
        wattroff(win, A_BOLD);
        wrefresh(win);

        int ch = wgetch(win);
        if (ch == 27 /* Esc */ || ch == ERR) {
            confirmed = false;
            break;
        }
        if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
            confirmed = (strcmp(input, "yes") == 0);
            break;
        }
        if (ch == KEY_BACKSPACE || ch == 127 || ch == 8) {
            if (ilen > 0) {
                input[--ilen] = '\0';
            }
        } else if (ch >= 32 && ch < 127 && ilen + 1 < sizeof(input)) {
            input[ilen++] = (char)ch;
            input[ilen] = '\0';
        }
    }

    curs_set(0);
    delwin(win);
    touchwin(stdscr);
    return confirmed;
}

static bool confirm_enable_delete(void) {
    static const char *lines[] = {
        "Enable deletion mode in this TUI session?",
        "Nothing is deleted immediately.",
        "",
        "After unlocking, you must still mark items (Space/d),",
        "review them (M/Tab), and type 'yes' to permanently delete.",
    };
    return confirm_typed_yes("ENABLE DELETION MODE", lines,
                             (int)(sizeof(lines) / sizeof(lines[0])), 1, -1,
                             "Type 'yes' and press Enter to unlock (Esc to cancel): ", false);
}

/* Modal confirmation dialog that requires typing 'yes' + Enter to proceed.
 * Esc, empty Enter, or any other input cancels safely and returns false. */
static bool confirm_delete(const struct tui *ui) {
    if (!ui->allow_delete || ui->nmarks == 0) {
        return false;
    }

    uint64_t m_blocks = 0, m_size = 0, m_items = 0;
    marks_totals(ui, &m_blocks, &m_size, &m_items);

    char header_line[160];
    if (ui->count_only) {
        char items_buf[32];
        format_commas(m_items, items_buf, sizeof(items_buf));
        snprintf(header_line, sizeof(header_line),
                 "Permanently delete %zu marked item(s) (%s entries)?", ui->nmarks, items_buf);
    } else {
        char size_buf[32];
        format_size(ui->apparent ? m_size : m_blocks * 512, size_buf, sizeof(size_buf));
        snprintf(header_line, sizeof(header_line),
                 "Permanently delete %zu marked item(s) freeing %s?", ui->nmarks, size_buf);
    }
    const char *warn_line = "THIS CANNOT BE UNDONE. Symlinks are unlinked, not followed.";

    size_t max_preview = 6;
    if (LINES < 16) {
        max_preview = 2;
    }
    size_t show_n = ui->nmarks < max_preview ? ui->nmarks : max_preview;
    bool has_more = ui->nmarks > show_n;

    char previews[6][PATH_MAX + 8];
    char more_line[64] = "";
    const char *lines[12];
    int n = 0;
    lines[n++] = header_line;
    lines[n++] = warn_line;
    lines[n++] = "";
    int tail_from = n;
    for (size_t i = 0; i < show_n; i++) {
        snprintf(previews[i], sizeof(previews[i]), "  %s%s", ui->marks[i].rel_path,
                 ui->marks[i].type == ENTRY_DIR ? "/" : "");
        lines[n++] = previews[i];
    }
    if (has_more) {
        snprintf(more_line, sizeof(more_line), "  ... and %zu more", ui->nmarks - show_n);
        lines[n++] = more_line;
    }

    return confirm_typed_yes("CONFIRM PERMANENT DELETION", lines, n, 2, tail_from,
                             "Type 'yes' and press Enter to delete (Esc to cancel): ", true);
}

/* Mark `node` and all of its descendants deleted in ui->t, freeing their cached
 * file_lists so they can never be shown or referenced again. */
static void mark_subtree_deleted(struct tui *ui, size_t root_deleted) {
    ui->t->nodes[root_deleted].deleted = true;
    free_file_list(ui->files[root_deleted]);
    ui->files[root_deleted] = NULL;

    /* Nodes are appended after their parents, so a single forward scan marks
     * every descendant of root_deleted. */
    for (size_t i = root_deleted + 1; i < ui->t->count; i++) {
        if (!ui->t->nodes[i].deleted && ui->t->nodes[ui->t->nodes[i].parent].deleted) {
            ui->t->nodes[i].deleted = true;
            free_file_list(ui->files[i]);
            ui->files[i] = NULL;
        }
    }
}

/* Subtract `delta` from `start_node` and all of its ancestors up to root 0. */
static void subtract_from_ancestors(struct dir_tree *t, size_t start_node,
                                    const struct stats *delta) {
    size_t cur = start_node;
    for (;;) {
        stats_sub(&t->nodes[cur].s, delta);
        if (cur == 0) {
            break;
        }
        cur = t->nodes[cur].parent;
    }
}

/* Remove deleted file or directory subtree entries from ui->topf. */
static void prune_top_files(struct tui *ui, const char *rel, bool is_dir) {
    if (!ui->topf || ui->topf->count == 0) {
        return;
    }
    size_t out = 0;
    for (size_t i = 0; i < ui->topf->count; i++) {
        const char *frel = top_rel_path(ui, ui->topf->items[i].path);
        bool match = strcmp(frel, rel) == 0 || (is_dir && rel_is_under(frel, rel));
        if (match) {
            free(ui->topf->items[i].path);
        } else {
            ui->topf->items[out++] = ui->topf->items[i];
        }
    }
    ui->topf->count = out;
}

/* Remove marks equal to or inside directory `rel` (or all marks if rel is "").
 * Returns the number of marks removed. */
static size_t prune_marks_under(struct tui *ui, const char *rel) {
    if (ui->nmarks == 0) {
        return 0;
    }
    if (rel[0] == '\0') {
        size_t removed = ui->nmarks;
        clear_all_marks(ui);
        return removed;
    }
    size_t out = 0;
    size_t removed = 0;
    for (size_t i = 0; i < ui->nmarks; i++) {
        const char *mrel = ui->marks[i].rel_path;
        if (strcmp(mrel, rel) == 0 || rel_is_under(mrel, rel)) {
            free(ui->marks[i].rel_path);
            removed++;
        } else {
            ui->marks[out++] = ui->marks[i];
        }
    }
    ui->nmarks = out;
    return removed;
}

struct rescan_progress_ui {
    const char *label;
};

static void draw_rescan_progress(uint64_t processed, void *user_data) {
    const struct rescan_progress_ui *p = user_data;
    char prefix[128];
    if (processed > 0) {
        char num[32];
        format_commas(processed, num, sizeof(num));
        snprintf(prefix, sizeof(prefix), " Rescanning [%s entries]: ", num);
    } else {
        snprintf(prefix, sizeof(prefix), " Rescanning: ");
    }

    int max_w = COLS > 1 ? COLS - 1 : 0;
    int plen = (int)strlen(prefix);
    attr_t bar_attr = bar_band_attr(CP_NOTICE);
    attron(bar_attr);
    mvhline(LINES - 1, 0, ' ', COLS);
    move(LINES - 1, 0);
    if (plen >= max_w) {
        addnstr(prefix, max_w);
    } else {
        addstr(prefix);
        int avail = max_w - plen;
        size_t llen = strlen(p->label);
        if ((int)llen <= avail) {
            addstr(p->label);
        } else if (avail > 3) {
            addstr("...");
            addstr(p->label + llen - (size_t)(avail - 3));
        } else if (avail > 0) {
            addnstr(p->label, avail);
        }
    }
    attroff(bar_attr);
    refresh();
}

/* Re-scan `target_node`'s subtree in parallel using ui->nthreads, splice the
 * updated nodes into ui->t, propagate deltas to ancestors, refresh top_files
 * and marks, rebuild the directory index, and redraw the current view. */
static void rescan_node(struct tui *ui, size_t target_node) {
    if (target_node >= ui->t->count || ui->t->nodes[target_node].deleted) {
        return;
    }

    char full_path[PATH_MAX];
    dir_tree_path(ui->t, target_node, full_path, sizeof(full_path));
    char rel_path[PATH_MAX];
    node_rel_path(ui->t, target_node, rel_path, sizeof(rel_path));
    const char *label = target_node == 0 ? full_path : rel_path;

    struct rescan_progress_ui prog = {.label = label};
    draw_rescan_progress(0, &prog);

    struct dir_tree sub = {0};
    struct top_files sub_top = {0};
    int scan_err = 0;
    size_t top_cap = (ui->topf && !ui->count_only) ? ui->topf->cap : 0;
    bool ok = rescan_directory_parallel(full_path, ui->flags_statx, ui->nthreads, ui->count_only,
                                        top_cap, draw_rescan_progress, &prog, &sub, &sub_top,
                                        &scan_err);

    if (!ok) {
        dir_tree_free(&sub);
        top_files_free(&sub_top);
        if (target_node != 0 && (scan_err == ENOENT || scan_err == ENOTDIR)) {
            struct stats old_s = ui->t->nodes[target_node].s;
            size_t parent = ui->t->nodes[target_node].parent;
            subtract_from_ancestors(ui->t, parent, &old_s);
            mark_subtree_deleted(ui, target_node);
            prune_top_files(ui, rel_path, true);
            size_t cleared = prune_marks_under(ui, rel_path);
            if (parent < ui->t->count) {
                free_file_list(ui->files[parent]);
                ui->files[parent] = NULL;
            }
            while (ui->cur != 0 && ui->t->nodes[ui->cur].deleted) {
                ui->cur = ui->t->nodes[ui->cur].parent;
            }
            if (ui->back_node != 0 && ui->t->nodes[ui->back_node].deleted) {
                while (ui->back_node != 0 && ui->t->nodes[ui->back_node].deleted) {
                    ui->back_node = ui->t->nodes[ui->back_node].parent;
                }
                free(ui->back_name);
                ui->back_name = NULL;
            }
            dir_index_free(&ui->ix);
            dir_index_build(ui->t, &ui->ix);
            ui->modified = true;
            open_node(ui, ui->cur, SIZE_MAX);
            if (cleared > 0) {
                snprintf(ui->notice, sizeof(ui->notice),
                         " Rescan: %.120s/ no longer exists (removed; cleared %zu mark(s)).", label,
                         cleared);
            } else {
                snprintf(ui->notice, sizeof(ui->notice),
                         " Rescan: %.120s/ no longer exists (removed from view).", label);
            }
        } else {
            snprintf(ui->notice, sizeof(ui->notice), " Rescan failed for %.120s: %s", label,
                     strerror(scan_err ? scan_err : EIO));
        }
        return;
    }

    size_t old_count = ui->t->count;
    size_t added_nodes = sub.count > 1 ? sub.count - 1 : 0;
    if (added_nodes > 0) {
        struct file_list **grown =
            realloc(ui->files, (old_count + added_nodes) * sizeof(*ui->files));
        if (!grown) {
            dir_tree_free(&sub);
            top_files_free(&sub_top);
            snprintf(ui->notice, sizeof(ui->notice), " Rescan failed: out of memory.");
            return;
        }
        memset(grown + old_count, 0, added_nodes * sizeof(*grown));
        ui->files = grown;
    }

    /* Mark all previous descendants of target_node deleted (keeping target_node
     * itself at its existing index), and drop cached file listings. */
    free_file_list(ui->files[target_node]);
    ui->files[target_node] = NULL;
    for (size_t i = target_node + 1; i < old_count; i++) {
        if (!ui->t->nodes[i].deleted) {
            size_t p = ui->t->nodes[i].parent;
            if (p == target_node || ui->t->nodes[p].deleted) {
                ui->t->nodes[i].deleted = true;
                free_file_list(ui->files[i]);
                ui->files[i] = NULL;
            }
        }
    }

    /* Append newly discovered descendants at [old_count ..], preserving the
     * parent < index invariant. */
    int base_depth = ui->t->nodes[target_node].depth;
    bool splice_oom = false;
    for (size_t k = 1; k < sub.count; k++) {
        size_t sp = sub.nodes[k].parent;
        size_t mapped_parent = sp == 0 ? target_node : old_count + (sp - 1);
        size_t idx = dir_tree_add(ui->t, dir_node_name(&sub, k), mapped_parent,
                                  base_depth + sub.nodes[k].depth, &sub.nodes[k].s);
        if (idx == SIZE_MAX) {
            splice_oom = true;
            ui->dirty_cache = true;
            break;
        }
    }

    struct stats old_s = ui->t->nodes[target_node].s;
    struct stats new_s = sub.nodes[0].s;
    ui->t->nodes[target_node].s = new_s;
    if (target_node != 0) {
        size_t anc = ui->t->nodes[target_node].parent;
        for (;;) {
            stats_sub(&ui->t->nodes[anc].s, &old_s);
            stats_add_tui(&ui->t->nodes[anc].s, &new_s);
            if (anc == 0) {
                break;
            }
            anc = ui->t->nodes[anc].parent;
        }
    }

    if (ui->topf && !ui->count_only && ui->topf->cap > 0) {
        if (target_node == 0) {
            size_t cap = ui->topf->cap;
            top_files_free(ui->topf);
            ui->topf->cap = cap;
        } else {
            prune_top_files(ui, rel_path, true);
        }
        top_files_merge_sorted(ui->topf, &sub_top);
    }

    size_t cleared_marks = prune_marks_under(ui, rel_path);

    dir_tree_free(&sub);
    top_files_free(&sub_top);

    if (ui->back_node != 0 && ui->t->nodes[ui->back_node].deleted) {
        while (ui->back_node != 0 && ui->t->nodes[ui->back_node].deleted) {
            ui->back_node = ui->t->nodes[ui->back_node].parent;
        }
        free(ui->back_name);
        ui->back_name = NULL;
    }

    dir_index_free(&ui->ix);
    dir_index_build(ui->t, &ui->ix);
    ui->modified = true;
    open_node(ui, ui->cur, target_node != ui->cur ? target_node : SIZE_MAX);

    uint64_t items = new_s.reg_count + new_s.dir_count + new_s.sym_count + new_s.other_count;
    char items_buf[32];
    format_commas(items > 0 ? items - 1 : 0, items_buf, sizeof(items_buf));
    const char *disp = target_node == 0 ? "." : dir_node_name(ui->t, target_node);

    if (splice_oom) {
        snprintf(ui->notice, sizeof(ui->notice),
                 " Rescanned %.120s/ (partial: out of memory).", disp);
    } else if (ui->count_only) {
        if (cleared_marks > 0) {
            snprintf(ui->notice, sizeof(ui->notice),
                     " Rescanned %.120s/ (%s items; cleared %zu mark(s))", disp, items_buf,
                     cleared_marks);
        } else {
            snprintf(ui->notice, sizeof(ui->notice), " Rescanned %.120s/ (%s items)", disp,
                     items_buf);
        }
    } else {
        char sz_buf[32];
        format_size(ui->apparent ? new_s.total_size : new_s.total_blocks * 512, sz_buf,
                    sizeof(sz_buf));
        if (cleared_marks > 0) {
            snprintf(ui->notice, sizeof(ui->notice),
                     " Rescanned %.120s/ (%s, %s items; cleared %zu mark(s))", disp, sz_buf,
                     items_buf, cleared_marks);
        } else {
            snprintf(ui->notice, sizeof(ui->notice), " Rescanned %.120s/ (%s, %s items)", disp,
                     sz_buf, items_buf);
        }
    }
}

struct delete_progress_ui {
    size_t idx;              /* 1-based index of the current marked target */
    size_t nmarks;           /* total number of marked targets */
    const char *rel_path;    /* relative path of the current marked target */
    uint64_t base_removed;   /* entries already removed in previous marked targets */
    uint64_t base_failed;    /* entries already failed in previous marked targets */
    uint64_t expected_items; /* total scanned items across all marked targets */
};

static void draw_delete_progress(uint64_t cur_removed, uint64_t cur_failed, void *user_data) {
    const struct delete_progress_ui *p = user_data;
    uint64_t removed = p->base_removed + cur_removed;
    uint64_t failed = p->base_failed + cur_failed;

    char rem_buf[32];
    format_commas(removed, rem_buf, sizeof(rem_buf));

    char prefix[192];
    if (failed > 0) {
        char fail_buf[32];
        format_commas(failed, fail_buf, sizeof(fail_buf));
        if (p->expected_items > 0 && removed <= p->expected_items) {
            char exp_buf[32];
            format_commas(p->expected_items, exp_buf, sizeof(exp_buf));
            snprintf(prefix, sizeof(prefix), " Deleting (%zu/%zu) [%s / %s removed, %s failed]: ",
                     p->idx, p->nmarks, rem_buf, exp_buf, fail_buf);
        } else {
            snprintf(prefix, sizeof(prefix), " Deleting (%zu/%zu) [%s removed, %s failed]: ",
                     p->idx, p->nmarks, rem_buf, fail_buf);
        }
    } else if (p->expected_items > 0 && removed <= p->expected_items) {
        char exp_buf[32];
        format_commas(p->expected_items, exp_buf, sizeof(exp_buf));
        snprintf(prefix, sizeof(prefix), " Deleting (%zu/%zu) [%s / %s removed]: ",
                 p->idx, p->nmarks, rem_buf, exp_buf);
    } else {
        snprintf(prefix, sizeof(prefix), " Deleting (%zu/%zu) [%s removed]: ",
                 p->idx, p->nmarks, rem_buf);
    }

    int max_w = COLS > 1 ? COLS - 1 : 0;
    int plen = (int)strlen(prefix);
    attr_t bar_attr = bar_band_attr(CP_HEADER_DANGER);
    attron(bar_attr);
    mvhline(LINES - 1, 0, ' ', COLS);
    move(LINES - 1, 0);
    if (plen >= max_w) {
        addnstr(prefix, max_w);
    } else {
        addstr(prefix);
        int avail = max_w - plen;
        size_t rlen = strlen(p->rel_path);
        if ((int)rlen <= avail) {
            addstr(p->rel_path);
        } else if (avail > 3) {
            addstr("...");
            addstr(p->rel_path + rlen - (size_t)(avail - 3));
        } else if (avail > 0) {
            addnstr(p->rel_path, avail);
        }
    }
    attroff(bar_attr);
    refresh();
}

/* Delete every currently marked entry after explicit user confirmation. */
static void execute_marked_deletions(struct tui *ui) {
    if (!ui->allow_delete || ui->view != VIEW_MARKED || ui->nmarks == 0) {
        return;
    }
    if (!confirm_delete(ui)) {
        snprintf(ui->notice, sizeof(ui->notice), " Deletion cancelled — nothing was removed.");
        return;
    }

    uint64_t expected_items = 0;
    marks_totals(ui, NULL, NULL, &expected_items);

    const char *root_path = dir_node_name(ui->t, 0);
    size_t deleted_marks = 0;
    uint64_t total_removed_entries = 0;
    uint64_t total_failed_entries = 0;
    uint64_t freed_blocks = 0;
    uint64_t freed_size = 0;
    int first_errno = 0;

    size_t kept = 0;
    for (size_t i = 0; i < ui->nmarks; i++) {
        struct mark_entry m = ui->marks[i];

        struct delete_progress_ui prog = {
            .idx = i + 1,
            .nmarks = ui->nmarks,
            .rel_path = m.rel_path,
            .base_removed = total_removed_entries,
            .base_failed = total_failed_entries,
            .expected_items = expected_items,
        };
        draw_delete_progress(0, 0, &prog);

        struct delete_result res;
        bool ok = delete_under_root_parallel(root_path, m.rel_path, ui->nthreads,
                                             draw_delete_progress, &prog, &res);
        total_removed_entries += res.removed_entries;
        total_failed_entries += res.failed_entries;
        if (first_errno == 0 && res.first_errno != 0) {
            first_errno = res.first_errno;
        }

        /* Always invalidate the containing directory's lazy file cache. */
        if (m.parent_node < ui->t->count) {
            free_file_list(ui->files[m.parent_node]);
            ui->files[m.parent_node] = NULL;
        }

        if (ok) {
            ui->modified = true;
            deleted_marks++;
            freed_blocks += m.blocks;
            freed_size += m.size;

            if (m.type == ENTRY_DIR && m.node != SIZE_MAX && m.node < ui->t->count &&
                !ui->t->nodes[m.node].deleted) {
                struct stats sub_s = ui->t->nodes[m.node].s;
                subtract_from_ancestors(ui->t, ui->t->nodes[m.node].parent, &sub_s);
                mark_subtree_deleted(ui, m.node);
                prune_top_files(ui, m.rel_path, true);
            } else {
                struct stats delta = {
                    .total_size = m.size,
                    .total_blocks = m.blocks,
                    .reg_count = m.type == ENTRY_FILE ? 1 : 0,
                    .sym_count = m.type == ENTRY_LINK ? 1 : 0,
                    .other_count = m.type == ENTRY_OTHER ? 1 : 0,
                    .total_processed = 1,
                };
                if (m.parent_node < ui->t->count) {
                    subtract_from_ancestors(ui->t, m.parent_node, &delta);
                }
                prune_top_files(ui, m.rel_path, false);
            }
            free(m.rel_path);
        } else {
            if (res.removed_entries > 0) {
                ui->modified = true;
                ui->dirty_cache = true;
            }
            if (m.type == ENTRY_DIR && m.node != SIZE_MAX && m.node < ui->t->count) {
                free_file_list(ui->files[m.node]);
                ui->files[m.node] = NULL;
            }
            if (res.first_errno == ENOENT) {
                free(m.rel_path); /* already absent on disk */
            } else {
                ui->marks[kept++] = m;
            }
        }
    }
    ui->nmarks = kept;

    /* Rebuild directory index so deleted directories disappear from navigation. */
    dir_index_free(&ui->ix);
    dir_index_build(ui->t, &ui->ix);

    /* Ensure back_node still points to an existing directory. */
    if (ui->back_node != 0 && ui->t->nodes[ui->back_node].deleted) {
        while (ui->back_node != 0 && ui->t->nodes[ui->back_node].deleted) {
            ui->back_node = ui->t->nodes[ui->back_node].parent;
        }
        free(ui->back_name);
        ui->back_name = NULL;
    }

    open_marked_view(ui, false);

    if (total_failed_entries > 0) {
        char l1[128], l2[128], l3[160];
        snprintf(l1, sizeof(l1), "Removed entries: %" PRIu64, total_removed_entries);
        snprintf(l2, sizeof(l2), "Failed entries:  %" PRIu64, total_failed_entries);
        snprintf(l3, sizeof(l3), "First error:     %s", strerror(first_errno));
        const char *lines[] = {
            l1,
            l2,
            l3,
            "",
            "Failed items remain marked for review.",
        };
        popup("Delete finished with errors", lines, 5, -1, true);
        snprintf(ui->notice, sizeof(ui->notice),
                 " Deleted %" PRIu64 " entries; %" PRIu64 " failed (%s)",
                 total_removed_entries, total_failed_entries, strerror(first_errno));
    } else if (ui->count_only) {
        snprintf(ui->notice, sizeof(ui->notice),
                 " Deleted %zu marked item(s) (%" PRIu64 " entries removed)",
                 deleted_marks, total_removed_entries);
    } else {
        char freed_buf[32];
        format_size(ui->apparent ? freed_size : freed_blocks * 512, freed_buf, sizeof(freed_buf));
        snprintf(ui->notice, sizeof(ui->notice),
                 " Deleted %zu marked item(s) (%" PRIu64 " entries, %s freed)",
                 deleted_marks, total_removed_entries, freed_buf);
    }
}

static void show_info(const struct tui *ui, const struct entry *e) {
    char path[PATH_MAX], alloc_buf[32], size_buf[32], num[32];
    char l_path[PATH_MAX + 16], l_type[64], l_alloc[96], l_size[96], l_ratio[64];
    char l_files[96], l_dirs[96], l_links[96], l_other[96], l_denied[96];
    const char *lines[12];
    int n = 0;

    dir_tree_path(ui->t, ui->cur, path, sizeof(path));
    size_t len = strlen(path);
    snprintf(path + len, sizeof(path) - len, "%s%s", path[len - 1] == '/' ? "" : "/", e->name);
    snprintf(l_path, sizeof(l_path), "Path:       %s", path);
    lines[n++] = l_path;

    static const char *type_names[] = {"directory", "directory", "regular file", "symbolic link", "other"};
    snprintf(l_type, sizeof(l_type), "Type:       %s", type_names[e->type]);
    lines[n++] = l_type;

    format_size(e->blocks * 512, alloc_buf, sizeof(alloc_buf));
    format_size(e->size, size_buf, sizeof(size_buf));
    snprintf(l_alloc, sizeof(l_alloc), "Allocated:  %s (%" PRIu64 " bytes)", alloc_buf, e->blocks * 512);
    snprintf(l_size, sizeof(l_size), "Apparent:   %s (%" PRIu64 " bytes)", size_buf, e->size);
    if (!ui->count_only) {
        lines[n++] = l_alloc;
        lines[n++] = l_size;
    }
    if (!ui->count_only && e->size > 0) {
        snprintf(l_ratio, sizeof(l_ratio), "Allocated / apparent: %.2fx",
                 (double)(e->blocks * 512) / (double)e->size);
        lines[n++] = l_ratio;
    }

    if (e->type == ENTRY_DIR && e->node != SIZE_MAX) {
        const struct stats *s = &ui->t->nodes[e->node].s;
        format_commas(s->reg_count, num, sizeof(num));
        snprintf(l_files, sizeof(l_files), "Files:      %s", num);
        format_commas(s->dir_count > 0 ? s->dir_count - 1 : 0, num, sizeof(num));
        snprintf(l_dirs, sizeof(l_dirs), "Subdirs:    %s", num);
        format_commas(s->sym_count, num, sizeof(num));
        snprintf(l_links, sizeof(l_links), "Symlinks:   %s", num);
        format_commas(s->other_count, num, sizeof(num));
        snprintf(l_other, sizeof(l_other), "Other:      %s", num);
        format_commas(s->perm_denied_count, num, sizeof(num));
        snprintf(l_denied, sizeof(l_denied), "Denied:     %s%s", num,
                 s->perm_denied_count ? " (totals here are undercounts)" : "");
        lines[n++] = "";
        lines[n++] = l_files;
        lines[n++] = l_dirs;
        lines[n++] = l_links;
        lines[n++] = l_other;
        lines[n++] = l_denied;
    }
    popup("Info", lines, n, 0, false);
}

static void show_help(bool allow_delete) {
    static const char *ro_lines[] = {
        "Up/Down, j/k       Move",
        "PgUp/PgDn, g/G     Move a page / to the top or bottom",
        "Enter, Right, l    Open directory (or show file info)",
        "Left, Backspace, h Go to the parent directory",
        "a                  Toggle allocated / apparent size",
        "s / n / c          Sort by size / name / item count",
        "i                  Show details of the selected entry",
        "r / R              Rescan highlighted dir / current directory",
        "L                  Largest files in the whole tree (Enter",
        "                   goes to a file's directory; L/Left back)",
        "W                  Enable deletion mode (asks to confirm)",
        "q                  Quit",
        "",
        "Read-only mode: nothing can be deleted or changed from here.",
        "Press W (or pass --allow-delete with --tui) to enable",
        "mark-and-confirm deletion.",
        "! marks directories with unreadable entries. @ marks symlinks.",
    };
    static const char *rw_lines[] = {
        "Up/Down, j/k       Move",
        "PgUp/PgDn, g/G     Move a page / to the top or bottom",
        "Enter, Right, l    Open directory (or show file info)",
        "Left, Backspace, h Go to the parent directory",
        "a                  Toggle allocated / apparent size",
        "s / n / c          Sort by size / name / item count",
        "i                  Show details of the selected entry",
        "r / R              Rescan highlighted dir / current directory",
        "L                  Largest files in the tree (Enter jumps)",
        "Space, d           Mark / unmark entry for deletion",
        "M, Tab             Review marked items (C clears all)",
        "D, Ctrl-R          Delete marked items (in Marked view; asks",
        "                   you to type 'yes' + Enter to confirm)",
        "W                  Return to read-only mode (clears marks)",
        "q                  Quit (marked items are NOT deleted)",
        "",
        "Safety: nothing is deleted until you review marks (M/Tab),",
        "press D/Ctrl-R, and type 'yes'. Symlinks are never followed.",
        "* marks an entry; + marks entries under a marked directory.",
        "! marks directories with unreadable entries. @ marks symlinks.",
    };
    if (allow_delete) {
        popup("Help", rw_lines, (int)(sizeof(rw_lines) / sizeof(rw_lines[0])), -1, false);
    } else {
        popup("Help", ro_lines, (int)(sizeof(ro_lines) / sizeof(ro_lines[0])), -1, false);
    }
}

bool run_tui(struct dir_tree *t, struct top_files *top, int flags_statx, int nthreads,
             bool count_only, bool allow_delete, bool *modified, bool *dirty_cache) {
    if (modified) *modified = false;
    if (dirty_cache) *dirty_cache = false;

    struct tui ui = {
        .t = t,
        .flags_statx = flags_statx,
        .nthreads = nthreads > 0 ? nthreads : 1,
        .topf = top,
        .count_only = count_only,
        .allow_delete = allow_delete,
        .sort = count_only ? SORT_ITEMS : SORT_SIZE,
        .view = VIEW_DIR,
    };
    ui.files = calloc(t->count, sizeof(*ui.files));
    if (!ui.files || !dir_index_build(t, &ui.ix)) {
        free(ui.files);
        return false;
    }

    setlocale(LC_CTYPE, "");
    /* A statically linked ncurses only searches the terminfo directories of
     * the system it was built on; distributions keep the database in
     * different places (Debian/Ubuntu put xterm in /lib/terminfo), so name
     * them all unless the user has chosen. */
    if (!getenv("TERMINFO") && !getenv("TERMINFO_DIRS")) {
        setenv("TERMINFO_DIRS", "/etc/terminfo:/lib/terminfo:/usr/share/terminfo:"
                                "/usr/lib/terminfo:/usr/share/lib/terminfo", 0);
    }
    SCREEN *screen = newterm(NULL, stdout, stdin);
    if (!screen) {
        dir_index_free(&ui.ix);
        free(ui.files);
        return false;
    }
    cbreak();
    noecho();
    keypad(stdscr, TRUE);
    set_escdelay(25);
    curs_set(0);
    init_tui_colors();

    open_node(&ui, 0, SIZE_MAX);
    for (bool quit = false; !quit;) {
        draw(&ui);
        int page = LINES - 4 > 1 ? LINES - 4 : 1;
        int ch = getch();
        ui.notice[0] = '\0';
        switch (ch) {
        case KEY_UP:
        case 'k':
            if (ui.sel > 0) {
                ui.sel--;
            }
            break;
        case KEY_DOWN:
        case 'j':
            if (ui.sel + 1 < ui.nrows) {
                ui.sel++;
            }
            break;
        case KEY_PPAGE:
            ui.sel = ui.sel > (size_t)page ? ui.sel - (size_t)page : 0;
            break;
        case KEY_NPAGE:
            ui.sel += (size_t)page;
            if (ui.sel >= ui.nrows) {
                ui.sel = ui.nrows > 0 ? ui.nrows - 1 : 0;
            }
            break;
        case KEY_HOME:
        case 'g':
            ui.sel = 0;
            break;
        case KEY_END:
        case 'G':
            ui.sel = ui.nrows > 0 ? ui.nrows - 1 : 0;
            break;
        case KEY_RIGHT:
        case KEY_ENTER:
        case 'l':
        case '\n':
        case '\r':
            if (ui.nrows == 0) {
                break;
            }
            if (ui.view == VIEW_TOP || ui.view == VIEW_MARKED) {
                if (ch != KEY_RIGHT && ch != 'l') {
                    jump_to_rel_path(&ui, ui.rows[ui.sel].name);
                }
            } else if (ui.rows[ui.sel].type == ENTRY_PARENT) {
                go_up(&ui);
            } else if (ui.rows[ui.sel].type == ENTRY_DIR) {
                open_node(&ui, ui.rows[ui.sel].node, SIZE_MAX);
            } else if (ch != KEY_RIGHT && ch != 'l') {
                show_info(&ui, &ui.rows[ui.sel]);
            }
            break;
        case KEY_LEFT:
        case KEY_BACKSPACE:
        case 'h':
        case 127:
        case 8:
            go_up(&ui);
            break;
        case 27: /* Esc closes overlay views (Marked / Largest) */
            if (ui.view != VIEW_DIR) {
                return_to_dir_view(&ui);
            }
            break;
        case ' ':
        case 'd':
            if (!ui.allow_delete) {
                snprintf(ui.notice, sizeof(ui.notice),
                         " Read-only mode: press W to unlock deletion (or pass --allow-delete).");
            } else {
                toggle_mark_selected(&ui);
            }
            break;
        case 'u':
            if (ui.allow_delete && ui.view == VIEW_MARKED) {
                toggle_mark_selected(&ui);
            }
            break;
        case 'C':
            if (ui.allow_delete && ui.view == VIEW_MARKED && ui.nmarks > 0) {
                clear_all_marks(&ui);
                open_marked_view(&ui, false);
                snprintf(ui.notice, sizeof(ui.notice), " Cleared all marked items.");
            }
            break;
        case 'M':
        case '\t':
            if (!ui.allow_delete) {
                snprintf(ui.notice, sizeof(ui.notice),
                         " Read-only mode: press W to unlock deletion (or pass --allow-delete).");
            } else if (ui.view == VIEW_MARKED) {
                return_to_dir_view(&ui);
            } else {
                open_marked_view(&ui, false);
            }
            break;
        case 'D':
        case KEY_CTRL_R:
            if (!ui.allow_delete) {
                snprintf(ui.notice, sizeof(ui.notice),
                         " Read-only mode: press W to unlock deletion (or pass --allow-delete).");
            } else if (ui.view == VIEW_MARKED) {
                if (ui.nmarks == 0) {
                    snprintf(ui.notice, sizeof(ui.notice), " No items marked for deletion.");
                } else {
                    execute_marked_deletions(&ui);
                }
            } else if (ui.nmarks > 0) {
                snprintf(ui.notice, sizeof(ui.notice),
                         " Press M (or Tab) to review %zu marked item(s) before deleting.",
                         ui.nmarks);
            } else {
                snprintf(ui.notice, sizeof(ui.notice),
                         " Press Space or d to mark items first, then M to review and delete.");
            }
            break;
        case 'W':
            if (ui.allow_delete) {
                clear_all_marks(&ui);
                ui.allow_delete = false;
                if (ui.view == VIEW_MARKED) {
                    return_to_dir_view(&ui);
                }
                snprintf(ui.notice, sizeof(ui.notice),
                         " Returned to read-only mode (marks cleared).");
            } else if (confirm_enable_delete()) {
                ui.allow_delete = true;
                snprintf(ui.notice, sizeof(ui.notice),
                         " Deletion mode enabled (Space mark, M review, D/Ctrl-R confirm).");
            } else {
                snprintf(ui.notice, sizeof(ui.notice), " Staying in read-only mode.");
            }
            break;
        case 'a':
            ui.apparent = !ui.apparent;
            sort_rows(&ui);
            break;
        case 's':
        case 'n':
        case 'c':
            ui.sort = ch == 's' ? SORT_SIZE : ch == 'n' ? SORT_NAME : SORT_ITEMS;
            sort_rows(&ui);
            break;
        case 'i':
            if (ui.nrows > 0 && ui.rows[ui.sel].type != ENTRY_PARENT) {
                show_info(&ui, &ui.rows[ui.sel]);
            }
            break;
        case 'r':
            if (ui.view != VIEW_DIR) {
                snprintf(ui.notice, sizeof(ui.notice),
                         " Return to directory view to rescan (r/R).");
            } else if (ui.nrows == 0 || ui.rows[ui.sel].type == ENTRY_PARENT) {
                rescan_node(&ui, ui.cur);
            } else if (ui.rows[ui.sel].type == ENTRY_DIR && ui.rows[ui.sel].node != SIZE_MAX) {
                rescan_node(&ui, ui.rows[ui.sel].node);
            } else {
                snprintf(ui.notice, sizeof(ui.notice),
                         " Highlight a directory to rescan (or press R to rescan current dir).");
            }
            break;
        case 'R':
            if (ui.view != VIEW_DIR) {
                snprintf(ui.notice, sizeof(ui.notice),
                         " Return to directory view to rescan (r/R).");
            } else {
                rescan_node(&ui, ui.cur);
            }
            break;
        case 'L':
            if (ui.view == VIEW_TOP) {
                return_to_dir_view(&ui);
            } else {
                open_top_view(&ui);
            }
            break;
        case '?':
            show_help(ui.allow_delete);
            break;
        case 'q':
        case 'Q':
            quit = true;
            break;
        default:
            break; /* includes KEY_RESIZE: just redraw */
        }
    }

    if (modified) *modified = ui.modified;
    if (dirty_cache) *dirty_cache = ui.dirty_cache;

    endwin();
    delscreen(screen);
    clear_all_marks(&ui);
    free(ui.marks);
    free(ui.back_name);
    for (size_t i = 0; i < t->count; i++) {
        free_file_list(ui.files[i]);
    }
    free(ui.files);
    free(ui.rows);
    dir_index_free(&ui.ix);
    return true;
}
