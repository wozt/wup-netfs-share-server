/* ctrl.c — see ctrl.h. */
#include "ctrl.h"
#include <gio/gio.h>
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

struct NetfsCtrl {
    char     *root;
    char     *host;
    int       port;
    char     *token;
    gboolean  read_write;
    char     *control_path;
    char     *log_path;             /* daemon --log file, for error tails */

    GPid      pid;              /* 0 = no child (or adopted headless) */
    CtrlState state;
    char     *error;
    GTimer   *started;          /* for the STARTING timeout */
    guint     stat_fails;       /* consecutive stats failures while RUNNING */
};

NetfsCtrl *ctrl_new(void)
{
    return g_new0(NetfsCtrl, 1);
}

static void ctrl_clear_error(NetfsCtrl *c)
{
    g_free(c->error);
    c->error = NULL;
}

void ctrl_set_config(NetfsCtrl *c, const char *root, const char *host,
                     int port, const char *token, gboolean read_write,
                     const char *control_path)
{
    g_free(c->root);        c->root = g_strdup(root);
    g_free(c->host);        c->host = g_strdup(host);
    c->port = port;
    g_free(c->token);       c->token = g_strdup(token);
    c->read_write = read_write;
    g_free(c->control_path); c->control_path = g_strdup(control_path);
}

void ctrl_free(NetfsCtrl *c)
{
    if (!c) return;
    ctrl_stop(c);
    g_free(c->root);
    g_free(c->host);
    g_free(c->token);
    g_free(c->control_path);
    g_free(c->log_path);
    g_free(c->error);
    if (c->started) g_timer_destroy(c->started);
    g_free(c);
}

const char *ctrl_find_server_binary(void)
{
    static char *found = NULL;
    static gboolean searched = FALSE;
    if (searched) return found;
    searched = TRUE;

    const char *env = g_getenv("NETFS_SERVER_BIN");
    if (env && *env && g_file_test(env, G_FILE_TEST_IS_EXECUTABLE)) {
        found = g_strdup(env);
        return found;
    }
    /* beside this executable (AppImage usr/bin layout) */
    char *self = g_file_read_link("/proc/self/exe", NULL);
    if (self) {
        char *dir = g_path_get_dirname(self);
        char *cand = g_build_filename(dir, "netfs-server", NULL);
        if (g_file_test(cand, G_FILE_TEST_IS_EXECUTABLE)) {
            found = cand;
            g_free(dir); g_free(self);
            return found;
        }
        g_free(cand);
        g_free(dir);
        g_free(self);
    }
    /* PATH lookup */
    gchar *which = g_find_program_in_path("netfs-server");
    if (which) { found = which; return found; }
    return NULL;
}

/* $XDG_CACHE_HOME/netfs-share/server.log (default ~/.cache/...). */
static char *server_log_path(void)
{
    const char *cache = g_getenv("XDG_CACHE_HOME");
    char *base = (cache && *cache) ? g_strdup(cache)
                                  : g_build_filename(g_get_home_dir(),
                                                     ".cache", NULL);
    char *dir = g_build_filename(base, "netfs-share", NULL);
    g_free(base);
    char *p = g_build_filename(dir, "server.log", NULL);
    g_free(dir);
    return p;
}

/* One unix-socket round trip: send `cmd`, read one line. NULL on failure. */
static char *control_query(const char *path, const char *cmd, gsize *len_out)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return NULL;
    struct timeval tv = { 0, 400000 };          /* 400 ms */
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof sa.sun_path) { close(fd); return NULL; }
    strcpy(sa.sun_path, path);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
        close(fd);
        return NULL;
    }
    gsize cl = strlen(cmd);
    if (send(fd, cmd, cl, MSG_NOSIGNAL) != (ssize_t)cl) { close(fd); return NULL; }
    char buf[4096];
    gsize got = 0;
    while (got < sizeof buf - 1) {
        ssize_t r = recv(fd, buf + got, sizeof buf - 1 - got, 0);
        if (r <= 0) break;
        got += (gsize)r;
        if (memchr(buf, '\n', got)) break;
    }
    close(fd);
    if (!got) return NULL;
    buf[got] = '\0';
    char *nl = strchr(buf, '\n');
    if (nl) *nl = '\0';
    if (len_out) *len_out = got;
    return g_strdup(buf);
}

