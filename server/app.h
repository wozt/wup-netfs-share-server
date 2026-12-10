/* app.h — shared state between main.c (GtkApplication, tray) and ui.c
 * (dashboard widgets). Single-threaded GTK; the netfs-server child process
 * does all networking. */
#pragma once
#include <gtk/gtk.h>
#include "wozt_ui_standard.h"
#include "ctrl.h"
#include "wup_icon.h"

#define APP_ID        "io.github.wozt.netfs-share"
#define APP_NAME      "NetFS Share"
#define APP_VERSION   "1.0.0"

typedef enum {
    KIND_DIR = 0,
    KIND_WUP,
    KIND_IMAGE,
    KIND_FILE
} EntryKind;

typedef struct {
    /* engine + process control */
    WoztUiStandard *std;
    NetfsCtrl      *ctrl;
    char           *data_dir;
    char           *config_path;
    char           *control_path;

    /* persisted settings */
    char     *share_dir;
    int       port;
    char     *token;
    gboolean  read_write;
    gboolean  autostart;

    /* widgets owned across callbacks */
    GtkWidget *window;
    GtkStatusIcon *status_icon; /* tray icon (deprecated GTK3 API, still the tray mechanism) */
    GtkWidget *tray_menu;
    GtkWidget *status_label;     /* header status */
    GtkWidget *server_state;     /* dashboard state label */
    GtkWidget *server_addr;
    GtkWidget *server_clients;
    GtkWidget *server_xfer;
    GtkWidget *start_button;
    GtkWidget *info_label;       /* footer selection info */
    GtkWidget *folder_entry;
    GtkWidget *port_spin;
    GtkWidget *token_entry;
    GtkWidget *rw_check;

    /* explorer */
    GtkListStore *store;
    GtkWidget    *icon_view;
    GtkWidget    *browse_path;   /* label: current dir relative to share */
    char          browse_dir[4096];   /* absolute path being shown */
    GHashTable   *wup_cache;     /* abspath -> WupInfo* (owned) */
    GHashTable   *icon_cache;    /* abspath -> GdkPixbuf* (owned ref) */

    /* dashboard layout */
    GtkWidget *dashboard;
    GtkWidget *row1;
    GtkWidget *frame_share;
    GtkWidget *frame_server;
    GtkWidget *frame_files;
    GtkWidget *files_line;
    GtkWidget *zones[8];
    gboolean   side_by_side;

    /* runtime */
    guint        poll_id;
    guint        blink_id;
    gboolean     blink_on;
    guint        tray_sig;
    gboolean     loading;
    gboolean     show_requested; /* --show flag */
    gboolean     quitting;
    gint         self_test_failures;
} App;

/* ui.c */
GtkWidget *ui_build_window(App *app);
void       ui_refresh_status(App *app);
void       ui_update_tray(App *app);
void       ui_rebuild_tray_menu(App *app);
void       ui_tray_popup(GtkStatusIcon *icon, guint button, guint activate_time, gpointer data);
void       ui_reflow(App *app, int width);
void       ui_layout_self_test(App *app);
void       ui_explorer_goto(App *app, const char *abs_dir);
void       ui_explorer_refresh(App *app);
void       ui_update_info(App *app);
void       ui_apply_saved_config(App *app);
gboolean   ui_save_config(App *app);
const char *ui_data_path(App *app, const char *rel);

/* main.c */
void app_show_window(App *app);
void app_quit(App *app);
