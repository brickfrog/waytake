#include "capture.h"
#include "portal_pipewire.h"
#include "encoding.h"

#include <gst/gst.h>
#include <gst/app/gstappsrc.h>
#include <libportal-gtk4/portal-gtk4.h>
#include <unistd.h>

struct Capture {
    GtkWindow *parent;
    CaptureMode mode;
    GdkMonitor *monitor;
    gboolean region_set;
    XdpPortal *portal;
    XdpParent *portal_parent;
    XdpSession *session;
    GstElement *pipeline;
    PortalPipeWire *source;
    guint bus_watch;
    guint source_watch;
    gint pipewire_fd;
    guint node;
    gboolean playing, record_requested, stopping;
    gchar *filename, *format, *codec, *preset, *audio;
    gint fps, quantizer, bitrate;
    CaptureEvent event;
    gpointer data;
};

static void capture_finish(Capture *capture, const gchar *message) {
    if (capture->source_watch) {
        g_source_remove(capture->source_watch);
        capture->source_watch = 0;
    }
    if (capture->bus_watch) {
        g_source_remove(capture->bus_watch);
        capture->bus_watch = 0;
    }
    portal_pipewire_free(capture->source);
    if (capture->pipeline) {
        gst_element_set_state(capture->pipeline, GST_STATE_NULL);
        gst_object_unref(capture->pipeline);
    }
    if (capture->pipewire_fd >= 0) close(capture->pipewire_fd);
    if (capture->session) {
        g_signal_handlers_disconnect_by_data(capture->session, capture);
        xdp_session_close(capture->session);
        g_object_unref(capture->session);
    }
    g_clear_object(&capture->monitor);
    if (capture->portal_parent) xdp_parent_free(capture->portal_parent);
    if (capture->portal) g_object_unref(capture->portal);
    capture->event(CAPTURE_FINISHED, message, capture->data);
    g_free(capture->filename);
    g_free(capture->format);
    g_free(capture->codec);
    g_free(capture->preset);
    g_free(capture->audio);
    g_free(capture);
}

static gboolean bus_message(GstBus *bus, GstMessage *message, gpointer data) {
    Capture *capture = data;
    (void)bus;
    if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_EOS) {
        gboolean has_video = portal_pipewire_frames(capture->source) > 0;
        capture->bus_watch = 0;
        capture_finish(capture, has_video ? NULL : "No video frames were captured");
        return G_SOURCE_REMOVE;
    }
    if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR) {
        GError *error = NULL;
        gchar *debug = NULL;
        gst_message_parse_error(message, &error, &debug);
        gchar *text = g_strdup(error ? error->message : "Recording failed");
        capture->bus_watch = 0;
        capture_finish(capture, text);
        g_free(text);
        g_clear_error(&error);
        g_free(debug);
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

static gchar *state_failure(GstElement *pipeline) {
    GstBus *bus = gst_element_get_bus(pipeline);
    GstMessage *failure = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR);
    gst_object_unref(bus);
    if (!failure) return g_strdup("Could not start recording pipeline");
    GError *error = NULL;
    gst_message_parse_error(failure, &error, NULL);
    gchar *message = g_strdup_printf("Could not start recording pipeline: %s",
                                     error ? error->message : "unknown GStreamer error");
    g_clear_error(&error);
    gst_message_unref(failure);
    return message;
}

/* VA-API size limits depend on the driver. Ask for system-memory NV12
 * and choose the nearest supported size before starting the pipeline. */
