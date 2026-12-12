#include "region_picker.h"
#include <math.h>

typedef struct {
    GtkWidget *canvas, *toolbar, *label, *confirm;
    int width, height;
    double start_x, start_y;
    int anchor_x, anchor_y;
    GdkRectangle area;
    RegionPicked picked;
    gpointer data;
} Picker;

/* Mirror GTK_CONTENT_FIT_CONTAIN. Only stream pixels reach the capture code,
 * independent of the monitor scale, rotation or where the picker is mapped. */
typedef struct { double scale, left, top; } View;

static View frame_view(const Picker *p, int width, int height) {
    double scale = MIN((double)width / p->width, (double)height / p->height);
    return (View){scale, (width - scale * p->width) / 2, (height - scale * p->height) / 2};
}

static View current_view(Picker *p) {
    return frame_view(p, gtk_widget_get_width(p->canvas), gtk_widget_get_height(p->canvas));
}

static int pixel(double position, double origin, double scale, int limit) {
    return (int)(CLAMP((position - origin) / scale, 0., (double)limit) + 0.5);
}

static void draw_mask(GtkDrawingArea *area, cairo_t *cr, int width, int height, gpointer data) {
    (void)area;
    Picker *p = data;
    View v = frame_view(p, width, height);
    double x = v.left + p->area.x * v.scale, y = v.top + p->area.y * v.scale;
    double w = p->area.width * v.scale, h = p->area.height * v.scale;
    cairo_rectangle(cr, 0, 0, width, height);
    cairo_rectangle(cr, x, y, w, h);
    cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
    cairo_set_source_rgba(cr, 0.02, 0.03, 0.06, 0.57);
    cairo_fill(cr);
    if (!w || !h) return;
    cairo_rectangle(cr, x, y, w, h);
    cairo_set_line_width(cr, 3);
    cairo_set_source_rgba(cr, 0, 0, 0, 0.65);
    cairo_stroke_preserve(cr);
    cairo_set_line_width(cr, 1.5);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_stroke(cr);
    for (int i = 0; i < 4; i++) {
        cairo_arc(cr, x + (i & 1 ? w : 0), y + (i & 2 ? h : 0), 4.5, 0, 2 * G_PI);
        cairo_fill(cr);
    }
}

static void drag_begin(GtkGestureDrag *gesture, double x, double y, gpointer data) {
    (void)gesture;
    Picker *p = data;
    View v = current_view(p);
    p->start_x = x;
    p->start_y = y;
    p->anchor_x = pixel(x, v.left, v.scale, p->width);
    p->anchor_y = pixel(y, v.top, v.scale, p->height);
    /* Drag a corner to resize from its opposite corner. Else start a new box. */
    GdkRectangle a = p->area;
    for (int i = 0; i < 4 && a.width && a.height; i++) {
        int cx = a.x + (i & 1 ? a.width : 0);
        int cy = a.y + (i & 2 ? a.height : 0);
        if (fabs(x - v.left - cx * v.scale) <= 12 && fabs(y - v.top - cy * v.scale) <= 12) {
            p->anchor_x = a.x + (i & 1 ? 0 : a.width);
            p->anchor_y = a.y + (i & 2 ? 0 : a.height);
            break;
        }
    }
}

static void drag_update(GtkGestureDrag *gesture, double dx, double dy, gpointer data) {
    (void)gesture;
    Picker *p = data;
    View v = current_view(p);
    int x = pixel(p->start_x + dx, v.left, v.scale, p->width);
    int y = pixel(p->start_y + dy, v.top, v.scale, p->height);
    p->area = (GdkRectangle){MIN(x, p->anchor_x), MIN(y, p->anchor_y),
                             ABS(x - p->anchor_x), ABS(y - p->anchor_y)};
    gboolean valid = p->area.width >= 2 && p->area.height >= 2;
    g_autofree gchar *size = g_strdup_printf("%d × %d px", p->area.width, p->area.height);
    gtk_label_set_text(GTK_LABEL(p->label), valid ? size : "Drag to select a region");
    gtk_widget_set_sensitive(p->confirm, valid);
    gtk_widget_set_valign(p->toolbar, y > p->height / 2 ? GTK_ALIGN_START : GTK_ALIGN_END);
    gtk_widget_queue_draw(p->canvas);
}

