/* Self-update command (`fue update`) from GitHub Releases.
 *
 * Downloads the prebuilt static Linux binary for the current architecture,
 * verifies its SHA-256 digest against the release's SHA256SUMS using a
 * built-in FIPS 180-4 SHA-256 implementation, smoke-tests `<new> --version`,
 * and atomically replaces the running executable via same-directory rename().
 *
 * Uses fork()+execvp() for curl/wget (never a shell) and adds zero external C
 * library dependencies so static musl builds stay small and self-contained. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#include "fue.h"

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#ifndef FUE_VERSION
#define FUE_VERSION "unknown"
#endif

#define DEFAULT_REPO_URL "https://github.com/amarchakitus/filesystem_usage_explorer"

/* ---- built-in FIPS 180-4 SHA-256 ----------------------------------------- */

struct sha256_ctx {
    uint32_t state[8];
    uint64_t bitcount;
    uint8_t buf[64];
    size_t buflen;
};

static const uint32_t SHA256_K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
    0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
    0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
    0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
    0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
    0xc67178f2u,
};

static uint32_t rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

static void sha256_transform(struct sha256_ctx *ctx, const uint8_t block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[i * 4] << 24) | ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) | (uint32_t)block[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];

    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + SHA256_K[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static void sha256_init(struct sha256_ctx *ctx) {
    ctx->state[0] = 0x6a09e667u;
    ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u;
    ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu;
    ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu;
    ctx->state[7] = 0x5be0cd19u;
    ctx->bitcount = 0;
    ctx->buflen = 0;
}

static void sha256_update(struct sha256_ctx *ctx, const uint8_t *data, size_t len) {
    ctx->bitcount += (uint64_t)len * 8u;
    while (len > 0) {
        size_t take = 64 - ctx->buflen;
        if (take > len) {
            take = len;
        }
        memcpy(ctx->buf + ctx->buflen, data, take);
        ctx->buflen += take;
        data += take;
        len -= take;
        if (ctx->buflen == 64) {
            sha256_transform(ctx, ctx->buf);
            ctx->buflen = 0;
        }
    }
}

static void sha256_final_hex(struct sha256_ctx *ctx, char hex_out[65]) {
    uint64_t bits = ctx->bitcount;
    ctx->buf[ctx->buflen++] = 0x80u;
    if (ctx->buflen > 56) {
        memset(ctx->buf + ctx->buflen, 0, 64 - ctx->buflen);
        sha256_transform(ctx, ctx->buf);
        ctx->buflen = 0;
    }
    memset(ctx->buf + ctx->buflen, 0, 56 - ctx->buflen);
    for (int i = 0; i < 8; i++) {
        ctx->buf[56 + i] = (uint8_t)(bits >> (56 - i * 8));
    }
    sha256_transform(ctx, ctx->buf);

    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 8; i++) {
        for (int j = 0; j < 4; j++) {
            uint8_t byte = (uint8_t)(ctx->state[i] >> (24 - j * 8));
            hex_out[(i * 4 + j) * 2] = hex[byte >> 4];
            hex_out[(i * 4 + j) * 2 + 1] = hex[byte & 0x0fu];
        }
    }
    hex_out[64] = '\0';
}

static bool sha256_file(const char *path, char hex_out[65]) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    struct sha256_ctx ctx;
    sha256_init(&ctx);
    uint8_t buf[16384];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        sha256_update(&ctx, buf, (size_t)n);
    }
    int saved = errno;
    close(fd);
    if (n < 0) {
        errno = saved;
        return false;
    }
    sha256_final_hex(&ctx, hex_out);
    return true;
}

/* ---- subprocess helpers (no shell) --------------------------------------- */

/* Check if `prog` exists and is executable on PATH. */
static bool program_on_path(const char *prog) {
    const char *path = getenv("PATH");
    if (!path) {
        return false;
    }
    const char *p = path;
    while (*p) {
        const char *colon = strchr(p, ':');
        size_t len = colon ? (size_t)(colon - p) : strlen(p);
        char full[PATH_MAX];
        if (len > 0 && len + 1 + strlen(prog) < sizeof(full)) {
            memcpy(full, p, len);
            full[len] = '/';
            strcpy(full + len + 1, prog);
            if (access(full, X_OK) == 0) {
                return true;
            }
        }
        if (!colon) {
            break;
        }
        p = colon + 1;
    }
    return false;
}

/* Run argv[0] with execvp(), capturing stdout (or both stdout+stderr when
 * merge_stderr is true) into out_buf (optional).  Returns child exit code
 * (0..255), or -1 on fork/wait/signal failure. */
