/* netfs_server.c — standalone NetFS daemon (headless).
 *
 * Serves a folder over the netfs wire protocol (PROTOCOL.md v1, shared with
 * libwup's netfs.c on the GamePad). C port of the reference
 * tools/netfs-server/netfs_server.py: same framing, limits, errno replies and
 * path sandbox. POSIX/Linux only.
 *
 *   netfs-server --root DIR [--host 0.0.0.0] [--port 8734]
 *                [--token SECRET] [--read-write]
 *                [--control-socket PATH] [--daemon]
 *
 * --control-socket exposes a tiny line protocol for the GTK companion app:
 *   "ping"  -> "pong"
 *   "stats" -> "clients=N handles=N rx=N tx=N root=PATH"
 *   "stop"  -> "bye" then graceful shutdown
 * Without it the daemon is pure headless. SIGTERM/SIGINT also stop it.
 * The traffic is NOT encrypted: trusted LAN only. */
#include "netfs_server.h"
#include "build_info.h"
#include <gio/gio.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define VER            1
#define CMD_AUTH       1
#define CMD_PING       2
#define CMD_STAT       3
#define CMD_OPENDIR    4
#define CMD_READDIR    5
#define CMD_FREEDIR    6
#define CMD_OPEN       7
#define CMD_READ       8
#define CMD_CLOSE      9
#define CMD_WRITE      10
#define CMD_DELETE     11

#define T_REG 0
#define T_DIR 1

#define MAX_PATH     512
#define MAX_PAYLOAD  (1u << 20)      /* 1 MiB per message */
#define MAX_READ     (256 * 1024)    /* one READ at a time */
#define MAX_READDIR  512             /* entries per READDIR answer */
#define IO_TIMEOUT_S 30              /* seconds of silence tolerated */
#define HDR_SIZE     8               /* cmd u8, ver u8, rsv u16, len u32 (LE) */
#define MAX_HANDLES  256
#define PATHBUF      4096

typedef struct {
    guint id;
    int   fd;
} Handle;

typedef struct Conn {
    int         fd;
    gboolean    authed;
    Handle      handles[MAX_HANDLES];
    guint       next_id;
    GHashTable *dirs;                 /* cookie -> DIR* */
    struct Conn *next;
} Conn;

struct NetfsServer {
    char     *root;                   /* realpath'd share root */
    char     *host;
    int       port;
    char     *token;                  /* NULL when no auth */
    gboolean  read_write;
    char     *control_path;           /* NULL = no control socket */

    int       listen_fd;
    pthread_t accept_thr;
    volatile int accept_run;
    int       accept_up;
    int       ctrl_fd;
    pthread_t ctrl_thr;
    volatile int ctrl_run;
    int       ctrl_up;

    GMutex    lock;
    Conn     *conns;                  /* live client list (lock-protected) */
    guint     open_handles;
    guint64   bytes_read;
    guint64   bytes_written;
};

/* ---- little helpers ----------------------------------------------------- */

static uint32_t rd32(const guint8 *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const guint8 *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | p[i];
    return v;
}
static void wr32(guint8 *p, uint32_t v)
{
    p[0] = v & 0xff; p[1] = (v >> 8) & 0xff;
    p[2] = (v >> 16) & 0xff; p[3] = (v >> 24) & 0xff;
}
static void wr64(guint8 *p, uint64_t v)
{
    for (int i = 0; i < 8; ++i) { p[i] = v & 0xff; v >>= 8; }
}

static FILE *log_fp;    /* optional --log file, mirrors stderr */

static int open_log_file(const char *path)
{
    if (!path || !*path) return -1;
    char *dir = g_path_get_dirname(path);
    if (dir && *dir && *dir != '.') g_mkdir_with_parents(dir, 0755);
    g_free(dir);
    struct stat st;
    const char *mode = "a";
    if (stat(path, &st) == 0 && st.st_size > (1 << 20)) mode = "w"; /* rotate >1MiB */
    log_fp = fopen(path, mode);
    return log_fp ? 0 : -1;
}

static void log_line(const char *fmt, ...)
{
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    fputs("netfs-server: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    if (log_fp) {
        fputs("netfs-server: ", log_fp);
        vfprintf(log_fp, fmt, ap2);
        fputc('\n', log_fp);
        fflush(log_fp);
    }
    va_end(ap2);
    va_end(ap);
}

/* ---- transport ---------------------------------------------------------- */

static int sock_recv_all(int fd, guint8 *buf, gsize n)
{
    gsize got = 0;
    while (got < n) {
        ssize_t r = recv(fd, buf + got, n - got, 0);
        if (r <= 0) return -1;
        got += (gsize)r;
    }
    return 0;
}