gboolean ctrl_stats(NetfsCtrl *c, CtrlStats *out)
{
    memset(out, 0, sizeof *out);
    /* No state gate: ctrl_state() relies on this to detect STARTING->RUNNING. */
    if (!c->control_path) return FALSE;
    char *reply = control_query(c->control_path, "stats\n", NULL);
    if (!reply) return FALSE;
    /* clients=N handles=N rx=N tx=N root=PATH */
    unsigned long long v;
    char *p = reply;
    while (*p) {
        char *eq = strchr(p, '=');
        if (!eq) break;
        *eq = '\0';
        char *end = NULL;
        v = strtoull(eq + 1, &end, 10);
        if (!strcmp(p, "clients")) out->clients = (guint)v;
        else if (!strcmp(p, "handles")) out->handles = (guint)v;
        else if (!strcmp(p, "rx")) out->rx = v;
        else if (!strcmp(p, "tx")) out->tx = v;
        if (!end || *end != ' ') break;
        p = end + 1;
    }
    g_free(reply);
    return TRUE;
}

/* Append the last log line to c->error so spawn failures are diagnosable
 * even though the daemon's stderr goes to /dev/null. */
static void append_log_tail(NetfsCtrl *c)
{
    if (!c->log_path || !c->error) return;
    FILE *f = fopen(c->log_path, "rb");
    if (!f) return;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return; }
    long sz = ftell(f);
    if (sz <= 0) { fclose(f); return; }
    long back = sz > 4096 ? 4096 : sz;
    if (fseek(f, sz - back, SEEK_SET) != 0) { fclose(f); return; }
    char buf[4097];
    size_t n = fread(buf, 1, (size_t)back, f);
    fclose(f);
    buf[n] = '\0';
    if (sz > back) {           /* drop the partial first line */
        char *nl = strchr(buf, '\n');
        if (!nl) return;
        size_t skip = (size_t)(nl - buf) + 1;
        memmove(buf, nl + 1, n - skip);
        n -= skip;
        buf[n] = '\0';
    }
    char *end = buf + n;
    while (end > buf && (end[-1] == '\n' || end[-1] == '\r')) *--end = '\0';
    char *nl = strrchr(buf, '\n');
    const char *line = nl ? nl + 1 : buf;
    if (!*line) return;
    char *msg = g_strdup_printf("%s: %s", c->error, line);
    g_free(c->error);
    c->error = msg;
}

static void ctrl_reap(NetfsCtrl *c)
{
    if (!c->pid) return;
    int status = 0;
    GPid r = waitpid(c->pid, &status, WNOHANG);
    if (r == c->pid) {
        c->pid = 0;
        if (c->state == CTRL_RUNNING || c->state == CTRL_STARTING) {
            c->state = CTRL_ERROR;
            ctrl_clear_error(c);
            c->error = g_strdup("server exited unexpectedly");
            append_log_tail(c);
        }
    }
}

gboolean ctrl_start(NetfsCtrl *c, GError **error)
{
    ctrl_reap(c);
    if (c->pid) { g_set_error(error, G_IO_ERROR, G_IO_ERROR_BUSY,
                              "server already running"); return FALSE; }
    ctrl_clear_error(c);
    /* A daemon already serving on our control socket (started headless or
     * left over from a previous GUI run) is adopted, not duplicated. */
    if (c->control_path) {
        CtrlStats st;
        if (ctrl_stats(c, &st)) {
            c->state = CTRL_RUNNING;
            c->stat_fails = 0;
            return TRUE;
        }
    }
    const char *bin = ctrl_find_server_binary();
    if (!bin) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                    "netfs-server binary not found (set NETFS_SERVER_BIN)");
        return FALSE;
    }
    if (!c->root || !*c->root) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                    "no share folder configured");
        return FALSE;
    }
    /* argv, quoted safely via g_shell_quote for the spawn helper */
    GPtrArray *argv = g_ptr_array_new();
    g_ptr_array_add(argv, (gpointer)bin);
    g_ptr_array_add(argv, (gpointer)"--root");
    g_ptr_array_add(argv, (gpointer)c->root);
    g_ptr_array_add(argv, (gpointer)"--host");
    g_ptr_array_add(argv, (gpointer)(c->host && *c->host ? c->host : "0.0.0.0"));
    char portbuf[16];
    snprintf(portbuf, sizeof portbuf, "%d", c->port > 0 ? c->port : 8734);
    g_ptr_array_add(argv, (gpointer)"--port");
    g_ptr_array_add(argv, (gpointer)portbuf);
    if (c->token && *c->token) {
        g_ptr_array_add(argv, (gpointer)"--token");
        g_ptr_array_add(argv, (gpointer)c->token);
    }
    if (c->read_write)
        g_ptr_array_add(argv, (gpointer)"--read-write");
    g_free(c->log_path);
    c->log_path = server_log_path();
    {
        char *dir = g_path_get_dirname(c->log_path);
        if (dir && *dir) g_mkdir_with_parents(dir, 0755);
        g_free(dir);
    }
    g_ptr_array_add(argv, (gpointer)"--log");
    g_ptr_array_add(argv, (gpointer)c->log_path);
    if (c->control_path && *c->control_path) {
        g_ptr_array_add(argv, (gpointer)"--control-socket");
        g_ptr_array_add(argv, (gpointer)c->control_path);
    }
    g_ptr_array_add(argv, NULL);

    GPid pid = 0;
    gint stdin_fd, stdout_fd, stderr_fd;
    GError *spawn_err = NULL;
    gboolean ok = g_spawn_async_with_pipes(NULL, (gchar **)argv->pdata,
                                            NULL,
                                            G_SPAWN_DO_NOT_REAP_CHILD |
                                            G_SPAWN_STDOUT_TO_DEV_NULL |
                                            G_SPAWN_STDERR_TO_DEV_NULL,
                                            NULL, NULL,
                                            &pid, &stdin_fd, &stdout_fd,
                                            &stderr_fd, &spawn_err);
    g_ptr_array_free(argv, TRUE);
    if (!ok) {
        g_propagate_error(error, spawn_err);
        return FALSE;
    }
    if (stdin_fd >= 0) close(stdin_fd);
    if (stdout_fd >= 0) close(stdout_fd);
    if (stderr_fd >= 0) close(stderr_fd);
    c->pid = pid;
    c->state = CTRL_STARTING;
    if (c->started) g_timer_destroy(c->started);
    c->started = g_timer_new();
    return TRUE;
}