static int run_exec(char *const argv[], char *out_buf, size_t out_size, bool merge_stderr) {
    int pipefd[2] = {-1, -1};
    if (out_buf && out_size > 0) {
        out_buf[0] = '\0';
        if (pipe(pipefd) != 0) {
            return -1;
        }
    }

    pid_t pid = fork();
    if (pid < 0) {
        if (pipefd[0] >= 0) {
            close(pipefd[0]);
            close(pipefd[1]);
        }
        return -1;
    }

    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (pipefd[1] < 0) {
                dup2(devnull, STDOUT_FILENO);
            }
            if (!merge_stderr) {
                dup2(devnull, STDERR_FILENO);
            }
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
        if (pipefd[1] >= 0) {
            close(pipefd[0]);
            dup2(pipefd[1], STDOUT_FILENO);
            if (merge_stderr) {
                dup2(pipefd[1], STDERR_FILENO);
            }
            close(pipefd[1]);
        }
        execvp(argv[0], argv);
        _exit(127);
    }

    if (pipefd[0] >= 0) {
        close(pipefd[1]);
        size_t pos = 0;
        ssize_t n;
        while ((n = read(pipefd[0], out_buf + pos, out_size - 1 - pos)) > 0) {
            pos += (size_t)n;
            if (pos + 1 >= out_size) {
                /* Drain remaining bytes so the child never blocks on SIGPIPE. */
                char discard[512];
                while (read(pipefd[0], discard, sizeof(discard)) > 0) {
                }
                break;
            }
        }
        out_buf[pos] = '\0';
        close(pipefd[0]);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            return -1;
        }
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return -1;
}

/* ---- release helpers ----------------------------------------------------- */

static bool is_valid_tag(const char *tag) {
    if (!tag || tag[0] != 'v' || tag[1] == '\0' || strlen(tag) > 64) {
        return false;
    }
    for (const char *p = tag; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '.' || c == '-' || c == '_' || c == '+')) {
            return false;
        }
    }
    return true;
}

/* Extract the tag after "/releases/tag/" in `url` into `tag_out`. */
static bool extract_tag_from_url(const char *url, char *tag_out, size_t size) {
    const char *marker = "/releases/tag/";
    const char *p = strstr(url, marker);
    if (!p) {
        return false;
    }
    p += strlen(marker);
    size_t len = 0;
    while (p[len] && p[len] != '/' && p[len] != '?' && p[len] != '#' &&
           !isspace((unsigned char)p[len])) {
        len++;
    }
    if (len == 0 || len >= size) {
        return false;
    }
    memcpy(tag_out, p, len);
    tag_out[len] = '\0';
    return is_valid_tag(tag_out);
}

static bool resolve_latest_tag(const char *base_url, bool use_curl, char *tag_out, size_t size) {
    char url[PATH_MAX];
    int n = snprintf(url, sizeof(url), "%s/releases/latest", base_url);
    if (n < 0 || (size_t)n >= sizeof(url)) {
        return false;
    }

    char output[4096];
    if (use_curl) {
        char *argv[] = {
            "curl", "-fsSLI", "--retry", "3", "--connect-timeout", "15", "--max-time", "30",
            "-o", "/dev/null", "-w", "%{url_effective}", url, NULL,
        };
        if (run_exec(argv, output, sizeof(output), false) != 0) {
            return false;
        }
        return extract_tag_from_url(output, tag_out, size);
    }

    /* wget fallback: inspect the 302 Location header without downloading the page. */
    char *argv[] = {
        "wget", "-qS", "--spider", "--max-redirect=0", "--timeout=15", url, NULL,
    };
    run_exec(argv, output, sizeof(output), true);
    const char *line = output;
    while (*line) {
        const char *nl = strchr(line, '\n');
        size_t len = nl ? (size_t)(nl - line) : strlen(line);
        const char *p = line;
        while (len > 0 && (*p == ' ' || *p == '\t')) {
            p++;
            len--;
        }
        if (len > 9 && strncasecmp(p, "location:", 9) == 0) {
            char loc[PATH_MAX];
            size_t vlen = len - 9;
            if (vlen >= sizeof(loc)) {
                vlen = sizeof(loc) - 1;
            }
            memcpy(loc, p + 9, vlen);
            loc[vlen] = '\0';
            if (extract_tag_from_url(loc, tag_out, size)) {
                return true;
            }
        }
        if (!nl) {
            break;
        }
        line = nl + 1;
    }
    return false;
}