static gboolean sock_write_all(int fd, const guint8 *buf, gsize n)
{
    while (n) {
        ssize_t w = send(fd, buf, n, MSG_NOSIGNAL);
        if (w <= 0) return FALSE;
        buf += w;
        n -= (gsize)w;
    }
    return TRUE;
}

/* Read one framed request. Returns malloc'd payload + length via *len_out,
 * or NULL on close/protocol error (*proto_error carries the errno to report,
 * 0 for a clean close). */
static guint8 *conn_read_request(Conn *c, guint8 *cmd_out, gsize *len_out,
                                 int *proto_error)
{
    guint8 hdr[HDR_SIZE];
    if (sock_recv_all(c->fd, hdr, HDR_SIZE) < 0) return NULL;
    guint8 cmd = hdr[0], ver = hdr[1];
    uint32_t len = rd32(hdr + 4);
    *cmd_out = cmd;
    *len_out = 0;
    if (ver != VER) { *proto_error = EPROTONOSUPPORT; return NULL; }
    if (len > MAX_PAYLOAD) { *proto_error = EFBIG; return NULL; }
    guint8 *payload = g_malloc(len ? len : 1);
    *len_out = len;
    if (len && sock_recv_all(c->fd, payload, len) < 0) {
        g_free(payload);
        *len_out = 0;
        return NULL;
    }
    return payload;
}

static void conn_reply(Conn *c, int status, const guint8 *payload, gsize len)
{
    guint8 hdr[HDR_SIZE];
    hdr[0] = (guint8)status;
    hdr[1] = VER;
    hdr[2] = hdr[3] = 0;
    wr32(hdr + 4, (uint32_t)len);
    if (!sock_write_all(c->fd, hdr, HDR_SIZE)) return;
    if (len) sock_write_all(c->fd, payload, len);
}

/* ---- path safety --------------------------------------------------------
 * Mirrors Python resolve(): path must start with '/', be <= MAX_PATH, contain
 * no NUL; the realpath must stay inside the share root. */
static char *resolve_path(NetfsServer *srv, const char *path, gboolean for_create)
{
    errno = ENOENT;
    if (!path || path[0] != '/' || strlen(path) > MAX_PATH)
        return NULL;
    /* Lexical check first (os.path.realpath in Python does not require the
     * path to exist): a '..' that climbs above the root is EACCES even when
     * the escaped target does not exist. */
    {
        int depth = 0;
        const char *p = path + 1;
        while (*p) {
            while (*p == '/') ++p;
            const char *start = p;
            while (*p && *p != '/') ++p;
            gsize cl = (gsize)(p - start);
            if (cl == 1 && start[0] == '.') continue;
            if (cl == 2 && start[0] == '.' && start[1] == '.') {
                if (depth == 0) { errno = EACCES; return NULL; }
                --depth;
                continue;
            }
            ++depth;
        }
    }
    char joined[PATHBUF];
    int n = snprintf(joined, sizeof joined, "%s/%s", srv->root, path + 1);
    if (n < 0 || (size_t)n >= sizeof joined) return NULL;

    char resolved[PATHBUF];
    if (realpath(joined, resolved)) {
        size_t rl = strlen(srv->root);
        if (strcmp(resolved, srv->root) == 0 ||
            (strncmp(resolved, srv->root, rl) == 0 && resolved[rl] == '/'))
            return g_strdup(resolved);
        errno = EACCES;                 /* escaped the root */
        return NULL;
    }
    if (!for_create) return NULL;
    /* creating a new file: resolve the parent directory instead */
    char *slash = strrchr(joined, '/');
    if (!slash || slash == joined) return NULL;
    char base[NAME_MAX + 1];
    snprintf(base, sizeof base, "%s", slash + 1);
    *slash = '\0';
    char parent[PATHBUF];
    if (!realpath(joined, parent)) return NULL;
    size_t rl = strlen(srv->root);
    if (strcmp(parent, srv->root) != 0 &&
        !(strncmp(parent, srv->root, rl) == 0 && parent[rl] == '/')) {
        errno = EACCES;
        return NULL;
    }
    size_t pl = strlen(parent), bl = strlen(base);
    if (pl + 1 + bl >= sizeof resolved) return NULL;
    memcpy(resolved, parent, pl);
    resolved[pl] = '/';
    memcpy(resolved + pl + 1, base, bl + 1);
    return g_strdup(resolved);
}

