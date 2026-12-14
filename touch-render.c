// touch-render: a fullscreen GTK4 touch viewer over the MuPDF renderer.
// MuPDF decodes/render a page into an RGBA pixmap; GTK4 gets it as a GdkTexture. One worker thread owns the MuPDF
// context, so the UI never blocks on a page; the next and previous pages are prefetched and a small texture cache
// keeps the recent ones. Swipe, tap left/right, and Left/Right/PageUp/PageDown turn pages; Escape closes.
#include <gtk/gtk.h>
#include <mupdf/fitz.h>
#include <mupdf/pdf.h>
#include <libdjvu/ddjvuapi.h>

#define CACHE_KEEP 8
#define TOUCH_RENDER_VERSION "0.1.8"


typedef struct PageImage {
    unsigned char *pixels;
    int w, h;
    cairo_surface_t *surface;
    int refs;
} PageImage;

static PageImage *page_image_ref(PageImage *im) { if (im) im->refs++; return im; }
static void page_image_unref(PageImage *im) {
    if (!im || --im->refs > 0) return;
    if (im->surface) cairo_surface_destroy(im->surface);
    g_free(im->pixels);
    g_free(im);
}

typedef struct {
    GtkApplication *app;
    gboolean long_zoom;
    GtkWidget *window, *picture, *scroller, *label, *pagepanel, *entry;
    PageImage *current;
    double content_w, content_h;
    cairo_surface_t *surface;
    int tex_w, tex_h;
    double rendered_zoom, tex_zoom;
    char *path;
    fz_context *ctx;
    fz_document *doc;
    gboolean is_djvu;
    ddjvu_context_t *dctx;
    ddjvu_document_t *ddoc;
    int pages;
    int page;
    double zoom, zoom_start;
    int rotation;
    int view_w, view_h, view_sf;
    guint resize_id;
    guint generation;
    GAsyncQueue *queue;
    gboolean *pending;
    PageImage **cache;
    GQueue cache_order;
    GMutex lock;
} Viewer;

static void save_state(Viewer *v);
static void fit_picture(Viewer *v, PageImage *image);
static void set_zoom(Viewer *v, double z);
static void update_label(Viewer *v);

typedef struct {
    Viewer *v;
    int page;
    guint generation;
    double zoom;
} Job;

static void show_page(Viewer *v, int page);

static char *state_path(Viewer *v) {
    char *sum = g_compute_checksum_for_string(G_CHECKSUM_SHA1, v->path, -1);
    char *dir = g_build_filename(g_get_user_state_dir(), "touch-render", NULL);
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
        int rot = g_key_file_get_integer(kf, "view", "rotation", NULL);
        if (rot >= 0 && rot < 4)
            v->rotation = rot;
    }
    g_key_file_free(kf);
    g_free(path);
}

static void save_state(Viewer *v) {
    char *path = state_path(v);
    GKeyFile *kf = g_key_file_new();
    g_key_file_set_integer(kf, "view", "page", v->page);
    g_key_file_set_double(kf, "view", "zoom", v->zoom);
    g_key_file_set_integer(kf, "view", "rotation", v->rotation);
    g_key_file_save_to_file(kf, path, NULL);
    g_key_file_free(kf);
    g_free(path);
}

static PageImage *render_page(Viewer *v, int page, double zoom) {
    fz_page *p = fz_load_page(v->ctx, v->doc, page - 1);
    if (!p)
        return NULL;
    fz_rect b = fz_bound_page(v->ctx, p);
    int widget_width = v->view_w;
    if (widget_width < 200)
        widget_width = 360;
    int scale_factor = v->view_sf > 0 ? v->view_sf : 1;
    float target = (float)widget_width * scale_factor * zoom;
    float source = b.x1 - b.x0;
    float source_h = b.y1 - b.y0;
    int widget_height = v->view_h;
    if (widget_height < 300)
        widget_height = 640;
    float height_target = (float)widget_height * scale_factor * zoom;
    if (source > 0 && source_h > 0 && target * (source_h / source) < height_target)
        target = height_target * source / source_h;
    float scale = source > 0 ? target / source : 1.0f;
    fz_matrix ctm = fz_scale(scale, scale);
    fz_pixmap *pix = fz_new_pixmap_from_page(v->ctx, p, ctm, fz_device_rgb(v->ctx), 1);
    PageImage *im = NULL;
    if (pix && fz_pixmap_components(v->ctx, pix) == 4) {
        int w = fz_pixmap_width(v->ctx, pix);
        int h = fz_pixmap_height(v->ctx, pix);
        int stride = fz_pixmap_stride(v->ctx, pix);
        im = g_new0(PageImage, 1);
        im->pixels = g_malloc((gsize)stride * h);
        const unsigned char *src = fz_pixmap_samples(v->ctx, pix);
        for (gsize i = 0; i < (gsize)stride * h; i += 4) {
            im->pixels[i]     = src[i + 2];
            im->pixels[i + 1] = src[i + 1];
            im->pixels[i + 2] = src[i + 0];
            im->pixels[i + 3] = src[i + 3];
        }
        im->w = w; im->h = h; im->refs = 1;
        im->surface = cairo_image_surface_create_for_data(im->pixels, CAIRO_FORMAT_ARGB32, w, h, stride);
    }
    if (pix)
        fz_drop_pixmap(v->ctx, pix);
    fz_drop_page(v->ctx, p);
    return im;
}