static bool download_file(const char *url, const char *dest, bool use_curl) {
    if (use_curl) {
        char *argv[] = {
            "curl", "-fsSL", "--retry", "3", "--connect-timeout", "15", "--max-time", "120",
            "-o", (char *)dest, (char *)url, NULL,
        };
        return run_exec(argv, NULL, 0, false) == 0;
    }
    char *argv[] = {
        "wget", "-q", "--tries=3", "--timeout=30", "-O", (char *)dest, (char *)url, NULL,
    };
    return run_exec(argv, NULL, 0, false) == 0;
}

/* Look up `asset` in a sha256sum-formatted file and copy its 64-char hex digest
 * (lowercased) into expected_hex. */
static bool lookup_expected_sha256(const char *sums_path, const char *asset,
                                   char expected_hex[65]) {
    FILE *fp = fopen(sums_path, "r");
    if (!fp) {
        return false;
    }
    char line[1024];
    bool found = false;
    while (fgets(line, sizeof(line), fp) != NULL) {
        char hash[128], name[512];
        if (sscanf(line, "%127s %511s", hash, name) != 2) {
            continue;
        }
        const char *fname = name[0] == '*' ? name + 1 : name;
        if (strcmp(fname, asset) != 0) {
            continue;
        }
        if (strlen(hash) != 64) {
            continue;
        }
        bool valid_hex = true;
        for (int i = 0; i < 64; i++) {
            if (!isxdigit((unsigned char)hash[i])) {
                valid_hex = false;
                break;
            }
            expected_hex[i] = (char)tolower((unsigned char)hash[i]);
        }
        if (valid_hex) {
            expected_hex[64] = '\0';
            found = true;
            break;
        }
    }
    fclose(fp);
    return found;
}

/* Copy `src_path` to a new temp file in `dest_dir`, sync, chmod, and atomically
 * rename over `exe_path`. */
