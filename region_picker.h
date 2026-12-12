#pragma once

#include <gtk/gtk.h>

/* The caller destroys the picker after selection, cancellation (NULL), or stream loss. */
typedef void (*RegionPicked)(const GdkRectangle *area, gpointer data);
GtkWindow *region_picker_new(GtkWindow *parent, GdkMonitor *monitor, GdkTexture *frame,
                             RegionPicked picked, gpointer data);
