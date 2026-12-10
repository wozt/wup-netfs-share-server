/* netfs_server: the read-only (or read-write) network filesystem the Wii U
 * GamePad mounts at /net. C port of tools/netfs-server/netfs_server.py —
 * the wire protocol is PROTOCOL.md version 1, shared with libwup's netfs.c.
 *
 * One pthread per client; every request is length-framed and size-capped.
 * The traffic is NOT encrypted: trusted LAN only. Mutations need read_write
 * (OPEN for write, WRITE uploads, DELETE). */
#pragma once
#include <glib.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NetfsServer NetfsServer;

/* root must be an existing directory; host "0.0.0.0" listens on all IPv4
 * interfaces (the warning about unencrypted LAN traffic is the caller's). */
NetfsServer *netfs_server_new(const char *root, const char *host, int port,
                              const char *token, gboolean read_write,
                              GError **error);
void         netfs_server_free(NetfsServer *srv);

/* Bind + listen + start the accept thread. FALSE on error (error set). */
gboolean     netfs_server_start(NetfsServer *srv, GError **error);
/* Stop accepting, drop every client, join threads. Idempotent. */
void         netfs_server_stop(NetfsServer *srv);
gboolean     netfs_server_running(const NetfsServer *srv);
const char  *netfs_server_root(const NetfsServer *srv);

/* Set the control socket path before start (owned copy). */
void         netfs_server_set_control(NetfsServer *srv, const char *path);

/* Live counters for the UI/tray icon. Safe from any thread. */
void         netfs_server_stats(const NetfsServer *srv,
                                guint *clients, guint *open_handles,
                                guint64 *bytes_read, guint64 *bytes_written);

#ifdef __cplusplus
}
#endif
