// mupdf-touch: a fullscreen GTK4 touch viewer over the MuPDF renderer.
// MuPDF decodes/render a page into an RGBA pixmap; GTK4 gets it as a GdkTexture. One worker thread owns the MuPDF
// context, so the UI never blocks on a page; the next and previous pages are prefetched and a small texture cache
// keeps the recent ones. Swipe, tap left/right, and Left/Right/PageUp/PageDown turn pages; Escape closes.
#include <gtk/gtk.h>
#include <mupdf/fitz.h>
#include <mupdf/pdf.h>

#define CACHE_KEEP 8


typedef struct {
    GtkApplication *app;
    GtkWidget *window, *picture, *canvas, *label, *scroller, *pagepanel, *entry;
    GdkTexture *current;
    double pan_h, pan_v;
    char *path;
    fz_context *ctx;
    fz_document *doc;
    int pages;
    int page;
    double zoom, zoom_start;
    guint generation;
    GAsyncQueue *queue;
    gboolean *pending;
    GdkTexture **cache;
    GQueue cache_order;
    GMutex lock;
} Viewer;

static void save_state(Viewer *v);
static void fit_picture(Viewer *v, GdkTexture *texture);
static void set_zoom(Viewer *v, double z);

typedef struct {
    Viewer *v;
    int page;
    guint generation;
} Job;

static void show_page(Viewer *v, int page);

static char *state_path(Viewer *v) {
    char *sum = g_compute_checksum_for_string(G_CHECKSUM_SHA1, v->path, -1);
    char *dir = g_build_filename(g_get_user_state_dir(), "mupdf-touch", NULL);
    g_mkdir_with_parents(dir, 0700);
    char *path = g_build_filename(dir, sum, NULL);
    g_free(dir);
    g_free(sum);
    return path;
}

static void load_state(Viewer *v) {
    char *path = state_path(v);
    GKeyFile *kf = g_key_file_new();
    if (g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL)) {
        int page = g_key_file_get_integer(kf, "view", "page", NULL);
        double zoom = g_key_file_get_double(kf, "view", "zoom", NULL);
        if (page >= 1 && page <= v->pages)
            v->page = page;
        if (zoom >= 1.0 && zoom <= 4.0)
            v->zoom = zoom;
    }
    g_key_file_free(kf);
    g_free(path);
}

static void save_state(Viewer *v) {
    char *path = state_path(v);
    GKeyFile *kf = g_key_file_new();
    g_key_file_set_integer(kf, "view", "page", v->page);
    g_key_file_set_double(kf, "view", "zoom", v->zoom);
    g_key_file_save_to_file(kf, path, NULL);
    g_key_file_free(kf);
    g_free(path);
}

static GdkTexture *render_page(Viewer *v, int page) {
    fz_page *p = fz_load_page(v->ctx, v->doc, page - 1);
    if (!p)
        return NULL;
    fz_rect b = fz_bound_page(v->ctx, p);
    int widget_width = gtk_widget_get_width(v->picture);
    if (widget_width < 200)                 // before the first allocation the view is 1 px wide
        widget_width = 360;                  // the phone's logical width; the device scale follows below
    int scale_factor = gtk_widget_get_scale_factor(v->picture);
    if (scale_factor <= 0)
        scale_factor = 1;
    float target = (float)widget_width * scale_factor;
    float source = b.x1 - b.x0;
    float scale = source > 0 ? target / source : 1.0f;
    fz_matrix ctm = fz_scale(scale, scale);
    fz_pixmap *pix = fz_new_pixmap_from_page(v->ctx, p, ctm, fz_device_rgb(v->ctx), 1);
    GdkTexture *texture = NULL;
    if (pix && fz_pixmap_components(v->ctx, pix) == 4) {
        int w = fz_pixmap_width(v->ctx, pix);
        int h = fz_pixmap_height(v->ctx, pix);
        int stride = fz_pixmap_stride(v->ctx, pix);
        GBytes *bytes = g_bytes_new(fz_pixmap_samples(v->ctx, pix), (gsize)stride * h);
        texture = gdk_memory_texture_new(w, h, GDK_MEMORY_R8G8B8A8, bytes, stride);
        g_bytes_unref(bytes);
    }
    if (pix)
        fz_drop_pixmap(v->ctx, pix);
    fz_drop_page(v->ctx, p);
    return texture;
}

