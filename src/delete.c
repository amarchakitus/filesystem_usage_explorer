/* Safe, symlink-proof deletion of files and directories under a scan root.
 *
 * Every deletion is strictly confined inside the canonical root directory:
 * - Relative paths containing '/', empty components, '.' or '..' are rejected
 *   before opening any file descriptor.
 * - Intermediate directories and subdirectories are traversed solely via
 *   openat(..., O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) and inspected
 *   with fstatat(..., AT_SYMLINK_NOFOLLOW), so symlinks are never followed at
 *   any level (a symlink to a directory is unlinked as a symlink).
 * - Directory removal is iterative (explicit heap stack) so deep trees cannot
 *   overflow the C call stack.
 * - No shell or external command is ever invoked. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "fue.h"

#ifndef NAME_MAX
#define NAME_MAX 255
#endif

struct del_frame {
    int fd;         /* owned by dir (via fdopendir) */
    DIR *dir;
    char *name;     /* basename in parent frame */
    bool had_error; /* true if any descendant failed to delete */
};

static void record_error(struct delete_result *out, int err) {
    out->failed_entries++;
    if (out->first_errno == 0) {
        out->first_errno = err ? err : EIO;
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

/* Iteratively remove directory `leaf` (whose parent directory is `parent_fd`)
 * without following any symlinks. */
static void remove_dir_iterative(int parent_fd, const char *leaf, struct delete_result *out) {
    int root_dir_fd = openat(parent_fd, leaf, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (root_dir_fd < 0) {
        record_error(out, errno);
        return;
    }
    DIR *root_dir = fdopendir(root_dir_fd);
    if (!root_dir) {
        int saved = errno;
        close(root_dir_fd);
        record_error(out, saved);
        return;
    }

    char *leaf_copy = strdup(leaf);
    if (!leaf_copy) {
        closedir(root_dir);
        record_error(out, ENOMEM);
        return;
    }

    size_t cap = 32;
    size_t depth = 0;
    struct del_frame *stack = malloc(cap * sizeof(*stack));
    if (!stack) {
        free(leaf_copy);
        closedir(root_dir);
        record_error(out, ENOMEM);
        return;
    }
    stack[depth++] = (struct del_frame){root_dir_fd, root_dir, leaf_copy, false};

    while (depth > 0) {
        struct del_frame *top = &stack[depth - 1];
        errno = 0;
        struct dirent *de = readdir(top->dir);
        if (de != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
                continue;
            }
            struct stat st;
            if (fstatat(top->fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                top->had_error = true;
                record_error(out, errno);
                continue;
            }
            if (S_ISDIR(st.st_mode)) {
                int sub_fd =
                    openat(top->fd, de->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (sub_fd < 0) {
                    top->had_error = true;
                    record_error(out, errno);
                    continue;
                }
                DIR *sub_dir = fdopendir(sub_fd);
                if (!sub_dir) {
                    int saved = errno;
                    close(sub_fd);
                    top->had_error = true;
                    record_error(out, saved);
                    continue;
                }
                if (depth == cap) {
                    size_t new_cap = cap * 2;
                    struct del_frame *grown = realloc(stack, new_cap * sizeof(*grown));
                    if (!grown) {
                        closedir(sub_dir);
                        top->had_error = true;
                        record_error(out, ENOMEM);
                        continue;
                    }
                    stack = grown;
                    cap = new_cap;
                    top = &stack[depth - 1];
                }
                char *name_copy = strdup(de->d_name);
                if (!name_copy) {
                    closedir(sub_dir);
                    top->had_error = true;
                    record_error(out, ENOMEM);
                    continue;
                }
                stack[depth++] = (struct del_frame){sub_fd, sub_dir, name_copy, false};
            } else {
                if (unlinkat(top->fd, de->d_name, 0) != 0) {
                    top->had_error = true;
                    record_error(out, errno);
                } else {
                    out->removed_entries++;
                }
            }
            continue;
        }

        if (errno != 0) {
            top->had_error = true;
            record_error(out, errno);
        }

        closedir(top->dir); /* also closes top->fd */
        char *done_name = top->name;
        bool had_error = top->had_error;
        depth--;

        int enclosing_fd = depth > 0 ? stack[depth - 1].fd : parent_fd;
        if (had_error) {
            if (depth > 0) {
                stack[depth - 1].had_error = true;
            }
        } else if (unlinkat(enclosing_fd, done_name, AT_REMOVEDIR) != 0) {
            record_error(out, errno);
            if (depth > 0) {
                stack[depth - 1].had_error = true;
            }
        } else {
            out->removed_entries++;
        }
        free(done_name);
    }

    free(stack);
}

bool delete_under_root(const char *root_path, const char *rel_path, struct delete_result *out) {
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
        remove_dir_iterative(parent_fd, leaf, out);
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
