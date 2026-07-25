/*
 * index_gate.c — see index_gate.h.
 */
#include "watcher/index_gate.h"

#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/constants.h"
#include "foundation/log.h"
#include "foundation/platform.h"
#include "foundation/str_util.h"
#include "foundation/win_utf8.h" /* cbm_utf8_to_wide — no-op on POSIX */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <process.h> /* _getpid */
#include <windows.h>
#define cbm_getpid _getpid
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#define cbm_getpid getpid
#endif

#if defined(_WIN32)
#define GATE_NULDEV "NUL"
#else
#define GATE_NULDEV "/dev/null"
#endif

struct cbm_index_gate {
#ifdef _WIN32
    HANDLE handle;
#else
    int fd;
#endif
    char project_name[CBM_SZ_256];
};

/* ── Path helpers ───────────────────────────────────────────────── */

/* Build <cache>/locks/<project><suffix> into out. Returns false when the
 * project name is invalid (path traversal guard) or the cache dir is
 * unavailable. Creates the locks/ directory. */
static bool gate_path(const char *project_name, const char *suffix, char *out, size_t out_size) {
    if (!project_name || !cbm_validate_project_name(project_name)) {
        return false;
    }
    const char *cache_dir = cbm_resolve_cache_dir();
    if (!cache_dir) {
        return false;
    }
    char dir[CBM_SZ_1K];
    snprintf(dir, sizeof(dir), "%s/locks", cache_dir);
    /* 0700: these files are coordination state for THIS user's sessions only.
     * The state file carries the repo's HEAD SHA, which other local accounts
     * have no business reading, and a group/other-writable locks dir would let
     * them plant symlinks or FIFOs on the well-known paths below. */
    if (!cbm_mkdir_p(dir, 0700)) {
        return false;
    }
#ifndef _WIN32
    /* mkdir_p leaves an EXISTING directory's mode alone, so a locks/ created by
     * an older build (0755) would stay world-readable forever — the hardening
     * would only ever apply to fresh installs. Tighten in place. */
    struct stat dst;
    if (stat(dir, &dst) == 0 && (dst.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
        (void)chmod(dir, 0700);
    }
#endif
    int n = snprintf(out, out_size, "%s/%s%s", dir, project_name, suffix);
    return n > 0 && (size_t)n < out_size;
}

/* ── State token ────────────────────────────────────────────────── */

#define FNV_OFFSET_BASIS 1469598103934665603ULL
#define FNV_PRIME 1099511628211ULL

static void fnv_bytes(uint64_t *h, const void *data, size_t len) {
    const unsigned char *p = data;
    for (size_t i = 0; i < len; i++) {
        *h ^= p[i];
        *h *= FNV_PRIME;
    }
}

/* FNV-1a 64-bit over the full output of a command. Returns true when the
 * command ran (rc 0) — hash of empty output is the FNV offset basis, which
 * still distinguishes "clean" from any dirty state. */
static bool hash_cmd_output(const char *cmd, uint64_t *hash, bool *was_empty) {
    FILE *fp = cbm_popen(cmd, "r");
    if (!fp) {
        return false;
    }
    uint64_t h = FNV_OFFSET_BASIS;
    size_t total = 0;
    unsigned char buf[CBM_SZ_1K];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
        fnv_bytes(&h, buf, n);
        total += n;
    }
    int rc = cbm_pclose(fp);
    if (rc != 0) {
        return false;
    }
    *hash = h;
    if (was_empty) {
        *was_empty = total == 0;
    }
    return true;
}

/* Cap on the porcelain listing we will hold in memory. A working tree with
 * more dirty paths than this fits in still produces a valid (if coarser)
 * token: the text hash covers every path, only the per-file stat detail is
 * truncated. Prevents an unbounded allocation on a pathological tree. */
#define PORCELAIN_MAX_BYTES (1u << 20) /* 1 MiB */

/* Fold a dirty path's identity AND its content signature into the hash.
 * The path list alone is not enough: `git status --porcelain` prints the
 * same " M file.c" line no matter how many times that file is edited, so a
 * name-only fingerprint would miss every edit after the first (#45). mtime
 * (nanosecond) + size moves on any real write. */