// A job that carries its texture; kept separate so the idle callback does not confuse an int and a pointer.
typedef struct {
    Viewer *v;
    int page;
    guint generation;
    GdkTexture *texture;
} Done;

static void clear_cache(Viewer *v) {
    for (int i = 0; i < v->pages; i++) {
        if (v->cache[i]) {
            g_object_unref(v->cache[i]);
            v->cache[i] = NULL;
        }
    }
    g_queue_clear(&v->cache_order);
}

static gboolean page_ready(gpointer data) {
    Done *d = data;
    Viewer *v = d->v;
    if (d->generation != v->generation) {
        if (d->texture)
            g_object_unref(d->texture);
        g_free(d);
        return G_SOURCE_REMOVE;
    }
    int idx = d->page - 1;
    if (idx >= 0 && idx < v->pages) {
        g_mutex_lock(&v->lock);
        v->pending[idx] = FALSE;
        g_mutex_unlock(&v->lock);
        if (d->texture) {
            if (v->cache[idx])
                g_object_unref(v->cache[idx]);
            v->cache[idx] = d->texture;
            g_queue_push_tail(&v->cache_order, GINT_TO_POINTER(d->page));
            while (g_queue_get_length(&v->cache_order) > CACHE_KEEP) {
                int old = GPOINTER_TO_INT(g_queue_pop_head(&v->cache_order));
                if (old != d->page && old >= 1 && old <= v->pages && v->cache[old - 1]) {
                    g_object_unref(v->cache[old - 1]);
                    v->cache[old - 1] = NULL;
                }
            }
            if (d->page == v->page)
                fit_picture(v, d->texture);
        }
    } else if (d->texture) {
        g_object_unref(d->texture);
    }
    if (d->page == v->page)
        gtk_label_set_text(GTK_LABEL(v->label), g_strdup_printf("%d / %d", v->page, v->pages));
    g_free(d);
    return G_SOURCE_REMOVE;
}

static gpointer worker(gpointer data) {
    Viewer *v = data;
    for (;;) {
        Job *job = g_async_queue_pop(v->queue);
        if (!job)
            break;
        Done *d = g_new0(Done, 1);
        d->v = v;
        d->page = job->page;
        d->generation = job->generation;
        d->texture = render_page(v, job->page);
        g_free(job);
        g_idle_add(page_ready, d);
    }
    return NULL;
}

static void start_page(Viewer *v, int page) {
    if (page < 1 || page > v->pages)
        return;
    g_mutex_lock(&v->lock);
    if (v->pending[page - 1]) {
        g_mutex_unlock(&v->lock);
        return;
    }
    v->pending[page - 1] = TRUE;
    g_mutex_unlock(&v->lock);
    Job *job = g_new0(Job, 1);
    job->v = v;
    job->page = page;
    job->generation = v->generation;
    g_async_queue_push(v->queue, job);
}

static void fit_picture(Viewer *v, GdkTexture *texture) {
    if (!texture) {
        if (v->current) {
            g_object_unref(v->current);
            v->current = NULL;
        }
        gtk_widget_set_size_request(v->picture, 1, 1);
        return;
    }
    if (v->current != texture) {
        if (v->current)
            g_object_unref(v->current);
        v->current = g_object_ref(texture);
    }
    int sf = gtk_widget_get_scale_factor(v->picture);
    if (sf <= 0) sf = 1;
    int w = (int)(gdk_texture_get_width(texture) / (double)sf * v->zoom);
    int h = (int)(gdk_texture_get_height(texture) / (double)sf * v->zoom);
    gtk_widget_set_size_request(v->picture, w, h);
    gtk_widget_set_size_request(v->canvas, w, h);
    gtk_widget_queue_resize(v->canvas);
    gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(v->picture), w);
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(v->picture), h);
    gtk_widget_queue_draw(v->picture);
}

static void show_page(Viewer *v, int page) {
    if (page < 1)
        page = 1;
    if (page > v->pages)
        page = v->pages;
    v->page = page;
    GdkTexture *cached = v->cache[page - 1];
    fit_picture(v, cached);
    gtk_label_set_text(GTK_LABEL(v->label), g_strdup_printf("%d / %d · %.1fx", page, v->pages, v->zoom));
    save_state(v);
    start_page(v, page);
    start_page(v, page + 1);
    if (page > 1)
        start_page(v, page - 1);
}

