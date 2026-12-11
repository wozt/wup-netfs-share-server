#include "app.h"
#include <sys/stat.h>
#include <string.h>
#include <stdlib.h>
#include <glib/gstdio.h>
#include <errno.h>

enum {
    CLIP_GNOME_FILES,
    CLIP_KDE_CUT,
    CLIP_URI_LIST,
    CLIP_TEXT
};

typedef struct {
    App *app;
    GList *paths;
    gboolean cut;
} FileClipData;

typedef struct {
    App *app;
    GList *paths;
    char *destdir;
    gboolean move;
    gboolean clear_owned_clipboard;
} TransferJob;

static GtkTargetEntry clipboard_targets[] = {
    { (char *)"x-special/gnome-copied-files", 0, CLIP_GNOME_FILES },
    { (char *)"application/x-kde-cutselection", 0, CLIP_KDE_CUT },
    { (char *)"text/uri-list", 0, CLIP_URI_LIST },
    { (char *)"UTF8_STRING", 0, CLIP_TEXT },
    { (char *)"text/plain", 0, CLIP_TEXT }
};

static GtkTargetEntry uri_target[] = {
    { (char *)"text/uri-list", 0, 0 }
};

static char *canonical_path(const char *path)
{
    if (!path || !*path) return NULL;
    char *rp = realpath(path, NULL);
    if (rp) {
        char *out = g_strdup(rp);
        free(rp);
        return out;
    }
    char *dir = g_path_get_dirname(path);
    char *base = g_path_get_basename(path);
    char *rd = realpath(dir, NULL);
    char *out = NULL;
    if (rd) {
        out = !strcmp(rd, "/") ? g_build_filename("/", base, NULL)
                               : g_build_filename(rd, base, NULL);
        free(rd);
    }
    g_free(dir);
    g_free(base);
    return out;
}

static gboolean same_or_child_path(const char *parent, const char *path)
{
    if (!parent || !path) return FALSE;
    if (!strcmp(parent, path)) return TRUE;
    if (!strcmp(parent, "/")) return path[0] == '/';
    size_t n = strlen(parent);
    return !strncmp(parent, path, n) && path[n] == '/';
}

static gboolean path_inside_share(App *app, const char *path)
{
    if (!app->share_dir || !*app->share_dir || !path) return FALSE;
    char *root = canonical_path(app->share_dir);
    char *p = canonical_path(path);
    gboolean ok = root && p && same_or_child_path(root, p);
    g_free(root);
    g_free(p);
    return ok;
}

static gboolean lexists(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0;
}

