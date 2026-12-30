/* gdk-pixbuf loader for .uwu images. The codec is linked into the module (see CMakeLists.txt), so nothing else has
 * to be installed. Animations are shown as their first frame. */
#define GDK_PIXBUF_ENABLE_BACKEND
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gdk-pixbuf/gdk-pixbuf-io.h>
#include <string.h>

#include "uwu_any.h"

#define MAX_FILE_BYTES (512u * 1024 * 1024)

typedef struct {
    GByteArray* file;
    GdkPixbufModuleSizeFunc size_func;
    GdkPixbufModulePreparedFunc prepared_func;
    GdkPixbufModuleUpdatedFunc updated_func;
    gpointer user_data;
} UwuContext;

static void free_pixels(guchar* pixels, gpointer data) {
    (void)data;
    codec_free(pixels);
}

static GdkPixbuf* fail(GError** error, const char* message) {
    const int code = codec_last_error_code() == UWU_ERR_OOM ? GDK_PIXBUF_ERROR_INSUFFICIENT_MEMORY
                                                            : GDK_PIXBUF_ERROR_CORRUPT_IMAGE;
    g_set_error(error, GDK_PIXBUF_ERROR, code, "Could not open the .uwu image: %s", message);
    return NULL;
}

/* The program turns the picture itself when it sees the "orientation" option, as it does for JPEG. */
static void set_options(GdkPixbuf* pixbuf, const uwu_image* img, const guint8* file, gsize len) {
    if (img->orientation > 1 && img->orientation <= 8) {
        const char text[2] = { (char)('0' + img->orientation), 0 };
        gdk_pixbuf_set_option(pixbuf, "orientation", text);
    }
    if (img->flags & UWU_HAS_ICC) {
        uint8_t* icc = NULL;
        size_t size = 0;
        if (uwu_get_chunk_c(file, len, "iccp", &icc, &size) == 0 && icc) {
            gchar* text = g_base64_encode(icc, size);
            gdk_pixbuf_set_option(pixbuf, "icc-profile", text);
            g_free(text);
            codec_free(icc);
        }
    }
}

static GdkPixbuf* decode(const UwuContext* ctx, GError** error) {
    const guint8* file = ctx->file->data;
    const gsize len = ctx->file->len;
    uwu_image img;
    memset(&img, 0, sizeof(img));
    img.struct_size = sizeof(img);
    if (uwu_info_any_c(file, len, &img) != 0) return fail(error, codec_last_error());

    /* A caller that only wants to know the size sets it to 0; then the slow part is skipped. */
    gint w = img.width, h = img.height;
    if (ctx->size_func) ctx->size_func(&w, &h, ctx->user_data);
    if (w == 0 || h == 0) return fail(error, "only the size was wanted");

    const gboolean alpha = (img.flags & UWU_HAS_ALPHA) != 0;
    const uint32_t flags = UWU_DECODE_8BIT | UWU_DECODE_UNTRUSTED | (alpha ? UWU_DECODE_RGBA : UWU_DECODE_RGB);
    memset(&img, 0, sizeof(img));
    img.struct_size = sizeof(img);
    if (uwu_decode_any_c(file, len, 0, 0, flags, &img) != 0) return fail(error, codec_last_error());

    GdkPixbuf* pixbuf = gdk_pixbuf_new_from_data(img.pixels, GDK_COLORSPACE_RGB, alpha, 8, img.width, img.height,
                                                 (int)img.stride, free_pixels, NULL);
    if (!pixbuf) {
        codec_free(img.pixels);
        return fail(error, "out of memory");
    }
    set_options(pixbuf, &img, file, len);
    return pixbuf;
}

static gpointer begin_load(GdkPixbufModuleSizeFunc size_func, GdkPixbufModulePreparedFunc prepared_func,
                           GdkPixbufModuleUpdatedFunc updated_func, gpointer user_data, GError** error) {
    (void)error;
    UwuContext* ctx = g_new0(UwuContext, 1);
    ctx->file = g_byte_array_new();
    ctx->size_func = size_func;
    ctx->prepared_func = prepared_func;
    ctx->updated_func = updated_func;
    ctx->user_data = user_data;
    return ctx;
}

static gboolean load_increment(gpointer data, const guchar* buf, guint size, GError** error) {
    UwuContext* ctx = data;
    if (size > MAX_FILE_BYTES - ctx->file->len) {
        g_set_error_literal(error, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_FAILED, "The .uwu file is too large");
        return FALSE;
    }
    g_byte_array_append(ctx->file, buf, size);
    return TRUE;
}

static gboolean stop_load(gpointer data, GError** error) {
    UwuContext* ctx = data;
    GdkPixbuf* pixbuf = decode(ctx, error);
    if (pixbuf) {
        if (ctx->prepared_func) ctx->prepared_func(pixbuf, NULL, ctx->user_data);
        if (ctx->updated_func) {
            ctx->updated_func(pixbuf, 0, 0, gdk_pixbuf_get_width(pixbuf), gdk_pixbuf_get_height(pixbuf),
                              ctx->user_data);
        }
        g_object_unref(pixbuf);
    }
    g_byte_array_unref(ctx->file);
    g_free(ctx);
    return pixbuf != NULL;
}

G_MODULE_EXPORT void fill_vtable(GdkPixbufModule* module) {
    module->begin_load = begin_load;
    module->load_increment = load_increment;
    module->stop_load = stop_load;
}

G_MODULE_EXPORT void fill_info(GdkPixbufFormat* info) {
    static GdkPixbufModulePattern signature[] = { { "UWU1", NULL, 100 }, { NULL, NULL, 0 } };
    static gchar* mime_types[] = { "image/x-uwu", NULL };
    static gchar* extensions[] = { "uwu", NULL };
    info->name = "uwu";
    info->signature = signature;
    info->description = "UwU image";
    info->mime_types = mime_types;
    info->extensions = extensions;
    info->flags = GDK_PIXBUF_FORMAT_THREADSAFE;
    info->license = "MIT";
}
