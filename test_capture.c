/* Exercise the real preview and encoding code with synthetic window frames.
 * Replace only the PipeWire connection so this runs without a portal picker. */
#include "portal_pipewire.h"
static PortalPipeWire *fake_source(int fd, guint node, GstElement *appsrc, GError **error);
#define portal_pipewire_new fake_source
#include "capture.c"
#undef portal_pipewire_new
#include "portal_pipewire.c"
#include <glib/gstdio.h>

static void send_frame(PortalPipeWire *source, guint width, guint height) {
    source->video.format = SPA_VIDEO_FORMAT_BGRx;
    source->video.size = SPA_RECTANGLE(width, height);
    gsize size = (gsize)width * height * 4;
    g_autofree guint8 *frame = g_malloc0(size);
    publish_frame(source, frame, width * 4);
}

static PortalPipeWire *fake_source(int fd, guint node, GstElement *appsrc, GError **error) {
    (void)fd; (void)node; (void)error;
    PortalPipeWire *source = g_new0(PortalPipeWire, 1);
    g_mutex_init(&source->frame_lock);
    source->appsrc = gst_object_ref(appsrc);
    return source;
}
static gboolean finished;
static guint started, stopping;
static const gchar *expected_message;
static void event(CaptureState state, const gchar *message, gpointer data) {
    (void)data;
    if (state == CAPTURE_STOPPING) {
        g_assert_nonnull(message);
        stopping++;
        return;
    }
    g_assert_cmpstr(message, ==, expected_message);
    if (state == CAPTURE_STARTED) started++;
    if (state == CAPTURE_FINISHED) finished = TRUE;
}
static void drain(guint ms) {
    gint64 end = g_get_monotonic_time() + ms * 1000;
    while (g_get_monotonic_time() < end) {
        while (g_main_context_iteration(NULL, FALSE)) {}
        g_usleep(1000);
    }
}
static Capture *new_capture(const gchar *path) {
    finished = FALSE;
    started = stopping = 0;
    expected_message = NULL;
    Capture *capture = g_new0(Capture, 1);
    capture->mode = CAPTURE_WINDOW;
    capture->pipewire_fd = -1;
    capture->filename = g_strdup(path);
    capture->format = g_strdup("mp4");
    capture->codec = g_strdup("libx264");
    capture->preset = g_strdup("ultrafast");
    capture->audio = g_strdup("none");
    capture->fps = 30;
    capture->quantizer = 23;
    capture->event = event;
    return capture;
}

static void preview_before_start(void) {
    const gchar *plugins[] = {"x264enc", "h264parse", "mp4mux"};
    for (guint i = 0; i < G_N_ELEMENTS(plugins); i++) {
        GstElementFactory *factory = gst_element_factory_find(plugins[i]);
        if (!factory) {
            g_test_skip("H.264 encoder/parser/muxer plugins are unavailable");
            return;
        }
        gst_object_unref(factory);
    }
    GError *error = NULL;
    gchar *dir = g_dir_make_tmp("waytake-preview-test-XXXXXX", &error);
    g_assert_no_error(error);
    gchar *path = g_build_filename(dir, "window.mp4", NULL);
    Capture *capture = new_capture(path);
    g_assert_true(start_pipeline(capture, &error));
    g_assert_no_error(error);
    send_frame(capture->source, 320, 240);
    drain(300);
    g_assert_false(capture->playing);
    g_assert_cmpuint(started, ==, 0);
    g_assert_cmpuint(portal_pipewire_frames(capture->source), ==, 0);
    g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
    GdkTexture *preview = capture_preview(capture);
    g_assert_nonnull(preview);
    g_assert_cmpint(gdk_texture_get_width(preview), ==, 320);
    GdkTexture *same = capture_preview(capture);
    g_assert_true(preview == same);
    g_object_unref(same);
    g_object_unref(preview);
    GstElement *sink = gst_bin_get_by_name(GST_BIN(capture->pipeline), "preview");
    g_assert_null(sink);
    capture_record(capture);
    g_assert_true(capture->playing);
    g_assert_null(capture_preview(capture));
    drain(700);
    g_assert_true(capture->playing);
    g_assert_cmpuint(started, ==, 1);
    g_assert_cmpuint(portal_pipewire_frames(capture->source), >, 0);
    capture_stop(capture);
    for (guint i = 0; i < 50 && !finished; i++) drain(100);
    g_assert_true(finished);
    GStatBuf info;
    g_assert_cmpint(g_stat(path, &info), ==, 0);
    g_assert_cmpint(info.st_size, >, 0);
    g_unlink(path);

    /* Canceling preview must also tear down the stream without creating a file. */
    capture = new_capture(path);
    expected_message = "Recording discarded";
    g_assert_true(start_pipeline(capture, &error));
    g_assert_no_error(error);
    drain(200);
    capture_cancel(capture);
    g_assert_true(finished);
    g_assert_cmpuint(started, ==, 0);
    g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
    g_rmdir(dir);
    g_free(path);
    g_free(dir);
}

