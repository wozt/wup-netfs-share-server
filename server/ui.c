/* ui.c — the NetFS Share dashboard: borderless WOZT-standard window with a
 * custom title bar, Share/Server/Files sections, file explorer with .wup
 * icons, selection info bar, and tray state handling. All networking lives
 * in the netfs-server child (ctrl.c); this file is GTK-only. */
#include "app.h"
#include "reference_layout.h"
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <sys/stat.h>
#include <string.h>

static App *g_app;

static void ui_translate_columns(App *app);

/* ---- small utilities ---------------------------------------------------- */

const char *ui_data_path(App *app, const char *rel)
{
    static char buf[4096];
    if (app->data_dir)
        snprintf(buf, sizeof buf, "%s/%s", app->data_dir, rel);
    else
        snprintf(buf, sizeof buf, "%s", rel);
    return buf;
}

static gchar *human_size(guint64 size)
{
    return g_format_size(size);
}

static gboolean is_image_name(const char *name)
{
    const char *ext = strrchr(name, '.');
    if (!ext) return FALSE;
    ++ext;
    static const char *const exts[] = {
        "png", "jpg", "jpeg", "gif", "bmp", "xpm", "ico", "tga", "ppm"
    };
    for (guint i = 0; i < G_N_ELEMENTS(exts); ++i)
        if (!g_ascii_strcasecmp(ext, exts[i])) return TRUE;
    return FALSE;
}

static gboolean is_wup_name(const char *name)
{
    return g_str_has_suffix(name, ".wup") || g_str_has_suffix(name, ".WUP");
}

/* First private-range IPv4 address, for the "LAN address" display. */
static char *lan_ip(void)
{
    struct ifaddrs *ifa = NULL, *p;
    char *ip = NULL, *pub = NULL;
    if (getifaddrs(&ifa) == 0) {
        for (p = ifa; p; p = p->ifa_next) {
            if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
            if (!(p->ifa_flags & IFF_UP) || (p->ifa_flags & IFF_LOOPBACK))
                continue;
            struct sockaddr_in *sin = (struct sockaddr_in *)p->ifa_addr;
            guint32 a = ntohl(sin->sin_addr.s_addr);
            guint16 top = a >> 16;
            gboolean priv = top == 0xc0a8 || top == 0xac10 ||
                            (a >> 20) == 0xa00 || top == 0xa9fe;
            char *s = g_strdup(inet_ntoa(sin->sin_addr));
            if (priv) { g_free(ip); ip = s; break; }
            if (!pub) pub = s; else g_free(s);
        }
    }
    freeifaddrs(ifa);
    if (ip) { g_free(pub); return ip; }
    if (pub) return pub;
    return g_strdup("0.0.0.0");
}

/* ---- config ------------------------------------------------------------- */

gboolean ui_save_config(App *app)
{
    GKeyFile *k = g_key_file_new();
    g_key_file_set_string(k, "share", "dir",
                          app->share_dir ? app->share_dir : "");
    g_key_file_set_integer(k, "share", "port", app->port);
    g_key_file_set_string(k, "share", "token",
                          app->token ? app->token : "");
    g_key_file_set_boolean(k, "share", "read-write", app->read_write);
    g_key_file_set_boolean(k, "app", "autostart", app->autostart);
    if (app->std) {
        g_key_file_set_string(k, "ui", "theme",
                              wozt_ui_standard_theme_id(app->std));
        g_key_file_set_string(k, "ui", "language",
                              wozt_ui_standard_language_id(app->std));
    }
    char *dir = g_path_get_dirname(app->config_path);
    g_mkdir_with_parents(dir, 0700);
    g_free(dir);
    GError *err = NULL;
    gboolean ok = g_key_file_save_to_file(k, app->config_path, &err);
    if (err) g_error_free(err);
    g_key_file_unref(k);
    return ok;
}

void ui_apply_saved_config(App *app)
{
    gtk_entry_set_text(GTK_ENTRY(app->folder_entry),
                       app->share_dir ? app->share_dir : "");
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(app->port_spin), app->port);
    gtk_entry_set_text(GTK_ENTRY(app->token_entry),
                       app->token ? app->token : "");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app->rw_check),
                                 app->read_write);
}

static void read_fields(App *app)
{
    const char *dir = gtk_entry_get_text(GTK_ENTRY(app->folder_entry));
    g_free(app->share_dir);
    app->share_dir = g_strdup(dir && *dir ? dir : NULL);
    app->port = gtk_spin_button_get_value_as_int(
        GTK_SPIN_BUTTON(app->port_spin));
    const char *tok = gtk_entry_get_text(GTK_ENTRY(app->token_entry));
    g_free(app->token);
    app->token = g_strdup(tok && *tok ? tok : NULL);
    app->read_write = gtk_toggle_button_get_active(
        GTK_TOGGLE_BUTTON(app->rw_check));
}

static void push_config(App *app)
{
    ctrl_set_config(app->ctrl, app->share_dir, "0.0.0.0", app->port,
                    app->token, app->read_write, app->control_path);
}

/* ---- explorer ----------------------------------------------------------- */

typedef struct {
    char    *name;
    char    *abspath;
    gboolean is_dir;
    guint64  size;
    gint64   mtime;
} DirEnt;

static gint dirent_cmp(gconstpointer a, gconstpointer b)
{
    const DirEnt *da = a, *db = b;
    if (da->is_dir != db->is_dir) return da->is_dir ? -1 : 1;
    return g_ascii_strcasecmp(da->name, db->name);
}

static GdkPixbuf *icon_from_name(const char *icon_name, gint size)
{
    GtkIconTheme *theme = gtk_icon_theme_get_default();
    if (!theme) return NULL;
    return gtk_icon_theme_load_icon(theme, icon_name, size,
                                    GTK_ICON_LOOKUP_FORCE_SIZE, NULL);
}

static GdkPixbuf *entry_icon(App *app, const char *abspath, const char *name,
                              gboolean is_dir, EntryKind *kind_out,
                              gint icon_px)
{
    *kind_out = KIND_FILE;
    if (is_dir) {
        *kind_out = KIND_DIR;
        GdkPixbuf *pb = icon_from_name("folder", icon_px);
        if (!pb) pb = icon_from_name("inode-directory", icon_px);
        return pb;
    }
    if (is_wup_name(name)) {
        *kind_out = KIND_WUP;
        GdkPixbuf *cached = g_hash_table_lookup(app->icon_cache, abspath);
        if (cached) return g_object_ref(cached);
        WupInfo info;
        GdkPixbuf *pb = NULL;
        if (wup_info_read(abspath, &info)) {
            WupInfo *copy = g_new0(WupInfo, 1);
            *copy = info;
            copy->description[sizeof copy->description - 1] = '\0';
            g_hash_table_insert(app->wup_cache, g_strdup(abspath), copy);
            pb = wup_icon_load(abspath, &info);
            if (pb && gdk_pixbuf_get_width(pb) > icon_px) {
                GdkPixbuf *s = gdk_pixbuf_scale_simple(
                    pb, icon_px, icon_px, GDK_INTERP_BILINEAR);
                g_object_unref(pb);
                pb = s;
            }
        }
        if (!pb) pb = icon_from_name("application-x-executable", icon_px);
        if (pb)
            g_hash_table_insert(app->icon_cache, g_strdup(abspath),
                                g_object_ref(pb));
        return pb;
    }
    if (is_image_name(name)) {
        *kind_out = KIND_IMAGE;
        GdkPixbuf *pb = gdk_pixbuf_new_from_file_at_scale(
            abspath, icon_px * 2, icon_px * 2, TRUE, NULL);
        if (pb) return pb;
    }
    gchar *ctype = g_content_type_guess(name, NULL, 0, NULL);
    const gchar *icon_name = ctype
        ? g_content_type_get_generic_icon_name(ctype) : NULL;
    GdkPixbuf *pb = icon_name ? icon_from_name(icon_name, icon_px) : NULL;
    g_free(ctype);
    if (!pb) pb = icon_from_name("text-x-generic", icon_px);
    if (!pb) pb = icon_from_name("unknown", icon_px);
    return pb;
}