static gboolean is_real_directory(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static gboolean copy_gfile_recursive(GFile *src, GFile *dst, GError **err)
{
    GFileInfo *info = g_file_query_info(src,
        G_FILE_ATTRIBUTE_STANDARD_TYPE,
        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, err);
    if (!info) return FALSE;
    GFileType type = g_file_info_get_file_type(info);
    g_object_unref(info);

    if (type == G_FILE_TYPE_DIRECTORY) {
        if (!g_file_make_directory(dst, NULL, err)) return FALSE;
        GFileEnumerator *en = g_file_enumerate_children(src,
            G_FILE_ATTRIBUTE_STANDARD_NAME,
            G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, err);
        if (!en) return FALSE;
        gboolean ok = TRUE;
        for (;;) {
            GFileInfo *child_info = g_file_enumerator_next_file(en, NULL, err);
            if (!child_info) break;
            const char *name = g_file_info_get_name(child_info);
            GFile *child_src = g_file_get_child(src, name);
            GFile *child_dst = g_file_get_child(dst, name);
            ok = copy_gfile_recursive(child_src, child_dst, err);
            g_object_unref(child_src);
            g_object_unref(child_dst);
            g_object_unref(child_info);
            if (!ok) break;
        }
        g_object_unref(en);
        return ok;
    }

    if (type == G_FILE_TYPE_REGULAR || type == G_FILE_TYPE_SYMBOLIC_LINK)
        return g_file_copy(src, dst, G_FILE_COPY_NOFOLLOW_SYMLINKS,
                           NULL, NULL, NULL, err);

    g_set_error(err, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                "Unsupported file type");
    return FALSE;
}

static gboolean delete_gfile_recursive(GFile *file, GError **err)
{
    GFileInfo *info = g_file_query_info(file,
        G_FILE_ATTRIBUTE_STANDARD_TYPE,
        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, err);
    if (!info) return FALSE;
    GFileType type = g_file_info_get_file_type(info);
    g_object_unref(info);
    if (type == G_FILE_TYPE_DIRECTORY) {
        GFileEnumerator *en = g_file_enumerate_children(file,
            G_FILE_ATTRIBUTE_STANDARD_NAME,
            G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, err);
        if (!en) return FALSE;
        gboolean ok = TRUE;
        for (;;) {
            GFileInfo *child_info = g_file_enumerator_next_file(en, NULL, err);
            if (!child_info) break;
            GFile *child = g_file_get_child(file,
                g_file_info_get_name(child_info));
            ok = delete_gfile_recursive(child, err);
            g_object_unref(child);
            g_object_unref(child_info);
            if (!ok) break;
        }
        g_object_unref(en);
        if (!ok) return FALSE;
    }
    return g_file_delete(file, NULL, err);
}

static gboolean move_with_recursive_fallback(const char *src, const char *dst,
                                             GError **err)
{
    GFile *s = g_file_new_for_path(src);
    GFile *d = g_file_new_for_path(dst);
    GError *move_err = NULL;
    if (g_file_move(s, d, G_FILE_COPY_NOFOLLOW_SYMLINKS,
                    NULL, NULL, NULL, &move_err)) {
        g_object_unref(s);
        g_object_unref(d);
        return TRUE;
    }
    gboolean retry = move_err &&
        (g_error_matches(move_err, G_IO_ERROR, G_IO_ERROR_WOULD_RECURSE) ||
         g_error_matches(move_err, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED));
    if (!retry) {
        if (move_err) g_propagate_error(err, move_err);
        g_object_unref(s);
        g_object_unref(d);
        return FALSE;
    }
    g_clear_error(&move_err);
    if (!copy_gfile_recursive(s, d, err)) {
        g_object_unref(s);
        g_object_unref(d);
        return FALSE;
    }
    gboolean ok = delete_gfile_recursive(s, err);
    g_object_unref(s);
    g_object_unref(d);
    return ok;
}

static char *unique_copy_destination(const char *destdir, const char *base)
{
    char *dst = g_build_filename(destdir, base, NULL);
    if (!lexists(dst)) return dst;
    g_free(dst);

    const char *dot = strrchr(base, '.');
    if (!dot || dot == base) dot = NULL;
    char *stem = dot ? g_strndup(base, (gsize)(dot - base)) : g_strdup(base);
    const char *ext = dot ? dot : "";
    for (int i = 1; i < 1000; ++i) {
        char *name = i == 1
            ? g_strdup_printf("%s (copy)%s", stem, ext)
            : g_strdup_printf("%s (copy %d)%s", stem, i, ext);
        dst = g_build_filename(destdir, name, NULL);
        g_free(name);
        if (!lexists(dst)) {
            g_free(stem);
            return dst;
        }
        g_free(dst);
    }
    g_free(stem);
    return g_build_filename(destdir, base, NULL);
}

static gboolean transfer_one(const char *src, const char *destdir,
                             gboolean move, GError **err)
{
    char *base = g_path_get_basename(src);
    if (!base || !*base || !strcmp(base, ".") || !strcmp(base, "..")) {
        g_set_error(err, G_IO_ERROR, G_IO_ERROR_INVALID_FILENAME,
                    "Invalid file name");
        g_free(base);
        return FALSE;
    }
    char *dst = move ? g_build_filename(destdir, base, NULL)
                     : unique_copy_destination(destdir, base);
    g_free(base);

    char *csrc = canonical_path(src);
    char *cdst = canonical_path(dst);
    if (is_real_directory(src) && csrc && cdst &&
        same_or_child_path(csrc, cdst)) {
        g_set_error(err, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                    move ? "Cannot move a folder into itself"
                         : "Cannot copy a folder into itself");
        g_free(csrc);
        g_free(cdst);
        g_free(dst);
        return FALSE;
    }
    g_free(csrc);
    g_free(cdst);

    if (move && lexists(dst)) {
        g_set_error(err, G_IO_ERROR, G_IO_ERROR_EXISTS,
                    "Destination already exists: %s", dst);
        g_free(dst);
        return FALSE;
    }

    gboolean ok;
    if (move) {
        ok = move_with_recursive_fallback(src, dst, err);
    } else {
        GFile *s = g_file_new_for_path(src);
        GFile *d = g_file_new_for_path(dst);
        ok = copy_gfile_recursive(s, d, err);
        g_object_unref(s);
        g_object_unref(d);
    }
    g_free(dst);
    return ok;
}

static gboolean transfer_paths(App *app, GList *paths, const char *destdir,
                               gboolean move, GError **err)
{
    if (!path_inside_share(app, destdir)) {
        g_set_error(err, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                    "Destination is outside the shared folder");
        return FALSE;
    }
    for (GList *p = paths; p; p = p->next) {
        const char *src = p->data;
        if (!src || !*src) continue;
        if (!transfer_one(src, destdir, move, err))
            return FALSE;
    }
    return TRUE;
}

static GList *copy_path_list(GList *paths)
{
    GList *out = NULL;
    for (GList *p = paths; p; p = p->next)
        out = g_list_append(out, g_strdup(p->data));
    return out;
}

static void transfer_job_free(gpointer data)
{
    TransferJob *job = data;
    if (!job) return;
    g_list_free_full(job->paths, g_free);
    g_free(job->destdir);
    g_free(job);
}

static void transfer_thread(GTask *task, gpointer source, gpointer task_data,
                            GCancellable *cancellable)
{
    (void)source;
    (void)cancellable;
    TransferJob *job = task_data;
    GError *err = NULL;
    gboolean ok = transfer_paths(job->app, job->paths, job->destdir,
                                 job->move, &err);
    if (ok)
        g_task_return_boolean(task, TRUE);
    else
        g_task_return_error(task, err);
}

static void clear_file_clipboard_data(App *app)
{
    g_list_free_full(app->clipboard_paths, g_free);
    app->clipboard_paths = NULL;
    app->clipboard_cut = FALSE;
}

static void transfer_done(GObject *source, GAsyncResult *result, gpointer data)
{
    (void)source;
    (void)data;
    GTask *task = G_TASK(result);
    TransferJob *job = g_task_get_task_data(task);
    GError *err = NULL;
    gboolean ok = g_task_propagate_boolean(task, &err);
    if (ok) {
        if (job->move && job->clear_owned_clipboard &&
            job->app->clipboard_owned) {
            clear_file_clipboard_data(job->app);
            job->app->clipboard_owned = FALSE;
            gtk_clipboard_clear(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD));
        }
    } else {
        GtkWidget *dlg = gtk_message_dialog_new(
            GTK_WINDOW(job->app->window), GTK_DIALOG_MODAL,
            GTK_MESSAGE_ERROR, GTK_BUTTONS_OK,
            "%s", wozt_ui_tr(job->app->std, "File operation failed"));
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dlg),
            "%s", err ? err->message : "");
        gtk_dialog_run(GTK_DIALOG(dlg));
        gtk_widget_destroy(dlg);
        if (err) g_error_free(err);
    }
    ui_explorer_refresh(job->app);
}

static void start_transfer(App *app, GList *paths, const char *destdir,
                           gboolean move)
{
    if (!paths || !destdir || !*destdir) return;
    TransferJob *job = g_new0(TransferJob, 1);
    job->app = app;
    job->paths = copy_path_list(paths);
    job->destdir = g_strdup(destdir);
    job->move = move;
    job->clear_owned_clipboard = move && app->clipboard_owned;
    gtk_label_set_text(GTK_LABEL(app->info_label),
        wozt_ui_tr(app->std, move ? "Moving files…" : "Copying files…"));
    GTask *task = g_task_new(NULL, NULL, transfer_done, NULL);
    g_task_set_task_data(task, job, transfer_job_free);
    g_task_run_in_thread(task, transfer_thread);
    g_object_unref(task);
}

static void file_clip_data_free(FileClipData *data)
{
    if (!data) return;
    g_list_free_full(data->paths, g_free);
    g_free(data);
}

