#include "portal_pipewire.h"

#include <gst/app/gstappsrc.h>
#include <pipewire/pipewire.h>
#include <spa/buffer/buffer.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>
#include <spa/utils/result.h>
#include <linux/dma-buf.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>

/* While recording, repeat the newest frame when niri sends none (window hidden or off screen),
 * so video keeps flowing and the muxer never stalls the audio branch. */
#define KEEPALIVE_MS 100

struct PortalPipeWire {
    struct pw_thread_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct pw_stream *stream;
    struct spa_hook listener;
    GstElement *appsrc;
    struct spa_video_info_raw video;
    gint failed;
    gchar *failure;
    gint frames_pushed;
    gint frames_seen;
    gboolean active;
    guint heartbeat, heartbeat_ms;
    GMutex frame_lock;
    GBytes *last_frame;
    GdkTexture *preview;
    guint preview_frame;
    gboolean finished, frozen;
    GdkRectangle crop;
    guint display_width, display_height;
    guint frame_width, frame_height;
    gboolean frame_alpha;
    gint64 last_push_us;
};

static void fail_source(PortalPipeWire *source, const gchar *message) {
    if (!g_atomic_int_get(&source->failed)) {
        source->failure = g_strdup(message);
        g_atomic_int_set(&source->failed, TRUE);
    }
}

static void state_changed(void *data, enum pw_stream_state old,
                          enum pw_stream_state state, const char *error) {
    if (state == PW_STREAM_STATE_UNCONNECTED && old != PW_STREAM_STATE_UNCONNECTED)
        fail_source(data, "Capture stream disconnected");
    if (state == PW_STREAM_STATE_ERROR)
        fail_source(data, error ? error : "PipeWire stream failed");
}

static const gchar *gst_format(enum spa_video_format format) {
    switch (format) {
    case SPA_VIDEO_FORMAT_BGRx: return "BGRx";
    case SPA_VIDEO_FORMAT_BGRA: return "BGRA";
    default: return NULL;
    }
}

static void format_changed(void *data, uint32_t id, const struct spa_pod *param) {
    PortalPipeWire *source = data;
    if (id != SPA_PARAM_Format || !param) return;
    if (spa_format_video_raw_parse(param, &source->video) < 0) {
        fail_source(source, "Could not read capture video format");
        return;
    }
    const gchar *format = gst_format(source->video.format);
    if (!format || !source->video.size.width || !source->video.size.height ||
        source->video.size.width > 8192 || source->video.size.height > 8192) {
        fail_source(source, "Unsupported capture video format");
        return;
    }
}

/* Serialize caps and frame delivery with the main thread's keepalive and Stop.
 * appsrc is non-blocking. A new header gets a fresh timestamp on each push,
 * while the preview and repeated frames share the same immutable pixels. */
static void push_frame_locked(PortalPipeWire *source) {
    if (!source->last_frame) return;
    GstBuffer *buffer = gst_buffer_new_wrapped_bytes(source->last_frame);
    if (gst_app_src_push_buffer(GST_APP_SRC(source->appsrc), buffer) == GST_FLOW_OK) {
        source->last_push_us = g_get_monotonic_time();
        g_atomic_int_inc(&source->frames_pushed);
    }
}

/* Copy only the chosen rows and columns out of the producer's buffer. The
 * preview, encoder and keepalive all share this same tightly packed image. */