static void explorer_load(App *app, const char *abs_dir)
{
    g_hash_table_remove_all(app->icon_cache);
    g_hash_table_remove_all(app->wup_cache);
    gtk_list_store_clear(app->store);

    const char *root = app->share_dir ? app->share_dir : "";
    if (abs_dir && *abs_dir && root && *root &&
        g_str_has_prefix(abs_dir, root)) {
        const char *rel = abs_dir + strlen(root);
        while (*rel == '/') ++rel;
        gtk_label_set_text(GTK_LABEL(app->browse_path), *rel ? rel : "/");
        gtk_widget_set_tooltip_text(app->browse_path, abs_dir);
    } else {
        gtk_label_set_text(GTK_LABEL(app->browse_path), "/");
        gtk_widget_set_tooltip_text(app->browse_path, NULL);
    }

    GDir *dir = g_dir_open(abs_dir, 0, NULL);
    if (!dir) {
        gtk_label_set_text(GTK_LABEL(app->info_label),
                           wozt_ui_tr(app->std, "Cannot open folder"));
        return;
    }
    /* elements are freed manually below (name, abspath, struct) —
     * a free_func here would double-free them */
    GPtrArray *ents = g_ptr_array_new();
    const char *name;
    while ((name = g_dir_read_name(dir))) {
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        char *ap = g_build_filename(abs_dir, name, NULL);
        gboolean is_dir = g_file_test(ap, G_FILE_TEST_IS_DIR);
        DirEnt *e = g_new0(DirEnt, 1);
        e->name = g_strdup(name);
        e->abspath = ap;
        e->is_dir = is_dir;
        {
            struct stat st;
            if (stat(ap, &st) == 0) {
                e->mtime = (gint64)st.st_mtime;
                if (!is_dir) e->size = (guint64)st.st_size;
            }
        }
        g_ptr_array_add(ents, e);
    }
    g_dir_close(dir);
    g_ptr_array_sort(ents, dirent_cmp);

    GtkTreeIter row;
    gboolean have_rows = FALSE;

    if (app->share_dir && strcmp(abs_dir, app->share_dir) != 0) {
        char *parent = g_path_get_dirname(abs_dir);
        if (g_str_has_prefix(parent, app->share_dir)) {
            GdkPixbuf *pb = icon_from_name("go-up", 32);
            if (!pb) pb = icon_from_name("folder", 32);
            gtk_list_store_append(app->store, &row);
            gtk_list_store_set(app->store, &row,
                               0, pb, 1, "..", 2, parent, 3, TRUE,
                               4, (guint64)0, 5, (gint)KIND_DIR,
                               6, (gint64)0, -1);
            if (pb) g_object_unref(pb);
            have_rows = TRUE;
        }
        g_free(parent);
    }

    for (guint i = 0; i < ents->len; ++i) {
        DirEnt *e = g_ptr_array_index(ents, i);
        EntryKind kind;
        GdkPixbuf *pb = entry_icon(app, e->abspath, e->name, e->is_dir,
                                   &kind, 32);
        gtk_list_store_append(app->store, &row);
        gtk_list_store_set(app->store, &row,
                           0, pb, 1, e->name, 2, e->abspath, 3, e->is_dir,
                           4, e->size, 5, (gint)kind, 6, e->mtime, -1);
        if (pb) g_object_unref(pb);
        have_rows = TRUE;
        g_free(e->name);
        g_free(e->abspath);
        g_free(e);
    }
    g_ptr_array_free(ents, TRUE);

    if (!have_rows)
        gtk_label_set_text(GTK_LABEL(app->info_label),
                           wozt_ui_tr(app->std, "This folder is empty"));
    ui_update_info(app);
}

void ui_explorer_goto(App *app, const char *abs_dir)
{
    if (!abs_dir || !*abs_dir) return;
    if (app->share_dir && *app->share_dir) {
        if (!g_str_has_prefix(abs_dir, app->share_dir)) return;
        const char *rel = abs_dir + strlen(app->share_dir);
        while (*rel == '/') ++rel;
        for (const char *p = rel; *p; ++p)
            if (*p == '.' && (p[1] == '/' || p[1] == '\0' ||
                (p[1] == '.' && (p[2] == '/' || p[2] == '\0'))))
                return;
    }
    g_strlcpy(app->browse_dir, abs_dir, sizeof app->browse_dir);
    explorer_load(app, abs_dir);
}

void ui_explorer_refresh(App *app)
{
    if (app->browse_dir[0]) explorer_load(app, app->browse_dir);
}

/* GtkTreeView selection -> first selected iter. */
static gboolean tree_selected_iter(App *app, GtkTreeIter *it)
{
    GtkTreeSelection *sel =
        gtk_tree_view_get_selection(GTK_TREE_VIEW(app->tree_view));
    GtkTreeModel *model = NULL;
    GList *rows = gtk_tree_selection_get_selected_rows(sel, &model);
    gboolean ok = FALSE;
    if (rows) {
        ok = gtk_tree_model_get_iter(model, it, rows->data);
        g_list_free_full(rows, (GDestroyNotify)gtk_tree_path_free);
    }
    return ok;
}

void ui_update_info(App *app)
{
    GtkTreeIter it;
    if (!tree_selected_iter(app, &it)) {
        gtk_label_set_text(GTK_LABEL(app->info_label), "");
        return;
    }
    GtkTreeModel *model = GTK_TREE_MODEL(app->store);
    gchar *name = NULL, *abspath = NULL;
    guint64 size = 0;
    gint kind = KIND_FILE;
    gboolean is_dir = FALSE;
    gtk_tree_model_get(model, &it,
                       1, &name, 2, &abspath, 3, &is_dir,
                       4, &size, 5, &kind, -1);
    GString *s = g_string_new("");
    if (kind == KIND_WUP) {
        WupInfo *info = abspath
            ? g_hash_table_lookup(app->wup_cache, abspath) : NULL;
        const char *appname = info && *info->name ? info->name : name;
        g_string_append(s, appname ? appname : "");
        if (info) {
            if (*info->author)
                g_string_append_printf(s, " — %s", info->author);
            if (*info->version)
                g_string_append_printf(s, " %s", info->version);
        }
        gchar *sz = human_size(size);
        g_string_append_printf(s, " — %s", sz);
        g_free(sz);
        if (info && *info->description) {
            g_string_append(s, "\n");
            g_string_append(s, info->description);
        }
    } else if (is_dir) {
        g_string_append(s, name ? name : "");
        g_string_append(s, " — ");
        g_string_append(s, wozt_ui_tr(app->std, "Folder"));
    } else {
        g_string_append(s, name ? name : "");
        gchar *sz = human_size(size);
        g_string_append_printf(s, " — %s", sz);
        g_free(sz);
        if (kind == KIND_IMAGE)
            g_string_append_printf(s, " — %s",
                                   wozt_ui_tr(app->std, "Image"));
    }
    gtk_label_set_text(GTK_LABEL(app->info_label), s->str);
    g_string_free(s, TRUE);
    g_free(name);
    g_free(abspath);
}

/* ---- server status / tray ----------------------------------------------- */

static const char *state_text(App *app, CtrlState st)
{
    switch (st) {
    case CTRL_STARTING: return "Starting…";
    case CTRL_RUNNING:  return "Running";
    case CTRL_ERROR: {
        const char *e = ctrl_error(app->ctrl);
        return (e && *e) ? e : "Error";
    }
    default:            return "Stopped";
    }
}

static GdkPixbuf *disc_pixbuf(guint32 rgba, int size)
{
    GdkPixbuf *pb = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, size, size);
    guint8 *px = gdk_pixbuf_get_pixels(pb);
    int stride = gdk_pixbuf_get_rowstride(pb);
    int r = (rgba >> 16) & 0xff, g = (rgba >> 8) & 0xff, b = rgba & 0xff;
    guchar a = (rgba >> 24) & 0xff;
    int cx = size / 2, cy = size / 2, rad = size / 2 - 1;
    for (int y = 0; y < size; ++y)
        for (int x = 0; x < size; ++x) {
            int dx = x - cx, dy = y - cy;
            guint8 *p = px + y * stride + x * 4;
            if (dx * dx + dy * dy <= rad * rad) {
                p[0] = r; p[1] = g; p[2] = b; p[3] = a;
            } else {
                p[0] = p[1] = p[2] = p[3] = 0;
            }
        }
    return pb;
}

static GdkPixbuf *app_icon_pixbuf(App *app, int size)
{
    const char *p = ui_data_path(app, "icons/netfs-share.png");
    GdkPixbuf *pb = gdk_pixbuf_new_from_file_at_scale(p, size, size, TRUE, NULL);
    if (!pb) pb = disc_pixbuf(0xFF9AA0A6u, size);
    return pb;
}