static gchar **paths_to_uris(GList *paths)
{
    guint n = g_list_length(paths);
    gchar **uris = g_new0(gchar *, n + 1);
    guint i = 0;
    for (GList *p = paths; p; p = p->next) {
        gchar *uri = g_filename_to_uri(p->data, NULL, NULL);
        if (uri) uris[i++] = uri;
    }
    return uris;
}

static void clipboard_get_cb(GtkClipboard *clipboard,
                             GtkSelectionData *selection, guint info,
                             gpointer data)
{
    (void)clipboard;
    FileClipData *clip = data;
    if (info == CLIP_KDE_CUT) {
        const guchar byte = clip->cut ? '1' : '0';
        gtk_selection_data_set(selection,
            gdk_atom_intern_static_string("application/x-kde-cutselection"),
            8, &byte, 1);
        return;
    }
    if (info == CLIP_GNOME_FILES) {
        GString *out = g_string_new(clip->cut ? "cut" : "copy");
        for (GList *p = clip->paths; p; p = p->next) {
            gchar *uri = g_filename_to_uri(p->data, NULL, NULL);
            if (uri) {
                g_string_append_c(out, '\n');
                g_string_append(out, uri);
                g_free(uri);
            }
        }
        gtk_selection_data_set(selection,
            gdk_atom_intern_static_string("x-special/gnome-copied-files"),
            8, (const guchar *)out->str, (gint)out->len);
        g_string_free(out, TRUE);
        return;
    }
    if (info == CLIP_URI_LIST) {
        gchar **uris = paths_to_uris(clip->paths);
        gtk_selection_data_set_uris(selection, uris);
        g_strfreev(uris);
        return;
    }
    GString *text = g_string_new("");
    for (GList *p = clip->paths; p; p = p->next) {
        if (text->len) g_string_append_c(text, '\n');
        g_string_append(text, (const char *)p->data);
    }
    gtk_selection_data_set_text(selection, text->str, (gint)text->len);
    g_string_free(text, TRUE);
}

static void clipboard_clear_cb(GtkClipboard *clipboard, gpointer data)
{
    (void)clipboard;
    FileClipData *clip = data;
    clip->app->clipboard_owned = FALSE;
    file_clip_data_free(clip);
}

static void store_file_clipboard(App *app, GList *paths, gboolean cut)
{
    clear_file_clipboard_data(app);
    app->clipboard_paths = copy_path_list(paths);
    app->clipboard_cut = cut;
    app->clipboard_owned = FALSE;

    FileClipData *clip = g_new0(FileClipData, 1);
    clip->app = app;
    clip->paths = copy_path_list(paths);
    clip->cut = cut;
    GtkClipboard *cb = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
    if (gtk_clipboard_set_with_data(cb, clipboard_targets,
                                    G_N_ELEMENTS(clipboard_targets),
                                    clipboard_get_cb, clipboard_clear_cb,
                                    clip))
        app->clipboard_owned = TRUE;
    else
        file_clip_data_free(clip);
}

static void add_file_uri_line(const char *line, GList **paths)
{
    if (!line || !*line) return;
    char *clean = g_strchomp(g_strdup(line));
    gchar *path = NULL;
    if (g_str_has_prefix(clean, "file://"))
        path = g_filename_from_uri(clean, NULL, NULL);
    else if (clean[0] == '/')
        path = g_strdup(clean);
    if (path && !g_list_find_custom(*paths, path,
                                    (GCompareFunc)g_strcmp0))
        *paths = g_list_append(*paths, path);
    else
        g_free(path);
    g_free(clean);
}

static GList *paths_from_uri_list_data(GtkSelectionData *data)
{
    GList *paths = NULL;
    gchar **uris = gtk_selection_data_get_uris(data);
    if (!uris) return NULL;
    for (guint i = 0; uris[i]; ++i)
        add_file_uri_line(uris[i], &paths);
    g_strfreev(uris);
    return paths;
}

static GList *paths_from_gnome_clipboard(GtkSelectionData *data,
                                         gboolean *cut)
{
    const guchar *raw = gtk_selection_data_get_data(data);
    gint len = gtk_selection_data_get_length(data);
    if (!raw || len <= 0) return NULL;
    char *text = g_strndup((const char *)raw, len);
    gchar **lines = g_strsplit(text, "\n", -1);
    g_free(text);
    GList *paths = NULL;
    if (lines[0]) {
        gchar *verb = g_strstrip(lines[0]);
        if (!strcmp(verb, "cut")) *cut = TRUE;
        else if (!strcmp(verb, "copy")) *cut = FALSE;
    }
    for (guint i = 1; lines[i]; ++i)
        add_file_uri_line(lines[i], &paths);
    g_strfreev(lines);
    return paths;
}

static gboolean clipboard_file_paths(App *app, GList **paths_out,
                                     gboolean *cut_out)
{
    *paths_out = NULL;
    *cut_out = FALSE;
    if (app->clipboard_owned && app->clipboard_paths) {
        *paths_out = copy_path_list(app->clipboard_paths);
        *cut_out = app->clipboard_cut;
        return TRUE;
    }

    GtkClipboard *cb = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
    GdkAtom gnome = gdk_atom_intern_static_string("x-special/gnome-copied-files");
    if (gtk_clipboard_wait_is_target_available(cb, gnome)) {
        GtkSelectionData *data = gtk_clipboard_wait_for_contents(cb, gnome);
        if (data) {
            gboolean cut = FALSE;
            GList *paths = paths_from_gnome_clipboard(data, &cut);
            gtk_selection_data_free(data);
            if (paths) {
                *paths_out = paths;
                *cut_out = cut;
                return TRUE;
            }
        }
    }

    GdkAtom uris_atom = gdk_atom_intern_static_string("text/uri-list");
    if (gtk_clipboard_wait_is_target_available(cb, uris_atom)) {
        GtkSelectionData *data = gtk_clipboard_wait_for_contents(cb, uris_atom);
        if (data) {
            GList *paths = paths_from_uri_list_data(data);
            gtk_selection_data_free(data);
            gboolean cut = FALSE;
            GdkAtom kde = gdk_atom_intern_static_string("application/x-kde-cutselection");
            if (gtk_clipboard_wait_is_target_available(cb, kde)) {
                GtkSelectionData *kd = gtk_clipboard_wait_for_contents(cb, kde);
                if (kd) {
                    const guchar *raw = gtk_selection_data_get_data(kd);
                    cut = raw && gtk_selection_data_get_length(kd) > 0 && raw[0] == '1';
                    gtk_selection_data_free(kd);
                }
            }
            if (paths) {
                *paths_out = paths;
                *cut_out = cut;
                return TRUE;
            }
        }
    }

    gchar *text = gtk_clipboard_wait_for_text(cb);
    if (text) {
        gchar **lines = g_strsplit(text, "\n", -1);
        for (guint i = 0; lines[i]; ++i)
            add_file_uri_line(lines[i], paths_out);
        g_strfreev(lines);
        g_free(text);
    }
    return *paths_out != NULL;
}