static void fold_path_stat(uint64_t *h, const char *root, const char *rel) {
    char full[CBM_SZ_1K];
    int n = snprintf(full, sizeof(full), "%s/%s", root, rel);
    if (n <= 0 || (size_t)n >= sizeof(full)) {
        return;
    }
    /* Never follow a symlink out of the repo: the indexer does not index
     * through links either (discover.c), so folding a target's mtime would
     * re-index on a change to a file that never enters the graph. It is also a
     * hazard — a link into a hung mount would block here while the caller holds
     * the index lock. Same POSIX/Windows split as discover.c and pass_pkgmap.c;
     * lstat and S_ISLNK do not exist on Windows. */
    int64_t sz = 0;
    int64_t mt = 0;
    int64_t mns = 0;
#ifdef _WIN32
    wchar_t *wpath = cbm_utf8_to_wide(full);
    if (!wpath) {
        return;
    }
    DWORD attr = GetFileAttributesW(wpath);
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
        free(wpath); /* junction / symlink — out of scope, same as POSIX */
        return;
    }
    struct _stat64 wst;
    int ret = _wstat64(wpath, &wst);
    free(wpath);
    if (ret != 0) {
        return; /* deleted / renamed-away: the porcelain text already moved */
    }
    sz = (int64_t)wst.st_size;
    mt = (int64_t)wst.st_mtime;
#else
    struct stat st;
    if (lstat(full, &st) != 0) {
        return; /* deleted / renamed-away: the porcelain text already moved */
    }
    if (S_ISLNK(st.st_mode)) {
        return; /* the link itself is the change surface; its target is not */
    }
    sz = (int64_t)st.st_size;
    mt = (int64_t)st.st_mtime;
#if defined(__APPLE__)
    mns = (int64_t)st.st_mtimespec.tv_nsec;
#else
    mns = (int64_t)st.st_mtim.tv_nsec;
#endif
#endif
    fnv_bytes(h, &sz, sizeof(sz));
    fnv_bytes(h, &mt, sizeof(mt));
    fnv_bytes(h, &mns, sizeof(mns));
}

/* Hash `git status --porcelain -z`: the raw record text plus a stat of every
 * listed path. NUL-terminated (-z) output needs no quote/escape parsing.
 *
 * Record layout: "XY <path>\0". A rename/copy (status R or C) is followed by a
 * SECOND field holding the old path with NO "XY " prefix:
 *     "R  new.txt\0old.txt\0"
 * That bare field must not be parsed as a record — stripping three characters
 * from it would stat an unrelated file (or the parent directory). It is also
 * not worth stat-ing: the old path no longer exists, and the rename is already
 * visible in the record text that gets hashed. */
static bool hash_worktree_state(const char *root_path, uint64_t *hash, bool *is_clean) {
    char cmd[CBM_SZ_1K];
    int cmdlen = snprintf(cmd, sizeof(cmd),
                          "git --no-optional-locks -C \"%s\" status --porcelain -z "
                          "--untracked-files=normal 2>%s",
                          root_path, GATE_NULDEV);
    /* Truncation must fail closed. A deep repo path can cut the tail of this
     * command, and some cuts still EXIT 0 with different semantics — dropping
     * `-z` yields newline-separated output, the NUL walk then finds no records,
     * no per-file stat is folded, and the fingerprint silently degrades to the
     * text-only form that misses repeated edits (i.e. #45 comes back). */
    if (cmdlen <= 0 || (size_t)cmdlen >= sizeof(cmd)) {
        cbm_log_warn("gate.cmd_truncated", "path", root_path);
        return false;
    }
    FILE *fp = cbm_popen(cmd, "r");
    if (!fp) {
        return false;
    }

    char *buf = malloc(PORCELAIN_MAX_BYTES);
    if (!buf) {
        (void)cbm_pclose(fp);
        return false;
    }
    size_t len = fread(buf, 1, PORCELAIN_MAX_BYTES - 1, fp);
    bool truncated = len == PORCELAIN_MAX_BYTES - 1;
    /* Drain any remainder so pclose reports git's real exit status. */
    if (truncated) {
        char drain[CBM_SZ_1K];
        while (fread(drain, 1, sizeof(drain), fp) > 0) { /* discard */
        }
    }
    if (cbm_pclose(fp) != 0) {
        free(buf);
        return false; /* not a git repo, or git failed */
    }
    buf[len] = '\0';
    if (is_clean) {
        *is_clean = (len == 0); /* empty porcelain listing == pristine tree */
    }

    uint64_t h = FNV_OFFSET_BASIS;
    fnv_bytes(&h, buf, len);

    /* Walk the NUL-separated records and fold each path's stat. */
    for (size_t i = 0; i < len;) {
        const char *rec = buf + i;
        size_t rlen = strlen(rec);
        /* "XY <path>" — 3-char prefix. Shorter records are malformed. */
        if (rlen > 3) {
            fold_path_stat(&h, root_path, rec + 3);
        }
        i += rlen + 1;
        /* Rename/copy: skip the trailing bare old-path field (see above). */
        if (rlen > 0 && (rec[0] == 'R' || rec[0] == 'C') && i < len) {
            i += strlen(buf + i) + 1;
        }
    }

    free(buf);
    *hash = h;
    return true;
}