void ui_update_tray(App *app)
{
    if (!app->status_icon) return;
    CtrlState st = ctrl_state(app->ctrl);
    CtrlStats stats;
    gboolean have_stats = ctrl_stats(app->ctrl, &stats);
    gboolean transfers = have_stats && stats.handles > 0;

    GdkPixbuf *icon = NULL;
    if (st == CTRL_STARTING || st == CTRL_ERROR)
        icon = disc_pixbuf(st == CTRL_STARTING ? 0xFFF59E0Bu : 0xFFE53935u, 22);
    else if (st == CTRL_RUNNING && transfers) {
        if (app->blink_on)
            icon = disc_pixbuf(0xFF43A047u, 22);      /* green */
        else
            icon = app_icon_pixbuf(app, 16);
    } else if (st == CTRL_RUNNING)
        icon = app_icon_pixbuf(app, 16);
    else
        icon = disc_pixbuf(0xFF757575u, 22);          /* gray stopped */

    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    gtk_status_icon_set_from_pixbuf(app->status_icon, icon);
    G_GNUC_END_IGNORE_DEPRECATIONS
    if (icon) g_object_unref(icon);

    GString *tip = g_string_new(APP_NAME " — ");
    g_string_append(tip, wozt_ui_tr(app->std, state_text(app, st)));
    if (have_stats) {
        g_string_append_printf(tip, " (%u)", stats.clients);
        if (stats.handles)
            g_string_append_printf(tip, ", %u transfers", stats.handles);
    }
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    gtk_status_icon_set_tooltip_text(app->status_icon, tip->str);
    G_GNUC_END_IGNORE_DEPRECATIONS
    g_string_free(tip, TRUE);

    /* rebuild the popup only when its content could have changed */
    guint sig = (guint)st * 4 + (transfers ? 2 : 0) + (stats.clients > 0);
    if (sig != app->tray_sig) {
        app->tray_sig = sig;
        ui_rebuild_tray_menu(app);
    }
}

static gboolean blink_tick(gpointer data)
{
    App *app = data;
    CtrlStats st;
    if (!ctrl_stats(app->ctrl, &st) || st.handles == 0) {
        app->blink_on = FALSE;
        app->blink_id = 0;
        ui_update_tray(app);
        return G_SOURCE_REMOVE;
    }
    app->blink_on = !app->blink_on;
    ui_update_tray(app);
    return G_SOURCE_CONTINUE;
}

void ui_refresh_status(App *app)
    {
    CtrlState st = ctrl_state(app->ctrl);
    const char *state = state_text(app, st);
    gtk_label_set_text(GTK_LABEL(app->status_label),
                       wozt_ui_tr(app->std, state));
    gtk_label_set_text(GTK_LABEL(app->server_state),
                       wozt_ui_tr(app->std, state));
    gtk_widget_set_tooltip_text(app->server_state,
                                wozt_ui_tr(app->std, state));

    gboolean running = st == CTRL_RUNNING || st == CTRL_STARTING ||
                       (st == CTRL_ERROR && ctrl_pid(app->ctrl) > 0);
    wozt_ui_button_set_label(GTK_BUTTON(app->start_button),
        wozt_ui_tr(app->std,
                   running ? "Stop sharing" : "Start sharing"));

    CtrlStats stats;
    gboolean have_stats = FALSE;
    if (st == CTRL_RUNNING) {
        char *ip = lan_ip();
        char addr[64];
        snprintf(addr, sizeof addr, "%s:%d", ip, app->port);
        gtk_label_set_text(GTK_LABEL(app->server_addr), addr);
        gtk_widget_set_tooltip_text(app->server_addr, addr);
        g_free(ip);
        have_stats = ctrl_stats(app->ctrl, &stats);
    } else {
        gtk_label_set_text(GTK_LABEL(app->server_addr), "—");
    }
    if (have_stats) {
        gchar *tmp = g_strdup_printf("%u", stats.clients);
        gtk_label_set_text(GTK_LABEL(app->server_clients), tmp);
        g_free(tmp);
        gchar *sz = human_size(stats.rx + stats.tx);
        gtk_label_set_text(GTK_LABEL(app->server_xfer), sz);
        g_free(sz);
    } else {
        gtk_label_set_text(GTK_LABEL(app->server_clients), "—");
        gtk_label_set_text(GTK_LABEL(app->server_xfer), "—");
    }

    /* blink timer follows transfer activity */
    gboolean transfers = have_stats && stats.handles > 0;
    if (transfers && !app->blink_id)
        app->blink_id = g_timeout_add(400, blink_tick, app);
    else if (!transfers && app->blink_id) {
        g_source_remove(app->blink_id);
        app->blink_id = 0;
        app->blink_on = FALSE;
    }
    ui_update_tray(app);
}

/* ---- actions ------------------------------------------------------------ */

static void on_browse(GtkButton *btn, gpointer data)
{
    (void)btn;
    App *app = data;
    GtkWidget *dlg = gtk_file_chooser_dialog_new(
        wozt_ui_tr(app->std, "Choose the folder to share"),
        GTK_WINDOW(app->window),
        GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
        "_Cancel", GTK_RESPONSE_CANCEL,
        "_Select", GTK_RESPONSE_ACCEPT, NULL);
    const char *cur = gtk_entry_get_text(GTK_ENTRY(app->folder_entry));
    if (cur && *cur)
        gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dlg), cur);
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        char *dir = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
        if (dir) {
            gtk_entry_set_text(GTK_ENTRY(app->folder_entry), dir);
            g_free(dir);
        }
    }
    gtk_widget_destroy(dlg);
}

static void on_save(GtkButton *btn, gpointer data)
{
    (void)btn;
    App *app = data;
    read_fields(app);
    ui_save_config(app);
    push_config(app);
    ui_refresh_status(app);
}

static void on_toggle_share(GtkButton *btn, gpointer data)
{
    (void)btn;
    App *app = data;
    CtrlState st = ctrl_state(app->ctrl);
    if (st == CTRL_RUNNING || st == CTRL_STARTING ||
        (st == CTRL_ERROR && ctrl_pid(app->ctrl) > 0)) {
        ctrl_stop(app->ctrl);
    } else {
        read_fields(app);
        ui_save_config(app);
        push_config(app);
        GError *err = NULL;
        if (!ctrl_start(app->ctrl, &err)) {
            GtkWidget *dlg = gtk_message_dialog_new(
                GTK_WINDOW(app->window), GTK_DIALOG_MODAL,
                GTK_MESSAGE_ERROR, GTK_BUTTONS_OK,
                "%s", err ? err->message : "failed to start server");
            gtk_dialog_run(GTK_DIALOG(dlg));
            gtk_widget_destroy(dlg);
            if (err) g_error_free(err);
        }
    }
    ui_refresh_status(app);
}

static void on_row_activated(GtkTreeView *view, GtkTreePath *path,
                             GtkTreeViewColumn *col, gpointer data)
{
    (void)col;
    App *app = data;
    GtkTreeModel *model = gtk_tree_view_get_model(view);
    GtkTreeIter it;
    if (!gtk_tree_model_get_iter(model, &it, path)) return;
    gchar *abspath = NULL;
    gboolean is_dir = FALSE;
    gtk_tree_model_get(model, &it, 2, &abspath, 3, &is_dir, -1);
    if (!abspath) return;
    if (is_dir) {
        ui_explorer_goto(app, abspath);
    } else {
        gchar *uri = g_filename_to_uri(abspath, NULL, NULL);
        if (uri) {
            GError *err = NULL;
            if (!g_app_info_launch_default_for_uri(uri, NULL, &err) && err)
                g_error_free(err);
            g_free(uri);
        }
    }
    g_free(abspath);
}

static void on_selection_changed(GtkTreeSelection *sel, gpointer data)
{
    (void)sel;
    ui_update_info(data);
}

static void on_go_up(GtkButton *btn, gpointer data)
{
    (void)btn;
    App *app = data;
    if (!app->browse_dir[0]) return;
    char *parent = g_path_get_dirname(app->browse_dir);
    if (app->share_dir && g_str_has_prefix(parent, app->share_dir))
        ui_explorer_goto(app, parent);
    else if (app->share_dir && !strcmp(parent, app->share_dir))
        ui_explorer_goto(app, parent);
    g_free(parent);
}

static void on_refresh(GtkButton *btn, gpointer data)
{
    (void)btn;
    App *app = data;
    ui_explorer_refresh(app);
    ui_refresh_status(app);
}

/* ---- theme / language / reload callbacks -------------------------------- */

static void on_theme_changed(GtkComboBox *c, gpointer data)
{
    App *app = data;
    if (app->loading) return;
    const char *id = gtk_combo_box_get_active_id(c);
    if (id) {
        wozt_ui_standard_apply_theme(app->std, id);
        ui_save_config(app);
    }
}