static void hardware_size(GstElement *pipeline, guint *width, guint *height) {
    GstElement *encoder = gst_bin_get_by_name(GST_BIN(pipeline), "video_encoder");
    GstPad *sink = gst_element_get_static_pad(encoder, "sink");
    GstCaps *filter = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "NV12", NULL);
    GstCaps *caps = gst_pad_query_caps(sink, filter);
    if (gst_caps_get_size(caps)) {
        GstStructure *sizes = gst_structure_copy(gst_caps_get_structure(caps, 0));
        gint w, h;
        gst_structure_fixate_field_nearest_int(sizes, "width", *width);
        gst_structure_fixate_field_nearest_int(sizes, "height", *height);
        if (gst_structure_get_int(sizes, "width", &w)) *width = w;
        if (gst_structure_get_int(sizes, "height", &h)) *height = h;
        gst_structure_free(sizes);
    }
    gst_caps_unref(caps);
    gst_caps_unref(filter);
    gst_object_unref(sink);
    gst_object_unref(encoder);
}

/* Recording starts on the first frame, so audio and video share a zero start
 * and a window that is off screen when recording begins adds no empty lead-in. */
static gboolean start_playing(Capture *capture) {
    /* Keep one encoder size across window resizes. Round odd dimensions up
     * for 4:2:0, and let videoconvertscale preserve the aspect ratio. */
    guint width, height;
    portal_pipewire_size(capture->source, &width, &height);
    gboolean hardware = encoding_find(capture->codec)->hardware;
    width = GST_ROUND_UP_2(width);
    height = GST_ROUND_UP_2(height);
    if (hardware) hardware_size(capture->pipeline, &width, &height);
    GstElement *filter = gst_bin_get_by_name(GST_BIN(capture->pipeline), "encoder_input");
    GstCaps *caps = gst_caps_new_simple("video/x-raw",
        "format", G_TYPE_STRING, hardware ? "NV12" : "I420",
        "width", G_TYPE_INT, (gint)width, "height", G_TYPE_INT, (gint)height,
        "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1, NULL);
    g_object_set(filter, "caps", caps, NULL);
    gst_caps_unref(caps);
    gst_object_unref(filter);
    if (gst_element_set_state(capture->pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        gchar *message = state_failure(capture->pipeline);
        capture_finish(capture, message);
        g_free(message);
        return FALSE;
    }
    capture->playing = TRUE;
    portal_pipewire_activate(capture->source, capture->fps);
    capture->event(CAPTURE_STARTED, NULL, capture->data);
    return TRUE;
}

/* Losing the portal while recording still leaves a valid encoder. Send EOS
 * so that the muxer writes its index and the audio source also stops. */
static void input_ended(Capture *capture, const gchar *reason) {
    if (capture->stopping) return;
    if (capture->playing) {
        capture->event(CAPTURE_STOPPING, reason, capture->data);
        capture_stop(capture);
    } else {
        capture_finish(capture, reason);
    }
}

static void session_closed(XdpSession *session, gpointer data) {
    Capture *capture = data;
    (void)session;
    input_ended(capture, "Screen sharing ended");
}

static gboolean source_health(gpointer data) {
    Capture *capture = data;
    const gchar *error = portal_pipewire_error(capture->source);
    if (error) {
        g_autofree gchar *message = g_strdup_printf("Capture failed: %s", error);
        input_ended(capture, message);
        return G_SOURCE_REMOVE;
    }
    if (capture->record_requested && !capture->playing && portal_pipewire_frames_seen(capture->source))
        return start_playing(capture);
    return G_SOURCE_CONTINUE;
}

static const gchar *parser_name(const gchar *codec) {
    if (g_str_has_suffix(codec, "x264") || !g_strcmp0(codec, "h264_vaapi")) return "h264parse";
    if (g_str_has_suffix(codec, "x265") || !g_strcmp0(codec, "hevc_vaapi")) return "h265parse";
    if (!g_strcmp0(codec, "libvpx-vp9")) return "vp9parse";
    return "av1parse";
}

static const gchar *mux_name(const gchar *format) {
    if (!g_strcmp0(format, "mp4")) return "mp4mux";
    if (!g_strcmp0(format, "mkv")) return "matroskamux";
    if (!g_strcmp0(format, "webm")) return "webmmux";
    return NULL;
}

static gboolean start_pipeline(Capture *capture, GError **error) {
    const CodecInfo *codec = encoding_find(capture->codec);
    const gchar *parser = parser_name(capture->codec);
    const gchar *mux = mux_name(capture->format);
    if (!codec || !mux || !encoding_allowed(capture->format, capture->codec)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Unsupported recording format");
        return FALSE;
    }
    gboolean with_audio = g_strcmp0(capture->audio, "none") != 0;
    const gchar *audio_encoder = !g_strcmp0(capture->format, "webm") ? "opusenc" : "avenc_aac";
    gchar *description = g_strdup_printf(
        "%s name=mux ! filesink name=output sync=false "
        "appsrc name=video_src is-live=true format=time do-timestamp=true max-bytes=0 max-buffers=2 leaky-type=downstream ! "
        /* Rate-limit before conversion. Drop stale raw frames on overload,
         * never encoded packets. Bound catch-up work after a long stall. */
        "videorate max-duplication-time=250000000 ! video/x-raw,framerate=%d/1 ! "
        "queue leaky=downstream max-size-buffers=8 max-size-bytes=0 max-size-time=250000000 ! "
        "videoconvertscale ! capsfilter name=encoder_input ! %s name=video_encoder ! %s ! queue ! mux. %s",
        mux, capture->fps, codec->gst_encoder, parser,
        with_audio ? "pulsesrc name=audio_src ! audioconvert ! audioresample ! queue ! " : "");
    if (with_audio) {
        gchar *with_encoder = g_strconcat(description, audio_encoder, " ! queue ! mux.", NULL);
        g_free(description);
        description = with_encoder;
    }
    capture->pipeline = gst_parse_launch(description, error);
    g_free(description);
    if (!capture->pipeline || (error && *error)) return FALSE;
    GstElement *source = gst_bin_get_by_name(GST_BIN(capture->pipeline), "video_src");
    GstElement *video = gst_bin_get_by_name(GST_BIN(capture->pipeline), "video_encoder");
    GstElement *output = gst_bin_get_by_name(GST_BIN(capture->pipeline), "output");
    if (!source || !video || !output) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Missing GStreamer recording element");
        goto fail;
    }
    g_object_set(output, "location", capture->filename, NULL);
    if (!g_strcmp0(capture->codec, "libx264") || !g_strcmp0(capture->codec, "libx265")) {
        gst_util_set_object_arg(G_OBJECT(video), "tune", "zerolatency");
        gst_util_set_object_arg(G_OBJECT(video), "speed-preset", capture->preset);
    }
    if (!g_strcmp0(capture->codec, "libx264")) {
        g_object_set(video, "pass", 5, "quantizer", (guint)MIN(capture->quantizer, 50), NULL);
    } else if (!g_strcmp0(capture->codec, "libx265")) {
        gchar *options = g_strdup_printf("crf=%d", capture->quantizer);
        g_object_set(video, "option-string", options, NULL);
        g_free(options);
    } else if (!g_strcmp0(capture->codec, "libvpx-vp9")) {
        /* Realtime speed settings: the default VP9/AV1 modes cannot keep up with screen capture. */
        g_object_set(video, "end-usage", 2, "cq-level", capture->quantizer,
                     "lag-in-frames", 0, "target-bitrate", 0,
                     "deadline", (gint64)1, "cpu-used", 8, "row-mt", TRUE,
                     "threads", (gint)MIN(g_get_num_processors(), 64), NULL);
    } else if (!g_strcmp0(capture->codec, "libaom-av1")) {
        g_object_set(video, "end-usage", 3,
                     "min-quantizer", (guint)capture->quantizer,
                     "max-quantizer", (guint)capture->quantizer,
                     "cpu-used", 8, "row-mt", TRUE, "lag-in-frames", 0u, "threads", 0u, NULL);
        gst_util_set_object_arg(G_OBJECT(video), "usage-profile", "realtime");
    } else if (!g_strcmp0(capture->codec, "h264_vaapi") ||
               !g_strcmp0(capture->codec, "hevc_vaapi")) {
        if (capture->bitrate > 0)
            g_object_set(video, "rate-control", 4, "bitrate", (guint)capture->bitrate, NULL);
        else
            g_object_set(video, "rate-control", 16,
                         "qpi", (guint)capture->quantizer,
                         "qpp", (guint)capture->quantizer,
                         "qpb", (guint)capture->quantizer, NULL);
    }
    if (with_audio) {
        GstElement *audio = gst_bin_get_by_name(GST_BIN(capture->pipeline), "audio_src");
        if (!audio) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Missing audio capture element");
            goto fail;
        }
        if (g_strcmp0(capture->audio, "default")) g_object_set(audio, "device", capture->audio, NULL);
        gst_object_unref(audio);
    }
    GstBus *bus = gst_element_get_bus(capture->pipeline);
    capture->bus_watch = gst_bus_add_watch(bus, bus_message, capture);
    gst_object_unref(bus);
    /* Leave encoders, audio, and filesink in NULL until Start. PipeWire can
     * collect preview frames without opening the output file or recording. */
    capture->source = portal_pipewire_new(capture->pipewire_fd, capture->node, source, error);
    if (!capture->source) goto fail;
    if (capture->pipewire_fd >= 0) close(capture->pipewire_fd);
    capture->pipewire_fd = -1;
    capture->source_watch = g_timeout_add(100, source_health, capture);
    gst_object_unref(source);
    gst_object_unref(video);
    gst_object_unref(output);
    return TRUE;
fail:
    if (source) gst_object_unref(source);
    if (video) gst_object_unref(video);
    if (output) gst_object_unref(output);
    return FALSE;
}