static void on_jump(GtkEntry *entry, gpointer data) {
    Viewer *v = data;
    const char *text = gtk_editable_get_text(GTK_EDITABLE(entry));
    char *end = NULL;
    long page = g_ascii_strtoll(text, &end, 10);
    if (end && end != text && page >= 1 && page <= v->pages)
        show_page(v, (int)page);
    gtk_widget_set_visible(v->pagepanel, FALSE);
    gtk_window_set_focus(GTK_WINDOW(v->window), NULL);
}

static void open_page_popover(Viewer *v) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", v->page);
    gtk_editable_set_text(GTK_EDITABLE(v->entry), buf);
    gtk_editable_select_region(GTK_EDITABLE(v->entry), 0, -1);
    gtk_widget_set_visible(v->pagepanel, TRUE);
}

static void page_append(Viewer *v, const char *s) {
    char buf[32];
    const char *old = gtk_editable_get_text(GTK_EDITABLE(v->entry));
    if (strlen(old) >= 6)
        return;
    snprintf(buf, sizeof(buf), "%s%s", old, s);
    gtk_editable_set_text(GTK_EDITABLE(v->entry), buf);
}

static void close_page_panel(Viewer *v) {
    gtk_widget_set_visible(v->pagepanel, FALSE);
    gtk_window_set_focus(GTK_WINDOW(v->window), NULL);
    gtk_widget_grab_focus(v->picture);
}

static void on_page_button(GtkButton *button, gpointer data) {
    Viewer *v = data;
    const char *label = gtk_button_get_label(button);
    if (!g_strcmp0(label, "OK")) {
        on_jump(GTK_ENTRY(v->entry), v);
    } else if (!g_strcmp0(label, "×")) {
        close_page_panel(v);
    } else if (!g_strcmp0(label, "⌫")) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%s", gtk_editable_get_text(GTK_EDITABLE(v->entry)));
        size_t n = strlen(buf);
        if (n) buf[n - 1] = '\0';
        gtk_editable_set_text(GTK_EDITABLE(v->entry), buf);
    } else {
        page_append(v, label);
    }
}

static void scroll_by(Viewer *v, double dy) {
    GtkAdjustment *a = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(v->scroller));
    double max = gtk_adjustment_get_upper(a) - gtk_adjustment_get_page_size(a);
    gtk_adjustment_set_value(a, CLAMP(gtk_adjustment_get_value(a) + dy, gtk_adjustment_get_lower(a), max));
}

static void on_scroll_up(GtkButton *b, gpointer data) { scroll_by((Viewer *)data, -240); }
static void on_scroll_down(GtkButton *b, gpointer data) { scroll_by((Viewer *)data, 240); }

static void on_zoom_plus(GtkButton *b, gpointer data) {
    set_zoom((Viewer *)data, ((Viewer *)data)->zoom + 0.5);
}

static void on_zoom_minus(GtkButton *b, gpointer data) {
    set_zoom((Viewer *)data, ((Viewer *)data)->zoom - 0.5);
}

static void on_page_label_click(GtkGestureClick *g, int n, double x, double y, gpointer data) {
    (void)g; (void)n; (void)x; (void)y;
    open_page_popover((Viewer *)data);
}

static void on_drag_begin(GtkGestureDrag *g, double x, double y, gpointer data) {
    Viewer *v = data;
    GtkAdjustment *h = gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(v->scroller));
    GtkAdjustment *va = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(v->scroller));
    v->pan_h = gtk_adjustment_get_value(h);
    v->pan_v = gtk_adjustment_get_value(va);
}

static void on_drag_update(GtkGestureDrag *g, double ox, double oy, gpointer data) {
    Viewer *v = data;
    GtkAdjustment *h = gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(v->scroller));
    GtkAdjustment *va = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(v->scroller));
    gtk_adjustment_set_value(h, CLAMP(v->pan_h - ox, gtk_adjustment_get_lower(h), gtk_adjustment_get_upper(h) - gtk_adjustment_get_page_size(h)));
    gtk_adjustment_set_value(va, CLAMP(v->pan_v - oy, gtk_adjustment_get_lower(va), gtk_adjustment_get_upper(va) - gtk_adjustment_get_page_size(va)));
}

static void on_swipe(GtkGestureSwipe *g, double vx, double vy, gpointer data) {
    Viewer *v = data;
    if (v->zoom > 1.01)
        return;
    if (ABS(vx) < 180 || ABS(vx) < ABS(vy))
        return;
    show_page(v, v->page + (vx < 0 ? 1 : -1));
}