int cbm_index_state_token(const char *root_path, char *out, size_t out_size, bool *is_clean) {
    if (out && out_size) {
        out[0] = '\0';
    }
    if (is_clean) {
        *is_clean = false;
    }
    if (!root_path || !root_path[0] || !out || out_size < CBM_SZ_128) {
        return CBM_NOT_FOUND;
    }
    /* All commands go through popen — refuse metacharacter paths outright
     * (same guard as cbm_watcher_watch). */
    if (!cbm_validate_shell_arg(root_path)) {
        return CBM_NOT_FOUND;
    }

    char cmd[CBM_SZ_1K];
    char head[CBM_SZ_64] = "nohead"; /* valid state: repo with no commits yet */

    snprintf(cmd, sizeof(cmd), "git -C \"%s\" rev-parse HEAD 2>%s", root_path, GATE_NULDEV);
    FILE *fp = cbm_popen(cmd, "r");
    if (!fp) {
        return CBM_NOT_FOUND;
    }
    if (fgets(head, sizeof(head), fp)) {
        size_t len = strlen(head);
        while (len > 0 && (head[len - 1] == '\n' || head[len - 1] == '\r')) {
            head[--len] = '\0';
        }
        if (len == 0) {
            snprintf(head, sizeof(head), "nohead");
        }
    }
    (void)cbm_pclose(fp);

    /* Working-tree fingerprint: the full porcelain listing plus a per-file
     * content signature, not merely "is anything dirty". This is the core of
     * the #45 fix — dirty is not a change signal; a *different* dirty state is. */
    uint64_t fp_hash = 0;
    if (!hash_worktree_state(root_path, &fp_hash, is_clean)) {
        return CBM_NOT_FOUND; /* not a git repo (status failed) */
    }

#if !defined(_WIN32)
    /* Fold in submodule dirt (invisible to the parent's porcelain output).
     * POSIX-only, same rationale as the watcher's original check. */
    uint64_t sub_hash = 0;
    bool sub_empty = true;
    int sublen = snprintf(cmd, sizeof(cmd),
                          "git --no-optional-locks -C '%s' submodule foreach --quiet --recursive "
                          "'git status --porcelain --untracked-files=normal 2>/dev/null' "
                          "2>/dev/null",
                          root_path);
    /* Truncating here can strip the closing quote, leaving an unterminated
     * string that makes the shell spew a parse error to the server's stderr on
     * every single poll. Skip the submodule probe instead. */
    if (sublen > 0 && (size_t)sublen < sizeof(cmd) && hash_cmd_output(cmd, &sub_hash, &sub_empty)) {
        fp_hash ^= sub_hash * FNV_PRIME;
        if (is_clean && !sub_empty) {
            *is_clean = false; /* parent looks pristine but a submodule is dirty */
        }
    }
#endif

    snprintf(out, out_size, "%s|%016llx", head, (unsigned long long)fp_hash);
    return 0;
}

/* ── Shared state file ──────────────────────────────────────────── */

bool cbm_index_gate_is_fresh(const char *project_name, const char *token) {
    if (!token || !token[0]) {
        return false;
    }
    char path[CBM_SZ_1K];
    if (!gate_path(project_name, ".state", path, sizeof(path))) {
        return false;
    }
#ifndef _WIN32
    /* O_NOFOLLOW|O_NONBLOCK: a symlink or FIFO planted at this well-known path
     * must not redirect the read or block the poll thread forever. */
    int rfd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (rfd < 0) {
        return false;
    }
    struct stat rst;
    if (fstat(rfd, &rst) != 0 || !S_ISREG(rst.st_mode)) {
        (void)close(rfd);
        return false; /* only a regular file is valid state */
    }
    FILE *f = fdopen(rfd, "rb");
    if (!f) {
        (void)close(rfd);
        return false;
    }
#else
    FILE *f = cbm_fopen(path, "rb");
    if (!f) {
        return false;
    }
#endif
    char stored[CBM_SZ_256] = {0};
    size_t n = fread(stored, 1, sizeof(stored) - 1, f);
    (void)fclose(f);
    stored[n] = '\0';
    /* Trim trailing newline, if a curious human edited the file. */
    while (n > 0 && (stored[n - 1] == '\n' || stored[n - 1] == '\r')) {
        stored[--n] = '\0';
    }
    return strcmp(stored, token) == 0;
}