void ctrl_stop(NetfsCtrl *c)
{
    ctrl_reap(c);
    /* Polite stop through the control socket first — it works for spawned
     * children AND for adopted headless instances whose pid we do not own
     * (pid == 0). Quitting the GUI therefore also stops a headless server
     * it has taken over. */
    if (c->control_path) {
        char *reply = control_query(c->control_path, "stop\n", NULL);
        g_free(reply);
        /* the child exits on its own; give it a moment */
        for (int i = 0; i < 20 && c->pid; ++i) {
            g_usleep(25000);
            ctrl_reap(c);
        }
    }
    if (c->pid) {
        kill(c->pid, SIGTERM);
        for (int i = 0; i < 40 && c->pid; ++i) {
            g_usleep(25000);
            ctrl_reap(c);
        }
        if (c->pid) {
            kill(c->pid, SIGKILL);
            ctrl_reap(c);
        }
    }
    c->state = CTRL_STOPPED;
    if (c->control_path) unlink(c->control_path);
}

CtrlState ctrl_state(NetfsCtrl *c)
{
    ctrl_reap(c);
    if (c->state == CTRL_STARTING) {
        if (c->started &&
            g_timer_elapsed(c->started, NULL) > 4.0) {
            /* Never came up: kill the stuck child so no orphan server is
             * left running unmanaged, then report the failure. */
            ctrl_stop(c);
            c->state = CTRL_ERROR;
            ctrl_clear_error(c);
            c->error = g_strdup("server did not come up in time");
            if (c->started) {
                g_timer_destroy(c->started);
                c->started = NULL;
            }
            return c->state;
        }
        /* STARTING -> RUNNING once the control socket answers. */
        CtrlStats st;
        if (ctrl_stats(c, &st)) {
            c->state = CTRL_RUNNING;
            c->stat_fails = 0;
            if (c->started) {
                g_timer_destroy(c->started);
                c->started = NULL;
            }
        }
        return c->state;
    }
    if (c->state == CTRL_RUNNING) {
        /* Spawned children are reaped on death; an adopted headless server
         * has no pid, so silence on the control socket is the only death
         * signal (6 misses ~= 3 s of polling grace). */
        CtrlStats st;
        if (ctrl_stats(c, &st)) {
            c->stat_fails = 0;
        } else if (++c->stat_fails >= 6) {
            c->state = CTRL_ERROR;
            ctrl_clear_error(c);
            c->error = g_strdup("server exited unexpectedly");
        }
        return c->state;
    }
    /* STOPPED/ERROR with no child of ours: a daemon started headless (or
     * surviving from a previous GUI run) that answers on our control
     * socket is adopted — the GUI takes over its management. */
    if (!c->pid && c->control_path) {
        CtrlStats st;
        if (ctrl_stats(c, &st)) {
            c->state = CTRL_RUNNING;
            c->stat_fails = 0;
            ctrl_clear_error(c);
        }
    }
    return c->state;
}

const char *ctrl_error(NetfsCtrl *c)
{
    return c->error;
}

GPid ctrl_pid(NetfsCtrl *c)
{
    return c->pid;
}