static gboolean path_is_djvu(const char *path) {
    const char *dot = strrchr(path, '.');
    if (!dot) return FALSE;
    return !g_ascii_strcasecmp(dot, ".djvu") || !g_ascii_strcasecmp(dot, ".djv");
}

static void djvu_wait_doc(Viewer *v) {
    while (!ddjvu_document_decoding_done(v->ddoc)) {
        ddjvu_message_t *m = ddjvu_message_wait(v->dctx);
        if (m && m->m_any.tag == DDJVU_ERROR)
            break;
        ddjvu_message_pop(v->dctx);
    }
    ddjvu_message_t *m;
    while ((m = ddjvu_message_peek(v->dctx)))
        ddjvu_message_pop(v->dctx);
}

static PageImage *render_page_djvu(Viewer *v, int page, double zoom) {
    ddjvu_page_t *dp = ddjvu_page_create_by_pageno(v->ddoc, page - 1);
    if (!dp)
        return NULL;
    while (!ddjvu_page_decoding_done(dp)) {
        ddjvu_message_t *m = ddjvu_message_wait(v->dctx);
        if (m && m->m_any.tag == DDJVU_ERROR)
            break;
        ddjvu_message_pop(v->dctx);
    }
    ddjvu_message_t *m;
    while ((m = ddjvu_message_peek(v->dctx)))
        ddjvu_message_pop(v->dctx);
    int pw = ddjvu_page_get_width(dp);
    int ph = ddjvu_page_get_height(dp);
    if (pw <= 0 || ph <= 0) {
        ddjvu_pageinfo_t info;
        if (ddjvu_document_get_pageinfo(v->ddoc, page - 1, &info) == DDJVU_JOB_OK) {
            pw = info.width; ph = info.height;
        }
    }
    PageImage *im = NULL;
    if (pw > 0 && ph > 0) {
        int widget_width = v->view_w;
        if (widget_width < 200) widget_width = 360;
        int sf = v->view_sf > 0 ? v->view_sf : 1;
        int w = (int)(widget_width * sf * zoom);
        int h = (int)((double)ph * w / pw + 0.5);
        int wh = v->view_h;
        if (wh < 300)
            wh = 640;
        int need_h = (int)(wh * sf * zoom);
        if (h < need_h) {
            h = need_h;
            w = (int)((double)ph > 0 ? (double)h * pw / ph + 0.5 : w);
        }
        if (w < 1) w = 1;
        if (h < 1) h = 1;
        ddjvu_format_t *fmt = ddjvu_format_create(DDJVU_FORMAT_RGB24, 0, NULL);
        ddjvu_format_set_row_order(fmt, 1);
        unsigned char *rgb = g_malloc((gsize)w * h * 3);
        ddjvu_rect_t pg = {0, 0, (unsigned)w, (unsigned)h};
        ddjvu_rect_t rd = {0, 0, (unsigned)w, (unsigned)h};
        int ok = ddjvu_page_render(dp, DDJVU_RENDER_COLOR, &pg, &rd, fmt, (unsigned long)w * 3, (char *)rgb);
        if (ok) {
            im = g_new0(PageImage, 1);
            im->pixels = g_malloc((gsize)w * h * 4);
            for (gsize i = 0, j = 0; i < (gsize)w * h; i++, j += 3) {
                unsigned char *d = im->pixels + i * 4;
                d[0] = rgb[j + 2];
                d[1] = rgb[j + 1];
                d[2] = rgb[j + 0];
                d[3] = 255;
            }
            im->w = w; im->h = h; im->refs = 1;
            im->surface = cairo_image_surface_create_for_data(im->pixels, CAIRO_FORMAT_ARGB32, w, h, w * 4);
        }
        g_free(rgb);
        ddjvu_format_release(fmt);
    }
    ddjvu_page_release(dp);
    return im;
}

