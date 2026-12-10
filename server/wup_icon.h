/* wup_icon: read metadata and the RGB565 icon out of a .wup app file.
 * Format: libwup/include/wupfmt.h — header (V1 112B .. V4 236B), deflated
 * code, then an optional icon_w x icon_h RGB565 bitmap. */
#pragma once
#include <glib.h>
#include <gdk-pixbuf/gdk-pixbuf.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char  name[32];
    char  author[32];
    char  version[16];
    char  description[96];
    guint icon_w, icon_h;      /* 0 when the file has no icon */
    guint64 icon_off;
    guint64 file_size;
    gboolean valid;            /* header magic + size checked */
} WupInfo;

/* Fills *info from the .wup at path; returns TRUE when the header parsed.
 * Never fails hard: missing/unreadable fields stay zeroed. */
gboolean wup_info_read(const char *path, WupInfo *info);

/* The icon as a GdkPixbuf (RGB), or NULL when absent/unreadable. */
GdkPixbuf *wup_icon_load(const char *path, const WupInfo *info);

#ifdef __cplusplus
}
#endif
