/* Replace the interactive desktop portal with a private PipeWire test source.
 * GTK, frame extraction, preview, encoder, muxer and saved files are real. */
#include <libportal-gtk4/portal-gtk4.h>
#include <sys/socket.h>
#include <sys/un.h>
#include "capture.h"
static void select_test_stream(XdpOutputType type, Capture *capture);
#define xdp_portal_create_screencast_session(portal,type,flags,cursor,persist,token,cancel,callback,data) \
    ((void)(callback), select_test_stream(type, data))
#include "capture.c"
#undef xdp_portal_create_screencast_session
#include "region_picker.c"
#define main recorder_main
#include "main.c"
#undef main

static gboolean connect_stream(gpointer data) {
    Capture *capture = data;
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    g_snprintf(address.sun_path, sizeof(address.sun_path), "%s/pipewire-0", g_getenv("WAYTAKE_TEST_RUNTIME"));
    capture->pipewire_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    g_assert_cmpint(connect(capture->pipewire_fd, (struct sockaddr *)&address, sizeof(address)), ==, 0);
    static guint session;
    g_auto(GStrv) nodes = g_strsplit(g_getenv("WAYTAKE_TEST_NODES"), " ", -1);
    g_assert_cmpuint(session, <, g_strv_length(nodes));
    capture->node = g_ascii_strtoull(nodes[session++], NULL, 10);
    GError *error = NULL;
    gboolean ready = start_pipeline(capture, &error);
    g_assert_no_error(error);
    g_assert_true(ready);
    capture->event(CAPTURE_SELECTED, NULL, capture->data);
    return G_SOURCE_REMOVE;
}

static void select_test_stream(XdpOutputType type, Capture *capture) {
    g_assert_cmpint(type, ==, capture->mode == CAPTURE_WINDOW ? XDP_OUTPUT_WINDOW : XDP_OUTPUT_MONITOR);
    g_idle_add(connect_stream, capture);
}

static void drain(guint ms) {
    gint64 end = g_get_monotonic_time() + ms * 1000;
    while (g_get_monotonic_time() < end) {
        while (g_main_context_iteration(NULL, FALSE)) {}
        g_usleep(1000);
    }
}

static Picker *open_region(Recorder *r) {
    set_capture_mode(r, "region");
    start_clicked(NULL, r);
    for (guint i = 0; i < 100 && !r->picker; i++) drain(50);
    g_assert_nonnull(r->picker);
    g_assert_false(r->prepared);
    g_assert_false(g_file_test(r->filename, G_FILE_TEST_EXISTS));
    Picker *p = g_object_get_data(G_OBJECT(r->picker), "picker");
    for (guint i = 0; i < 100 && !gtk_widget_get_width(p->canvas); i++) drain(20);
    g_assert_cmpint(gtk_widget_get_width(p->canvas), >, 0);
    g_assert_cmpint(p->width, ==, 1920);
    return p;
}