// A job that carries its image; kept separate so the idle callback does not confuse an int and a pointer.
typedef struct {
    Viewer *v;
    int page;
    guint generation;
    double zoom;
    PageImage *image;
} Done;

static void clear_cache(Viewer *v) {
    for (int i = 0; i < v->pages; i++) {
        if (v->cache[i]) {
            page_image_unref(v->cache[i]);
            v->cache[i] = NULL;
        }
    }
    g_queue_clear(&v->cache_order);
}

static gboolean page_ready(gpointer data) {
    Done *d = data;
    Viewer *v = d->v;
    if (d->generation != v->generation) {
        if (d->image)
            page_image_unref(d->image);
        g_free(d);
        return G_SOURCE_REMOVE;
    }
    int idx = d->page - 1;
    if (idx >= 0 && idx < v->pages) {
        g_mutex_lock(&v->lock);
        v->pending[idx] = FALSE;
        g_mutex_unlock(&v->lock);
        if (d->image) {
            if (v->cache[idx])
                page_image_unref(v->cache[idx]);
            v->cache[idx] = d->image;
            d->image = NULL;
            g_queue_push_tail(&v->cache_order, GINT_TO_POINTER(d->page));
            while (g_queue_get_length(&v->cache_order) > CACHE_KEEP) {
                int old = GPOINTER_TO_INT(g_queue_pop_head(&v->cache_order));
                if (old != d->page && old >= 1 && old <= v->pages && v->cache[old - 1]) {
                    page_image_unref(v->cache[old - 1]);
                    v->cache[old - 1] = NULL;
                }
            }
            if (d->page == v->page) {
                v->tex_zoom = d->zoom;
                fit_picture(v, v->cache[idx]);
            }
        }
    } else if (d->image) {
        page_image_unref(d->image);
    }
    if (d->page == v->page)
        update_label(v);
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
        d->zoom = job->zoom;
        d->image = v->is_djvu ? render_page_djvu(v, job->page, job->zoom) : render_page(v, job->page, job->zoom);
        g_free(job);
        g_idle_add(page_ready, d);
    }
    return NULL;
}

static void start_page(Viewer *v, int page) {
    if (page < 1 || page > v->pages)
        return;
    int w = gtk_widget_get_width(v->window);
    int h = gtk_widget_get_height(v->window);
    int sf = gtk_widget_get_scale_factor(v->picture);
    if (w > 0) v->view_w = w;
    if (h > 0) v->view_h = h;
    if (sf > 0) v->view_sf = sf;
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
    job->zoom = v->zoom;
    g_async_queue_push(v->queue, job);
}

static void fit_picture(Viewer *v, PageImage *image) {
    if (!image) {
        if (v->current) {
            page_image_unref(v->current);
            v->current = NULL;
        }
        v->surface = NULL;
        v->content_w = v->content_h = 0;
        gtk_widget_queue_draw(v->picture);
        return;
    }
    if (v->current != image) {
        PageImage *old = v->current;
        v->current = page_image_ref(image);
        v->surface = image->surface;
        v->tex_w = image->w;
        v->tex_h = image->h;
        if (old)
            page_image_unref(old);
    }
    int sf = gtk_widget_get_scale_factor(v->picture);
    if (sf <= 0) sf = 1;
    double ratio = v->zoom / (v->tex_zoom > 0 ? v->tex_zoom : 1);
    int sw = (v->rotation & 1) ? v->tex_h : v->tex_w;
    int sh = (v->rotation & 1) ? v->tex_w : v->tex_h;
    v->content_w = sw / (double)sf * ratio;
    v->content_h = sh / (double)sf * ratio;
    v->rendered_zoom = v->zoom;
    gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(v->picture), (int)v->content_w);
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(v->picture), (int)v->content_h);
    gtk_widget_set_size_request(v->picture, (int)v->content_w, (int)v->content_h);
    gtk_widget_queue_draw(v->picture);
}

