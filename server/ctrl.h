/* ctrl: spawn and supervise the netfs-server child process, and talk to its
 * unix control socket (stats / stop). Runs entirely on the GTK main thread —
 * the child does the networking; the UI only polls lightweight stats. */
#pragma once
#include <glib.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CTRL_STOPPED = 0,
    CTRL_STARTING,
    CTRL_RUNNING,
    CTRL_ERROR
} CtrlState;

typedef struct {
    guint   clients;
    guint   handles;          /* open file handles = transfers in flight */
    guint64 rx;               /* bytes served to the GamePad */
    guint64 tx;               /* bytes received from the GamePad */
} CtrlStats;

typedef struct NetfsCtrl NetfsCtrl;

NetfsCtrl *ctrl_new(void);
void       ctrl_free(NetfsCtrl *c);

/* (Re)configure what the next start() will launch. All strings copied. */
void ctrl_set_config(NetfsCtrl *c, const char *root, const char *host,
                     int port, const char *token, gboolean read_write,
                     const char *control_path);

/* Locate the server binary: explicit path > NETFS_SERVER_BIN > beside this
 * executable > PATH. Result is cached; NULL when not found. */
const char *ctrl_find_server_binary(void);

gboolean   ctrl_start(NetfsCtrl *c, GError **error);
void       ctrl_stop(NetfsCtrl *c);          /* polite "stop" then SIGTERM */
CtrlState  ctrl_state(NetfsCtrl *c);
const char *ctrl_error(NetfsCtrl *c);        /* last start/spawn error */
gboolean   ctrl_stats(NetfsCtrl *c, CtrlStats *out);  /* FALSE when down */
GPid       ctrl_pid(NetfsCtrl *c);

#ifdef __cplusplus
}
#endif
