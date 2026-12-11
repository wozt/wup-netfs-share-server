/* main.c — netfs-share: the GTK companion of the netfs-server daemon.
 *
 * Follows the wozt-gtk-standard app pattern: plain gtk_main() loop,
 * borderless window kept hidden, tray icon as the primary UI.
 * Single instance: a second launch asks the running instance to raise
 * its window over a private unix socket, then exits.
 *
 *   netfs-share [--show] [--self-test]
 */
#include "app.h"
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/file.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>

static App *g_app;

void app_show_window(App *app)
{
    if (!app->window) return;
    gtk_widget_show_all(app->window);
    gtk_window_present(GTK_WINDOW(app->window));
    gtk_window_deiconify(GTK_WINDOW(app->window));
}

void app_quit(App *app)
{
    if (app->quitting) return;
    app->quitting = TRUE;
    if (app->poll_id) { g_source_remove(app->poll_id); app->poll_id = 0; }
    if (app->blink_id) { g_source_remove(app->blink_id); app->blink_id = 0; }
    ctrl_stop(app->ctrl);
    ui_save_config(app);
    gtk_main_quit();
}

/* tray icon click: toggle the window */
static void tray_activate(GtkStatusIcon *icon, gpointer data)
{
    (void)icon;
    App *app = data;
    if (app->window && gtk_widget_get_visible(app->window))
        gtk_widget_hide(app->window);
    else
        app_show_window(app);
}

static void load_config(App *app)
{
    GKeyFile *k = g_key_file_new();
    if (g_key_file_load_from_file(k, app->config_path, G_KEY_FILE_NONE,
                                  NULL)) {
        gchar *s = g_key_file_get_string(k, "share", "dir", NULL);
        if (s) {
            g_free(app->share_dir);
            app->share_dir = g_strdup(*s ? s : NULL);
            g_free(s);
        }
        gint port = (gint)g_key_file_get_integer(k, "share", "port", NULL);
        if (port > 0) app->port = port;
        s = g_key_file_get_string(k, "share", "token", NULL);
        if (s) {
            g_free(app->token);
            app->token = g_strdup(*s ? s : NULL);
            g_free(s);
        }
        app->read_write = g_key_file_get_boolean(k, "share", "read-write",
                                                 NULL);
        app->autostart = g_key_file_get_boolean(k, "app", "autostart", NULL);
    }
    g_key_file_unref(k);
}

static void build_tray(App *app)
{
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    app->status_icon = gtk_status_icon_new();
    G_GNUC_END_IGNORE_DEPRECATIONS
    g_signal_connect(app->status_icon, "activate",
                     G_CALLBACK(tray_activate), app);
    g_signal_connect(app->status_icon, "popup-menu",
                     G_CALLBACK(ui_tray_popup), app);
    ui_update_tray(app);
}

static gboolean main_poll(gpointer data)
{
    ui_refresh_status(data);
    return G_SOURCE_CONTINUE;
}

/* ---- single instance ----------------------------------------------------
 * The primary instance listens on a private unix socket. Wire protocol
 * (one line per message):
 *   "hello <version> <hash>"  -> "same\n" | "different\n" (+ window raised)
 *   "quit"                    -> "bye\n"  then graceful shutdown
 *   "restart <version> <hash>"-> "bye\n"  then shutdown, or "busy\n" while
 *                               transfers are in flight
 *   "show" (legacy client)    -> window raised, no reply
 * Builds predating this protocol never answer "hello": the client reads
 * an empty reply and treats the instance as "old" (cannot be managed
 * remotely — the user must close it from its tray icon). */

static char *app_socket_path(void)
{
    const char *rt = g_getenv("XDG_RUNTIME_DIR");
    if (rt && *rt)
        return g_build_filename(rt, "netfs-share-app.sock", NULL);
    return g_strdup_printf("/tmp/netfs-share-app-%d.sock", (int)getuid());
}

/* returns the listening fd, or -1 when another instance owns the socket */
static int instance_listen(const char *path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
    unlink(path);
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
        close(fd);
        return -1;
    }
    chmod(path, 0600);
    if (listen(fd, 4) < 0) { close(fd); return -1; }
    return fd;
}

static void instance_reply(int fd, const char *msg)
{
    send(fd, msg, strlen(msg), MSG_NOSIGNAL);
}