static void session_started(GObject *source, GAsyncResult *result, gpointer data) {
    Capture *capture = data;
    GError *error = NULL;
    if (!xdp_session_start_finish(XDP_SESSION(source), result, &error)) {
        capture_finish(capture, error ? error->message : "Selection cancelled");
        g_clear_error(&error);
        return;
    }
    GVariant *streams = xdp_session_get_streams(capture->session);
    if (!streams || !g_variant_n_children(streams)) {
        if (streams) g_variant_unref(streams);
        capture_finish(capture, "No source selected");
        return;
    }
    GVariant *first = g_variant_get_child_value(streams, 0);
    GVariant *properties = NULL;
    g_variant_get(first, "(u@a{sv})", &capture->node, &properties);
    gint x, y;
    if (capture->mode == CAPTURE_REGION && g_variant_lookup(properties, "position", "(ii)", &x, &y)) {
        GListModel *monitors = gdk_display_get_monitors(gtk_widget_get_display(GTK_WIDGET(capture->parent)));
        for (guint i = 0; i < g_list_model_get_n_items(monitors); i++) {
            GdkMonitor *monitor = g_list_model_get_item(monitors, i);
            GdkRectangle bounds;
            gdk_monitor_get_geometry(monitor, &bounds);
            if (bounds.x == x && bounds.y == y) {
                capture->monitor = monitor;
                break;
            }
            g_object_unref(monitor);
        }
    }
    g_variant_unref(properties);
    g_variant_unref(first);
    g_variant_unref(streams);
    capture->pipewire_fd = xdp_session_open_pipewire_remote(capture->session);
    if (capture->pipewire_fd < 0) {
        capture_finish(capture, "Could not open video stream");
        return;
    }
    if (!start_pipeline(capture, &error)) {
        capture_finish(capture, error ? error->message : "Could not prepare preview");
        g_clear_error(&error);
        return;
    }
    g_signal_connect(capture->session, "closed", G_CALLBACK(session_closed), capture);
    capture->event(CAPTURE_SELECTED, NULL, capture->data);
}