static int open_read(NetfsServer *srv, const char *path)
{
    char *real = resolve_path(srv, path, FALSE);
    if (!real) return -1;               /* errno set by resolve_path */
    int fd = open(real, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    int e = errno;
    g_free(real);
    errno = e;
    return fd;
}

static int open_write(NetfsServer *srv, const char *path, guint8 flags)
{
    if (!srv->read_write) { errno = EROFS; return -1; }
    char *real = resolve_path(srv, path, (flags & 2) != 0);
    if (!real) return -1;               /* errno set by resolve_path */
    int mode = O_WRONLY | O_NOFOLLOW | O_CLOEXEC;
    if (flags & 2) mode |= O_CREAT | O_TRUNC;
    int fd = open(real, mode, 0644);
    int e = errno;
    g_free(real);
    errno = e;
    return fd;
}

static int handle_lookup(Conn *c, guint hid)
{
    for (int i = 0; i < MAX_HANDLES; ++i)
        if (c->handles[i].id == hid) return c->handles[i].fd;
    return -1;
}

static int handle_free_slot(Conn *c)
{
    for (int i = 0; i < MAX_HANDLES; ++i)
        if (c->handles[i].id == 0) return i;
    return -1;
}

static void handle_drop(NetfsServer *srv, Conn *c, int slot)
{
    if (c->handles[slot].fd > 0) {
        close(c->handles[slot].fd);
        c->handles[slot].fd = 0;
        c->handles[slot].id = 0;
        g_mutex_lock(&srv->lock);
        if (srv->open_handles) --srv->open_handles;
        g_mutex_unlock(&srv->lock);
    }
}

/* ---- commands -----------------------------------------------------------
 * Each fills *out (a fresh GByteArray) on success and returns 0; otherwise
 * returns the errno-style status. */

static int cmd_auth(NetfsServer *srv, Conn *c, const guint8 *p, gsize n)
{
    if (!srv->token) return 0;
    guint8 tlen = n ? p[0] : 0;
    gsize toklen = tlen <= n - 1 ? tlen : 0;
    if (strlen(srv->token) == toklen &&
        (toklen == 0 || memcmp(p + 1, srv->token, toklen) == 0)) {
        c->authed = TRUE;
        return 0;
    }
    return EACCES;
}

static int cmd_stat(NetfsServer *srv, const guint8 *p, gsize n, GByteArray **out)
{
    char path[MAX_PATH + 1];
    gsize plen = n;
    while (plen && p[plen - 1] == '\0') --plen;
    if (plen > MAX_PATH) plen = MAX_PATH;
    memcpy(path, p, plen);
    path[plen] = '\0';
    char *real = resolve_path(srv, path, FALSE);
    if (!real) return errno;
    struct stat st;
    int rc = stat(real, &st);
    int e = errno;
    g_free(real);
    if (rc < 0) return e ? e : ENOENT;
    GByteArray *b = g_byte_array_new();
    guint8 h[9];
    h[0] = S_ISDIR(st.st_mode) ? T_DIR : T_REG;
    wr64(h + 1, S_ISDIR(st.st_mode) ? 0 : (uint64_t)st.st_size);
    g_byte_array_append(b, h, sizeof h);
    *out = b;
    return 0;
}

static int cmd_opendir(NetfsServer *srv, const guint8 *p, gsize n,
                       Conn *c, GByteArray **out)
{
    char path[MAX_PATH + 1];
    gsize plen = n;
    while (plen && p[plen - 1] == '\0') --plen;
    if (plen > MAX_PATH) plen = MAX_PATH;
    memcpy(path, p, plen);
    path[plen] = '\0';
    char *real = resolve_path(srv, path, FALSE);
    if (!real) return errno;
    DIR *d = opendir(real);
    int e = errno;
    g_free(real);
    if (!d) return e ? e : ENOENT;
    guint cookie = ++c->next_id;
    if (cookie == 0) cookie = ++c->next_id;
    g_hash_table_insert(c->dirs, GUINT_TO_POINTER(cookie), d);
    GByteArray *b = g_byte_array_new();
    guint8 t[4];
    wr32(t, cookie);
    g_byte_array_append(b, t, 4);
    *out = b;
    return 0;
}

static int cmd_readdir(Conn *c, const guint8 *p, gsize n, GByteArray **out)
{
    if (n < 8) return EINVAL;
    guint cookie = rd32(p);
    uint32_t want = rd32(p + 4);
    if (want == 0 || want > MAX_READDIR) want = MAX_READDIR;
    DIR *d = g_hash_table_lookup(c->dirs, GUINT_TO_POINTER(cookie));
    if (!d) return EBADF;
    GByteArray *b = g_byte_array_new();
    guint count = 0;
    struct dirent *de = NULL;
    while (count < want && (de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        gsize nl = strlen(de->d_name);
        if (nl > 255) continue;
        struct stat st;
        if (fstatat(dirfd(d), de->d_name, &st, AT_SYMLINK_NOFOLLOW) < 0)
            continue;
        guint8 eh[10];
        eh[0] = (guint8)nl;
        eh[1] = S_ISDIR(st.st_mode) ? T_DIR : T_REG;
        wr64(eh + 2, S_ISDIR(st.st_mode) ? 0 : (uint64_t)st.st_size);
        g_byte_array_append(b, eh, sizeof eh);
        g_byte_array_append(b, (const guint8 *)de->d_name, nl);
        ++count;
    }
    /* de == NULL means readdir hit end-of-dir: exhausted. count == want means
     * the client must call again (next=cookie), matching Python semantics —
     * an exactly-full last page yields one extra empty page with next=0. */
    guint32 next;
    if (de == NULL) {
        next = 0;
        g_hash_table_remove(c->dirs, GUINT_TO_POINTER(cookie));
        closedir(d);
    } else {
        next = cookie;
    }
    guint8 t[4];
    wr32(t, next);
    g_byte_array_append(b, t, 4);
    *out = b;
    return 0;
}

static int cmd_freedir(Conn *c, const guint8 *p, gsize n)
{
    if (n >= 4) {
        guint cookie = rd32(p);
        DIR *d = g_hash_table_lookup(c->dirs, GUINT_TO_POINTER(cookie));
        if (d) {
            g_hash_table_remove(c->dirs, GUINT_TO_POINTER(cookie));
            closedir(d);
        }
    }
    return 0;
}

static int cmd_open(NetfsServer *srv, Conn *c, const guint8 *p, gsize n,
                    GByteArray **out)
{
    if (!n) return EINVAL;
    guint8 flags = p[n - 1];
    char path[MAX_PATH + 1];
    gsize plen = n - 1;
    while (plen && p[plen - 1] == '\0') --plen;
    if (plen > MAX_PATH) plen = MAX_PATH;
    memcpy(path, p, plen);
    path[plen] = '\0';
    int fd = (flags & 1) ? open_write(srv, path, flags)
                         : open_read(srv, path);
    if (fd < 0) return errno;
    int slot = handle_free_slot(c);
    if (slot < 0) { close(fd); return EMFILE; }
    guint hid = ++c->next_id;
    if (hid == 0) hid = ++c->next_id;
    c->handles[slot].id = hid;
    c->handles[slot].fd = fd;
    struct stat st;
    guint8 typ = T_REG;
    uint64_t size = 0;
    if (fstat(fd, &st) == 0) {
        if (S_ISDIR(st.st_mode)) typ = T_DIR;
        else if (S_ISREG(st.st_mode)) size = (uint64_t)st.st_size;
    }
    GByteArray *b = g_byte_array_new();
    guint8 h[13];
    wr32(h, hid);
    h[4] = typ;
    wr64(h + 5, size);
    g_byte_array_append(b, h, sizeof h);
    g_mutex_lock(&srv->lock);
    ++srv->open_handles;
    g_mutex_unlock(&srv->lock);
    *out = b;
    return 0;
}

static int cmd_read(NetfsServer *srv, Conn *c, const guint8 *p, gsize n,
                    GByteArray **out)
{
    if (n < 16) return EINVAL;
    guint hid = rd32(p);
    uint64_t off = rd64(p + 4);
    uint32_t ln = rd32(p + 12);
    if (ln > MAX_READ) ln = MAX_READ;
    int fd = handle_lookup(c, hid);
    if (fd < 0) return EBADF;
    guint8 *buf = g_malloc(ln ? ln : 1);
    ssize_t r = pread(fd, buf, ln, (off_t)off);
    if (r < 0) {
        int e = errno;
        g_free(buf);
        return e ? e : EIO;
    }
    GByteArray *b = g_byte_array_new();
    g_byte_array_append(b, buf, (guint)r);
    g_free(buf);
    g_mutex_lock(&srv->lock);
    srv->bytes_read += (guint64)r;
    g_mutex_unlock(&srv->lock);
    (void)srv;
    *out = b;
    return 0;
}

static int cmd_write(NetfsServer *srv, Conn *c, const guint8 *p, gsize n)
{
    if (n < 12) return EINVAL;
    guint hid = rd32(p);
    uint64_t off = rd64(p + 4);
    int fd = handle_lookup(c, hid);
    if (fd < 0) return EBADF;
    const guint8 *data = p + 12;
    gsize dlen = n - 12;
    if (dlen) {
        ssize_t w = pwrite(fd, data, dlen, (off_t)off);
        if (w < 0) return errno ? errno : EIO;
        g_mutex_lock(&srv->lock);
        srv->bytes_written += (guint64)w;
        g_mutex_unlock(&srv->lock);
    }
    return 0;
}

static int cmd_close(NetfsServer *srv, Conn *c, const guint8 *p, gsize n)
{
    if (n >= 4) {
        guint hid = rd32(p);
        for (int i = 0; i < MAX_HANDLES; ++i)
            if (c->handles[i].id == hid) { handle_drop(srv, c, i); break; }
    }
    return 0;
}

static int cmd_delete(NetfsServer *srv, const guint8 *p, gsize n)
{
    char path[MAX_PATH + 1];
    gsize plen = n;
    while (plen && p[plen - 1] == '\0') --plen;
    if (plen > MAX_PATH) plen = MAX_PATH;
    memcpy(path, p, plen);
    path[plen] = '\0';
    char *real = resolve_path(srv, path, FALSE);
    if (!real) return errno;
    if (remove(real) < 0) {
        int e = errno;
        if (e == EISDIR || e == EPERM) {
            if (rmdir(real) < 0) e = errno;
            else e = 0;
        }
        g_free(real);
        return e;
    }
    g_free(real);
    return 0;
}

static int dispatch(NetfsServer *srv, Conn *c, guint8 cmd,
                    const guint8 *p, gsize n, GByteArray **out)
{
    if (cmd == CMD_AUTH) return cmd_auth(srv, c, p, n);
    if (!c->authed) return EPERM;
    switch (cmd) {
    case CMD_PING:     return 0;
    case CMD_STAT:     return cmd_stat(srv, p, n, out);
    case CMD_OPENDIR:  return cmd_opendir(srv, p, n, c, out);
    case CMD_READDIR:  return cmd_readdir(c, p, n, out);
    case CMD_FREEDIR:  cmd_freedir(c, p, n); return 0;
    case CMD_OPEN:     return cmd_open(srv, c, p, n, out);
    case CMD_READ:     return cmd_read(srv, c, p, n, out);
    case CMD_CLOSE:    cmd_close(srv, c, p, n); return 0;
    case CMD_WRITE:    return srv->read_write ? cmd_write(srv, c, p, n) : EROFS;
    case CMD_DELETE:   return srv->read_write ? cmd_delete(srv, p, n) : EROFS;
    default:           return ENOSYS;
    }
}

/* ---- client thread ------------------------------------------------------ */

typedef struct {
    NetfsServer *srv;
    Conn        *conn;
} ClientJob;

static void conn_free(NetfsServer *srv, Conn *c)
{
    g_mutex_lock(&srv->lock);
    Conn **pp = &srv->conns;
    while (*pp && *pp != c) pp = &(*pp)->next;
    if (*pp) *pp = c->next;
    g_mutex_unlock(&srv->lock);
    for (int i = 0; i < MAX_HANDLES; ++i)
        if (c->handles[i].id) handle_drop(srv, c, i);
    GHashTableIter it;
    gpointer k, v;
    g_hash_table_iter_init(&it, c->dirs);
    while (g_hash_table_iter_next(&it, &k, &v)) closedir((DIR *)v);
    g_hash_table_destroy(c->dirs);
    close(c->fd);
    g_free(c);
}

static void *client_main(void *arg)
{
    ClientJob *job = arg;
    NetfsServer *srv = job->srv;
    Conn *c = job->conn;
    g_free(job);

    struct timeval tv = { IO_TIMEOUT_S, 0 };
    setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    int one = 1;
    setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

    for (;;) {
        guint8 cmd = 0;
        gsize plen = 0;
        int proto_error = 0;
        guint8 *payload = conn_read_request(c, &cmd, &plen, &proto_error);
        if (!payload) {
            if (proto_error) {
                conn_reply(c, proto_error, NULL, 0);
                g_usleep(50000);           /* let the error reach the peer */
            }
            break;
        }
        GByteArray *out = NULL;
        int status = dispatch(srv, c, cmd, payload, plen, &out);
        g_free(payload);
        if (status == 0 && out) {
            conn_reply(c, 0, out->data, out->len);
            g_byte_array_free(out, TRUE);
        } else {
            if (out) g_byte_array_free(out, TRUE);
            conn_reply(c, status, NULL, 0);
        }
    }
    conn_free(srv, c);
    return NULL;
}

static void *accept_loop(void *arg)
{
    NetfsServer *srv = arg;
    while (srv->accept_run) {
        struct sockaddr_storage ss;
        socklen_t sl = sizeof ss;
        int fd = accept(srv->listen_fd, (struct sockaddr *)&ss, &sl);
        if (fd < 0) {
            if (srv->accept_run) g_usleep(100000);
            continue;
        }
        Conn *c = g_new0(Conn, 1);
        c->fd = fd;
        c->dirs = g_hash_table_new(g_direct_hash, g_direct_equal);
        c->authed = srv->token == NULL;
        g_mutex_lock(&srv->lock);
        c->next = srv->conns;
        srv->conns = c;
        g_mutex_unlock(&srv->lock);

        ClientJob *job = g_new(ClientJob, 1);
        job->srv = srv;
        job->conn = c;
        pthread_t thr;
        if (pthread_create(&thr, NULL, client_main, job) == 0)
            pthread_detach(thr);
        else {
            g_free(job);
            conn_free(srv, c);
        }
    }
    return NULL;
}

/* ---- control socket (GTK companion) -------------------------------------
 * Line protocol on a Unix domain socket: ping / stats / stop. */

static void control_stats(NetfsServer *srv, char *buf, gsize n)
{
    guint clients = 0, handles = 0;
    guint64 rx = 0, tx = 0;
    g_mutex_lock(&srv->lock);
    for (Conn *c = srv->conns; c; c = c->next) ++clients;
    handles = srv->open_handles;
    rx = srv->bytes_read;
    tx = srv->bytes_written;
    g_mutex_unlock(&srv->lock);
    snprintf(buf, n, "clients=%u handles=%u rx=%llu tx=%llu root=%s\n",
             clients, handles, (unsigned long long)rx,
             (unsigned long long)tx, srv->root);
}

static gboolean control_write_all(int fd, const char *s)
{
    gsize n = strlen(s);
    while (n) {
        ssize_t w = send(fd, s, n, MSG_NOSIGNAL);
        if (w <= 0) return FALSE;
        s += w;
        n -= (gsize)w;
    }
    return TRUE;
}

static void *control_main(void *arg)
{
    NetfsServer *srv = arg;
    while (srv->ctrl_run) {
        struct sockaddr_un ss;
        socklen_t sl = sizeof ss;
        int fd = accept(srv->ctrl_fd, (struct sockaddr *)&ss, &sl);
        if (fd < 0) {
            if (srv->ctrl_run) g_usleep(100000);
            continue;
        }
        /* one command per connection, then close */
        char line[256];
        gsize got = 0;
        for (;;) {
            ssize_t r = recv(fd, line + got, sizeof line - 1 - got, 0);
            if (r <= 0) break;
            got += (gsize)r;
            if (memchr(line, '\n', got)) break;
            if (got >= sizeof line - 1) break;
        }
        line[got] = '\0';
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        if (!strcmp(line, "ping")) {
            control_write_all(fd, "pong\n");
        } else if (!strcmp(line, "stats")) {
            char out[PATHBUF + 128];
            control_stats(srv, out, sizeof out);
            control_write_all(fd, out);
        } else if (!strcmp(line, "stop")) {
            control_write_all(fd, "bye\n");
            /* Cannot join ourselves: shut the listeners down and exit —
             * the process is dedicated to this daemon. */
            g_mutex_lock(&srv->lock);
            srv->accept_run = 0;
            srv->ctrl_run = 0;
            g_mutex_unlock(&srv->lock);
            if (srv->listen_fd >= 0) shutdown(srv->listen_fd, SHUT_RDWR);
            if (srv->ctrl_fd >= 0) shutdown(srv->ctrl_fd, SHUT_RDWR);
            g_mutex_lock(&srv->lock);
            for (Conn *c = srv->conns; c; c = c->next)
                shutdown(c->fd, SHUT_RDWR);
            g_mutex_unlock(&srv->lock);
            if (srv->control_path) unlink(srv->control_path);
            _exit(0);
        } else {
            control_write_all(fd, "error unknown command\n");
        }
        close(fd);
        if (!strcmp(line, "stop")) break;
    }
    return NULL;
}

/* ---- lifecycle ---------------------------------------------------------- */

NetfsServer *netfs_server_new(const char *root, const char *host, int port,
                              const char *token, gboolean read_write,
                              GError **error)
{
    char resolved[PATHBUF];
    if (!root || !*root || !realpath(root, resolved) ||
        access(resolved, R_OK | X_OK) != 0) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                    "root is not a readable directory: %s", root ? root : "(null)");
        return NULL;
    }
    struct stat st;
    if (stat(resolved, &st) < 0 || !S_ISDIR(st.st_mode)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                    "root is not a directory: %s", resolved);
        return NULL;
    }
    NetfsServer *srv = g_new0(NetfsServer, 1);
    srv->root = g_strdup(resolved);
    srv->host = g_strdup(host && *host ? host : "127.0.0.1");
    srv->port = port > 0 ? port : 8734;
    srv->token = token && *token ? g_strdup(token) : NULL;
    srv->read_write = read_write;
    srv->listen_fd = -1;
    srv->ctrl_fd = -1;
    g_mutex_init(&srv->lock);
    return srv;
}