static gboolean instance_accept(GIOChannel *ch, GIOCondition cond,
                                gpointer data)
{
    (void)cond;
    App *app = data;
    int cfd = accept(g_io_channel_unix_get_fd(ch), NULL, NULL);
    if (cfd >= 0) {
        char buf[256];
        ssize_t n = recv(cfd, buf, sizeof buf - 1, 0);
        if (n > 0) {
            buf[n] = 0;
            if (!strncmp(buf, "hello ", 6)) {
                char ver[64] = "", hash[64] = "";
                sscanf(buf + 6, "%63s %63s", ver, hash);
                gboolean same = !strcmp(ver, BUILD_VERSION) &&
                                !strcmp(hash, BUILD_GIT_HASH);
                instance_reply(cfd, same ? "same\n" : "different\n");
                app_show_window(app);
            } else if (!strncmp(buf, "restart ", 8)) {
                CtrlStats st;
                if (ctrl_stats(app->ctrl, &st) && st.handles > 0)
                    instance_reply(cfd, "busy\n");
                else {
                    instance_reply(cfd, "bye\n");
                    app_quit(app);
                }
            } else if (!strncmp(buf, "quit", 4)) {
                instance_reply(cfd, "bye\n");
                app_quit(app);
            } else if (strstr(buf, "show")) {
                app_show_window(app);   /* legacy second-instance client */
            }
        }
        close(cfd);
    }
    return G_SOURCE_CONTINUE;
}

/* Ask the running instance `msg`; returns 1 when it answered (reply may
 * be empty for builds predating the protocol), 0 when none is running. */
static int instance_request(const char *path, const char *msg,
                            char *reply, size_t rlen)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
        close(fd);
        return 0;
    }
    send(fd, msg, strlen(msg), MSG_NOSIGNAL);
    struct timeval tv = { 0, 400000 };   /* legacy builds never reply */
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    ssize_t n = recv(fd, reply, (int)rlen - 1, 0);
    if (n < 0) n = 0;
    reply[n] = '\0';
    close(fd);
    return 1;
}

/* Wait until the primary's socket stops accepting (process gone). The
 * socket file itself may linger — connect() failing is the real signal. */
static void instance_wait_exit(const char *path)
{
    for (int i = 0; i < 100; ++i) {
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) return;
        struct sockaddr_un sa;
        memset(&sa, 0, sizeof sa);
        sa.sun_family = AF_UNIX;
        snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
        if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
            close(fd);
            return;
        }
        close(fd);
        g_usleep(50000);
    }
}

/* Re-exec this binary with --show (clean restart after an update). */
static gboolean respawn_self(void)
{
    char *self = g_file_read_link("/proc/self/exe", NULL);
    if (!self) return FALSE;
    char *args[] = { self, (char *)"--show", NULL };
    execv(self, args);
    g_free(self);
    return FALSE;   /* reached only on execv failure */
}

/* Another build owns the instance socket: "different" means the running
 * instance understands this protocol and can be asked to restart;
 * anything else means a legacy build that must be closed by hand. */
static gboolean conflict_dialog(App *app, const char *reply)
{
    if (!strncmp(reply, "different", 9)) {
        GtkWidget *dlg = gtk_message_dialog_new(
            NULL, GTK_DIALOG_MODAL, GTK_MESSAGE_WARNING, GTK_BUTTONS_NONE,
            "%s\n\n%s",
            wozt_ui_tr(app->std,
                "A different version of NetFS Share is already running."),
            wozt_ui_tr(app->std,
                "Restart it to use this version?"));
        gtk_dialog_add_button(GTK_DIALOG(dlg),
            wozt_ui_tr(app->std, "Restart"), GTK_RESPONSE_YES);
        gtk_dialog_add_button(GTK_DIALOG(dlg),
            wozt_ui_tr(app->std, "Cancel"), GTK_RESPONSE_NO);
        gint r = gtk_dialog_run(GTK_DIALOG(dlg));
        gtk_widget_destroy(dlg);
        return r == GTK_RESPONSE_YES;
    }
    GtkWidget *dlg = gtk_message_dialog_new(
        NULL, GTK_DIALOG_MODAL, GTK_MESSAGE_INFO, GTK_BUTTONS_OK,
        "%s\n\n%s",
        wozt_ui_tr(app->std,
            "An older version of NetFS Share is already running."),
        wozt_ui_tr(app->std,
            "It cannot be managed remotely: close it from its tray icon "
            "(Quit), then launch this version again."));
    gtk_dialog_run(GTK_DIALOG(dlg));
    gtk_widget_destroy(dlg);
    return FALSE;
}