static void confirm(GtkButton *button, gpointer data) {
    (void)button;
    Picker *p = data;
    if (p->area.width >= 2 && p->area.height >= 2) p->picked(&p->area, p->data);
}

static void cancel(GtkButton *button, gpointer data) {
    (void)button;
    Picker *p = data;
    p->picked(NULL, p->data);
}

static gboolean close_picker(GtkWindow *window, gpointer data) {
    (void)window;
    cancel(NULL, data);
    return TRUE;
}

static gboolean key_pressed(GtkEventControllerKey *controller, guint key, guint code,
                            GdkModifierType state, gpointer data) {
    (void)controller; (void)code; (void)state;
    if (key == GDK_KEY_Escape) cancel(NULL, data);
    else if (key == GDK_KEY_Return || key == GDK_KEY_KP_Enter) confirm(NULL, data);
    else return FALSE;
    return TRUE;
}

GtkWindow *region_picker_new(GtkWindow *parent, GdkMonitor *monitor, GdkTexture *frame,
                             RegionPicked picked, gpointer data) {
    GtkWindow *window = GTK_WINDOW(gtk_window_new());
    Picker *p = g_new0(Picker, 1);
    g_object_set_data_full(G_OBJECT(window), "picker", p, g_free);
    p->picked = picked;
    p->data = data;
    p->width = gdk_texture_get_width(frame);
    p->height = gdk_texture_get_height(frame);
    gtk_window_set_title(window, "Select recording region");
    gtk_window_set_decorated(window, FALSE);
    gtk_window_set_transient_for(window, parent);
    gtk_window_set_modal(window, TRUE);
    GtkWidget *overlay = gtk_overlay_new();
    gtk_window_set_child(window, overlay);
    GtkWidget *picture = gtk_picture_new_for_paintable(GDK_PAINTABLE(frame));
    gtk_picture_set_content_fit(GTK_PICTURE(picture), GTK_CONTENT_FIT_CONTAIN);
    gtk_picture_set_can_shrink(GTK_PICTURE(picture), TRUE);
    gtk_overlay_set_child(GTK_OVERLAY(overlay), picture);
    p->canvas = gtk_drawing_area_new();
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(p->canvas), draw_mask, p, NULL);
    gtk_widget_set_cursor_from_name(p->canvas, "crosshair");
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), p->canvas);
    GtkGesture *drag = gtk_gesture_drag_new();
    g_signal_connect(drag, "drag-begin", G_CALLBACK(drag_begin), p);
    g_signal_connect(drag, "drag-update", G_CALLBACK(drag_update), p);
    g_signal_connect(drag, "drag-end", G_CALLBACK(drag_update), p);
    gtk_widget_add_controller(p->canvas, GTK_EVENT_CONTROLLER(drag));

    p->toolbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_add_css_class(p->toolbar, "region-toolbar");
    gtk_widget_set_halign(p->toolbar, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(p->toolbar, GTK_ALIGN_END);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), p->toolbar);
    p->label = gtk_label_new("Drag to select a region");
    gtk_box_append(GTK_BOX(p->toolbar), p->label);
    GtkWidget *back = gtk_button_new_with_label("Cancel");
    g_signal_connect(back, "clicked", G_CALLBACK(cancel), p);
    gtk_box_append(GTK_BOX(p->toolbar), back);
    p->confirm = gtk_button_new_with_label("Use region");
    gtk_widget_add_css_class(p->confirm, "suggested-action");
    gtk_widget_set_sensitive(p->confirm, FALSE);
    g_signal_connect(p->confirm, "clicked", G_CALLBACK(confirm), p);
    gtk_box_append(GTK_BOX(p->toolbar), p->confirm);
    GtkEventController *keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(key_pressed), p);
    gtk_widget_add_controller(GTK_WIDGET(window), keys);
    g_signal_connect(window, "close-request", G_CALLBACK(close_picker), p);
    if (monitor && gdk_monitor_is_valid(monitor)) gtk_window_fullscreen_on_monitor(window, monitor);
    else gtk_window_fullscreen(window);
    gtk_window_present(window);
    return window;
}