static void show_page(Viewer *v, int page) {
    if (page < 1)
        page = 1;
    if (page > v->pages)
        page = v->pages;
    v->page = page;
    PageImage *cached = v->cache[page - 1];
    fit_picture(v, cached);
    update_label(v);
    save_state(v);
    if (!cached)
        start_page(v, page);
    if (page < v->pages && !v->cache[page])
        start_page(v, page + 1);
    if (page > 1 && !v->cache[page - 2])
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




static void on_page_label_click(GtkGestureClick *g, int n, double x, double y, gpointer data) {
    (void)g; (void)n; (void)x; (void)y;
    open_page_popover((Viewer *)data);
}


static void on_swipe(GtkGestureSwipe *g, double vx, double vy, gpointer data) {
    Viewer *v = data;
    if (v->zoom > 1.01)
        return;
    if (ABS(vx) < 180 || ABS(vx) < ABS(vy))
        return;
    show_page(v, v->page + (vx < 0 ? 1 : -1));
}

static gboolean on_long_press(GtkGestureLongPress *g, double x, double y, gpointer data) {
    Viewer *v = data;
    v->long_zoom = TRUE;
    set_zoom(v, v->zoom > 1.01 ? 1.0 : 2.0);
    return TRUE;
}

static void on_rerender(GtkButton *b, gpointer data) {
    Viewer *v = data;
    v->generation++;
    g_mutex_lock(&v->lock);
    for (int i = 0; i < v->pages; i++)
        v->pending[i] = FALSE;
    g_mutex_unlock(&v->lock);
    clear_cache(v);
    v->tex_zoom = 1.0;
    show_page(v, v->page);
}

static void on_prev_page(GtkButton *b, gpointer data) { Viewer *v = data; show_page(v, v->page - 1); }
static void on_next_page(GtkButton *b, gpointer data) { Viewer *v = data; show_page(v, v->page + 1); }
static void on_zoom_in(GtkButton *b, gpointer data) { Viewer *v = data; set_zoom(v, v->zoom * 1.25); }
static void on_zoom_out(GtkButton *b, gpointer data) { Viewer *v = data; set_zoom(v, v->zoom / 1.25); }

static void on_click(GtkGestureClick *g, int n, double x, double y, gpointer data) {
    Viewer *v = data;
    (void)g; (void)x; (void)y;
    if (v->long_zoom) {
        v->long_zoom = FALSE;
        return;
    }
    if (n >= 2)
        set_zoom(v, v->zoom > 1.01 ? 1.0 : 2.0);
}

static void on_zoom_begin(GtkGestureZoom *g, GdkEventSequence *seq, gpointer data) {
    Viewer *v = data;
    v->zoom_start = v->zoom;
}

static void update_label(Viewer *v) {
    gtk_label_set_text(GTK_LABEL(v->label), g_strdup_printf("%d / %d · %.1fx",
                                                              v->page, v->pages, v->zoom));
}

static void rotate_view(Viewer *v, int delta) {
    v->rotation = (v->rotation + delta + 4) % 4;
    int sf = gtk_widget_get_scale_factor(v->picture);
    if (sf <= 0) sf = 1;
    double ratio = v->zoom / (v->tex_zoom > 0 ? v->tex_zoom : 1);
    int sw = (v->rotation & 1) ? v->tex_h : v->tex_w;
    int sh = (v->rotation & 1) ? v->tex_w : v->tex_h;
    v->content_w = sw / (double)sf * ratio;
    v->content_h = sh / (double)sf * ratio;
    gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(v->picture), (int)v->content_w);
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(v->picture), (int)v->content_h);
    gtk_widget_set_size_request(v->picture, (int)v->content_w, (int)v->content_h);
    save_state(v);
    gtk_widget_queue_draw(v->picture);
}

static void apply_zoom(Viewer *v, double z, gboolean save) {
    double nz = CLAMP(z, 1.0, 4.0);
    if (nz != v->zoom)
        clear_cache(v);
    v->zoom = nz;
    int sf = gtk_widget_get_scale_factor(v->picture);
    if (sf <= 0) sf = 1;
    double ratio = v->zoom / (v->tex_zoom > 0 ? v->tex_zoom : 1);
    int sw = (v->rotation & 1) ? v->tex_h : v->tex_w;
    int sh = (v->rotation & 1) ? v->tex_w : v->tex_h;
    v->content_w = sw / (double)sf * ratio;
    v->content_h = sh / (double)sf * ratio;
    gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(v->picture), (int)v->content_w);
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(v->picture), (int)v->content_h);
    gtk_widget_set_size_request(v->picture, (int)v->content_w, (int)v->content_h);
    update_label(v);
    if (save)
        save_state(v);
    gtk_widget_queue_draw(v->picture);
}