static void push_config(App *app)
{
    ctrl_set_config(app->ctrl, app->share_dir, "0.0.0.0", app->port,
                    app->token, app->read_write, app->control_path);
}

static char *find_data_dir(void)
{
    const char *env = g_getenv("WOZT_DATA_DIR");
    if (env && *env) return g_strdup(env);
    char *self = g_file_read_link("/proc/self/exe", NULL);
    if (self) {
        char *dir = g_path_get_dirname(self);
        /* AppDir layout: <AppDir>/usr/bin/netfs-share -> ../share/netfs-share */
        char *cand = g_build_filename(dir, "..", "share", "netfs-share", NULL);
        if (g_file_test(cand, G_FILE_TEST_IS_DIR)) {
            g_free(dir); g_free(self);
            return cand;
        }
        g_free(cand);
        /* development layout: server/ next to data/ */
        cand = g_build_filename(dir, "..", "data", NULL);
        if (g_file_test(cand, G_FILE_TEST_IS_DIR)) {
            g_free(dir); g_free(self);
            return cand;
        }
        g_free(cand);
        /* fallback: ./data relative to cwd */
        if (g_file_test("data/themes", G_FILE_TEST_IS_DIR))
            { g_free(dir); g_free(self); return g_strdup("data"); }
        g_free(dir);
        g_free(self);
    }
    return g_strdup("data");
}