static void copy_frame_locked(PortalPipeWire *source, const guint8 *pixels, guint stride,
                              GdkRectangle area, gboolean alpha) {
    guint width = area.width, height = area.height;
    gsize row = (gsize)width * 4;
    const guint8 *from = pixels + (gsize)area.y * stride + (gsize)area.x * 4;
    guint8 *copy = g_malloc_n(row, height);
    if (stride == row) memcpy(copy, from, row * height);
    else for (guint y = 0; y < height; y++)
        memcpy(copy + y * row, from + (gsize)y * stride, row);

    if (width != source->frame_width || height != source->frame_height || alpha != source->frame_alpha) {
        GstCaps *caps = gst_caps_new_simple("video/x-raw",
            "format", G_TYPE_STRING, alpha ? "BGRA" : "BGRx",
            "width", G_TYPE_INT, (gint)width, "height", G_TYPE_INT, (gint)height,
            "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1,
            "framerate", GST_TYPE_FRACTION, 0, 1, NULL);
        gst_app_src_set_caps(GST_APP_SRC(source->appsrc), caps);
        gst_caps_unref(caps);
        source->frame_width = width;
        source->frame_height = height;
        source->frame_alpha = alpha;
    }
    g_clear_pointer(&source->last_frame, g_bytes_unref);
    source->last_frame = g_bytes_new_take(copy, row * height);
    if (source->active) push_frame_locked(source);
}

static void publish_frame(PortalPipeWire *source, const guint8 *pixels, guint stride) {
    guint width = source->video.size.width, height = source->video.size.height;
    g_mutex_lock(&source->frame_lock);
    if ((source->frozen && (source->frame_width != width || source->frame_height != height)) ||
        (source->crop.width && (source->display_width != width || source->display_height != height))) {
        /* A changed layout must never turn a region capture into a full display. */
        fail_source(source, "Display size changed. Select the region again");
    } else if (!source->finished && !source->frozen && !g_atomic_int_get(&source->failed)) {
        GdkRectangle area = source->crop.width ? source->crop : (GdkRectangle){0, 0, width, height};
        copy_frame_locked(source, pixels, stride, area, source->video.format == SPA_VIDEO_FORMAT_BGRA);
        g_atomic_int_inc(&source->frames_seen);
    }
    g_mutex_unlock(&source->frame_lock);
}

gboolean portal_pipewire_set_region(PortalPipeWire *source, const GdkRectangle *area) {
    g_mutex_lock(&source->frame_lock);
    gboolean valid = source->frozen && !source->active && !source->finished && !g_atomic_int_get(&source->failed) &&
        area->x >= 0 && area->y >= 0 && area->width >= 2 && area->height >= 2 &&
        (gint64)area->x + area->width <= source->frame_width &&
        (gint64)area->y + area->height <= source->frame_height;
    if (valid) {
        source->display_width = source->frame_width;
        source->display_height = source->frame_height;
        source->crop = *area;
        /* A static display may never send a second frame. Seed the preview
         * with the selected part of the frozen frame, never the entire screen. */
        copy_frame_locked(source, g_bytes_get_data(source->last_frame, NULL),
                          source->display_width * 4, *area, source->frame_alpha);
        g_clear_object(&source->preview);
        source->frozen = FALSE;
    }
    g_mutex_unlock(&source->frame_lock);
    return valid;
}

static void process_frame(void *data) {
    PortalPipeWire *source = data;
    struct pw_buffer *frame = NULL, *next;
    /* After a stall, only map and copy the newest available frame. */
    while ((next = pw_stream_dequeue_buffer(source->stream))) {
        if (frame) pw_stream_queue_buffer(source->stream, frame);
        frame = next;
    }
    if (!frame) return;
    struct spa_buffer *buffer = frame->buffer;
    guint width = source->video.size.width, height = source->video.size.height;
    if (buffer && buffer->n_datas && width && height && !g_atomic_int_get(&source->failed)) {
        struct spa_data *plane = &buffer->datas[0];
        struct spa_chunk *chunk = plane->chunk;
        guint row = width * 4;
        guint stride = chunk && chunk->stride > 0 ? (guint)chunk->stride : row;
        void *mapping = NULL;
        gsize available = plane->maxsize;
        const guint8 *pixels = plane->data;
        if (!pixels && (plane->type == SPA_DATA_DmaBuf || plane->type == SPA_DATA_MemFd)) {
            struct stat info;
            if (fstat(plane->fd, &info) == 0 && info.st_size > plane->mapoffset)
                available = (gsize)(info.st_size - plane->mapoffset);
            mapping = available ? mmap(NULL, available, PROT_READ, MAP_SHARED,
                                       plane->fd, plane->mapoffset) : MAP_FAILED;
            if (mapping == MAP_FAILED) {
                mapping = NULL;
                fail_source(source, "Could not map capture video buffer");
            } else {
                pixels = mapping;
                if (plane->type == SPA_DATA_DmaBuf) {
                    struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
                    ioctl(plane->fd, DMA_BUF_IOCTL_SYNC, &sync);
                }
            }
        }
        if (pixels && chunk && stride >= row &&
            (guint64)chunk->offset + (guint64)stride * (height - 1) + row <= available) {
            publish_frame(source, pixels + chunk->offset, stride);
        }
        if (mapping) {
            if (plane->type == SPA_DATA_DmaBuf) {
                struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ};
                ioctl(plane->fd, DMA_BUF_IOCTL_SYNC, &sync);
            }
            munmap(mapping, available);
        }
    }
    pw_stream_queue_buffer(source->stream, frame);
}