static void on_zoom_changed(GtkGestureZoom *g, double scale, gpointer data) {
    Viewer *v = data;
    apply_zoom(v, v->zoom_start * scale, FALSE);
}

static void set_zoom(Viewer *v, double z) {
    apply_zoom(v, z, TRUE);
}

static void on_zoom_end(GtkGestureZoom *g, GdkEventSequence *seq, gpointer data) {
    Viewer *v = data;
    if (v->zoom_start != v->zoom)
        apply_zoom(v, v->zoom, TRUE);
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
    if (!g_strcmp0(name, "bracketleft")) { rotate_view(v, -1); return TRUE; }
    if (!g_strcmp0(name, "bracketright")) { rotate_view(v, 1); return TRUE; }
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
                page_image_unref(v->cache[i]);
        g_free(v->cache);
    }
    g_free(v->pending);
    if (v->current)
        page_image_unref(v->current);
    if (v->ddoc)
        ddjvu_document_release(v->ddoc);
    if (v->dctx)
        ddjvu_context_release(v->dctx);
    if (v->doc)
        fz_drop_document(v->ctx, v->doc);
    if (v->ctx)
        fz_drop_context(v->ctx);
    g_free(v->path);
    g_free(v);
}

static void draw_page(GtkDrawingArea *area, cairo_t *cr, int width, int height, gpointer data) {
    Viewer *v = data;
    cairo_set_source_rgb(cr, 0.96, 0.94, 0.86);
    cairo_paint(cr);
    if (!v->surface)
        return;
    cairo_save(cr);
    if (v->rotation == 1) {
        cairo_translate(cr, v->content_w, 0);
        cairo_rotate(cr, G_PI / 2);
    } else if (v->rotation == 2) {
        cairo_translate(cr, v->content_w, v->content_h);
        cairo_rotate(cr, G_PI);
    } else if (v->rotation == 3) {
        cairo_translate(cr, 0, v->content_h);
        cairo_rotate(cr, -G_PI / 2);
    }
    double sw = (v->rotation & 1) ? v->tex_h : v->tex_w;
    double sh = (v->rotation & 1) ? v->tex_w : v->tex_h;
    cairo_scale(cr, v->content_w / sw, v->content_h / sh);
    cairo_set_source_surface(cr, v->surface, 0, 0);
    cairo_paint(cr);
    cairo_restore(cr);
}

static gboolean resize_timeout(gpointer data) {
    Viewer *v = data;
    v->resize_id = 0;
    int w = gtk_widget_get_width(v->window);
    int h = gtk_widget_get_height(v->window);
    int sf = gtk_widget_get_scale_factor(v->picture);
    if (w < 10 || h < 10)
        return G_SOURCE_REMOVE;
    if (w == v->view_w && h == v->view_h && sf == v->view_sf)
        return G_SOURCE_REMOVE;
    v->view_w = w;
    v->view_h = h;
    if (sf > 0) v->view_sf = sf;
    v->generation++;
    g_mutex_lock(&v->lock);
    for (int i = 0; i < v->pages; i++)
        v->pending[i] = FALSE;
    g_mutex_unlock(&v->lock);
    clear_cache(v);
    start_page(v, v->page);
    if (v->page < v->pages) start_page(v, v->page + 1);
    if (v->page > 1) start_page(v, v->page - 1);
    return G_SOURCE_REMOVE;
}

static void on_view_resize(GObject *obj, GParamSpec *pspec, gpointer data) {
    Viewer *v = data;
    (void)obj; (void)pspec;
    if (v->resize_id)
        g_source_remove(v->resize_id);
    v->resize_id = g_timeout_add(120, resize_timeout, v);
}