static void on_click(GtkGestureClick *g, int n, double x, double y, gpointer data) {
    Viewer *v = data;
    int width = gtk_widget_get_width(v->picture);
    if (x < width * 0.33)
        show_page(v, v->page - 1);
    else if (x > width * 0.67)
        show_page(v, v->page + 1);
}

static void on_zoom_begin(GtkGestureZoom *g, GdkEventSequence *seq, gpointer data) {
    Viewer *v = data;
    v->zoom_start = v->zoom;
}

static void on_zoom_changed(GtkGestureZoom *g, double scale, gpointer data) {
    Viewer *v = data;
    double z = v->zoom_start * scale;
    if (z < 1.0) z = 1.0;
    if (z > 4.0) z = 4.0;
    v->zoom = z;
    gtk_label_set_text(GTK_LABEL(v->label), g_strdup_printf("%d / %d · %.1fx", v->page, v->pages, v->zoom));
}

static void set_zoom(Viewer *v, double z) {
    if (z < 1.0) z = 1.0;
    if (z > 4.0) z = 4.0;
    if (z == v->zoom) {
        fit_picture(v, v->cache[v->page - 1]);
        save_state(v);
        return;
    }
    v->zoom = z;
    fit_picture(v, v->cache[v->page - 1]);
    gtk_label_set_text(GTK_LABEL(v->label), g_strdup_printf("%d / %d · %.1fx", v->page, v->pages, v->zoom));
    save_state(v);
}

static void on_zoom_end(GtkGestureZoom *g, GdkEventSequence *seq, gpointer data) {
    Viewer *v = data;
    if (v->zoom_start != v->zoom)
        set_zoom(v, v->zoom);
}

static gboolean on_key(GtkEventControllerKey *c, guint keyval, guint keycode, GdkModifierType state, gpointer data) {
    Viewer *v = data;
    const char *name = gdk_keyval_name(keyval);
    if (!name)
        return FALSE;
    if (!g_strcmp0(name, "Right") || !g_strcmp0(name, "Page_Down") || !g_strcmp0(name, "space")) {
        show_page(v, v->page + 1);
        return TRUE;
    }
    if (!g_strcmp0(name, "Left") || !g_strcmp0(name, "Page_Up") || !g_strcmp0(name, "BackSpace")) {
        show_page(v, v->page - 1);
        return TRUE;
    }
    if (!g_strcmp0(name, "g") || !g_strcmp0(name, "p")) {
        open_page_popover(v);
        return TRUE;
    }
    if (!g_strcmp0(name, "plus") || !g_strcmp0(name, "equal") || !g_strcmp0(name, "KP_Add")) {
        set_zoom(v, v->zoom + 0.5);
        return TRUE;
    }
    if (!g_strcmp0(name, "minus") || !g_strcmp0(name, "KP_Subtract")) {
        set_zoom(v, v->zoom - 0.5);
        return TRUE;
    }
    if (!g_strcmp0(name, "Escape")) {
        if (gtk_widget_get_visible(v->pagepanel)) {
            close_page_panel(v);
            return TRUE;
        }
        gtk_window_close(GTK_WINDOW(v->window));
        return TRUE;
    }
    return FALSE;
}

static void free_viewer(gpointer data) {
    Viewer *v = data;
    if (!v)
        return;
    if (v->queue)
        g_async_queue_push(v->queue, NULL);
    if (v->cache) {
        for (int i = 0; i < v->pages; i++)
            if (v->cache[i])
                g_object_unref(v->cache[i]);
        g_free(v->cache);
    }
    g_free(v->pending);
    if (v->current)
        g_object_unref(v->current);
    if (v->doc)
        fz_drop_document(v->ctx, v->doc);
    if (v->ctx)
        fz_drop_context(v->ctx);
    g_free(v->path);
    g_free(v);
}

static void draw_page(GtkDrawingArea *area, cairo_t *cr, int width, int height, gpointer data) {
    Viewer *v = data;
    if (!v->current)
        return;
    GtkSnapshot *snapshot = gtk_snapshot_new();
    graphene_rect_t rect = GRAPHENE_RECT_INIT(0, 0, width, height);
    gtk_snapshot_append_texture(snapshot, v->current, &rect);
    GskRenderNode *node = gtk_snapshot_free_to_node(snapshot);
    if (node) {
        gsk_render_node_draw(node, cr);
        gsk_render_node_unref(node);
    }
}