static gboolean clipboard_has_files(App *app)
{
    if (app->clipboard_owned && app->clipboard_paths) return TRUE;
    GtkClipboard *cb = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
    return gtk_clipboard_wait_is_target_available(cb,
        gdk_atom_intern_static_string("x-special/gnome-copied-files")) ||
        gtk_clipboard_wait_is_target_available(cb,
        gdk_atom_intern_static_string("text/uri-list"));
}

static GList *selected_file_paths(App *app)
{
    GtkTreeSelection *sel = gtk_tree_view_get_selection(
        GTK_TREE_VIEW(app->tree_view));
    GtkTreeModel *model = NULL;
    GList *rows = gtk_tree_selection_get_selected_rows(sel, &model);
    GList *paths = NULL;
    for (GList *r = rows; r; r = r->next) {
        GtkTreeIter it;
        if (!gtk_tree_model_get_iter(model, &it, r->data)) continue;
        gchar *name = NULL, *path = NULL;
        gtk_tree_model_get(model, &it, 1, &name, 2, &path, -1);
        if (path && name && strcmp(name, "..") && path_inside_share(app, path))
            paths = g_list_append(paths, g_strdup(path));
        g_free(name);
        g_free(path);
    }
    g_list_free_full(rows, (GDestroyNotify)gtk_tree_path_free);
    return paths;
}

static gboolean first_selected(App *app, char **path_out, gboolean *is_dir_out,
                               char **name_out)
{
    GtkTreeIter it;
    GtkTreeSelection *sel = gtk_tree_view_get_selection(
        GTK_TREE_VIEW(app->tree_view));
    GtkTreeModel *model = NULL;
    GList *rows = gtk_tree_selection_get_selected_rows(sel, &model);
    if (!rows) return FALSE;
    gboolean have_iter = gtk_tree_model_get_iter(model, &it, rows->data);
    g_list_free_full(rows, (GDestroyNotify)gtk_tree_path_free);
    if (!have_iter) return FALSE;
    gchar *name = NULL, *path = NULL;
    gboolean is_dir = FALSE;
    gtk_tree_model_get(model, &it, 1, &name, 2, &path, 3, &is_dir, -1);
    if (!path || (name && !strcmp(name, ".."))) {
        g_free(name);
        g_free(path);
        return FALSE;
    }
    if (path_out) *path_out = path; else g_free(path);
    if (name_out) *name_out = name; else g_free(name);
    if (is_dir_out) *is_dir_out = is_dir;
    return TRUE;
}

static void open_local_path(App *app, const char *path, gboolean is_dir)
{
    if (!path) return;
    if (is_dir) {
        ui_explorer_goto(app, path);
        return;
    }
    gchar *uri = g_filename_to_uri(path, NULL, NULL);
    if (!uri) return;
    GError *err = NULL;
    if (!g_app_info_launch_default_for_uri(uri, NULL, &err) && err)
        g_error_free(err);
    g_free(uri);
}

static void show_error(App *app, const char *message)
{
    GtkWidget *dlg = gtk_message_dialog_new(
        GTK_WINDOW(app->window), GTK_DIALOG_MODAL,
        GTK_MESSAGE_ERROR, GTK_BUTTONS_OK,
        "%s", wozt_ui_tr(app->std, "File operation failed"));
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dlg),
                                             "%s", message ? message : "");
    gtk_dialog_run(GTK_DIALOG(dlg));
    gtk_widget_destroy(dlg);
}

static void action_open(GtkMenuItem *item, gpointer data)
{
    (void)item;
    App *app = data;
    char *path = NULL;
    gboolean is_dir = FALSE;
    if (first_selected(app, &path, &is_dir, NULL)) {
        open_local_path(app, path, is_dir);
        g_free(path);
    }
}

static void action_open_file_manager(GtkMenuItem *item, gpointer data)
{
    (void)item;
    App *app = data;
    char *path = NULL;
    gboolean is_dir = FALSE;
    if (!first_selected(app, &path, &is_dir, NULL)) return;
    char *target = is_dir ? g_strdup(path) : g_path_get_dirname(path);
    gchar *uri = g_filename_to_uri(target, NULL, NULL);
    if (uri) {
        GError *err = NULL;
        if (!g_app_info_launch_default_for_uri(uri, NULL, &err) && err)
            g_error_free(err);
        g_free(uri);
    }
    g_free(target);
    g_free(path);
}

static void action_copy_cut(GtkMenuItem *item, gpointer data)
{
    App *app = data;
    gboolean cut = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(item), "cut"));
    GList *paths = selected_file_paths(app);
    if (paths) {
        store_file_clipboard(app, paths, cut);
        g_list_free_full(paths, g_free);
    }
}

typedef struct {
    App *app;
    char *destdir;
} PasteCtx;

static void paste_ctx_free(gpointer p)
{
    PasteCtx *ctx = p;
    if (!ctx) return;
    g_free(ctx->destdir);
    g_free(ctx);
}

static void action_paste(GtkMenuItem *item, gpointer data)
{
    (void)item;
    PasteCtx *ctx = data;
    GList *paths = NULL;
    gboolean cut = FALSE;
    if (!clipboard_file_paths(ctx->app, &paths, &cut) || !paths) return;
    start_transfer(ctx->app, paths, ctx->destdir, cut);
    g_list_free_full(paths, g_free);
}