static void on_language_changed(GtkComboBox *c, gpointer data)
{
    App *app = data;
    if (app->loading) return;
    const char *id = gtk_combo_box_get_active_id(c);
    if (id) {
        app->loading = TRUE;
        wozt_ui_standard_apply_language(app->std, id, app->window);
        ui_translate_columns(app);
        ui_rebuild_tray_menu(app);
        ui_update_info(app);
        ui_refresh_status(app);
        app->loading = FALSE;
        ui_save_config(app);
    }
}

static void on_reload(GtkButton *b, gpointer data)
{
    (void)b;
    App *app = data;
    app->loading = TRUE;
    wozt_ui_standard_reload(app->std, app->window);
    ui_rebuild_tray_menu(app);
    ui_update_info(app);
    ui_refresh_status(app);
    app->loading = FALSE;
}

/* ---- tray ---------------------------------------------------------------- */

static void tray_menu_show(GtkMenuItem *item, gpointer data)
{
    (void)item;
    app_show_window(data);
}

static void tray_menu_toggle(GtkMenuItem *item, gpointer data)
{
    (void)item;
    App *app = data;
    CtrlState st = ctrl_state(app->ctrl);
    if (st == CTRL_RUNNING || st == CTRL_STARTING ||
        (st == CTRL_ERROR && ctrl_pid(app->ctrl) > 0)) {
        ctrl_stop(app->ctrl);
    } else {
        read_fields(app);
        ui_save_config(app);
        push_config(app);
        GError *err = NULL;
        ctrl_start(app->ctrl, &err);
        if (err) g_error_free(err);
    }
    ui_refresh_status(app);
}

static void tray_menu_quit(GtkMenuItem *item, gpointer data)
{
    (void)item;
    app_quit(data);
}

void ui_tray_popup(GtkStatusIcon *icon, guint button,
                         guint activate_time, gpointer data)
{
    (void)icon; (void)button; (void)activate_time;
    App *app = data;
    if (!app->tray_menu) ui_rebuild_tray_menu(app);
    gtk_menu_popup_at_pointer(GTK_MENU(app->tray_menu), NULL);
}

void ui_rebuild_tray_menu(App *app)
{
    if (!app->status_icon) return;
    if (app->tray_menu) gtk_widget_destroy(app->tray_menu);
    app->tray_menu = gtk_menu_new();
    CtrlState st = ctrl_state(app->ctrl);
    gboolean running = st == CTRL_RUNNING || st == CTRL_STARTING;

    GtkWidget *mi = gtk_menu_item_new_with_label(
        wozt_ui_tr(app->std, "Show NetFS Share"));
    g_signal_connect(mi, "activate", G_CALLBACK(tray_menu_show), app);
    gtk_menu_shell_append(GTK_MENU_SHELL(app->tray_menu), mi);

    mi = gtk_menu_item_new_with_label(
        wozt_ui_tr(app->std, running ? "Stop sharing" : "Start sharing"));
    g_signal_connect(mi, "activate", G_CALLBACK(tray_menu_toggle), app);
    gtk_menu_shell_append(GTK_MENU_SHELL(app->tray_menu), mi);

    gtk_menu_shell_append(GTK_MENU_SHELL(app->tray_menu),
                          gtk_separator_menu_item_new());
    mi = gtk_menu_item_new_with_label(wozt_ui_tr(app->std, "Quit"));
    g_signal_connect(mi, "activate", G_CALLBACK(tray_menu_quit), app);
    gtk_menu_shell_append(GTK_MENU_SHELL(app->tray_menu), mi);
    gtk_widget_show_all(app->tray_menu);

}

/* ---- window chrome ------------------------------------------------------- */

static gboolean drag_move(GtkWidget *w, GdkEventButton *e, gpointer p)
{
    (void)p;
    GtkWidget *win = gtk_widget_get_toplevel(w);
    if (!win || !GTK_IS_WINDOW(win)) return FALSE;
    if (e->button != 1) return FALSE;
    if (e->type == GDK_2BUTTON_PRESS) {
        if (gtk_window_is_maximized(GTK_WINDOW(win)))
            gtk_window_unmaximize(GTK_WINDOW(win));
        else
            gtk_window_maximize(GTK_WINDOW(win));
    } else if (e->type == GDK_BUTTON_PRESS) {
        gtk_window_begin_move_drag(GTK_WINDOW(win), 1,
                                   e->x_root, e->y_root, e->time);
    }
    return TRUE;
}

static void win_action(GtkButton *b, gpointer p)
{
    App *app = g_app;
    (void)b;
    switch (GPOINTER_TO_INT(p)) {
    case 0: gtk_window_iconify(GTK_WINDOW(app->window)); break;
    case 1:
        if (gtk_window_is_maximized(GTK_WINDOW(app->window)))
            gtk_window_unmaximize(GTK_WINDOW(app->window));
        else
            gtk_window_maximize(GTK_WINDOW(app->window));
        break;
    default: gtk_widget_hide(app->window); break;   /* close -> tray */
    }
}

static gboolean win_state(GtkWidget *w, GdkEventWindowState *e, gpointer p)
{
    (void)w;
    App *app = p;
    for (int i = 0; i < 8; ++i)
        if (app->zones[i])
            gtk_widget_set_visible(app->zones[i],
                !(e->new_window_state & GDK_WINDOW_STATE_MAXIMIZED));
    return FALSE;
}

static gboolean win_configure(GtkWidget *w, GdkEventConfigure *e, gpointer p)
{
    (void)w;
    ui_reflow(p, e->width);
    return FALSE;
}

static gboolean win_delete(GtkWidget *w, GdkEvent *e, gpointer p)
{
    (void)w; (void)e;
    App *app = p;
    gtk_widget_hide(app->window);           /* close -> tray */
    return TRUE;
}

/* ---- dashboard construction --------------------------------------------- */

static GtkWidget *make_frame(App *app, const char *title, const char *icon,
                             GtkWidget **grid_out, GtkWidget **box_out)
{
    GtkWidget *f = gtk_frame_new(NULL);
    GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_style_context_add_class(gtk_widget_get_style_context(f),
                                "wozt-section");
    GtkWidget *img = gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_MENU);
    gtk_box_pack_start(GTK_BOX(h), img, FALSE, FALSE, 0);
    GtkWidget *t = gtk_label_new(wozt_ui_tr(app->std, title));
    gtk_style_context_add_class(gtk_widget_get_style_context(t),
                                "wozt-section-title");
    gtk_box_pack_start(GTK_BOX(h), t, FALSE, FALSE, 0);
    gtk_frame_set_label_widget(GTK_FRAME(f), h);
    GtkWidget *outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    gtk_widget_set_margin_start(outer, 5);
    gtk_widget_set_margin_end(outer, 5);
    gtk_widget_set_margin_top(outer, 2);
    gtk_widget_set_margin_bottom(outer, 3);
    gtk_container_add(GTK_CONTAINER(f), outer);
    if (box_out) *box_out = outer;
    if (grid_out) {
        *grid_out = gtk_grid_new();
        gtk_grid_set_row_spacing(GTK_GRID(*grid_out), 3);
        gtk_grid_set_column_spacing(GTK_GRID(*grid_out), 6);
        gtk_box_pack_start(GTK_BOX(outer), *grid_out, FALSE, FALSE, 0);
    }
    return f;
}

static void grid_add(App *app, GtkWidget *grid, int row, const char *label,
                     GtkWidget *widget)
{
    GtkWidget *l = gtk_label_new(wozt_ui_tr(app->std, label));
    gtk_widget_set_halign(l, GTK_ALIGN_START);
    gtk_label_set_single_line_mode(GTK_LABEL(l), TRUE);
    gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(l), 16);
    gtk_widget_set_tooltip_text(l, wozt_ui_tr(app->std, label));
    gtk_grid_attach(GTK_GRID(grid), l, 0, row, 1, 1);
    gtk_widget_set_halign(widget, GTK_ALIGN_FILL);
    /* the grid column only expands when its child asks for it: without
     * hexpand the entries stayed at their natural (narrow) width */
    gtk_widget_set_hexpand(widget, TRUE);
    gtk_grid_attach(GTK_GRID(grid), widget, 1, row, 1, 1);
}

/* Long values (LAN address, byte counts, error messages) must not force an
 * excessive minimum width on the Server panel: single-line + ellipsis. */
static void ellipsize_value(GtkWidget *l)
{
    gtk_label_set_single_line_mode(GTK_LABEL(l), TRUE);
    gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_END);
}

static int widget_pref_width(GtkWidget *w)
{
    gint mn = 0, nat = 0;
    gtk_widget_get_preferred_width(w, &mn, &nat);
    return MAX(mn, nat);
}