static const struct pw_stream_events events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = state_changed,
    .param_changed = format_changed,
    .process = process_frame,
};

PortalPipeWire *portal_pipewire_new(int fd, guint node, GstElement *appsrc, GError **error) {
    static gsize initialized = 0;
    if (g_once_init_enter(&initialized)) {
        pw_init(NULL, NULL);
        g_once_init_leave(&initialized, 1);
    }
    PortalPipeWire *source = g_new0(PortalPipeWire, 1);
    g_mutex_init(&source->frame_lock);
    source->appsrc = gst_object_ref(appsrc);
    source->loop = pw_thread_loop_new("waytake-capture", NULL);
    if (!source->loop || pw_thread_loop_start(source->loop) < 0) goto failed;
    pw_thread_loop_lock(source->loop);
    source->context = pw_context_new(pw_thread_loop_get_loop(source->loop), NULL, 0);
    if (!source->context) goto unlock_failed;
    int owned_fd = dup(fd);
    if (owned_fd < 0) goto unlock_failed;
    source->core = pw_context_connect_fd(source->context, owned_fd, NULL, 0);
    if (!source->core) goto unlock_failed; // PipeWire closes owned_fd on error.
    source->stream = pw_stream_new(source->core, "Waytake",
        pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture",
                          PW_KEY_MEDIA_ROLE, "Screen", NULL));
    if (!source->stream) goto unlock_failed;
    pw_stream_add_listener(source->stream, &source->listener, &events, source);

    guint8 bytes[4096];
    struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(bytes, sizeof(bytes));
    const struct spa_pod *params[6];
    struct spa_rectangle preferred = SPA_RECTANGLE(1920, 1080);
    struct spa_rectangle minimum = SPA_RECTANGLE(1, 1);
    struct spa_rectangle maximum = SPA_RECTANGLE(8192, 8192);
    struct spa_fraction rate = SPA_FRACTION(0, 1);
    struct spa_fraction maximum_rate = SPA_FRACTION(360, 1);
    const guint formats[] = {SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA};
    const guint64 modifiers[] = {0, 0x00ffffffffffffffULL};
    guint count = 0;
    for (guint i = 0; i < G_N_ELEMENTS(modifiers); i++)
        for (guint j = 0; j < G_N_ELEMENTS(formats); j++)
            params[count++] = spa_pod_builder_add_object(&builder,
                SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
                SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
                SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
                SPA_FORMAT_VIDEO_format, SPA_POD_Id(formats[j]),
                SPA_FORMAT_VIDEO_modifier, SPA_POD_Long(modifiers[i]),
                SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&preferred, &minimum, &maximum),
                SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&rate, &rate, &maximum_rate));
    /* Producers using shared memory advertise raw video without a modifier. */
    for (guint i = 0; i < G_N_ELEMENTS(formats); i++)
        params[count++] = spa_pod_builder_add_object(&builder,
            SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_VIDEO_format, SPA_POD_Id(formats[i]),
            SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&preferred, &minimum, &maximum),
            SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&rate, &rate, &maximum_rate));
    int result = pw_stream_connect(source->stream, PW_DIRECTION_INPUT, node,
        PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS, params, count);
    pw_thread_loop_unlock(source->loop);
    if (result < 0) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                    "Cannot connect capture stream: %s", spa_strerror(result));
        portal_pipewire_free(source);
        return NULL;
    }
    return source;