static void gate_write_state(const char *project_name, const char *token) {
    char path[CBM_SZ_1K];
    char tmp[CBM_SZ_1K];
    if (!gate_path(project_name, ".state", path, sizeof(path))) {
        return;
    }
    /* PID-suffixed temp name: a fixed "<project>.state.tmp" is a predictable
     * target an attacker can pre-plant as a symlink (arbitrary file overwrite)
     * or a FIFO (blocks the writer forever). */
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)cbm_getpid());
    if (n <= 0 || (size_t)n >= sizeof(tmp)) {
        return;
    }
#ifndef _WIN32
    /* O_NOFOLLOW|O_EXCL: refuse to write through a symlink or reuse a planted
     * file. cbm_fopen cannot express these, so open() directly here. */
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        return;
    }
    FILE *f = fdopen(fd, "wb");
    if (!f) {
        (void)close(fd);
        (void)cbm_unlink(tmp);
        return;
    }
#else
    FILE *f = cbm_fopen(tmp, "wb");
    if (!f) {
        return;
    }
#endif
    size_t len = strlen(token);
    bool ok = fwrite(token, 1, len, f) == len;
    ok = (fclose(f) == 0) && ok;
    if (!ok) {
        (void)cbm_unlink(tmp);
        return;
    }
#ifdef _WIN32
    /* rename() fails over an existing dest on Windows; the lock holder is
     * the sole writer, so unlink-then-rename cannot race another writer. */
    (void)cbm_unlink(path);
#endif
    if (rename(tmp, path) != 0) {
        (void)cbm_unlink(tmp);
    }
}

/* ── Lock acquire / release ─────────────────────────────────────── */

cbm_index_gate_t *cbm_index_gate_try_acquire(const char *project_name, bool *busy) {
    if (busy) {
        *busy = false;
    }
    char path[CBM_SZ_1K];
    if (!gate_path(project_name, ".lock", path, sizeof(path))) {
        return NULL; /* unusable gate → caller proceeds ungated */
    }

    cbm_index_gate_t *g = calloc(1, sizeof(*g));
    if (!g) {
        return NULL;
    }
    snprintf(g->project_name, sizeof(g->project_name), "%s", project_name);

#ifdef _WIN32
    /* dwShareMode 0: any second opener fails while we hold the handle —
     * the handle itself is the lock. Auto-released on process death. */
    g->handle = CreateFileA(path, GENERIC_WRITE, 0, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (g->handle != INVALID_HANDLE_VALUE) {
        return g;
    }
    if (busy && GetLastError() == ERROR_SHARING_VIOLATION) {
        *busy = true;
    }
    free(g);
    return NULL;
#else
    /* O_NOFOLLOW so a planted symlink cannot redirect the lock (and the empty
     * file we create) to an arbitrary path. 0600 to match the locks dir. */
    g->fd = open(path, O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (g->fd < 0) {
        free(g);
        return NULL;
    }
    /* flock: advisory, per open-file-description, auto-released when the
     * holder dies — a SIGKILLed indexer can never wedge peers. */
    if (flock(g->fd, LOCK_EX | LOCK_NB) != 0) {
        if (busy && (errno == EWOULDBLOCK || errno == EAGAIN || errno == EINTR)) {
            *busy = true;
        }
        (void)close(g->fd);
        free(g);
        return NULL;
    }
    return g;
#endif
}

void cbm_index_gate_release(cbm_index_gate_t *g) {
    if (!g) {
        return;
    }
#ifdef _WIN32
    CloseHandle(g->handle);
#else
    (void)flock(g->fd, LOCK_UN);
    (void)close(g->fd);
#endif
    free(g);
}

void cbm_index_gate_forget(const char *project_name) {
    char path[CBM_SZ_1K];
    if (!gate_path(project_name, ".state", path, sizeof(path))) {
        return;
    }
    /* Take the lock first where we can: an indexing peer commits its token on
     * completion, which would resurrect the state we are deleting. Holding the
     * lock closes that window. If a peer holds it we unlink anyway — the DB is
     * going regardless, and a stale marker is worse than a redundant index. */
    bool busy = false;
    cbm_index_gate_t *g = cbm_index_gate_try_acquire(project_name, &busy);
    (void)cbm_unlink(path);
    if (g) {
        cbm_index_gate_release(g);
    } else if (busy) {
        cbm_log_warn("gate.forget.peer_active", "project", project_name);
    }
    /* The .lock file itself is intentionally left: a peer may hold it right
     * now, and an empty lockfile carries no staleness of its own. */
}

void cbm_index_gate_commit(cbm_index_gate_t *g, const char *token) {
    if (!g) {
        return;
    }
    if (token && token[0]) {
        gate_write_state(g->project_name, token);
    }
    cbm_index_gate_release(g);
}