/* ---- file list columns --------------------------------------------------- */

static void size_cell_data(GtkTreeViewColumn *col, GtkCellRenderer *cr,
                           GtkTreeModel *model, GtkTreeIter *it, gpointer data)
{
    (void)col; (void)data;
    gboolean is_dir = FALSE;
    guint64 size = 0;
    gtk_tree_model_get(model, it, 3, &is_dir, 4, &size, -1);
    if (is_dir) {
        g_object_set(cr, "text", "—", NULL);
        return;
    }
    gchar *sz = human_size(size);
    g_object_set(cr, "text", sz, NULL);
    g_free(sz);
}

static void type_cell_data(GtkTreeViewColumn *col, GtkCellRenderer *cr,
                           GtkTreeModel *model, GtkTreeIter *it, gpointer data)
{
    (void)col;
    App *app = data;
    gboolean is_dir = FALSE;
    gint kind = KIND_FILE;
    gtk_tree_model_get(model, it, 3, &is_dir, 5, &kind, -1);
    const char *t = "WUP";
    if (is_dir)               t = wozt_ui_tr(app->std, "Folder");
    else if (kind == KIND_WUP) t = "WUP";
    else if (kind == KIND_IMAGE) t = wozt_ui_tr(app->std, "Image");
    else                       t = wozt_ui_tr(app->std, "File");
    g_object_set(cr, "text", t, NULL);
}

static void mtime_cell_data(GtkTreeViewColumn *col, GtkCellRenderer *cr,
                            GtkTreeModel *model, GtkTreeIter *it, gpointer data)
{
    (void)col; (void)data;
    gint64 mt = 0;
    gtk_tree_model_get(model, it, 6, &mt, -1);
    if (mt <= 0) { g_object_set(cr, "text", "—", NULL); return; }
    GDateTime *dt = g_date_time_new_from_unix_local((gint64)mt);
    gchar *s = g_date_time_format(dt, "%Y-%m-%d %H:%M");
    g_date_time_unref(dt);
    g_object_set(cr, "text", s, NULL);
    g_free(s);
}

/* sort functions: keyed by model column index (name=1 size=4 type=5 mtime=6) */
static gint sort_name(GtkTreeModel *m, GtkTreeIter *a, GtkTreeIter *b,
                      gpointer data)
{
    (void)data;
    gboolean da = FALSE, db = FALSE;
    gchar *na = NULL, *nb = NULL;
    gtk_tree_model_get(m, a, 3, &da, 1, &na, -1);
    gtk_tree_model_get(m, b, 3, &db, 1, &nb, -1);
    gint r;
    if (da != db) r = da ? -1 : 1;          /* folders first */
    else          r = g_ascii_strcasecmp(na, nb);
    g_free(na); g_free(nb);
    return r;
}

static gint sort_size(GtkTreeModel *m, GtkTreeIter *a, GtkTreeIter *b,
                      gpointer data)
{
    (void)data;
    guint64 sa = 0, sb = 0;
    gtk_tree_model_get(m, a, 4, &sa, -1);
    gtk_tree_model_get(m, b, 4, &sb, -1);
    return sa < sb ? -1 : sa > sb;
}

static gint sort_type(GtkTreeModel *m, GtkTreeIter *a, GtkTreeIter *b,
                      gpointer data)
{
    (void)data;
    gint ka = 0, kb = 0;
    gtk_tree_model_get(m, a, 5, &ka, -1);
    gtk_tree_model_get(m, b, 5, &kb, -1);
    return ka - kb;
}

static gint sort_mtime(GtkTreeModel *m, GtkTreeIter *a, GtkTreeIter *b,
                       gpointer data)
{
    (void)data;
    gint64 ta = 0, tb = 0;
    gtk_tree_model_get(m, a, 6, &ta, -1);
    gtk_tree_model_get(m, b, 6, &tb, -1);
    return ta < tb ? -1 : ta > tb;
}

/* Column titles are not widgets: the generic retranslate walk cannot see
 * them, so they are refreshed explicitly on language change. */
static const char *const col_keys[] = {"Name", "Size", "Type", "Modified"};

static void ui_translate_columns(App *app)
{
    if (!app->tree_view) return;
    for (gint i = 0; i < 4; ++i) {
        GtkTreeViewColumn *c = gtk_tree_view_get_column(
            GTK_TREE_VIEW(app->tree_view), i);
        if (c) gtk_tree_view_column_set_title(
            c, wozt_ui_tr(app->std, col_keys[i]));
    }
}