static void activate(GtkApplication *app, gpointer data) {
    Viewer *v = data;
    v->window = gtk_application_window_new(app);
    gtk_window_set_decorated(GTK_WINDOW(v->window), FALSE);
    gtk_window_set_title(GTK_WINDOW(v->window), "mupdf-touch");
    v->picture = gtk_drawing_area_new();
    gtk_widget_set_hexpand(v->picture, FALSE);
    gtk_widget_set_vexpand(v->picture, FALSE);
    gtk_widget_set_focusable(v->picture, TRUE);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(v->picture), draw_page, v, NULL);
    v->scroller = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(v->scroller), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    v->canvas = gtk_fixed_new();
    gtk_fixed_put(GTK_FIXED(v->canvas), v->picture, 0, 0);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(v->scroller), v->canvas);
    v->label = gtk_label_new("");
    gtk_widget_set_halign(v->label, GTK_ALIGN_END);
    gtk_widget_set_valign(v->label, GTK_ALIGN_START);
    gtk_widget_set_margin_top(v->label, 10);
    gtk_widget_set_margin_end(v->label, 14);
    GtkWidget *overlay = gtk_overlay_new();
    gtk_overlay_set_child(GTK_OVERLAY(overlay), v->scroller);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), v->label);
    gtk_window_set_child(GTK_WINDOW(v->window), overlay);

    GtkGesture *swipe = gtk_gesture_swipe_new();
    g_signal_connect(swipe, "swipe", G_CALLBACK(on_swipe), v);
    gtk_widget_add_controller(v->picture, GTK_EVENT_CONTROLLER(swipe));
    GtkGesture *click = gtk_gesture_click_new();
    g_signal_connect(click, "released", G_CALLBACK(on_click), v);
    gtk_widget_add_controller(v->picture, GTK_EVENT_CONTROLLER(click));
    GtkGesture *drag = gtk_gesture_drag_new();
    g_signal_connect(drag, "drag-begin", G_CALLBACK(on_drag_begin), v);
    g_signal_connect(drag, "drag-update", G_CALLBACK(on_drag_update), v);
    gtk_widget_add_controller(v->window, GTK_EVENT_CONTROLLER(drag));
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(drag), GTK_PHASE_CAPTURE);
    GtkGesture *zoom = gtk_gesture_zoom_new();
    g_signal_connect(zoom, "scale-changed", G_CALLBACK(on_zoom_changed), v);
    g_signal_connect(zoom, "begin", G_CALLBACK(on_zoom_begin), v);
    g_signal_connect(zoom, "end", G_CALLBACK(on_zoom_end), v);
    gtk_widget_add_controller(v->picture, GTK_EVENT_CONTROLLER(zoom));
    GtkEventController *keys = gtk_event_controller_key_new();
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key), v);
    gtk_widget_add_controller(v->window, keys);

    GtkCssProvider *css = gtk_css_provider_new();
    gtk_css_provider_load_from_data(css, ".c01-pdf-status{background:rgba(10,12,16,.72);color:#f4f7fa;"
                                    "padding:4px 10px;border-radius:9px;font-size:15px;}", -1);
    gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(css),
                                               GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    v->entry = gtk_entry_new();
    gtk_entry_set_input_purpose(GTK_ENTRY(v->entry), GTK_INPUT_PURPOSE_NUMBER);
    gtk_entry_set_placeholder_text(GTK_ENTRY(v->entry), "page");
    gtk_entry_set_alignment(GTK_ENTRY(v->entry), 0.5);
    gtk_widget_set_size_request(v->entry, 210, -1);
    gtk_widget_set_focusable(v->entry, FALSE);
    gtk_editable_set_editable(GTK_EDITABLE(v->entry), FALSE);
    g_signal_connect(v->entry, "activate", G_CALLBACK(on_jump), v);
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 4);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 4);
    const char *pagekeys[] = {"1","2","3","4","5","6","7","8","9","⌫","0","OK","×"};
    for (int i = 0; i < 13; i++) {
        GtkWidget *btn = gtk_button_new_with_label(pagekeys[i]);
        gtk_widget_set_size_request(btn, 58, 40);
        g_signal_connect(btn, "clicked", G_CALLBACK(on_page_button), v);
        gtk_grid_attach(GTK_GRID(grid), btn, i % 3, i / 3, 1, 1);
    }
    v->pagepanel = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_add_css_class(v->pagepanel, "c01-page-panel");
    gtk_widget_set_halign(v->pagepanel, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(v->pagepanel, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(v->pagepanel), v->entry);
    gtk_box_append(GTK_BOX(v->pagepanel), grid);
    gtk_widget_set_visible(v->pagepanel, FALSE);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), v->pagepanel);
    GtkWidget *zoomrow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_widget_set_halign(zoomrow, GTK_ALIGN_START);
    gtk_widget_set_valign(zoomrow, GTK_ALIGN_START);
    gtk_widget_set_margin_top(zoomrow, 8);
    gtk_widget_set_margin_start(zoomrow, 8);
    GtkWidget *minus = gtk_button_new_with_label("−");
    GtkWidget *plus = gtk_button_new_with_label("+");
    gtk_widget_set_size_request(minus, 46, 38);
    gtk_widget_set_size_request(plus, 46, 38);
    g_signal_connect(minus, "clicked", G_CALLBACK(on_zoom_minus), v);
    g_signal_connect(plus, "clicked", G_CALLBACK(on_zoom_plus), v);
    gtk_box_append(GTK_BOX(zoomrow), minus);
    gtk_box_append(GTK_BOX(zoomrow), plus);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), zoomrow);
    GtkWidget *scrollbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_halign(scrollbox, GTK_ALIGN_END);
    gtk_widget_set_valign(scrollbox, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_end(scrollbox, 8);
    GtkWidget *up = gtk_button_new_with_label("▲");
    GtkWidget *down = gtk_button_new_with_label("▼");
    gtk_widget_set_size_request(up, 46, 46);
    gtk_widget_set_size_request(down, 46, 46);
    g_signal_connect(up, "clicked", G_CALLBACK(on_scroll_up), v);
    g_signal_connect(down, "clicked", G_CALLBACK(on_scroll_down), v);
    gtk_box_append(GTK_BOX(scrollbox), up);
    gtk_box_append(GTK_BOX(scrollbox), down);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), scrollbox);
    GtkGesture *label_click = gtk_gesture_click_new();
    g_signal_connect(label_click, "released", G_CALLBACK(on_page_label_click), v);
    gtk_widget_add_controller(v->label, GTK_EVENT_CONTROLLER(label_click));
    gtk_widget_set_can_target(v->label, TRUE);
    gtk_widget_add_css_class(v->label, "c01-pdf-status");
    gtk_window_fullscreen(GTK_WINDOW(v->window));
    gtk_window_present(GTK_WINDOW(v->window));
    show_page(v, v->page);
}