static int open_listener(NetfsServer *srv, GError **error)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
                    "socket: %s", strerror(errno));
        return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)srv->port);
    if (inet_pton(AF_INET, srv->host, &sa.sin_addr) != 1) {
        close(fd);
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                    "invalid host address: %s", srv->host);
        return -1;
    }
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) < 0 ||
        listen(fd, 8) < 0) {
        int e = errno;
        close(fd);
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(e),
                    "cannot listen on %s:%d: %s", srv->host, srv->port,
                    strerror(e));
        return -1;
    }
    return fd;
}

static int open_control(NetfsServer *srv)
{
    if (!srv->control_path) return 0;
    unlink(srv->control_path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    if (strlen(srv->control_path) >= sizeof sa.sun_path) {
        close(fd);
        errno = ENAMETOOLONG;
        return -1;
    }
    strcpy(sa.sun_path, srv->control_path);
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) < 0 ||
        listen(fd, 4) < 0) {
        close(fd);
        return -1;
    }
    chmod(srv->control_path, 0600);
    return fd;
}

gboolean netfs_server_start(NetfsServer *srv, GError **error)
{
    if (!srv) return FALSE;
    if (srv->listen_fd >= 0) return TRUE;    /* already running */
    srv->listen_fd = open_listener(srv, error);
    if (srv->listen_fd < 0) return FALSE;
    srv->accept_run = 1;
    if (pthread_create(&srv->accept_thr, NULL, accept_loop, srv) != 0) {
        close(srv->listen_fd);
        srv->listen_fd = -1;
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                    "cannot start accept thread");
        return FALSE;
    }
    srv->accept_up = 1;
    srv->ctrl_fd = open_control(srv);
    if (srv->ctrl_fd >= 0) {
        srv->ctrl_run = 1;
        if (pthread_create(&srv->ctrl_thr, NULL, control_main, srv) == 0)
            srv->ctrl_up = 1;
        else
            srv->ctrl_run = 0;
    }
    return TRUE;
}