static gboolean valid_child_name(const char *name)
{
    return name && *name && strcmp(name, ".") && strcmp(name, "..") &&
           !strchr(name, '/');
}

static char *ask_file_name(App *app, const char *title, const char *initial,
                           const char *accept_label)
{
    GtkWidget *dlg = gtk_dialog_new_with_buttons(
        wozt_ui_tr(app->std, title), GTK_WINDOW(app->window),
        GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
        wozt_ui_tr(app->std, "Cancel"), GTK_RESPONSE_CANCEL,
        wozt_ui_tr(app->std, accept_label), GTK_RESPONSE_ACCEPT, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_ACCEPT);
    GtkWidget *area = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(entry), initial ? initial : "");
    gtk_entry_set_width_chars(GTK_ENTRY(entry), 42);
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    gtk_editable_select_region(GTK_EDITABLE(entry), 0, -1);
    gtk_widget_set_margin_start(entry, 10);
    gtk_widget_set_margin_end(entry, 10);
    gtk_widget_set_margin_top(entry, 10);
    gtk_widget_set_margin_bottom(entry, 10);
    gtk_box_pack_start(GTK_BOX(area), entry, TRUE, TRUE, 0);
    gtk_widget_show_all(dlg);
    char *result = NULL;
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        const char *name = gtk_entry_get_text(GTK_ENTRY(entry));
        if (valid_child_name(name)) result = g_strdup(name);
    }
    gtk_widget_destroy(dlg);
    return result;
}

static void action_rename(GtkMenuItem *item, gpointer data)
{
    (void)item;
    App *app = data;
    char *path = NULL, *oldname = NULL;
    if (!first_selected(app, &path, NULL, &oldname)) return;
    if (!path_inside_share(app, path)) {
        g_free(path);
        g_free(oldname);
        return;
    }
    char *newname = ask_file_name(app, "Rename", oldname, "Rename");
    if (newname && strcmp(newname, oldname)) {
        char *dir = g_path_get_dirname(path);
        char *dst = g_build_filename(dir, newname, NULL);
        if (lexists(dst)) {
            show_error(app, wozt_ui_tr(app->std,
                                       "A file with this name already exists."));
        } else {
            GFile *s = g_file_new_for_path(path);
            GFile *d = g_file_new_for_path(dst);
            GError *err = NULL;
            if (!g_file_move(s, d, G_FILE_COPY_NOFOLLOW_SYMLINKS,
                             NULL, NULL, NULL, &err)) {
                show_error(app, err ? err->message : "");
                if (err) g_error_free(err);
            } else {
                ui_explorer_refresh(app);
            }
            g_object_unref(s);
            g_object_unref(d);
        }
        g_free(dir);
        g_free(dst);
    }
    g_free(newname);
    g_free(path);
    g_free(oldname);
}

static void action_trash(GtkMenuItem *item, gpointer data)
{
    (void)item;
    App *app = data;
    GList *paths = selected_file_paths(app);
    GError *first_err = NULL;
    gboolean changed = FALSE;
    for (GList *p = paths; p; p = p->next) {
        GFile *f = g_file_new_for_path(p->data);
        GError *err = NULL;
        if (g_file_trash(f, NULL, &err))
            changed = TRUE;
        else {
            if (!first_err && err) first_err = g_error_copy(err);
            if (err) g_error_free(err);
        }
        g_object_unref(f);
    }
    if (first_err) {
        show_error(app, first_err->message);
        g_error_free(first_err);
    }
    if (changed) ui_explorer_refresh(app);
    g_list_free_full(paths, g_free);
}

static void action_copy_path(GtkMenuItem *item, gpointer data)
{
    (void)item;
    App *app = data;
    GList *paths = selected_file_paths(app);
    if (!paths && app->browse_dir[0])
        paths = g_list_append(paths, g_strdup(app->browse_dir));
    if (!paths) return;
    GString *text = g_string_new("");
    for (GList *p = paths; p; p = p->next) {
        if (text->len) g_string_append_c(text, '\n');
        g_string_append(text, (const char *)p->data);
    }
    GtkClipboard *cb = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
    gtk_clipboard_set_text(cb, text->str, -1);
    g_string_free(text, TRUE);
    g_list_free_full(paths, g_free);
}

static char *unique_child_name(const char *dir, const char *base)
{
    if (!base || !*base) return g_strdup("file");
    char *candidate = g_strdup(base);
    for (int i = 2; ; ++i) {
        char *path = g_build_filename(dir, candidate, NULL);
        gboolean exists = lexists(path);
        g_free(path);
        if (!exists) return candidate;
        g_free(candidate);
        candidate = g_strdup_printf("%s %d", base, i);
        if (i > 999) break;
    }
    g_free(candidate);
    return g_strdup(base);
}

static void create_child(App *app, gboolean folder)
{
    if (!app->browse_dir[0] || !path_inside_share(app, app->browse_dir)) return;
    const char *basekey = folder ? "New Folder" : "New Empty File";
    char *localized = g_strdup(wozt_ui_tr(app->std, basekey));
    char *initial = unique_child_name(app->browse_dir, localized);
    char *name = ask_file_name(app, basekey, initial,
                               folder ? "Create" : "Create");
    if (name) {
        char *path = g_build_filename(app->browse_dir, name, NULL);
        if (lexists(path)) {
            show_error(app, wozt_ui_tr(app->std,
                                       "A file with this name already exists."));
        } else if (folder) {
            if (g_mkdir(path, 0755) != 0)
                show_error(app, g_strerror(errno));
            else
                ui_explorer_refresh(app);
        } else {
            GFile *f = g_file_new_for_path(path);
            GError *err = NULL;
            GFileOutputStream *out = g_file_create(f, G_FILE_CREATE_NONE,
                                                   NULL, &err);
            if (out) {
                g_output_stream_close(G_OUTPUT_STREAM(out), NULL, NULL);
                g_object_unref(out);
                ui_explorer_refresh(app);
            } else {
                show_error(app, err ? err->message : "");
                if (err) g_error_free(err);
            }
            g_object_unref(f);
        }
        g_free(path);
    }
    g_free(name);
    g_free(initial);
    g_free(localized);
}