static void activate(GtkApplication *app, gpointer data) {
    Viewer *v = data;
    v->window = gtk_application_window_new(app);
    gtk_window_set_decorated(GTK_WINDOW(v->window), FALSE);
    gtk_window_set_title(GTK_WINDOW(v->window), "touch-render");
    v->picture = gtk_drawing_area_new();
    gtk_widget_set_hexpand(v->picture, FALSE);
    gtk_widget_set_vexpand(v->picture, FALSE);
    gtk_widget_set_focusable(v->picture, TRUE);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(v->picture), draw_page, v, NULL);
    v->scroller = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(v->scroller), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(v->scroller), v->picture);
    v->label = gtk_label_new("");
    gtk_widget_set_halign(v->label, GTK_ALIGN_END);
    gtk_widget_set_valign(v->label, GTK_ALIGN_START);
    gtk_widget_set_margin_top(v->label, 10);
    gtk_widget_set_margin_end(v->label, 14);
    GtkAdjustment *hadj = gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(v->scroller));
    GtkAdjustment *vadj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(v->scroller));
    g_signal_connect(hadj, "notify::page-size", G_CALLBACK(on_view_resize), v);
    g_signal_connect(vadj, "notify::page-size", G_CALLBACK(on_view_resize), v);
    GtkWidget *overlay = gtk_overlay_new();
    gtk_overlay_set_child(GTK_OVERLAY(overlay), v->scroller);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), v->label);
    gtk_window_set_child(GTK_WINDOW(v->window), overlay);

    /* touch gestures disabled: zoom/page only by buttons */
    GtkEventController *keys = gtk_event_controller_key_new();
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key), v);
    gtk_widget_add_controller(v->window, keys);

    GtkCssProvider *css = gtk_css_provider_new();
    gtk_css_provider_load_from_data(css, ".c01-pdf-status{background:rgba(10,12,16,.72);color:#f4f7fa;"
                                    "padding:4px 10px;border-radius:9px;font-size:15px;}"
                                    ".c01-controls button{padding:0;font-size:16px;}"
                                    ".c01-controls{background:rgba(10,12,16,.72);padding:3px;border-radius:10px;}", -1);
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
    GtkWidget *controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_widget_set_halign(controls, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(controls, GTK_ALIGN_END);
    gtk_widget_set_margin_bottom(controls, 8);
    gtk_widget_add_css_class(controls, "c01-controls");
    const char *clabels[] = {"◀", "▶", "−", "+", "⟳"};
    GCallback cfns[] = {G_CALLBACK(on_prev_page), G_CALLBACK(on_next_page),
                        G_CALLBACK(on_zoom_out), G_CALLBACK(on_zoom_in), G_CALLBACK(on_rerender)};
    for (int i = 0; i < 5; i++) {
        GtkWidget *b = gtk_button_new_with_label(clabels[i]);
        gtk_widget_set_size_request(b, 40, 32);
        g_signal_connect(b, "clicked", cfns[i], v);
        gtk_box_append(GTK_BOX(controls), b);
    }
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), controls);
    GtkGesture *label_click = gtk_gesture_click_new();
    g_signal_connect(label_click, "released", G_CALLBACK(on_page_label_click), v);
    gtk_widget_add_controller(v->label, GTK_EVENT_CONTROLLER(label_click));
    gtk_widget_set_can_target(v->label, TRUE);
    gtk_widget_add_css_class(v->label, "c01-pdf-status");
    gtk_window_set_default_size(GTK_WINDOW(v->window), 360, 640);
    gtk_window_present(GTK_WINDOW(v->window));
    show_page(v, v->page);
}

static void open_and_run(GtkApplication *app, const char *path) {
    Viewer *v = g_new0(Viewer, 1);
    v->app = app;
    v->path = g_strdup(path);
    v->is_djvu = path_is_djvu(path);
    if (v->is_djvu) {
        v->dctx = ddjvu_context_create("touch-render");
        v->ddoc = v->dctx ? ddjvu_document_create_by_filename_utf8(v->dctx, path, 1) : NULL;
        if (!v->ddoc) {
            g_printerr("DjVu: cannot open %s\n", path);
            exit(1);
        }
        djvu_wait_doc(v);
        v->pages = ddjvu_document_get_pagenum(v->ddoc);
    } else {
        v->ctx = fz_new_context(NULL, NULL, 16u << 20);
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
    }
    if (v->pages < 1)
        v->pages = 1;
    v->zoom = 1.0;
    v->zoom_start = 1.0;
    v->generation = 1;
    v->page = 1;
    v->rendered_zoom = 1.0;
    v->cache = g_new0(PageImage *, v->pages);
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
    if (argc > 1 && !g_strcmp0(argv[1], "--version")) {
        g_print("touch-render %s\n", TOUCH_RENDER_VERSION);
        return 0;
    }
    if (argc < 2) {
        g_printerr("usage: touch-render FILE.pdf\n");
        return 2;
    }
    GtkApplication *app = gtk_application_new("touch.render", G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app, "activate", G_CALLBACK(open_and_run), (gpointer)argv[1]);
    int rc = g_application_run(G_APPLICATION(app), 1, argv);
    g_object_unref(app);
    return rc;
}
