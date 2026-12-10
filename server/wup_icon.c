/* wup_icon.c — .wup metadata + icon extraction (see wupfmt.h). */
#include "wup_icon.h"
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define WUP_MAGIC   0x30505557u
#define WUP_HDR_V1  112
#define WUP_HDR_V2  208
#define WUP_HDR_V3  216
#define WUP_HDR_V4  236
#define WUP_MAX_HDR 4096

static guint32 rd32(const guint8 *p)
{
    return (guint32)p[0] | ((guint32)p[1] << 8) |
           ((guint32)p[2] << 16) | ((guint32)p[3] << 24);
}

static void cstr_copy(char *dst, gsize n, const char *src)
{
    gsize l = strnlen(src, n - 1);
    memcpy(dst, src, l);
    dst[l] = '\0';
}

gboolean wup_info_read(const char *path, WupInfo *info)
{
    memset(info, 0, sizeof *info);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return FALSE;
    struct stat st;
    if (fstat(fd, &st) == 0) info->file_size = (guint64)st.st_size;

    guint8 hdr[WUP_MAX_HDR];
    ssize_t got = read(fd, hdr, sizeof hdr);
    close(fd);
    if (got < WUP_HDR_V1) return FALSE;

    guint32 magic = rd32(hdr);
    guint32 hsize = rd32(hdr + 4);
    if (magic != WUP_MAGIC) return FALSE;
    if (hsize != WUP_HDR_V1 && hsize != WUP_HDR_V2 &&
        hsize != WUP_HDR_V3 && hsize != WUP_HDR_V4)
        return FALSE;
    if ((gsize)hsize > (gsize)got) return FALSE;

    guint64 icon_off = rd32(hdr + 20);
    info->icon_w = rd32(hdr + 24);
    info->icon_h = rd32(hdr + 28);
    info->icon_off = icon_off;
    cstr_copy(info->name, sizeof info->name, (const char *)hdr + 32);
    cstr_copy(info->author, sizeof info->author, (const char *)hdr + 64);
    cstr_copy(info->version, sizeof info->version, (const char *)hdr + 96);
    if (hsize >= WUP_HDR_V2)
        cstr_copy(info->description, sizeof info->description,
                  (const char *)hdr + 112);
    info->valid = TRUE;
    return TRUE;
}

static void rgb_free(guchar *pixels, gpointer data)
{
    (void)data;
    g_free(pixels);
}

GdkPixbuf *wup_icon_load(const char *path, const WupInfo *info)
{
    if (!info || !info->valid || !info->icon_w || !info->icon_h ||
        !info->icon_off)
        return NULL;
    guint w = info->icon_w, h = info->icon_h;
    if (w > 1024 || h > 1024) return NULL;
    gsize npix = (gsize)w * h;
    gsize bytes = npix * 2;
    if (info->icon_off > G_MAXUINT64 - bytes) return NULL;

    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    guint8 *rgb565 = g_malloc(bytes);
    GdkPixbuf *pb = NULL;
    if (lseek(fd, (off_t)info->icon_off, SEEK_SET) >= 0 &&
        read(fd, rgb565, bytes) == (ssize_t)bytes) {
        guint8 *rgb = g_malloc(npix * 3);
        for (gsize i = 0; i < npix; ++i) {
            guint16 px = (guint16)rgb565[i * 2] |
                         ((guint16)rgb565[i * 2 + 1] << 8);
            rgb[i * 3]     = (guint8)(((px >> 11) & 0x1f) * 255 / 31);
            rgb[i * 3 + 1] = (guint8)(((px >> 5) & 0x3f) * 255 / 63);
            rgb[i * 3 + 2] = (guint8)((px & 0x1f) * 255 / 31);
        }
        pb = gdk_pixbuf_new_from_data(rgb, GDK_COLORSPACE_RGB, FALSE, 8,
                                      w, h, (int)(w * 3),
                                      rgb_free, NULL);
        if (!pb) g_free(rgb);
    }
    g_free(rgb565);
    close(fd);
    return pb;
}