static void action_new_folder(GtkMenuItem *item, gpointer data)
{
    (void)item;
    create_child(data, TRUE);
}

static void action_new_file(GtkMenuItem *item, gpointer data)
{
    (void)item;
    create_child(data, FALSE);
}

static void action_properties(GtkMenuItem *item, gpointer data)
{
    (void)item;
    App *app = data;
    GList *paths = selected_file_paths(app);
    guint count = g_list_length(paths);
    char *single = NULL;
    if (!paths && app->browse_dir[0])
        single = g_strdup(app->browse_dir);
    else if (count == 1)
        single = g_strdup(paths->data);

    if (count > 1) {
        gchar *primary = g_strdup_printf("%u", count);
        GtkWidget *dlg = gtk_message_dialog_new(
            GTK_WINDOW(app->window), GTK_DIALOG_MODAL, GTK_MESSAGE_INFO,
            GTK_BUTTONS_OK, "%s", primary);
        gchar *secondary = g_strdup_printf("%s",
            wozt_ui_tr(app->std, "items selected"));
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dlg),
                                                 "%s", secondary);
        gtk_window_set_title(GTK_WINDOW(dlg),
                             wozt_ui_tr(app->std, "Properties"));
        gtk_dialog_run(GTK_DIALOG(dlg));
        gtk_widget_destroy(dlg);
        g_free(primary);
        g_free(secondary);
    } else if (single) {
        struct stat st;
        const char *name = NULL;
        char *base = g_path_get_basename(single);
        name = base;
        GtkWidget *dlg = gtk_message_dialog_new(
            GTK_WINDOW(app->window), GTK_DIALOG_MODAL, GTK_MESSAGE_INFO,
            GTK_BUTTONS_OK, "%s", name);
        gtk_window_set_title(GTK_WINDOW(dlg),
                             wozt_ui_tr(app->std, "Properties"));
        GString *s = g_string_new("");
        g_string_append_printf(s, "%s: %s\n",
            wozt_ui_tr(app->std, "Path"), single);
        gboolean is_dir = g_file_test(single, G_FILE_TEST_IS_DIR);
        g_string_append_printf(s, "%s: %s\n",
            wozt_ui_tr(app->std, "Type"),
            is_dir ? wozt_ui_tr(app->std, "Folder")
                   : wozt_ui_tr(app->std, "File"));
        if (stat(single, &st) == 0) {
            if (!is_dir) {
                gchar *sz = g_format_size((guint64)st.st_size);
                g_string_append_printf(s, "%s: %s\n",
                    wozt_ui_tr(app->std, "Size"), sz);
                g_free(sz);
            }
            GDateTime *dt = g_date_time_new_from_unix_local((gint64)st.st_mtime);
            if (dt) {
                gchar *mt = g_date_time_format(dt, "%Y-%m-%d %H:%M");
                g_string_append_printf(s, "%s: %s",
                    wozt_ui_tr(app->std, "Modified"), mt);
                g_free(mt);
                g_date_time_unref(dt);
            }
        }
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dlg),
                                                 "%s", s->str);
        g_string_free(s, TRUE);
        gtk_dialog_run(GTK_DIALOG(dlg));
        gtk_widget_destroy(dlg);
        g_free(base);
    }
    g_free(single);
    g_list_free_full(paths, g_free);
}

static void action_refresh(GtkMenuItem *item, gpointer data)
{
    (void)item;
    ui_explorer_refresh(data);
}

static void action_select_all(GtkMenuItem *item, gpointer data)
{
    (void)item;
    App *app = data;
    GtkTreeSelection *sel = gtk_tree_view_get_selection(
        GTK_TREE_VIEW(app->tree_view));
    gtk_tree_selection_select_all(sel);
}

static GtkWidget *append_item(App *app, GtkWidget *menu, const char *label,
                              GCallback cb, gpointer data, gboolean sensitive)
{
    GtkWidget *item = gtk_menu_item_new_with_label(wozt_ui_tr(app->std, label));
    gtk_widget_set_sensitive(item, sensitive);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    if (cb) g_signal_connect(item, "activate", cb, data);
    return item;
}

static void append_paste_item(App *app, GtkWidget *menu, const char *label,
                              const char *destdir, gboolean sensitive)
{
    PasteCtx *ctx = g_new0(PasteCtx, 1);
    ctx->app = app;
    ctx->destdir = g_strdup(destdir);
    GtkWidget *item = append_item(app, menu, label,
        G_CALLBACK(action_paste), ctx, sensitive);
    g_object_set_data_full(G_OBJECT(item), "paste-context", ctx,
                           paste_ctx_free);
}

static void popup_file_menu(App *app, GdkEventButton *event,
                            gboolean has_selection)
{
    GtkWidget *menu = gtk_menu_new();
    GList *valid_paths = selected_file_paths(app);
    int selected_count = (int)g_list_length(valid_paths);
    gboolean paste_available = clipboard_has_files(app);
    char *path = NULL;
    gboolean is_dir = FALSE;
    gboolean single_valid = selected_count == 1 &&
        first_selected(app, &path, &is_dir, NULL);

    if (has_selection) {
        append_item(app, menu, "Open", G_CALLBACK(action_open), app,
                    selected_count > 0);
        append_item(app, menu, "Open in file manager",
                    G_CALLBACK(action_open_file_manager), app,
                    selected_count == 1);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
        GtkWidget *cut = append_item(app, menu, "Cut",
            G_CALLBACK(action_copy_cut), app, selected_count > 0);
        g_object_set_data(G_OBJECT(cut), "cut", GINT_TO_POINTER(TRUE));
        GtkWidget *copy = append_item(app, menu, "Copy",
            G_CALLBACK(action_copy_cut), app, selected_count > 0);
        g_object_set_data(G_OBJECT(copy), "cut", GINT_TO_POINTER(FALSE));
        append_paste_item(app, menu, "Paste", app->browse_dir, paste_available);
        if (single_valid && is_dir)
            append_paste_item(app, menu, "Paste into folder", path,
                              paste_available);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
        append_item(app, menu, "Rename…", G_CALLBACK(action_rename), app,
                    selected_count == 1);
        append_item(app, menu, "Move to Trash", G_CALLBACK(action_trash), app,
                    selected_count > 0);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
        append_item(app, menu, "Copy path", G_CALLBACK(action_copy_path), app,
                    selected_count > 0);
        append_item(app, menu, "Properties", G_CALLBACK(action_properties), app,
                    selected_count > 0);
    } else {
        append_item(app, menu, "New Folder…", G_CALLBACK(action_new_folder), app,
                    app->browse_dir[0] != '\0');
        append_item(app, menu, "New Empty File…", G_CALLBACK(action_new_file), app,
                    app->browse_dir[0] != '\0');
        append_paste_item(app, menu, "Paste", app->browse_dir, paste_available);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
        append_item(app, menu, "Select All", G_CALLBACK(action_select_all), app,
                    TRUE);
        append_item(app, menu, "Copy path", G_CALLBACK(action_copy_path), app,
                    app->browse_dir[0] != '\0');
        append_item(app, menu, "Refresh", G_CALLBACK(action_refresh), app, TRUE);
        append_item(app, menu, "Properties", G_CALLBACK(action_properties), app,
                    app->browse_dir[0] != '\0');
    }

    g_free(path);
    g_list_free_full(valid_paths, g_free);
    gtk_widget_show_all(menu);
    g_signal_connect(menu, "selection-done", G_CALLBACK(gtk_widget_destroy), NULL);
    gtk_menu_popup_at_pointer(GTK_MENU(menu), (const GdkEvent *)event);
}