static void resize_and_disconnect(gconstpointer data) {
    const CodecInfo *info = data;
    const gchar *format = encoding_allowed("mp4", info->id) ? "mp4" : "webm";
    const gchar *plugins[] = {info->gst_encoder, parser_name(info->id), mux_name(format)};
    for (guint i = 0; i < G_N_ELEMENTS(plugins); i++) {
        GstElementFactory *factory = gst_element_factory_find(plugins[i]);
        if (!factory) {
            g_test_skip(plugins[i]);
            return;
        }
        gst_object_unref(factory);
    }

    GError *error = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("waytake-resize-XXXXXX", &error);
    g_assert_no_error(error);
    g_autofree gchar *path = g_build_filename(dir, "recording", NULL);
    Capture *capture = new_capture(path);
    g_free(capture->codec);
    g_free(capture->format);
    capture->codec = g_strdup(info->id);
    capture->format = g_strdup(format);
    g_assert_true(start_pipeline(capture, &error));
    g_assert_no_error(error);
    capture_record(capture);
    drain(120);
    g_assert_false(capture->playing);
    g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
    send_frame(capture->source, 321, 241);
    drain(350);
    g_assert_cmpuint(started, ==, 1);
    send_frame(capture->source, 480, 270);
    drain(300);
    GstElement *encoder = gst_bin_get_by_name(GST_BIN(capture->pipeline), "video_encoder");
    GstPad *pad = gst_element_get_static_pad(encoder, "sink");
    GstCaps *caps = gst_pad_get_current_caps(pad);
    g_assert_nonnull(caps);
    const GstStructure *video = gst_caps_get_structure(caps, 0);
    gint width, height;
    g_assert_true(gst_structure_get_int(video, "width", &width));
    g_assert_true(gst_structure_get_int(video, "height", &height));
    if (info->hardware) {
        g_assert_cmpint(width, >=, 322);
        g_assert_cmpint(height, >=, 242);
    } else {
        g_assert_cmpint(width, ==, 322);
        g_assert_cmpint(height, ==, 242);
    }
    g_assert_cmpstr(gst_structure_get_string(video, "format"), ==, info->hardware ? "NV12" : "I420");
    gst_caps_unref(caps);
    gst_object_unref(pad);
    gst_object_unref(encoder);

    state_changed(capture->source, PW_STREAM_STATE_STREAMING, PW_STREAM_STATE_UNCONNECTED, NULL);
    for (guint i = 0; i < 100 && !finished; i++) drain(50);
    g_assert_cmpuint(stopping, ==, 1);
    g_assert_true(finished);
    GStatBuf file;
    g_assert_cmpint(g_stat(path, &file), ==, 0);
    g_assert_cmpint(file.st_size, >, 0);
    g_unlink(path);
    g_rmdir(dir);
}