unlock_failed:
    pw_thread_loop_unlock(source->loop);
failed:
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        "Could not start PipeWire video stream");
    portal_pipewire_free(source);
    return NULL;
}

const gchar *portal_pipewire_error(PortalPipeWire *source) {
    return source && g_atomic_int_get(&source->failed) ? source->failure : NULL;
}

guint portal_pipewire_frames(PortalPipeWire *source) {
    return source ? (guint)g_atomic_int_get(&source->frames_pushed) : 0;
}

guint portal_pipewire_frames_seen(PortalPipeWire *source) {
    return source ? (guint)g_atomic_int_get(&source->frames_seen) : 0;
}

static gboolean keepalive(gpointer data) {
    PortalPipeWire *source = data;
    g_mutex_lock(&source->frame_lock);
    if (g_get_monotonic_time() - source->last_push_us >= source->heartbeat_ms * 1000)
        push_frame_locked(source);
    g_mutex_unlock(&source->frame_lock);
    return G_SOURCE_CONTINUE;
}

void portal_pipewire_size(PortalPipeWire *source, guint *width, guint *height) {
    g_mutex_lock(&source->frame_lock);
    *width = source->frame_width;
    *height = source->frame_height;
    g_mutex_unlock(&source->frame_lock);
}

void portal_pipewire_activate(PortalPipeWire *source, guint fps) {
    if (!source || source->active || source->finished) return;
    g_clear_object(&source->preview);
    g_mutex_lock(&source->frame_lock);
    source->active = TRUE;
    push_frame_locked(source);
    g_mutex_unlock(&source->frame_lock);
    /* Keep videorate bursts below the eight-frame queue even at high FPS. */
    source->heartbeat_ms = MIN(KEEPALIVE_MS, 4000 / fps);
    source->heartbeat = g_timeout_add(source->heartbeat_ms, keepalive, source);
}

void portal_pipewire_finish_frame(PortalPipeWire *source) {
    if (!source || !source->active) return;
    if (source->heartbeat) {
        g_source_remove(source->heartbeat);
        source->heartbeat = 0;
    }
    g_mutex_lock(&source->frame_lock);
    source->active = FALSE;
    source->finished = TRUE;
    push_frame_locked(source);
    g_mutex_unlock(&source->frame_lock);
}

void portal_pipewire_free(PortalPipeWire *source) {
    if (!source) return;
    if (source->heartbeat) g_source_remove(source->heartbeat);
    if (source->loop) pw_thread_loop_stop(source->loop);
    if (source->stream) pw_stream_destroy(source->stream);
    if (source->core) pw_core_disconnect(source->core);
    if (source->context) pw_context_destroy(source->context);
    if (source->loop) pw_thread_loop_destroy(source->loop);
    if (source->appsrc) gst_object_unref(source->appsrc);
    g_clear_object(&source->preview);
    g_clear_pointer(&source->last_frame, g_bytes_unref);
    g_mutex_clear(&source->frame_lock);
    g_free(source->failure);
    g_free(source);
}

GdkTexture *portal_pipewire_preview(PortalPipeWire *source, gboolean freeze) {
    if (!source || source->active || source->finished) return NULL;
    g_mutex_lock(&source->frame_lock);
    if (freeze && source->last_frame) source->frozen = TRUE;
    guint frame = portal_pipewire_frames_seen(source);
    if (source->last_frame && (!source->preview || frame != source->preview_frame)) {
        g_clear_object(&source->preview);
        source->preview = gdk_memory_texture_new(source->frame_width, source->frame_height,
            source->frame_alpha ? GDK_MEMORY_B8G8R8A8 : GDK_MEMORY_B8G8R8X8,
            source->last_frame, (gsize)source->frame_width * 4);
        source->preview_frame = frame;
    }
    g_mutex_unlock(&source->frame_lock);
    return source->preview ? g_object_ref(source->preview) : NULL;
}