GtkWidget *ui_build_window(App *app)
{
    g_app = app;
    app->window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    GtkWidget *win = app->window;
    gtk_window_set_title(GTK_WINDOW(win), APP_NAME);
    gtk_window_set_decorated(GTK_WINDOW(win), FALSE);
    gtk_window_set_resizable(GTK_WINDOW(win), TRUE);
    gtk_window_set_default_size(GTK_WINDOW(win), 880, 640);
    GdkGeometry geom = { 0 };
    geom.min_width = 560;
    geom.min_height = 420;
    gtk_window_set_geometry_hints(GTK_WINDOW(win), win, &geom,
                                  GDK_HINT_MIN_SIZE);
    gtk_style_context_add_class(gtk_widget_get_style_context(win),
                                "wozt-window");

    /* desktop identity: stable WM_CLASS + real icon (taskbar/Alt+Tab) */
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    gtk_window_set_wmclass(GTK_WINDOW(win), "netfs-share", "netfs-share");
    G_GNUC_END_IGNORE_DEPRECATIONS
    {
        static const int icon_sizes[] =
            { 16, 22, 24, 32, 48, 64, 128, 256 };
        GList *icons = NULL;
        for (guint i = 0; i < G_N_ELEMENTS(icon_sizes); ++i) {
            char rel[128];
            snprintf(rel, sizeof rel, "icons/netfs-share-%d.png",
                     icon_sizes[i]);
            GdkPixbuf *pb = gdk_pixbuf_new_from_file(ui_data_path(app, rel),
                                                     NULL);
            if (pb) icons = g_list_append(icons, pb);
        }
        if (!icons) {
            GdkPixbuf *pb = gdk_pixbuf_new_from_file(
                ui_data_path(app, "icons/netfs-share.png"), NULL);
            if (pb) icons = g_list_append(icons, pb);
        }
        if (icons) {
            gtk_window_set_icon_list(GTK_WINDOW(win), icons);
            g_list_free_full(icons, g_object_unref);
        }
    }

    GtkWidget *overlay = gtk_overlay_new();
    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_container_add(GTK_CONTAINER(win), overlay);
    gtk_container_add(GTK_CONTAINER(overlay), root);

    /* ---- custom title bar ---- */
    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
    gtk_widget_set_margin_start(header, 7);
    gtk_widget_set_margin_end(header, 7);
    gtk_widget_set_margin_top(header, 6);
    gtk_style_context_add_class(gtk_widget_get_style_context(header),
                                "wozt-titlebar");
    gtk_box_pack_start(GTK_BOX(root), header, FALSE, FALSE, 0);

    GtkWidget *dragbox = gtk_event_box_new();
    gtk_widget_add_events(dragbox, GDK_BUTTON_PRESS_MASK);
    GtkWidget *brand = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
    GtkWidget *appimg = gtk_image_new();
    GdkPixbuf *title_pb = app_icon_pixbuf(app, 16);
    if (title_pb) {
        gtk_image_set_from_pixbuf(GTK_IMAGE(appimg), title_pb);
        g_object_unref(title_pb);
    } else {
        gtk_image_set_from_icon_name(GTK_IMAGE(appimg),
                                     "folder-remote-symbolic",
                                     GTK_ICON_SIZE_MENU);
    }
    gtk_widget_set_valign(appimg, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(brand), appimg, FALSE, FALSE, 0);
    GtkWidget *brand_label = gtk_label_new(APP_NAME);
    gtk_style_context_add_class(gtk_widget_get_style_context(brand_label),
                                "wozt-title");
    gtk_box_pack_start(GTK_BOX(brand), brand_label, FALSE, FALSE, 0);
    app->status_label = gtk_label_new("");
    gtk_style_context_add_class(gtk_widget_get_style_context(app->status_label),
                                "wozt-muted");
    gtk_box_pack_start(GTK_BOX(brand), app->status_label, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(dragbox), brand);
    gtk_box_pack_start(GTK_BOX(header), dragbox, TRUE, TRUE, 0);
    g_signal_connect(dragbox, "button-press-event", G_CALLBACK(drag_move), NULL);

    GtkWidget *tc = wozt_ui_standard_theme_combo(app->std);
    GtkWidget *lc = wozt_ui_standard_language_combo(app->std);
    gtk_box_pack_start(GTK_BOX(header), tc, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(header), lc, FALSE, FALSE, 0);
    g_signal_connect(tc, "changed", G_CALLBACK(on_theme_changed), app);
    g_signal_connect(lc, "changed", G_CALLBACK(on_language_changed), app);
    GtkWidget *rb = gtk_button_new_with_label("↻");
    gtk_widget_set_tooltip_text(rb, "Reload themes and languages");
    gtk_box_pack_start(GTK_BOX(header), rb, FALSE, FALSE, 0);
    g_signal_connect(rb, "clicked", G_CALLBACK(on_reload), app);
    const char *glyphs[] = {"−", "□", "×"};
    const char *tips[] = {"Minimize", "Maximize / restore", "Close"};
    for (int i = 0; i < 3; ++i) {
        GtkWidget *b = gtk_button_new_with_label(glyphs[i]);
        gtk_widget_set_tooltip_text(b, tips[i]);
        gtk_style_context_add_class(gtk_widget_get_style_context(b),
                                    "wozt-window-button");
        gtk_box_pack_start(GTK_BOX(header), b, FALSE, FALSE, 0);
        g_signal_connect(b, "clicked", G_CALLBACK(win_action),
                         GINT_TO_POINTER(i));
    }

    /* ---- dashboard ---- */
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(scroll, 1, 1);
    gtk_box_pack_start(GTK_BOX(root), scroll, TRUE, TRUE, 0);
    app->dashboard = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
    gtk_widget_set_hexpand(app->dashboard, TRUE);
    gtk_widget_set_margin_start(app->dashboard, 6);
    gtk_widget_set_margin_end(app->dashboard, 6);
    gtk_widget_set_margin_top(app->dashboard, 5);
    gtk_widget_set_margin_bottom(app->dashboard, 5);
    gtk_container_add(GTK_CONTAINER(scroll), app->dashboard);
    /* no custom size-allocate handler: GTK's own vexpand distribution gives
     * the surplus to files_line only; row1 keeps its natural height. */

    /* row 1: Share + Server inside one re-orientable box */
    app->row1 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(app->dashboard), app->row1, FALSE, FALSE, 0);
    GtkWidget *g1, *g2;
    app->frame_share = make_frame(app, "Share", "folder-symbolic", &g1, NULL);
    app->frame_server =
        make_frame(app, "Server", "network-server-symbolic", &g2, NULL);
    /* expand+fill in the pack call is what GtkBox actually honours for
     * main-axis growth; both frames share the surplus equally so the split
     * adapts to content/translations (no dead zone right of Server) */
    gtk_box_pack_start(GTK_BOX(app->row1), app->frame_share, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(app->row1), app->frame_server, TRUE, TRUE, 0);
    app->side_by_side = TRUE;   /* row1 starts horizontal; reflow flips it */

    /* Share grid */
    GtkWidget *folder_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    app->folder_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app->folder_entry),
                                   "/path/to/folder");
    gtk_widget_set_hexpand(app->folder_entry, TRUE);
    gtk_box_pack_start(GTK_BOX(folder_row), app->folder_entry, TRUE, TRUE, 0);
    GtkWidget *browse = gtk_button_new_with_label(
        wozt_ui_tr(app->std, "Browse…"));
    gtk_box_pack_start(GTK_BOX(folder_row), browse, FALSE, FALSE, 0);
    g_signal_connect(browse, "clicked", G_CALLBACK(on_browse), app);
    grid_add(app, g1, 0, "Folder", folder_row);

    GtkWidget *port_tok = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    app->port_spin = gtk_spin_button_new_with_range(1, 65535, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(app->port_spin), 8734);
    gtk_widget_set_size_request(app->port_spin, 90, -1);
    gtk_box_pack_start(GTK_BOX(port_tok), app->port_spin, FALSE, FALSE, 0);
    app->token_entry = gtk_entry_new();
    gtk_entry_set_visibility(GTK_ENTRY(app->token_entry), FALSE);
    gtk_entry_set_placeholder_text(GTK_ENTRY(app->token_entry),
                                   wozt_ui_tr(app->std, "optional"));
    gtk_widget_set_hexpand(app->token_entry, TRUE);
    gtk_box_pack_start(GTK_BOX(port_tok), app->token_entry, TRUE, TRUE, 0);
    grid_add(app, g1, 1, "Port / token", port_tok);

    GtkWidget *btn_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    app->rw_check = gtk_check_button_new_with_label(
        wozt_ui_tr(app->std, "Read & write"));
    gtk_box_pack_start(GTK_BOX(btn_row), app->rw_check, FALSE, FALSE, 0);
    GtkWidget *save_btn =
        gtk_button_new_with_label(wozt_ui_tr(app->std, "Save"));
    gtk_box_pack_end(GTK_BOX(btn_row), save_btn, FALSE, FALSE, 0);
    g_signal_connect(save_btn, "clicked", G_CALLBACK(on_save), app);
    app->start_button = gtk_button_new_with_label(
        wozt_ui_tr(app->std, "Start sharing"));
    gtk_style_context_add_class(gtk_widget_get_style_context(app->start_button),
                                "wozt-primary");
    gtk_box_pack_end(GTK_BOX(btn_row), app->start_button, FALSE, FALSE, 0);
    g_signal_connect(app->start_button, "clicked",
                     G_CALLBACK(on_toggle_share), app);
    grid_add(app, g1, 2, "Server", btn_row);

    /* Server grid */
    GtkWidget *state_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    app->server_state =
        gtk_label_new(wozt_ui_tr(app->std, "Stopped"));
    ellipsize_value(app->server_state);
    gtk_label_set_max_width_chars(GTK_LABEL(app->server_state), 30);
    gtk_box_pack_start(GTK_BOX(state_row), app->server_state, FALSE, FALSE, 0);
    app->server_addr = gtk_label_new("—");
    ellipsize_value(app->server_addr);
    gtk_label_set_max_width_chars(GTK_LABEL(app->server_addr), 21);
    gtk_style_context_add_class(gtk_widget_get_style_context(app->server_addr),
                                "wozt-muted");
    gtk_box_pack_end(GTK_BOX(state_row), app->server_addr, FALSE, FALSE, 0);
    grid_add(app, g2, 0, "Status", state_row);

    GtkWidget *cli_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    app->server_clients = gtk_label_new("—");
    ellipsize_value(app->server_clients);
    gtk_label_set_max_width_chars(GTK_LABEL(app->server_clients), 10);
    gtk_box_pack_start(GTK_BOX(cli_row), app->server_clients, FALSE, FALSE, 0);
    GtkWidget *cli_lab = gtk_label_new(wozt_ui_tr(app->std, "clients"));
    gtk_style_context_add_class(gtk_widget_get_style_context(cli_lab),
                                "wozt-muted");
    gtk_box_pack_end(GTK_BOX(cli_row), cli_lab, FALSE, FALSE, 0);
    grid_add(app, g2, 1, "Clients", cli_row);

    GtkWidget *xf_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    app->server_xfer = gtk_label_new("—");
    ellipsize_value(app->server_xfer);
    gtk_label_set_max_width_chars(GTK_LABEL(app->server_xfer), 12);
    gtk_box_pack_start(GTK_BOX(xf_row), app->server_xfer, FALSE, FALSE, 0);
    GtkWidget *xf_lab = gtk_label_new(wozt_ui_tr(app->std, "transferred"));
    gtk_style_context_add_class(gtk_widget_get_style_context(xf_lab),
                                "wozt-muted");
    gtk_box_pack_end(GTK_BOX(xf_row), xf_lab, FALSE, FALSE, 0);
    grid_add(app, g2, 2, "Traffic", xf_row);

    /* row 2: Files explorer (wrapped in a line box for height allocation) */
    GtkWidget *g3, *files_box = NULL;
    app->frame_files =
        make_frame(app, "Files", "folder-documents-symbolic", &g3,
                   &files_box);
    app->files_line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(app->files_line, TRUE);
    gtk_widget_set_vexpand(app->files_line, TRUE);
    gtk_box_pack_start(GTK_BOX(app->dashboard), app->files_line,
                       TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(app->files_line), app->frame_files,
                       TRUE, TRUE, 0);

    GtkWidget *files_outer = files_box;
    gtk_widget_set_margin_bottom(files_outer, 3);

    GtkWidget *ftbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    GtkWidget *up = gtk_button_new_with_label("↑");
    gtk_widget_set_tooltip_text(up, wozt_ui_tr(app->std, "Parent folder"));
    gtk_widget_set_size_request(up, 26, -1);
    gtk_box_pack_start(GTK_BOX(ftbar), up, FALSE, FALSE, 0);
    g_signal_connect(up, "clicked", G_CALLBACK(on_go_up), app);
    app->browse_path = gtk_label_new("/");
    gtk_label_set_single_line_mode(GTK_LABEL(app->browse_path), TRUE);
    gtk_label_set_ellipsize(GTK_LABEL(app->browse_path),
                            PANGO_ELLIPSIZE_START);
    gtk_widget_set_hexpand(app->browse_path, TRUE);
    gtk_box_pack_start(GTK_BOX(ftbar), app->browse_path, TRUE, TRUE, 0);
    GtkWidget *rf = gtk_button_new_with_label("↻");
    gtk_widget_set_tooltip_text(rf, wozt_ui_tr(app->std, "Refresh"));
    gtk_widget_set_size_request(rf, 26, -1);
    gtk_box_pack_end(GTK_BOX(ftbar), rf, FALSE, FALSE, 0);
    g_signal_connect(rf, "clicked", G_CALLBACK(on_refresh), app);
    gtk_box_pack_start(GTK_BOX(files_outer), ftbar, FALSE, FALSE, 0);

    GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw),
                                   GTK_POLICY_AUTOMATIC,
                                   GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(sw, 1, 200);
    gtk_widget_set_vexpand(sw, TRUE);
    gtk_box_pack_start(GTK_BOX(files_outer), sw, TRUE, TRUE, 0);

    /* store: icon, name, abspath, is_dir, size, kind, mtime */
    app->store = gtk_list_store_new(7,
        GDK_TYPE_PIXBUF, G_TYPE_STRING, G_TYPE_STRING,
        G_TYPE_BOOLEAN, G_TYPE_UINT64, G_TYPE_INT, G_TYPE_INT64);

    app->tree_view = gtk_tree_view_new_with_model(
        GTK_TREE_MODEL(app->store));
    gtk_tree_view_set_headers_visible(GTK_TREE_VIEW(app->tree_view), TRUE);

    /* Name: icon + text in a single column */
    GtkCellRenderer *icon_cr = gtk_cell_renderer_pixbuf_new();
    GtkCellRenderer *name_cr = gtk_cell_renderer_text_new();
    g_object_set(name_cr, "ellipsize", PANGO_ELLIPSIZE_END, NULL);
    GtkTreeViewColumn *col_name = gtk_tree_view_column_new_with_attributes(
        wozt_ui_tr(app->std, "Name"), name_cr, "text", 1, NULL);
    gtk_tree_view_column_pack_start(col_name, icon_cr, FALSE);
    gtk_tree_view_column_add_attribute(col_name, icon_cr, "pixbuf", 0);
    gtk_tree_view_column_set_sort_column_id(col_name, 1);
    gtk_tree_view_column_set_resizable(col_name, TRUE);
    gtk_tree_view_column_set_expand(col_name, TRUE);
    gtk_tree_view_column_set_min_width(col_name, 160);
    gtk_tree_view_append_column(GTK_TREE_VIEW(app->tree_view), col_name);

    GtkCellRenderer *size_cr = gtk_cell_renderer_text_new();
    gtk_cell_renderer_set_alignment(size_cr, 1.0, 0.5);
    GtkTreeViewColumn *col_size = gtk_tree_view_column_new();
    gtk_tree_view_column_set_title(col_size,
                                   wozt_ui_tr(app->std, "Size"));
    gtk_tree_view_column_pack_start(col_size, size_cr, TRUE);
    gtk_tree_view_column_set_cell_data_func(col_size, size_cr,
                                            size_cell_data, NULL, NULL);
    gtk_tree_view_column_set_sort_column_id(col_size, 4);
    gtk_tree_view_column_set_resizable(col_size, TRUE);
    gtk_tree_view_append_column(GTK_TREE_VIEW(app->tree_view), col_size);

    GtkCellRenderer *type_cr = gtk_cell_renderer_text_new();
    GtkTreeViewColumn *col_type = gtk_tree_view_column_new();
    gtk_tree_view_column_set_title(col_type,
                                   wozt_ui_tr(app->std, "Type"));
    gtk_tree_view_column_pack_start(col_type, type_cr, TRUE);
    gtk_tree_view_column_set_cell_data_func(col_type, type_cr,
                                            type_cell_data, app, NULL);
    gtk_tree_view_column_set_sort_column_id(col_type, 5);
    gtk_tree_view_column_set_resizable(col_type, TRUE);
    gtk_tree_view_append_column(GTK_TREE_VIEW(app->tree_view), col_type);

    GtkCellRenderer *mt_cr = gtk_cell_renderer_text_new();
    gtk_cell_renderer_set_alignment(mt_cr, 1.0, 0.5);
    GtkTreeViewColumn *col_mt = gtk_tree_view_column_new();
    gtk_tree_view_column_set_title(col_mt,
                                   wozt_ui_tr(app->std, "Modified"));
    gtk_tree_view_column_pack_start(col_mt, mt_cr, TRUE);
    gtk_tree_view_column_set_cell_data_func(col_mt, mt_cr,
                                            mtime_cell_data, NULL, NULL);
    gtk_tree_view_column_set_sort_column_id(col_mt, 6);
    gtk_tree_view_column_set_resizable(col_mt, TRUE);
    gtk_tree_view_append_column(GTK_TREE_VIEW(app->tree_view), col_mt);

    /* clickable headers sort the store (it is a GtkTreeSortable) */
    GtkTreeSortable *sort = GTK_TREE_SORTABLE(app->store);
    gtk_tree_sortable_set_sort_func(sort, 1, sort_name, NULL, NULL);
    gtk_tree_sortable_set_sort_func(sort, 4, sort_size, NULL, NULL);
    gtk_tree_sortable_set_sort_func(sort, 5, sort_type, NULL, NULL);
    gtk_tree_sortable_set_sort_func(sort, 6, sort_mtime, NULL, NULL);
    gtk_tree_sortable_set_sort_column_id(sort, 1, GTK_SORT_ASCENDING);

    gtk_container_add(GTK_CONTAINER(sw), app->tree_view);
    g_signal_connect(app->tree_view, "row-activated",
                     G_CALLBACK(on_row_activated), app);
    GtkTreeSelection *tsel =
        gtk_tree_view_get_selection(GTK_TREE_VIEW(app->tree_view));
    gtk_tree_selection_set_mode(tsel, GTK_SELECTION_MULTIPLE);
    gtk_tree_view_set_rubber_banding(GTK_TREE_VIEW(app->tree_view), TRUE);
    g_signal_connect(tsel, "changed",
                     G_CALLBACK(on_selection_changed), app);
    ui_explorer_install_interactions(app);

    /* ---- footer: selection info + version ---- */
    GtkWidget *footer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
    gtk_widget_set_margin_start(footer, 7);
    gtk_widget_set_margin_end(footer, 7);
    gtk_widget_set_margin_bottom(footer, 6);
    app->info_label = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(app->info_label), 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(app->info_label),
                            PANGO_ELLIPSIZE_END);
    gtk_label_set_line_wrap(GTK_LABEL(app->info_label), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(app->info_label), 60);
    gtk_widget_set_hexpand(app->info_label, TRUE);
    gtk_box_pack_start(GTK_BOX(footer), app->info_label, TRUE, TRUE, 0);
    GtkWidget *ver = gtk_label_new("netfs-share v" APP_VERSION_FULL);
    gtk_style_context_add_class(gtk_widget_get_style_context(ver),
                                "wozt-muted");
    gtk_box_pack_end(GTK_BOX(footer), ver, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(root), footer, FALSE, FALSE, 0);

    /* ---- resize zones (8) ---- */
    wozt_add_resize_zones(overlay, win);
    GList *children = gtk_container_get_children(GTK_CONTAINER(overlay));
    int z = 0;
    for (GList *i = children; i; i = i->next)
        if (i->data != root && z < 8) {
            app->zones[z++] = GTK_WIDGET(i->data);
            gtk_widget_set_no_show_all(app->zones[z - 1], TRUE);
            gtk_widget_show(app->zones[z - 1]);
        }
    g_list_free(children);

    g_signal_connect(win, "window-state-event", G_CALLBACK(win_state), app);
    g_signal_connect(win, "configure-event", G_CALLBACK(win_configure), app);
    g_signal_connect(win, "delete-event", G_CALLBACK(win_delete), app);
    g_signal_connect(win, "destroy", G_CALLBACK(gtk_main_quit), NULL);

    return win;
}