int main(int argc, char **argv)
{
    gboolean self_test = FALSE, show = FALSE;
    gboolean quit_req = FALSE, restart_req = FALSE;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--self-test")) self_test = TRUE;
        else if (!strcmp(argv[i], "--show")) show = TRUE;
        else if (!strcmp(argv[i], "--quit")) quit_req = TRUE;
        else if (!strcmp(argv[i], "--restart")) restart_req = TRUE;
        else if (!strcmp(argv[i], "--version")) {
            /* no display, no instance handshake: pure provenance query */
            printf("netfs-share v%s (%s)\n", BUILD_VERSION, BUILD_GIT_HASH);
            return 0;
        }
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            printf("netfs-share — GTK companion of the netfs-server daemon\n"
                   "usage: netfs-share [--show] [--self-test] [--quit] "
                   "[--restart]\n"
                   "  --show         open the window instead of starting in tray\n"
                   "  --self-test    build UI under Xvfb and quit (CI)\n"
                   "  --quit         ask the running instance to close, then exit\n"
                   "  --restart      ask the running instance to restart this "
                   "binary, then exit\n"
                   "  --version      print version + build hash and exit\n");
            return 0;
        }
    }

    gtk_init(&argc, &argv);

    App *app = g_new0(App, 1);
    g_app = app;
    app->ctrl = ctrl_new();
    app->show_requested = show;
    app->port = 8734;

    app->data_dir = find_data_dir();
    app->config_path = g_build_filename(g_get_user_config_dir(),
                                        "netfs-share", "settings.ini", NULL);
    const char *rt = g_getenv("XDG_RUNTIME_DIR");
    if (rt && *rt)
        app->control_path = g_build_filename(rt, "netfs-share.sock", NULL);
    else
        app->control_path = g_strdup_printf("/tmp/netfs-share-%d.sock",
                                            (int)getuid());

    app->wup_cache = g_hash_table_new_full(g_str_hash, g_str_equal,
                                           g_free, g_free);
    app->icon_cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                            (GDestroyNotify)g_object_unref);

    char *sock_path = app_socket_path();

    /* --quit / --restart delegate to the running instance, then exit */
    if (!self_test && (quit_req || restart_req)) {
        char msg[192], reply[64] = "";
        if (quit_req)
            snprintf(msg, sizeof msg, "quit\n");
        else
            snprintf(msg, sizeof msg, "restart %s %s\n",
                     BUILD_VERSION, BUILD_GIT_HASH);
        if (instance_request(sock_path, msg, reply, sizeof reply)) {
            if (quit_req) {
                g_free(sock_path);
                return 0;
            }
            if (!strncmp(reply, "bye", 3)) {
                instance_wait_exit(sock_path);
                g_free(sock_path);
                respawn_self();
                return 1;   /* only reached if execv failed */
            }
            fprintf(stderr, "netfs-share: the running instance refused "
                    "the restart (transfers in progress or legacy build)\n");
            g_free(sock_path);
            return 1;
        }
        /* nobody running: --quit is a no-op, --restart starts fresh */
        if (quit_req) { g_free(sock_path); return 0; }
    }

    load_config(app);

    /* default share folder: ~/wup-share (created on first run) */
    if (!app->share_dir || !*app->share_dir) {
        char *def = g_build_filename(g_get_home_dir(), "wup-share", NULL);
        g_mkdir_with_parents(def, 0755);
        app->share_dir = def;
    }

    /* theme/language engine (ids persisted in the same settings file) */
    gchar *theme = NULL, *lang = NULL;
    GKeyFile *k = g_key_file_new();
    if (g_key_file_load_from_file(k, app->config_path, G_KEY_FILE_NONE,
                                  NULL)) {
        theme = g_key_file_get_string(k, "ui", "theme", NULL);
        lang = g_key_file_get_string(k, "ui", "language", NULL);
    }
    g_key_file_unref(k);
    app->std = wozt_ui_standard_new(app->data_dir,
                                    theme ? theme : "graphite",
                                    lang ? lang : "en");
    g_free(theme);
    g_free(lang);

    /* single instance: same build -> the running one shows its window and
     * we exit; different or legacy build -> ask the user what to do */
    if (!self_test) {
        char hello[192], reply[64] = "";
        snprintf(hello, sizeof hello, "hello %s %s\n",
                 BUILD_VERSION, BUILD_GIT_HASH);
        if (instance_request(sock_path, hello, reply, sizeof reply)) {
            if (!strncmp(reply, "same", 4)) {
                g_free(sock_path);
                return 0;
            }
            gboolean restart = conflict_dialog(app, reply);
            if (restart) {
                char rmsg[192], rreply[64] = "";
                snprintf(rmsg, sizeof rmsg, "restart %s %s\n",
                         BUILD_VERSION, BUILD_GIT_HASH);
                instance_request(sock_path, rmsg, rreply, sizeof rreply);
                if (!strncmp(rreply, "bye", 3)) {
                    instance_wait_exit(sock_path);
                    g_free(sock_path);
                    respawn_self();
                    return 1;
                }
                GtkWidget *dlg = gtk_message_dialog_new(
                    NULL, GTK_DIALOG_MODAL, GTK_MESSAGE_INFO,
                    GTK_BUTTONS_OK, "%s",
                    wozt_ui_tr(app->std,
                        "Transfers are in progress — the restart was "
                        "refused. Try again later."));
                gtk_dialog_run(GTK_DIALOG(dlg));
                gtk_widget_destroy(dlg);
            }
            g_free(sock_path);
            return 0;
        }
    }

    /* build UI + tray */
    ui_build_window(app);
    build_tray(app);
    ui_apply_saved_config(app);
    push_config(app);

    /* autostart the share when a folder is configured (skipped under
     * --self-test so geometry checks are deterministic regardless of the
     * user's saved autostart preference) */
    if (!self_test && app->share_dir && *app->share_dir && app->autostart) {
        GError *err = NULL;
        ctrl_start(app->ctrl, &err);
        if (err) g_error_free(err);
    }
    if (app->share_dir && *app->share_dir)
        ui_explorer_goto(app, app->share_dir);
    app->poll_id = g_timeout_add(500, main_poll, app);
    ui_refresh_status(app);

    if (show) app_show_window(app);
    /* otherwise the window stays hidden: collapsed in the tray */

    /* single-instance listener (skipped under self-test) */
    int inst_fd = -1;
    if (!self_test) {
        inst_fd = instance_listen(sock_path);
        if (inst_fd >= 0) {
            GIOChannel *ch = g_io_channel_unix_new(inst_fd);
            g_io_add_watch(ch, G_IO_IN, instance_accept, app);
            g_io_channel_unref(ch);
        }
    }
    g_free(sock_path);

    if (self_test)
        ui_layout_self_test(app);   /* measures geometry, then quits */

    gtk_main();
    if (app->window) ctrl_stop(app->ctrl);
    return app->self_test_failures ? 1 : 0;
}
