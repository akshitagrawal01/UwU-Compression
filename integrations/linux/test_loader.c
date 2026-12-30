/* test_loader file...: opens each file through gdk-pixbuf and prints "width height has_alpha sha256-of-RGBA name". */
#include <gdk-pixbuf/gdk-pixbuf.h>

int main(int argc, char** argv) {
    for (int k = 1; k < argc; ++k) {
        GError* error = NULL;
        gint iw = 0, ih = 0;
        GdkPixbufFormat* format = gdk_pixbuf_get_file_info(argv[k], &iw, &ih);
        GdkPixbuf* pb = gdk_pixbuf_new_from_file(argv[k], &error);
        if (!pb) {
            g_print("error %s: %s\n", argv[k], error->message);
            g_clear_error(&error);
            continue;
        }
        const int w = gdk_pixbuf_get_width(pb), h = gdk_pixbuf_get_height(pb), n = gdk_pixbuf_get_n_channels(pb);
        if (!format || iw != w || ih != h) g_print("error %s: file info says %d x %d\n", argv[k], iw, ih);
        GChecksum* sum = g_checksum_new(G_CHECKSUM_SHA256);
        guchar* row = g_malloc((gsize)w * 4);
        for (int y = 0; y < h; ++y) {
            const guchar* s = gdk_pixbuf_read_pixels(pb) + (gsize)y * gdk_pixbuf_get_rowstride(pb);
            for (int x = 0; x < w; ++x, s += n) {
                for (int c = 0; c < 3; ++c) row[x * 4 + c] = s[c];
                row[x * 4 + 3] = n == 4 ? s[3] : 255;
            }
            g_checksum_update(sum, row, (gssize)w * 4);
        }
        g_print("%d %d %d %s %s\n", w, h, gdk_pixbuf_get_has_alpha(pb), g_checksum_get_string(sum), argv[k]);
        g_free(row);
        g_checksum_free(sum);
        g_object_unref(pb);
    }
    return 0;
}