/* Responsive reflow: Share+Server side by side when wide, stacked when
 * narrow; Files always full width. The two top frames live permanently in
 * row1 — only its orientation changes. */
void ui_reflow(App *app, int width)
{
    int avail = MAX(1, width - 30);
    int a = widget_pref_width(app->frame_share);
    int b = widget_pref_width(app->frame_server);
    int need = a + b + 12;
    /* hysteresis: switch to stacked only 10px below the need, back to
     * side-by-side only 10px above it — a resize hovering on the boundary
     * cannot oscillate the orientation */
    gboolean side = app->side_by_side ? (avail >= need - 10)
                                    : (avail >= need + 10);
    if (side == app->side_by_side) return;
    app->side_by_side = side;

    gtk_orientable_set_orientation(GTK_ORIENTABLE(app->row1),
        side ? GTK_ORIENTATION_HORIZONTAL : GTK_ORIENTATION_VERTICAL);
    gtk_box_set_spacing(GTK_BOX(app->row1), side ? 6 : 5);
    /* expand only along the row's main axis: side-by-side the two frames
     * split the width; stacked they must keep their natural height and
     * only fill the width (fill stays TRUE for the cross axis) */
    gtk_box_set_child_packing(GTK_BOX(app->row1), app->frame_share,
                              side, TRUE, 0, GTK_PACK_START);
    gtk_box_set_child_packing(GTK_BOX(app->row1), app->frame_server,
                              side, TRUE, 0, GTK_PACK_START);
    gtk_widget_show_all(app->dashboard);
}