GdkMonitor *capture_monitor(Capture *capture) {
    return capture->monitor;
}

gboolean capture_set_region(Capture *capture, const GdkRectangle *area) {
    if (!capture || capture->mode != CAPTURE_REGION || capture->region_set ||
        !capture->source || !portal_pipewire_set_region(capture->source, area)) return FALSE;
    capture->region_set = TRUE;
    return TRUE;
}

void capture_record(Capture *capture) {
    if (!capture || capture->record_requested || !capture->source) return;
    if (capture->mode == CAPTURE_REGION && !capture->region_set) return;
    capture->record_requested = TRUE;
    /* A cached preview can start immediately, without waiting for a poll. */
    source_health(capture);
}

static void session_created(GObject *source, GAsyncResult *result, gpointer data) {
    Capture *capture = data;
    GError *error = NULL;
    capture->session = xdp_portal_create_screencast_session_finish(XDP_PORTAL(source), result, &error);
    if (!capture->session) {
        capture_finish(capture, error ? error->message : "Could not create capture session");
        g_clear_error(&error);
        return;
    }
    capture->portal_parent = xdp_parent_new_gtk(capture->parent);
    xdp_session_start(capture->session, capture->portal_parent, NULL, session_started, capture);
}

Capture *capture_begin(GtkWindow *parent, CaptureMode mode, const gchar *filename,
                       const gchar *format, const gchar *codec,
                       gint fps, gint quantizer, gint bitrate, const gchar *preset,
                       const gchar *audio, CaptureEvent event,
                       gpointer data) {
    Capture *capture = g_new0(Capture, 1);
    capture->parent = parent;
    capture->mode = mode;
    capture->portal = xdp_portal_new();
    capture->pipewire_fd = -1;
    capture->filename = g_strdup(filename);
    capture->format = g_strdup(format);
    capture->codec = g_strdup(codec);
    capture->preset = g_strdup(preset);
    capture->audio = g_strdup(audio);
    capture->fps = fps;
    capture->quantizer = quantizer;
    capture->bitrate = bitrate;
    capture->event = event;
    capture->data = data;
    XdpOutputType type = mode == CAPTURE_WINDOW ? XDP_OUTPUT_WINDOW : XDP_OUTPUT_MONITOR;
    xdp_portal_create_screencast_session(capture->portal, type,
                                         XDP_SCREENCAST_FLAG_NONE,
                                         XDP_CURSOR_MODE_EMBEDDED,
                                         XDP_PERSIST_MODE_NONE, NULL, NULL,
                                         session_created, capture);
    return capture;
}