void netfs_server_stop(NetfsServer *srv)
{
    if (!srv) return;
    g_mutex_lock(&srv->lock);
    srv->accept_run = 0;
    srv->ctrl_run = 0;
    g_mutex_unlock(&srv->lock);
    if (srv->listen_fd >= 0) {
        shutdown(srv->listen_fd, SHUT_RDWR);
        close(srv->listen_fd);
        srv->listen_fd = -1;
    }
    if (srv->ctrl_fd >= 0) {
        shutdown(srv->ctrl_fd, SHUT_RDWR);
        close(srv->ctrl_fd);
        srv->ctrl_fd = -1;
    }
    if (srv->control_path) {
        unlink(srv->control_path);
        g_free(srv->control_path);
        srv->control_path = NULL;
    }
    /* Wake every client so its thread can exit. */
    g_mutex_lock(&srv->lock);
    for (Conn *c = srv->conns; c; c = c->next)
        shutdown(c->fd, SHUT_RDWR);
    g_mutex_unlock(&srv->lock);
    if (srv->accept_up) { pthread_join(srv->accept_thr, NULL); srv->accept_up = 0; }
    if (srv->ctrl_up) { pthread_join(srv->ctrl_thr, NULL); srv->ctrl_up = 0; }
}

void netfs_server_free(NetfsServer *srv)
{
    if (!srv) return;
    netfs_server_stop(srv);
    g_free(srv->root);
    g_free(srv->host);
    g_free(srv->token);
    g_free(srv->control_path);
    g_mutex_clear(&srv->lock);
    g_free(srv);
}