static void region_pixels(void) {
    /* Each source row ends in two padding pixels. Neither padding nor
     * neighboring pixels may appear in the preview or the encoded input. */
    GstElement *appsrc = gst_element_factory_make("appsrc", NULL);
    PortalPipeWire *source = fake_source(-1, 0, appsrc, NULL);
    gst_object_unref(appsrc);
    source->video.format = SPA_VIDEO_FORMAT_BGRx;
    source->video.size = SPA_RECTANGLE(6, 4);
    guint32 pixels[32];
    for (guint i = 0; i < G_N_ELEMENTS(pixels); i++) pixels[i] = i;
    publish_frame(source, (guint8 *)pixels, 8 * 4);
    g_autoptr(GdkTexture) snapshot = portal_pipewire_preview(source, TRUE);
    g_assert_nonnull(snapshot);
    g_assert_false(portal_pipewire_set_region(source, &(GdkRectangle){-1, 0, 2, 2}));
    g_assert_false(portal_pipewire_set_region(source, &(GdkRectangle){0, 0, 1, 2}));
    g_assert_false(portal_pipewire_set_region(source, &(GdkRectangle){1, 1, G_MAXINT, 2}));
    pixels[10] = 123;
    publish_frame(source, (guint8 *)pixels, 8 * 4);
    g_assert_true(portal_pipewire_set_region(source, &(GdkRectangle){2, 1, 4, 3}));
    guint32 expected[] = {10, 11, 12, 13, 18, 19, 20, 21, 26, 27, 28, 29};
    g_assert_cmpmem(g_bytes_get_data(source->last_frame, NULL), g_bytes_get_size(source->last_frame),
                    expected, sizeof(expected));
    g_autoptr(GdkTexture) preview = portal_pipewire_preview(source, FALSE);
    g_assert_cmpint(gdk_texture_get_width(preview), ==, 4);
    g_assert_cmpint(gdk_texture_get_height(preview), ==, 3);
    publish_frame(source, (guint8 *)pixels, 8 * 4);
    expected[0] = 123;
    g_assert_cmpmem(g_bytes_get_data(source->last_frame, NULL), g_bytes_get_size(source->last_frame),
                    expected, sizeof(expected));
    source->video.size = SPA_RECTANGLE(4, 3);
    publish_frame(source, (guint8 *)pixels, 8 * 4);
    g_assert_nonnull(portal_pipewire_error(source));
    g_assert_cmpmem(g_bytes_get_data(source->last_frame, NULL), g_bytes_get_size(source->last_frame),
                    expected, sizeof(expected));
    portal_pipewire_free(source);
}

static void region_requires_selection(void) {
    Capture *capture = new_capture("unused");
    capture->mode = CAPTURE_REGION;
    GstElement *appsrc = gst_element_factory_make("appsrc", NULL);
    capture->source = fake_source(-1, 0, appsrc, NULL);
    gst_object_unref(appsrc);
    send_frame(capture->source, 800, 600);
    capture_record(capture);
    g_assert_false(capture->record_requested);
    g_assert_false(capture->playing);
    g_autoptr(GdkTexture) snapshot = capture_preview(capture);
    g_assert_nonnull(snapshot);
    send_frame(capture->source, 600, 800);
    g_assert_nonnull(portal_pipewire_error(capture->source));
    g_assert_false(capture_set_region(capture, &(GdkRectangle){0, 0, 320, 240}));
    expected_message = "Recording cancelled";
    capture_stop(capture);
    g_assert_true(finished);
}

int main(int argc, char **argv) {
    gst_init(&argc, &argv);
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/window-capture/preview-before-start", preview_before_start);
    g_test_add_func("/region/padded-rows-and-resize", region_pixels);
    g_test_add_func("/region/requires-selection", region_requires_selection);
    gsize count;
    const CodecInfo *codecs = encoding_codecs(&count);
    for (gsize i = 0; i < count; i++) {
        g_autofree gchar *name = g_strdup_printf("/window-capture/resize-and-disconnect/%s", codecs[i].id);
        g_test_add_data_func(name, &codecs[i], resize_and_disconnect);
    }
    return g_test_run();
}
