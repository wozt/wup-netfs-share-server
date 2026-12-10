/* main.c — netfs-share: the GTK companion of the netfs-server daemon.
 *
 * Single instance (GtkApplication): a second launch raises the window.
 * Starts collapsed in the notification area; the tray icon opens it.
 * Icon states: orange = starting, app icon = running, green blink =
 * transfers in flight, gray = stopped.
 *
 *   netfs-share [--show] [--self-test]
 */
#include "app.h"
#include <string.h>
#include <unistd.h>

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

typedef struct {
    gboolean self_test;
} GtkApp;

static void on_activate(GtkApplication *app, gpointer data)
{
    (void)app;
    GtkApp *ga = data;
    App *a = g_app;
    if (!a->window) {
        ui_build_window(a);
        build_tray(a);
        ui_apply_saved_config(a);
        push_config(a);
        /* autostart the share when a folder is configured */
        if (a->share_dir && *a->share_dir && a->autostart) {
            GError *err = NULL;
            ctrl_start(a->ctrl, &err);
            if (err) g_error_free(err);
        }
        if (a->share_dir && *a->share_dir)
            ui_explorer_goto(a, a->share_dir);
        a->poll_id = g_timeout_add(500, main_poll, a);
        ui_refresh_status(a);
        if (ga->self_test)
            g_timeout_add(1200, self_test_quit, NULL);
    }
    if (a->show_requested)
        app_show_window(a);
    /* otherwise the window stays hidden: collapsed in the tray */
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

    load_config(app);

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

    GtkApp ga = { self_test };
    GtkApplication *gapp = gtk_application_new(APP_ID,
                                               G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(gapp, "activate", G_CALLBACK(on_activate), &ga);

    /* strip our own flags: GApplication rejects unknown options */
    char **av2 = g_new(char *, argc + 1);
    int ac2 = 0;
    for (int i = 0; i < argc; ++i) {
        if (!strcmp(argv[i], "--self-test") || !strcmp(argv[i], "--show"))
            continue;
        av2[ac2++] = argv[i];
    }
    av2[ac2] = NULL;
    int status = g_application_run(G_APPLICATION(gapp), ac2, av2);
    g_free(av2);
    if (app->window) ctrl_stop(app->ctrl);
    return status;
}
