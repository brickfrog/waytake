#pragma once

#include <gtk/gtk.h>

typedef struct Capture Capture;
typedef enum { CAPTURE_REGION, CAPTURE_WINDOW, CAPTURE_DISPLAY } CaptureMode;
typedef enum {
    CAPTURE_SELECTED, /* source chosen; call capture_record() to start */
    CAPTURE_STARTED,  /* first frame arrived; the recording timeline starts here */
    CAPTURE_STOPPING, /* input ended externally, saving captured frames */
    CAPTURE_FINISHED, /* capture freed; message is NULL on success */
} CaptureState;
typedef void (*CaptureEvent)(CaptureState state, const gchar *message, gpointer data);

Capture *capture_begin(GtkWindow *parent, CaptureMode mode, const gchar *filename,
                       const gchar *format, const gchar *codec,
                       gint fps, gint quantizer, gint bitrate, const gchar *preset,
                       const gchar *audio, CaptureEvent event,
                       gpointer data);
/* Region mode freezes the first preview until a crop has been confirmed. */
gboolean capture_set_region(Capture *capture, const GdkRectangle *area);
GdkMonitor *capture_monitor(Capture *capture); /* borrowed, if portal position was provided */
/* Ends preview and waits for the first frame before recording (STARTED). */
void capture_record(Capture *capture);
/* Finalizes a recording, or cancels a capture that has not started recording. */
void capture_stop(Capture *capture);
/* Tears the capture down immediately without finalizing the file (FINISHED follows). */
void capture_cancel(Capture *capture);
/* TRUE once the first frame arrived and the recording timeline started. */
gboolean capture_recording(Capture *capture);
/* Returns the newest frame before recording is requested, or NULL. Main thread only. */
GdkTexture *capture_preview(Capture *capture);