static bool atomic_replace_binary(const char *src_path, const char *dest_dir,
                                  const char *exe_path, mode_t mode) {
    char stage_path[PATH_MAX];
    int n = snprintf(stage_path, sizeof(stage_path), "%s/.fue.update.XXXXXX", dest_dir);
    if (n < 0 || (size_t)n >= sizeof(stage_path)) {
        errno = ENAMETOOLONG;
        return false;
    }

    int dst_fd = mkstemp(stage_path);
    if (dst_fd < 0) {
        return false;
    }
    int src_fd = open(src_path, O_RDONLY | O_CLOEXEC);
    if (src_fd < 0) {
        int saved = errno;
        close(dst_fd);
        unlink(stage_path);
        errno = saved;
        return false;
    }

    uint8_t buf[16384];
    ssize_t r;
    bool ok = true;
    int saved_err = 0;
    while ((r = read(src_fd, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < r) {
            ssize_t w = write(dst_fd, buf + off, (size_t)(r - off));
            if (w < 0) {
                if (errno == EINTR) {
                    continue;
                }
                ok = false;
                saved_err = errno;
                break;
            }
            off += w;
        }
        if (!ok) {
            break;
        }
    }
    if (r < 0) {
        ok = false;
        saved_err = errno;
    }
    close(src_fd);

    if (ok && fchmod(dst_fd, mode) != 0) {
        ok = false;
        saved_err = errno;
    }
    if (ok && fsync(dst_fd) != 0 && errno != EINVAL) {
        ok = false;
        saved_err = errno;
    }
    if (close(dst_fd) != 0 && ok) {
        ok = false;
        saved_err = errno;
    }
    if (ok && rename(stage_path, exe_path) != 0) {
        ok = false;
        saved_err = errno;
    }
    if (!ok) {
        unlink(stage_path);
        errno = saved_err;
    }
    return ok;
}

static bool detect_asset_name(char *asset_out, size_t size) {
    struct utsname uts;
    if (uname(&uts) != 0) {
        fprintf(stderr, "Error: could not determine platform (%s).\n", strerror(errno));
        return false;
    }
    if (strcmp(uts.sysname, "Linux") != 0) {
        fprintf(stderr,
                "Error: prebuilt fue releases are Linux-only (this is %s); build from source.\n",
                uts.sysname);
        return false;
    }
    const char *arch = NULL;
    if (strcmp(uts.machine, "x86_64") == 0 || strcmp(uts.machine, "amd64") == 0) {
        arch = "x86_64";
    } else if (strcmp(uts.machine, "aarch64") == 0 || strcmp(uts.machine, "arm64") == 0) {
        arch = "aarch64";
    } else {
        fprintf(stderr,
                "Error: no prebuilt fue binary for architecture '%s'; build from source.\n",
                uts.machine);
        return false;
    }
    snprintf(asset_out, size, "fue-linux-%s", arch);
    return true;
}

static void print_update_help(const char *prog) {
    printf("Update fue to the latest (or specified) GitHub release.\n");
    printf("Usage: %s update [options]\n\n", prog);
    printf("Options:\n");
    printf("  --check          Check whether a newer release is available without installing\n");
    printf("  --version VER    Install a specific release (e.g. v0.2.0 or 0.2.0)\n");
    printf("  --force          Reinstall even if already on the target version\n");
    printf("  -h, --help       Show this message\n");
}

int run_update(int argc, char *argv[]) {
    bool check_only = false;
    bool force = false;
    const char *requested = NULL;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--check") == 0) {
            check_only = true;
        } else if (strcmp(argv[i], "--force") == 0) {
            force = true;
        } else if (strcmp(argv[i], "--version") == 0) {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                fprintf(stderr, "Error: --version requires a release version (e.g. v0.2.0).\n");
                return 1;
            }
            requested = argv[++i];
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_update_help(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown option for update: %s\n", argv[i]);
            return 1;
        }
    }

    char asset[64];
    if (!detect_asset_name(asset, sizeof(asset))) {
        return 1;
    }

    bool use_curl = program_on_path("curl");
    bool use_wget = !use_curl && program_on_path("wget");
    if (!use_curl && !use_wget) {
        fprintf(stderr, "Error: need curl or wget to download fue releases.\n");
        return 1;
    }

    const char *base_url = getenv("FUE_UPDATE_BASE_URL");
    if (!base_url || base_url[0] == '\0') {
        base_url = DEFAULT_REPO_URL;
    }
    /* Strip any trailing slash on base_url. */
    char clean_base[PATH_MAX];
    snprintf(clean_base, sizeof(clean_base), "%s", base_url);
    size_t blen = strlen(clean_base);
    while (blen > 1 && clean_base[blen - 1] == '/') {
        clean_base[--blen] = '\0';
    }

    /* Locate the running executable and check write permission up front. */
    char raw_exe[PATH_MAX];
    char exe_path[PATH_MAX];
    char exe_dir[PATH_MAX];
    mode_t exe_mode = 0755;
    if (!check_only) {
        ssize_t rlen = readlink("/proc/self/exe", raw_exe, sizeof(raw_exe) - 1);
        if (rlen <= 0 || (size_t)rlen >= sizeof(raw_exe)) {
            fprintf(stderr, "Error: could not locate the running fue executable.\n");
            return 1;
        }
        raw_exe[rlen] = '\0';
        if (!realpath(raw_exe, exe_path)) {
            fprintf(stderr, "Error: could not resolve executable path '%s': %s\n", raw_exe,
                    strerror(errno));
            return 1;
        }
        struct stat est;
        if (stat(exe_path, &est) == 0) {
            exe_mode = (est.st_mode & 0777u) | 0111u;
        }
        snprintf(exe_dir, sizeof(exe_dir), "%s", exe_path);
        char *slash = strrchr(exe_dir, '/');
        if (!slash) {
            fprintf(stderr, "Error: invalid executable path '%s'.\n", exe_path);
            return 1;
        }
        if (slash == exe_dir) {
            exe_dir[1] = '\0';
        } else {
            *slash = '\0';
        }
        if (access(exe_dir, W_OK | X_OK) != 0) {
            fprintf(stderr,
                    "Error: cannot write to %s (%s). Run with appropriate permissions or "
                    "reinstall fue in ~/.local/bin.\n",
                    exe_dir, strerror(errno));
            return 1;
        }
    }

    /* Resolve target release tag. */
    char target_tag[128];
    if (requested) {
        if (requested[0] == 'v') {
            snprintf(target_tag, sizeof(target_tag), "%s", requested);
        } else {
            snprintf(target_tag, sizeof(target_tag), "v%s", requested);
        }
        if (!is_valid_tag(target_tag)) {
            fprintf(stderr, "Error: invalid release version '%s'.\n", requested);
            return 1;
        }
    } else {
        if (!resolve_latest_tag(clean_base, use_curl, target_tag, sizeof(target_tag))) {
            fprintf(stderr, "Error: could not determine the latest fue release from %s.\n",
                    clean_base);
            return 1;
        }
    }

    bool same_version = (strcmp(FUE_VERSION, target_tag) == 0);
    if (check_only) {
        if (same_version) {
            printf("fue is already up to date (%s).\n", FUE_VERSION);
        } else {
            printf("Update available: %s -> %s\n", FUE_VERSION, target_tag);
        }
        return 0;
    }
    if (same_version && !force) {
        printf("fue is already up to date (%s).\n", FUE_VERSION);
        return 0;
    }

    /* Download binary and SHA256SUMS into a private temp directory. */
    const char *tmpdir = getenv("TMPDIR");
    if (!tmpdir || tmpdir[0] == '\0') {
        tmpdir = "/tmp";
    }
    char workdir[PATH_MAX];
    int wn = snprintf(workdir, sizeof(workdir), "%s/fue-update.XXXXXX", tmpdir);
    if (wn < 0 || (size_t)wn >= sizeof(workdir) || !mkdtemp(workdir)) {
        fprintf(stderr, "Error: could not create temporary directory: %s\n", strerror(errno));
        return 1;
    }

    char tmp_bin[PATH_MAX] = "";
    char tmp_sums[PATH_MAX] = "";
    char bin_url[PATH_MAX], sums_url[PATH_MAX];
    int rc = 1;

    if (snprintf(tmp_bin, sizeof(tmp_bin), "%s/%s", workdir, asset) >= (int)sizeof(tmp_bin) ||
        snprintf(tmp_sums, sizeof(tmp_sums), "%s/SHA256SUMS", workdir) >= (int)sizeof(tmp_sums) ||
        snprintf(bin_url, sizeof(bin_url), "%s/releases/download/%s/%s", clean_base, target_tag,
                 asset) >= (int)sizeof(bin_url) ||
        snprintf(sums_url, sizeof(sums_url), "%s/releases/download/%s/SHA256SUMS", clean_base,
                 target_tag) >= (int)sizeof(sums_url)) {
        fprintf(stderr, "Error: download URL or path too long.\n");
        goto cleanup;
    }

    printf("Downloading %s (%s)...\n", asset, target_tag);
    if (!download_file(bin_url, tmp_bin, use_curl)) {
        fprintf(stderr, "Error: could not download %s (does release %s exist?).\n", bin_url,
                target_tag);
        goto cleanup;
    }
    if (!download_file(sums_url, tmp_sums, use_curl)) {
        fprintf(stderr, "Error: could not download %s.\n", sums_url);
        goto cleanup;
    }

    /* Verify SHA-256 digest strictly before executing or installing. */
    char expected_hex[65], actual_hex[65];
    if (!lookup_expected_sha256(tmp_sums, asset, expected_hex)) {
        fprintf(stderr, "Error: SHA256SUMS has no valid entry for %s.\n", asset);
        goto cleanup;
    }
    if (!sha256_file(tmp_bin, actual_hex)) {
        fprintf(stderr, "Error: could not hash downloaded binary: %s\n", strerror(errno));
        goto cleanup;
    }
    if (strcmp(expected_hex, actual_hex) != 0) {
        fprintf(stderr,
                "Error: SHA-256 checksum mismatch for %s\n"
                "  expected: %s\n"
                "  actual:   %s\n"
                "Refusing to install.\n",
                asset, expected_hex, actual_hex);
        goto cleanup;
    }

    if (chmod(tmp_bin, 0755) != 0) {
        fprintf(stderr, "Error: chmod failed: %s\n", strerror(errno));
        goto cleanup;
    }

    /* Verify the downloaded binary runs on this machine before replacing. */
    char ver_out[256];
    char *ver_argv[] = {tmp_bin, "--version", NULL};
    if (run_exec(ver_argv, ver_out, sizeof(ver_out), false) != 0 ||
        strncmp(ver_out, "fue ", 4) != 0) {
        fprintf(stderr,
                "Error: downloaded binary failed --version check; refusing to replace %s.\n",
                exe_path);
        goto cleanup;
    }
    /* Strip trailing newline from ver_out for display. */
    char *nl = strchr(ver_out, '\n');
    if (nl) {
        *nl = '\0';
    }

    if (!atomic_replace_binary(tmp_bin, exe_dir, exe_path, exe_mode)) {
        fprintf(stderr, "Error: failed to replace %s: %s\n", exe_path, strerror(errno));
        goto cleanup;
    }

    printf("Updated %s (%s -> %s)\n", exe_path, FUE_VERSION, ver_out);
    rc = 0;

cleanup:
    if (tmp_bin[0]) {
        unlink(tmp_bin);
    }
    if (tmp_sums[0]) {
        unlink(tmp_sums);
    }
    rmdir(workdir);
    return rc;
}