static gboolean on_tree_button_press(GtkWidget *widget, GdkEventButton *event,
                                     gpointer data)
{
    (void)widget;
    App *app = data;
    if (event->type != GDK_BUTTON_PRESS || event->button != 3) return FALSE;
    GtkTreeView *view = GTK_TREE_VIEW(app->tree_view);
    GtkTreeSelection *sel = gtk_tree_view_get_selection(view);
    GtkTreePath *path = NULL;
    gboolean row = gtk_tree_view_get_path_at_pos(view,
        (gint)event->x, (gint)event->y, &path, NULL, NULL, NULL);
    gboolean has_selection = FALSE;
    if (row && path) {
        if (!gtk_tree_selection_path_is_selected(sel, path)) {
            if (!(event->state & (GDK_CONTROL_MASK | GDK_SHIFT_MASK)))
                gtk_tree_selection_unselect_all(sel);
            gtk_tree_selection_select_path(sel, path);
        }
        has_selection = TRUE;
        gtk_tree_path_free(path);
    } else {
        gtk_tree_selection_unselect_all(sel);
    }
    popup_file_menu(app, event, has_selection);
    return TRUE;
}

static gboolean keyboard_copy_cut(App *app, gboolean cut)
{
    GList *paths = selected_file_paths(app);
    if (!paths) return FALSE;
    store_file_clipboard(app, paths, cut);
    g_list_free_full(paths, g_free);
    return TRUE;
}

static gboolean on_tree_key_press(GtkWidget *widget, GdkEventKey *event,
                                  gpointer data)
{
    (void)widget;
    App *app = data;
    gboolean ctrl = (event->state & GDK_CONTROL_MASK) != 0;
    if (ctrl && (event->keyval == GDK_KEY_c || event->keyval == GDK_KEY_C))
        return keyboard_copy_cut(app, FALSE);
    if (ctrl && (event->keyval == GDK_KEY_x || event->keyval == GDK_KEY_X))
        return keyboard_copy_cut(app, TRUE);
    if (ctrl && (event->keyval == GDK_KEY_v || event->keyval == GDK_KEY_V)) {
        GList *paths = NULL;
        gboolean cut = FALSE;
        if (clipboard_file_paths(app, &paths, &cut) && paths) {
            start_transfer(app, paths, app->browse_dir, cut);
            g_list_free_full(paths, g_free);
        }
        return TRUE;
    }
    if (ctrl && (event->keyval == GDK_KEY_a || event->keyval == GDK_KEY_A)) {
        GtkTreeSelection *sel = gtk_tree_view_get_selection(
            GTK_TREE_VIEW(app->tree_view));
        gtk_tree_selection_select_all(sel);
        return TRUE;
    }
    if (event->keyval == GDK_KEY_Delete) {
        action_trash(NULL, app);
        return TRUE;
    }
    if (event->keyval == GDK_KEY_F2) {
        action_rename(NULL, app);
        return TRUE;
    }
    return FALSE;
}

static char *drop_target_dir_at(App *app, gint x, gint y,
                                GtkTreePath **row_out)
{
    if (row_out) *row_out = NULL;
    if (!app->browse_dir[0]) return NULL;
    const char *target = app->browse_dir;
    char *target_owned = NULL;
    GtkTreeView *view = GTK_TREE_VIEW(app->tree_view);
    GtkTreePath *path = NULL;
    if (x >= 0 && y >= 0 &&
        gtk_tree_view_get_path_at_pos(view, x, y, &path, NULL, NULL, NULL)) {
        GtkTreeIter it;
        GtkTreeModel *model = GTK_TREE_MODEL(app->store);
        if (gtk_tree_model_get_iter(model, &it, path)) {
            gboolean is_dir = FALSE;
            gtk_tree_model_get(model, &it, 2, &target_owned, 3, &is_dir, -1);
            if (target_owned && is_dir) {
                target = target_owned;
                if (row_out) *row_out = gtk_tree_path_copy(path);
            }
        }
        gtk_tree_path_free(path);
    }
    char *canon = NULL;
    if (target && path_inside_share(app, target))
        canon = canonical_path(target);
    g_free(target_owned);
    return canon;
}

static gboolean drag_motion_cb(GtkWidget *widget, GdkDragContext *context,
                               gint x, gint y, guint time, gpointer data)
{
    (void)widget;
    App *app = data;
    GtkTreePath *row = NULL;
    char *target = drop_target_dir_at(app, x, y, &row);
    if (!target) {
        gdk_drag_status(context, 0, time);
        gtk_tree_view_unset_rows_drag_dest(GTK_TREE_VIEW(app->tree_view));
        return TRUE;
    }
    GdkDragAction action = gdk_drag_context_get_suggested_action(context);
    if (!(action & (GDK_ACTION_COPY | GDK_ACTION_MOVE)))
        action = GDK_ACTION_COPY;
    gdk_drag_status(context, action, time);
    if (row)
        gtk_tree_view_set_drag_dest_row(GTK_TREE_VIEW(app->tree_view), row,
                                        GTK_TREE_VIEW_DROP_INTO_OR_BEFORE);
    else
        gtk_tree_view_unset_rows_drag_dest(GTK_TREE_VIEW(app->tree_view));
    if (row) gtk_tree_path_free(row);
    g_free(target);
    return TRUE;
}

