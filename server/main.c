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
 * The primary instance listens on a private unix socket; a second launch
 * connects, sends "show\n" and exits. The primary raises its window. */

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

static gboolean instance_accept(GIOChannel *ch, GIOCondition cond,
                                gpointer data)
{
    (void)cond;
    App *app = data;
    int cfd = accept(g_io_channel_unix_get_fd(ch), NULL, NULL);
    if (cfd >= 0) {
        char buf[64];
        ssize_t n = recv(cfd, buf, sizeof buf - 1, 0);
        if (n > 0) {
            buf[n] = 0;
            if (strstr(buf, "show")) app_show_window(app);
        }
        close(cfd);
    }
    return G_SOURCE_CONTINUE;
}

/* returns TRUE when another instance is running (and was asked to show) */
static gboolean instance_notify_existing(const char *path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return FALSE;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
        close(fd);
        return FALSE;
    }
    send(fd, "show\n", 5, MSG_NOSIGNAL);
    close(fd);
    return TRUE;
}

static gboolean self_test_quit(gpointer data)
{
    (void)data;
    app_quit(g_app);
    return G_SOURCE_REMOVE;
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
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--self-test")) self_test = TRUE;
        else if (!strcmp(argv[i], "--show")) show = TRUE;
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            printf("netfs-share — GTK companion of the netfs-server daemon\n"
                   "usage: netfs-share [--show] [--self-test]\n"
                   "  --show         open the window instead of starting in tray\n"
                   "  --self-test    build UI under Xvfb and quit (CI)\n");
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

    /* single instance: ask the running one to show its window, then exit */
    char *sock_path = app_socket_path();
    if (!self_test && instance_notify_existing(sock_path)) {
        g_free(sock_path);
        return 0;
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

    /* build UI + tray */
    ui_build_window(app);
    build_tray(app);
    ui_apply_saved_config(app);
    push_config(app);

    /* autostart the share when a folder is configured */
    if (app->share_dir && *app->share_dir && app->autostart) {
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
        g_timeout_add(1200, self_test_quit, NULL);

    gtk_main();
    if (app->window) ctrl_stop(app->ctrl);
    return 0;
}