static void open_and_run(GtkApplication *app, const char *path) {
    Viewer *v = g_new0(Viewer, 1);
    v->app = app;
    v->path = g_strdup(path);
    v->ctx = fz_new_context(NULL, NULL, FZ_STORE_UNLIMITED);
    if (!v->ctx) {
        g_printerr("MuPDF: no context\n");
        exit(1);
    }
    fz_register_document_handlers(v->ctx);
    fz_try(v->ctx)
        v->doc = fz_open_document(v->ctx, path);
    fz_catch(v->ctx) {
        g_printerr("MuPDF: cannot open %s\n", path);
        exit(1);
    }
    v->pages = fz_count_pages(v->ctx, v->doc);
    if (v->pages < 1)
        v->pages = 1;
    v->zoom = 1.0;
    v->zoom_start = 1.0;
    v->generation = 1;
    v->page = 1;
    v->cache = g_new0(GdkTexture *, v->pages);
    v->pending = g_new0(gboolean, v->pages);
    g_queue_init(&v->cache_order);
    g_mutex_init(&v->lock);
    load_state(v);
    v->queue = g_async_queue_new();
    g_thread_new("mupdf-render", worker, v);
    g_object_set_data_full(G_OBJECT(app), "viewer", v, free_viewer);
    activate(app, v);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        g_printerr("usage: mupdf-touch FILE.pdf\n");
        return 2;
    }
    GtkApplication *app = gtk_application_new("mupdf.touch", G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app, "activate", G_CALLBACK(open_and_run), (gpointer)argv[1]);
    int rc = g_application_run(G_APPLICATION(app), 1, argv);
    g_object_unref(app);
    return rc;
}