static void record_target(Recorder *r, const gchar *mode, const gchar *size) {
    if (!g_strcmp0(mode, "region")) {
        Picker *p = open_region(r);
        View v = current_view(p);
        /* Reverse drag, then resize a corner in a scaled viewport. */
        drag_begin(NULL, v.left + 800 * v.scale, v.top + 600 * v.scale, p);
        drag_update(NULL, -400 * v.scale, -300 * v.scale, p);
        g_assert_cmpint(p->area.x, ==, 400);
        g_assert_cmpint(p->area.y, ==, 300);
        drag_begin(NULL, v.left + 400 * v.scale, v.top + 300 * v.scale, p);
        drag_update(NULL, -240 * v.scale, -60 * v.scale, p);
        g_assert_cmpint(p->area.width, ==, 640);
        g_assert_cmpint(p->area.height, ==, 360);
        g_signal_emit_by_name(p->confirm, "clicked");
        g_assert_null(r->picker);
    } else {
        set_capture_mode(r, mode);
        start_clicked(NULL, r);
    }
    for (guint i = 0; i < 100 && !gtk_picture_get_paintable(GTK_PICTURE(r->preview)); i++) drain(50);
    g_assert_true(r->prepared);
    GdkPaintable *preview = gtk_picture_get_paintable(GTK_PICTURE(r->preview));
    g_assert_nonnull(preview);
    g_assert_cmpint(gdk_paintable_get_intrinsic_width(preview), ==, r->mode == CAPTURE_REGION ? 640 : 1920);
    g_assert_false(g_file_test(r->filename, G_FILE_TEST_EXISTS));
    start_clicked(NULL, r);
    g_assert_true(capture_recording(r->capture));
    g_assert_cmpuint(r->preview_source, ==, 0);
    drain(800);
    g_assert_cmpuint(portal_pipewire_frames_seen(r->capture->source), >, 4);
    stop_clicked(NULL, r);
    for (guint i = 0; i < 100 && r->capture; i++) drain(50);
    g_assert_null(r->capture);
    g_assert_true(gtk_widget_get_visible(r->last_card));

    const gchar *argv[] = {"ffprobe", "-v", "error", "-select_streams", "v:0",
        "-show_entries", "stream=width,height", "-of", "csv=p=0", r->filename, NULL};
    g_autofree gchar *result = NULL;
    gint status;
    g_assert_true(g_spawn_sync(NULL, (gchar **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL,
                               &result, NULL, &status, NULL));
    g_assert_true(g_spawn_check_wait_status(status, NULL));
    g_assert_cmpstr(g_strstrip(result), ==, size);
    g_print("Verified %s at %s\n", mode, size);
    reveal_saved_file(r, FALSE);
}

int main(int argc, char **argv) {
    g_assert_nonnull(g_getenv("WAYTAKE_TEST_RUNTIME"));
    g_assert_cmpstr(g_getenv("WAYTAKE_TEST_RUNTIME"), ==, g_getenv("XDG_RUNTIME_DIR"));
    gst_init(&argc, &argv);
    gtk_init();
    GtkApplication *app = gtk_application_new(WAYTAKE_APP_ID, G_APPLICATION_NON_UNIQUE);
    g_assert_true(g_application_register(G_APPLICATION(app), NULL, NULL));
    g_autofree gchar *legacy_dir = g_build_filename(g_get_user_config_dir(), "wf-recorder-control", NULL);
    g_autofree gchar *legacy = g_build_filename(legacy_dir, "settings.ini", NULL);
    g_assert_cmpint(g_mkdir_with_parents(legacy_dir, 0700), ==, 0);
    g_assert_true(g_file_set_contents(legacy, "[recording]\nfps=24\n", -1, NULL));
    Recorder r = {0};
    activated(app, &r);
    g_assert_cmpstr(gtk_window_get_title(GTK_WINDOW(r.window)), ==, "Waytake");
    g_assert_cmpint(gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(r.fps)), ==, 24);
    g_autofree gchar *path = settings_path();
    g_assert_true(g_file_test(path, G_FILE_TEST_IS_REGULAR));
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(r.fps), 30);
    save_settings(&r);
    load_settings(&r);
    g_assert_cmpint(gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(r.fps)), ==, 30);
    g_autofree gchar *original = NULL;
    g_assert_true(g_file_get_contents(legacy, &original, NULL, NULL));
    g_assert_cmpstr(original, ==, "[recording]\nfps=24\n");
    gtk_editable_set_text(GTK_EDITABLE(r.folder), g_getenv("WAYTAKE_TEST_RUNTIME"));

    Picker *p = open_region(&r);
    key_pressed(NULL, GDK_KEY_Escape, 0, 0, p);
    g_assert_null(r.capture);
    g_assert_null(r.picker);
    g_assert_false(g_file_test(r.filename, G_FILE_TEST_EXISTS));

    record_target(&r, "region", "640,360");
    record_target(&r, "output", "1920,1080");
    record_target(&r, "window", "1920,1080");

    gtk_check_button_set_active(GTK_CHECK_BUTTON(r.countdown), TRUE);
    start_clicked(NULL, &r);
    for (guint i = 0; i < 100 && !r.prepared; i++) drain(20);
    start_clicked(NULL, &r);
    g_assert_true(r.counting);
    session_closed(NULL, r.capture);
    g_assert_false(r.counting);
    g_assert_cmpuint(r.countdown_source, ==, 0);
    g_assert_null(r.capture);
    g_assert_false(g_file_test(r.filename, G_FILE_TEST_EXISTS));
    gtk_window_destroy(GTK_WINDOW(r.window));
    g_free(r.filename);
    g_object_unref(app);
    return 0;
}