gboolean netfs_server_running(const NetfsServer *srv)
{
    return srv && srv->listen_fd >= 0;
}

const char *netfs_server_root(const NetfsServer *srv)
{
    return srv ? srv->root : NULL;
}

void netfs_server_stats(const NetfsServer *srv,
                        guint *clients, guint *open_handles,
                        guint64 *bytes_read, guint64 *bytes_written)
{
    guint cl = 0, hd = 0;
    guint64 rx = 0, tx = 0;
    if (srv) {
        g_mutex_lock((GMutex *)&srv->lock);
        for (Conn *c = srv->conns; c; c = c->next) ++cl;
        hd = srv->open_handles;
        rx = srv->bytes_read;
        tx = srv->bytes_written;
        g_mutex_unlock((GMutex *)&srv->lock);
    }
    if (clients) *clients = cl;
    if (open_handles) *open_handles = hd;
    if (bytes_read) *bytes_read = rx;
    if (bytes_written) *bytes_written = tx;
}

/* Set the control socket path before start (owned copy). */
void netfs_server_set_control(NetfsServer *srv, const char *path)
{
    g_free(srv->control_path);
    srv->control_path = path && *path ? g_strdup(path) : NULL;
}

/* ---- main --------------------------------------------------------------- */

static void usage(FILE *f)
{
    fprintf(f,
        "netfs-server — NetFS file server for the Wii U GamePad (/net)\n"
        "usage: netfs-server --root DIR [options]\n"
        "  --root DIR          folder to share (required)\n"
        "  --host ADDR         listen address (default 127.0.0.1)\n"
        "  --port N            TCP port (default 8734)\n"
        "  --token SECRET      shared secret; clients must AUTH first\n"
        "  --read-write        allow uploads (OPEN write / WRITE / DELETE)\n"
        "  --control-socket P  unix socket for the GTK companion (stats/stop)\n"
        "  --log FILE          also append log lines to FILE\n"
        "  --daemon            detach from the terminal\n"
        "  --version           print version + build hash and exit\n"
        "  -h, --help          this help\n");
}