/* ---- layout self-test ----------------------------------------------------
 * CI geometry assertions: resizes the window through a matrix of sizes and
 * languages, then checks the GTK allocations — top panels must keep their
 * natural height, the explorer must absorb the vertical surplus, and the
 * Share/Server split must fill the width without dead zones. */

typedef struct {
    int w, h;
    const char *lang;
} LayoutCase;

static const LayoutCase layout_cases[] = {
    {560, 420, "en"}, {880, 640, "en"}, {880, 1040, "en"},
    {1280, 720, "en"}, {1920, 1080, "en"},
    {880, 640, "fr"}, {880, 640, "de"},
};

static int lt_idx, lt_phase;
static int lt_share_h_640 = -1, lt_files_h_640 = -1, lt_share_h_1040 = -1;

static void lt_check(App *app, gboolean ok, const char *what)
{
    if (ok) return;
    ++app->self_test_failures;
    printf("LAYOUT FAIL %s\n", what);
}

static gboolean layout_tick(gpointer data)
{
    App *app = data;
    if (lt_idx >= (int)G_N_ELEMENTS(layout_cases)) {
        printf("LAYOUT-SELFTEST failures=%d\n", app->self_test_failures);
        gtk_main_quit();
        return G_SOURCE_REMOVE;
    }
    const LayoutCase *c = &layout_cases[lt_idx];
    if (lt_phase == 0) {
        if (c->lang && g_strcmp0(c->lang,
                wozt_ui_standard_language_id(app->std)))
            wozt_ui_standard_apply_language(app->std, c->lang, app->window);
        ui_translate_columns(app);
        gtk_window_resize(GTK_WINDOW(app->window), c->w, c->h);
        gtk_widget_queue_resize(app->window);
        lt_phase = 1;
        return G_SOURCE_CONTINUE;
    }
    lt_phase = 0;
    const int idx = lt_idx++;

    GtkAllocation wa, da, ra, sa, ta, la, fa;
    gtk_widget_get_allocation(app->window, &wa);
    gtk_widget_get_allocation(app->dashboard, &da);
    gtk_widget_get_allocation(app->row1, &ra);
    gtk_widget_get_allocation(app->frame_share, &sa);
    gtk_widget_get_allocation(app->frame_server, &ta);
    gtk_widget_get_allocation(app->files_line, &la);
    gtk_widget_get_allocation(app->frame_files, &fa);
    GtkWidget *footer = gtk_widget_get_parent(app->info_label);
    GtkAllocation foot;
    gtk_widget_get_allocation(footer, &foot);
    int fx = 0, fy = 0;
    gtk_widget_translate_coordinates(footer, app->window,
                                     0, foot.height, &fx, &fy);

    gboolean horiz =
        gtk_orientable_get_orientation(GTK_ORIENTABLE(app->row1)) ==
        GTK_ORIENTATION_HORIZONTAL;
    printf("LAYOUT %dx%d %s orient=%c hexp_s=%d hexp_t=%d vexp_f=%d "
           "dash=%dx%d row1=%dx%d@%d,%d "
           "share=%dx%d@%d,%d "
           "server=%dx%d@%d,%d files=%dx%d@%d,%d win=%dx%d\n",
           c->w, c->h, c->lang, horiz ? 'H' : 'V',
           gtk_widget_get_hexpand(app->frame_share),
           gtk_widget_get_hexpand(app->frame_server),
           gtk_widget_get_vexpand(app->files_line),
           da.width, da.height, ra.width, ra.height, ra.x, ra.y,
           sa.width, sa.height, sa.x, sa.y,
           ta.width, ta.height, ta.x, ta.y,
           la.width, la.height, la.x, la.y,
           wa.width, wa.height);

    char what[160];

    /* window reached the requested size */
    snprintf(what, sizeof what, "%dx%d %s: window size %dx%d",
             c->w, c->h, c->lang, wa.width, wa.height);
    lt_check(app, abs(wa.width - c->w) <= 2 && abs(wa.height - c->h) <= 2,
             what);

    /* top panels keep a sane natural height (regression: they used to
     * swallow ~160px each of vertical surplus) */
    snprintf(what, sizeof what, "%dx%d %s: share height %d",
             c->w, c->h, c->lang, sa.height);
    lt_check(app, sa.height > 40 && sa.height <= 180, what);
    snprintf(what, sizeof what, "%dx%d %s: server height %d",
             c->w, c->h, c->lang, ta.height);
    lt_check(app, ta.height > 40 && ta.height <= 180, what);

    /* no overlap between the two top panels */
    if (horiz) {
        lt_check(app, ta.x >= sa.x + sa.width - 1,
                 "side-by-side panels overlap");
        /* Server must reach the right edge: no dead zone */
        snprintf(what, sizeof what, "%dx%d %s: right gap %d",
                 c->w, c->h, c->lang,
                 ra.width - (ta.x + ta.width));
        lt_check(app, ra.width - (ta.x + ta.width) <= 8, what);
    } else {
        lt_check(app, ta.y >= sa.y + sa.height - 1,
                 "stacked panels overlap");
        /* stacked: both frames use the full width */
        lt_check(app, abs(sa.width - ra.width) <= 2 &&
                    abs(ta.width - ra.width) <= 2,
                 "stacked frame not full width");
    }

    /* Files sits below row1, inside the dashboard, with real height */
    lt_check(app, la.y >= ra.y + ra.height - 1,
             "files_line overlaps row1");
    /* child allocations carry the dashboard's margin offset (~5px), so
     * allow a small tolerance on the bottom-edge comparison */
    lt_check(app, la.y + la.height <= da.height + 8,
             "files_line overflows dashboard");
    snprintf(what, sizeof what, "%dx%d %s: files height %d",
             c->w, c->h, c->lang, la.height);
    lt_check(app, la.height >= 60, what);

    /* footer anchored at the bottom of the window */
    snprintf(what, sizeof what, "%dx%d %s: footer bottom y=%d win=%d",
             c->w, c->h, c->lang, fy, wa.height);
    lt_check(app, fy >= wa.height - 30 && fy <= wa.height + 2, what);

    /* vertical surplus must go to the explorer, not the top panels:
     * 880x640 vs 880x1040 (en) — panels identical, files grows ~400px */
    if (idx == 1) { lt_share_h_640 = sa.height; lt_files_h_640 = la.height; }
    if (idx == 2) {
        lt_share_h_1040 = sa.height;
        snprintf(what, sizeof what,
                 "vertical surplus: share %d->%d files %d->%d",
                 lt_share_h_640, sa.height, lt_files_h_640, la.height);
        lt_check(app, abs(sa.height - lt_share_h_640) <= 2 &&
                    la.height - lt_files_h_640 >= 300, what);
    }
    return G_SOURCE_CONTINUE;
}

void ui_layout_self_test(App *app)
{
    lt_idx = lt_phase = 0;
    lt_share_h_640 = lt_files_h_640 = lt_share_h_1040 = -1;
    app->self_test_failures = 0;
    gtk_widget_show_all(app->window);
    gtk_window_present(GTK_WINDOW(app->window));
    g_timeout_add(250, layout_tick, app);
}