void capture_stop(Capture *capture) {
    if (!capture || capture->stopping) return;
    if (!capture->playing) {
        if (capture->source) capture_finish(capture, "Recording cancelled");
        return;
    }
    capture->stopping = TRUE;
    if (capture->source_watch) {
        g_source_remove(capture->source_watch);
        capture->source_watch = 0;
    }
    portal_pipewire_finish_frame(capture->source);
    GstElement *source = gst_bin_get_by_name(GST_BIN(capture->pipeline), "video_src");
    if (source) {
        gst_app_src_end_of_stream(GST_APP_SRC(source));
        gst_object_unref(source);
    }
    /* The muxer finalizes only after every branch ends, including live audio. */
    GstElement *audio = gst_bin_get_by_name(GST_BIN(capture->pipeline), "audio_src");
    if (audio) {
        gst_element_send_event(audio, gst_event_new_eos());
        gst_object_unref(audio);
    }
}

void capture_cancel(Capture *capture) {
    if (capture) capture_finish(capture, "Recording discarded");
}

gboolean capture_recording(Capture *capture) {
    return capture && capture->playing;
}

GdkTexture *capture_preview(Capture *capture) {
    if (!capture || capture->record_requested) return NULL;
    return portal_pipewire_preview(capture->source, capture->mode == CAPTURE_REGION && !capture->region_set);
}