static void drag_leave_cb(GtkWidget *widget, GdkDragContext *context,
                          guint time, gpointer data)
{
    (void)widget;
    (void)context;
    (void)time;
    App *app = data;
    gtk_tree_view_unset_rows_drag_dest(GTK_TREE_VIEW(app->tree_view));
}

static gboolean drag_drop_cb(GtkWidget *widget, GdkDragContext *context,
                             gint x, gint y, guint time, gpointer data)
{
    App *app = data;
    char *target = drop_target_dir_at(app, x, y, NULL);
    if (!target) return FALSE;
    g_free(target);
    GdkAtom atom = gtk_drag_dest_find_target(widget, context, NULL);
    if (atom == GDK_NONE) return FALSE;
    gtk_drag_get_data(widget, context, atom, time);
    return TRUE;
}

static void drag_data_received_cb(GtkWidget *widget, GdkDragContext *context,
                                  gint x, gint y, GtkSelectionData *data_sel,
                                  guint info, guint time, gpointer data)
{
    (void)widget;
    (void)info;
    App *app = data;
    gboolean success = FALSE;
    gboolean move = FALSE;
    GError *err = NULL;
    GList *paths = paths_from_uri_list_data(data_sel);
    char *destdir = drop_target_dir_at(app, x, y, NULL);
    if (paths && destdir) {
        GdkDragAction action = gdk_drag_context_get_selected_action(context);
        move = action == GDK_ACTION_MOVE;
        /* The drop must be finished with the real result before the source
         * is told whether it may delete moved files.  Doing this
         * synchronously is what prevents a failed move from destroying the
         * original in Dolphin or in this process. */
        success = transfer_paths(app, paths, destdir, move, &err);
    }
    gtk_drag_finish(context, success, success && move, time);
    gtk_tree_view_unset_rows_drag_dest(GTK_TREE_VIEW(app->tree_view));
    if (success)
        ui_explorer_refresh(app);
    else if (err) {
        show_error(app, err->message);
        g_error_free(err);
    }
    g_list_free_full(paths, g_free);
    g_free(destdir);
}

static void path_list_destroy(gpointer data)
{
    g_list_free_full(data, g_free);
}

static GList *dragged_paths(App *app, GdkDragContext *context)
{
    GList *paths = g_object_get_data(G_OBJECT(context), "netfs-dragged-paths");
    if (paths) return paths;
    paths = selected_file_paths(app);
    g_object_set_data_full(G_OBJECT(context), "netfs-dragged-paths",
                           paths, path_list_destroy);
    return paths;
}

static void drag_begin_cb(GtkWidget *widget, GdkDragContext *context,
                          gpointer data)
{
    (void)widget;
    App *app = data;
    dragged_paths(app, context);
}

static void drag_data_get_cb(GtkWidget *widget, GdkDragContext *context,
                             GtkSelectionData *data_sel, guint info,
                             guint time, gpointer data)
{
    (void)widget;
    (void)info;
    (void)time;
    App *app = data;
    if (gtk_selection_data_get_target(data_sel) !=
        gdk_atom_intern_static_string("text/uri-list"))
        return;
    GList *paths = dragged_paths(app, context);
    if (!paths) return;
    gchar **uris = paths_to_uris(paths);
    gtk_selection_data_set_uris(data_sel, uris);
    g_strfreev(uris);
}

static void drag_data_delete_cb(GtkWidget *widget, GdkDragContext *context,
                                gpointer data)
{
    (void)widget;
    App *app = data;
    GList *paths = dragged_paths(app, context);
    for (GList *p = paths; p; p = p->next) {
        const char *path = p->data;
        if (!path_inside_share(app, path) || !lexists(path)) continue;
        GFile *f = g_file_new_for_path(path);
        GError *err = NULL;
        delete_gfile_recursive(f, &err);
        if (err) g_error_free(err);
        g_object_unref(f);
    }
    /* Some destinations perform the rename/remove themselves before asking
     * the source to delete.  Refresh even when the file is already gone so
     * the explorer never keeps a stale row for a completed move. */
    ui_explorer_refresh(app);
}

void ui_explorer_install_interactions(App *app)
{
    gtk_drag_dest_set(app->tree_view, GTK_DEST_DEFAULT_ALL,
                      uri_target, G_N_ELEMENTS(uri_target),
                      GDK_ACTION_COPY | GDK_ACTION_MOVE);
    g_signal_connect(app->tree_view, "drag-motion",
                     G_CALLBACK(drag_motion_cb), app);
    g_signal_connect(app->tree_view, "drag-leave",
                     G_CALLBACK(drag_leave_cb), app);
    g_signal_connect(app->tree_view, "drag-drop",
                     G_CALLBACK(drag_drop_cb), app);
    g_signal_connect(app->tree_view, "drag-data-received",
                     G_CALLBACK(drag_data_received_cb), app);

    gtk_tree_view_enable_model_drag_source(GTK_TREE_VIEW(app->tree_view),
                        GDK_BUTTON1_MASK, NULL, 0,
                        GDK_ACTION_COPY | GDK_ACTION_MOVE);
    gtk_drag_source_add_uri_targets(app->tree_view);
    g_signal_connect(app->tree_view, "drag-begin",
                     G_CALLBACK(drag_begin_cb), app);
    g_signal_connect(app->tree_view, "drag-data-get",
                     G_CALLBACK(drag_data_get_cb), app);
    g_signal_connect(app->tree_view, "drag-data-delete",
                     G_CALLBACK(drag_data_delete_cb), app);

    g_signal_connect(app->tree_view, "button-press-event",
                     G_CALLBACK(on_tree_button_press), app);
    g_signal_connect(app->tree_view, "key-press-event",
                     G_CALLBACK(on_tree_key_press), app);
}