int main(int argc, char **argv)
{
    const char *root = NULL, *host = "127.0.0.1", *token = NULL;
    const char *control = NULL, *log_path = NULL;
    int port = 8734;
    gboolean rw = FALSE, daemon = FALSE;

    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        const char *val = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--root") && val) { root = val; ++i; }
        else if (!strcmp(a, "--host") && val) { host = val; ++i; }
        else if (!strcmp(a, "--port") && val) { port = atoi(val); ++i; }
        else if (!strcmp(a, "--token") && val) { token = val; ++i; }
        else if (!strcmp(a, "--control-socket") && val) { control = val; ++i; }
        else if (!strcmp(a, "--log") && val) { log_path = val; ++i; }
        else if (!strcmp(a, "--read-write")) rw = TRUE;
        else if (!strcmp(a, "--daemon")) daemon = TRUE;
        else if (!strcmp(a, "--version")) {
            printf("netfs-server v%s (%s)\n", BUILD_VERSION, BUILD_GIT_HASH);
            return 0;
        }
        else if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(stdout); return 0; }
        else { usage(stderr); return 2; }
    }
    if (!root) { usage(stderr); return 2; }
    if (log_path) open_log_file(log_path);

    if (daemon) {
        if (fork() > 0) return 0;
        setsid();
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); if (dn > 2) close(dn); }
    }

    /* Block SIGTERM/SIGINT and wait for them with sigwait — no signal
     * handler, so netfs_server_stop() runs on the main thread safely. */
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigprocmask(SIG_BLOCK, &mask, NULL);
    signal(SIGPIPE, SIG_IGN);

    GError *error = NULL;
    NetfsServer *srv = netfs_server_new(root, host, port, token, rw, &error);
    if (!srv) {
        log_line("%s", error->message);
        g_error_free(error);
        return 1;
    }
    netfs_server_set_control(srv, control);
    if (!netfs_server_start(srv, &error)) {
        log_line("%s", error->message);
        g_error_free(error);
        netfs_server_free(srv);
        return 1;
    }
    if (strcmp(host, "127.0.0.1") && strcmp(host, "::1"))
        log_line("warning: listening on %s — the protocol is NOT encrypted; "
                 "keep it on a trusted LAN", host);
    log_line("serving %s on %s:%d%s%s",
             srv->root, srv->host, srv->port,
             srv->token ? " (token required)" : "",
             rw ? " (read-write)" : "");

    /* Park until SIGTERM/SIGINT (control "stop" exits the process itself). */
    int sig = 0;
    sigwait(&mask, &sig);
    netfs_server_stop(srv);
    netfs_server_free(srv);
    return 0;
}
