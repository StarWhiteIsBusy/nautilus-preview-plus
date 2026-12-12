/*
 * libnautilus-quickview.so — In-window QuickView extension for GNOME Files (Nautilus 43+/51)
 *
 * Renders file previews (Images, Markdown, PDF, Office, Code/Text) as an AdwDialog
 * overlay directly INSIDE the active Nautilus window — no separate window spawned.
 *
 * Triggered by:
 *   1. Pressing Space in Nautilus (registers org.gnome.NautilusPreviewer2 in-process)
 *   2. Right-clicking any file -> "快速预览 (QuickView)" (NautilusMenuProvider)
 */

#define _GNU_SOURCE
#include <adwaita.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gtk/gtk.h>
#include <md4c.h>
#include <nautilus-extension.h>
#include <poppler.h>
#include "qv-media.h"
#include "qv-mpris.h"
#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define QV_DBUS_NAME "org.gnome.NautilusPreviewer"
#define QV_DBUS_PATH "/org/gnome/NautilusPreviewer"
#define QV_MAX_TEXT_BYTES (512 * 1024)
#define QV_MAX_PDF_PAGES 100

static const char *QV_INTROSPECTION_XML =
    "<node>"
    "  <interface name='org.gnome.NautilusPreviewer2'>"
    "    <method name='ShowFile'>"
    "      <arg type='s' name='uri' direction='in'/>"
    "      <arg type='s' name='parent_handle' direction='in'/>"
    "      <arg type='b' name='close_if_already_shown' direction='in'/>"
    "      <arg type='s' name='activation_token' direction='in'/>"
    "    </method>"
    "    <method name='Close'/>"
    "    <signal name='SelectionEvent'>"
    "      <arg type='u' name='direction'/>"
    "    </signal>"
    "  </interface>"
    "  <interface name='org.gnome.NautilusPreviewer'>"
    "    <method name='ShowFile'>"
    "      <arg type='s' name='uri' direction='in'/>"
    "      <arg type='i' name='xid' direction='in'/>"
    "      <arg type='b' name='close_if_already_shown' direction='in'/>"
    "    </method>"
    "    <method name='Close'/>"
    "  </interface>"
    "</node>";

typedef enum {
    QV_KIND_UNKNOWN = 0,
    QV_KIND_IMAGE,
    QV_KIND_PDF,
    QV_KIND_MARKDOWN,
    QV_KIND_OFFICE,
    QV_KIND_TEXT,
    QV_KIND_VIDEO,
    QV_KIND_AUDIO
} QvKind;

typedef struct {
    AdwDialog *dialog;
    AdwWindowTitle *title_widget;
    GtkWidget *prev_btn;
    GtkWidget *next_btn;
    GtkWidget *info_btn;
    GtkWidget *info_popover;
    GtkWidget *extra_box;
    AdwBin *content_bin;
    AdwToastOverlay *toast_overlay;

    char *current_path;
    char *current_mime;
    goffset current_size;
    gint64 current_mtime;
    int current_lines;
    GPtrArray *siblings;   /* char* sorted file paths */
    int sibling_index;
    QvKind kind;

    /* Image state */
    GdkTexture *img_texture;
    cairo_surface_t *img_surface;
    GtkWidget *img_area;
    int img_w;
    int img_h;
    double img_zoom;
    gboolean img_fit;
    double img_pan_x;
    double img_pan_y;
    double pan_drag_start_x;
    double pan_drag_start_y;

    /* PDF state */
    PopplerDocument *pdf_doc;
    GPtrArray *pdf_areas;  /* GtkWidget* */
    double pdf_zoom;
    double pdf_fit_zoom;

    /* Markdown state */
    GtkWidget *md_stack;
    GtkWidget *md_toggle_btn;
    char *copy_text;

    /* Media (Audio/Video) state */
    QvMediaPlayer *media_player;
    QvMpris *mpris;
    GtkWidget *vid_area;
    cairo_surface_t *vid_surface;
    GMutex vid_lock;
    int vid_w;
    int vid_h;
    double vid_zoom;
    gboolean vid_fit;
    double vid_pan_x;
    double vid_pan_y;
    double media_cur_sec;
    double media_dur_sec;
    GtkWidget *media_play_btn;
    GtkWidget *media_bottom_play_btn;
    GtkWidget *media_mute_btn;
    GtkWidget *media_loop_btn;
    GtkWidget *media_scale;
    GtkWidget *media_cur_lbl;
    GtkWidget *media_dur_lbl;
    gboolean media_seeking;
    /* Scroll & pointer state for smooth cursor-anchored Ctrl+Scroll zoom */
    GtkWidget *active_scroll;
    double pointer_x;
    double pointer_y;
    gboolean has_pointer;
    guint zoom_tick_id;
    double zoom_target;
    gboolean zoom_anim_anchored;
    double zoom_anchor_u;
    double zoom_anchor_v;
    double zoom_anchor_px;
    double zoom_anchor_py;
    gint64 last_scroll_nav_us;
} QvSession;

static QvSession *g_session = NULL;
static guint g_bus_owner_id = 0;
static guint g_dbus_reg_ids[2] = {0, 0};
static GDBusConnection *g_dbus_conn = NULL;

/* Forward declarations */
static void qv_session_load_path (QvSession *s, const char *path);
static void qv_open_preview_for_path (const char *path, gboolean close_if_same);
static void qv_video_update_view (QvSession *s);
static void qv_clamp_pan (double *px, double *py, double vw, double vh, double cw, double ch);
static void qv_navigate (QvSession *s, int delta);
static GtkWindow *qv_find_active_nautilus_window (void);
static gboolean qv_is_disabled (void);

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

static char *
qv_format_size (goffset bytes)
{
    static const char *units[] = {"B", "KB", "MB", "GB", "TB"};
    double val = (double) bytes;
    int u = 0;
    while (val >= 1024.0 && u < 4) {
        val /= 1024.0;
        u++;
    }
    if (u == 0)
        return g_strdup_printf ("%" G_GOFFSET_FORMAT " B", bytes);
    return g_strdup_printf ("%.1f %s", val, units[u]);
}

static char *
qv_get_ext_lower (const char *path)
{
    const char *base = strrchr (path, '/');
    base = base ? base + 1 : path;
    const char *dot = strrchr (base, '.');
    if (!dot || dot == base)
        return g_strdup ("");
    return g_ascii_strdown (dot, -1);
}

static gboolean
qv_str_in_list (const char *val, const char *const *list)
{
    for (int i = 0; list[i] != NULL; i++) {
        if (strcmp (val, list[i]) == 0)
            return TRUE;
    }
    return FALSE;
}

static QvKind
qv_detect_kind (const char *path, const char *mime)
{
    static const char *const img_exts[] = {
        ".png", ".jpg", ".jpeg", ".webp", ".gif", ".svg", ".bmp",
        ".ico", ".tif", ".tiff", ".avif", ".heif", ".heic", ".jxl", NULL
    };
    static const char *const md_exts[] = {
        ".md", ".markdown", ".mdown", ".mkd", ".mdx", NULL
    };
    static const char *const office_exts[] = {
        ".docx", ".xlsx", ".pptx", ".odt", ".csv", ".tsv", NULL
    };
    static const char *const text_exts[] = {
        ".txt", ".log", ".json", ".yaml", ".yml", ".toml", ".ini", ".cfg",
        ".conf", ".kdl", ".py", ".rs", ".go", ".js", ".ts", ".tsx", ".jsx",
        ".c", ".h", ".cpp", ".hpp", ".java", ".kt", ".sh", ".bash", ".zsh",
        ".fish", ".html", ".css", ".xml", ".sql", ".env", ".service",
        ".desktop", ".cmake", ".mk", NULL
    };
    static const char *const video_exts[] = {
        ".mp4", ".mkv", ".webm", ".avi", ".mov", ".m4v", ".flv",
        ".wmv", ".ts", ".ogv", ".3gp", ".mpg", ".mpeg", NULL
    };
    static const char *const audio_exts[] = {
        ".mp3", ".flac", ".wav", ".ogg", ".opus", ".m4a", ".aac",
        ".wma", ".aiff", ".alac", ".oga", NULL
    };

    char *ext = qv_get_ext_lower (path);
    QvKind kind = QV_KIND_UNKNOWN;

    if (qv_str_in_list (ext, img_exts) || (mime && g_str_has_prefix (mime, "image/"))) {
        kind = QV_KIND_IMAGE;
    } else if (qv_str_in_list (ext, video_exts) || (mime && g_str_has_prefix (mime, "video/"))) {
        kind = QV_KIND_VIDEO;
    } else if (qv_str_in_list (ext, audio_exts) || (mime && g_str_has_prefix (mime, "audio/"))) {
        kind = QV_KIND_AUDIO;
    } else if (strcmp (ext, ".pdf") == 0 || (mime && strcmp (mime, "application/pdf") == 0)) {
        kind = QV_KIND_PDF;
    } else if (qv_str_in_list (ext, md_exts) ||
               (mime && (strcmp (mime, "text/markdown") == 0 || strcmp (mime, "text/x-markdown") == 0))) {
        kind = QV_KIND_MARKDOWN;
    } else if (qv_str_in_list (ext, office_exts)) {
        kind = QV_KIND_OFFICE;
    } else if (qv_str_in_list (ext, text_exts) ||
               (mime && (g_str_has_prefix (mime, "text/") ||
                         strcmp (mime, "application/json") == 0 ||
                         strcmp (mime, "application/xml") == 0 ||
                         strcmp (mime, "application/javascript") == 0 ||
                         strcmp (mime, "application/x-shellscript") == 0))) {
        kind = QV_KIND_TEXT;
    }

    g_free (ext);
    return kind;
}

static void
qv_show_toast (QvSession *s, const char *msg)
{
    if (s && s->toast_overlay)
        adw_toast_overlay_add_toast (s->toast_overlay, adw_toast_new (msg));
}

static void
qv_clear_extra_controls (QvSession *s)
{
    if (!s || !s->extra_box)
        return;
    GtkWidget *child = gtk_widget_get_first_child (s->extra_box);
    while (child) {
        GtkWidget *next = gtk_widget_get_next_sibling (child);
        gtk_box_remove (GTK_BOX (s->extra_box), child);
        child = next;
    }
}

static void
qv_session_clear_renderer_state (QvSession *s)
{
    g_clear_object (&s->img_texture);
    g_clear_pointer (&s->img_surface, cairo_surface_destroy);
    s->img_area = NULL;
    s->img_w = 0;
    s->img_h = 0;
    s->img_zoom = 1.0;
    s->img_fit = TRUE;
    s->img_pan_x = 0.0;
    s->img_pan_y = 0.0;

    g_clear_object (&s->pdf_doc);
    if (s->pdf_areas) {
        g_ptr_array_free (s->pdf_areas, TRUE);
        s->pdf_areas = NULL;
    }
    s->pdf_zoom = 1.15;

    s->md_stack = NULL;
    s->md_toggle_btn = NULL;
    s->current_lines = 0;
    g_clear_pointer (&s->copy_text, g_free);

    if (s->mpris) {
        qv_mpris_free (s->mpris);
        s->mpris = NULL;
    }
    if (s->media_player) {
        qv_media_player_free (s->media_player);
        s->media_player = NULL;
    }
    s->vid_area = NULL;
    g_clear_pointer (&s->vid_surface, cairo_surface_destroy);
    s->vid_w = 0;
    s->vid_h = 0;
    s->vid_zoom = 1.0;
    s->vid_fit = TRUE;
    s->vid_pan_x = 0.0;
    s->vid_pan_y = 0.0;
    s->media_cur_sec = 0.0;
    s->media_dur_sec = 0.0;
    s->media_play_btn = NULL;
    s->media_bottom_play_btn = NULL;
    s->media_mute_btn = NULL;
    s->media_loop_btn = NULL;
    s->media_scale = NULL;
    s->media_cur_lbl = NULL;
    s->media_dur_lbl = NULL;
    s->media_seeking = FALSE;

    if (s->zoom_tick_id > 0 && s->content_bin) {
        gtk_widget_remove_tick_callback (GTK_WIDGET (s->content_bin), s->zoom_tick_id);
        s->zoom_tick_id = 0;
    }
    s->zoom_anim_anchored = FALSE;
    s->active_scroll = NULL;
    s->kind = QV_KIND_UNKNOWN;
}

static void
qv_show_status (QvSession *s, const char *icon, const char *title, const char *desc)
{
    GtkWidget *page = adw_status_page_new ();
    adw_status_page_set_icon_name (ADW_STATUS_PAGE (page), icon);
    adw_status_page_set_title (ADW_STATUS_PAGE (page), title);
    adw_status_page_set_description (ADW_STATUS_PAGE (page), desc);
    adw_bin_set_child (s->content_bin, page);
}

/* ------------------------------------------------------------------------- */
/* Image Renderer                                                            */
/* ------------------------------------------------------------------------- */

typedef struct {
    GtkScrolledWindow *scroll;
    double start_h;
    double start_v;
} QvPanState;

static void
qv_pan_drag_begin (GtkGestureDrag *gesture, double start_x, double start_y, gpointer user_data)
{
    (void) gesture;
    (void) start_x;
    (void) start_y;
    QvPanState *ps = (QvPanState *) user_data;
    if (!ps || !ps->scroll)
        return;
    GtkAdjustment *ha = gtk_scrolled_window_get_hadjustment (ps->scroll);
    GtkAdjustment *va = gtk_scrolled_window_get_vadjustment (ps->scroll);
    ps->start_h = ha ? gtk_adjustment_get_value (ha) : 0.0;
    ps->start_v = va ? gtk_adjustment_get_value (va) : 0.0;
}

static void
qv_pan_drag_update (GtkGestureDrag *gesture, double offset_x, double offset_y, gpointer user_data)
{
    (void) gesture;
    QvPanState *ps = (QvPanState *) user_data;
    if (!ps || !ps->scroll)
        return;
    GtkAdjustment *ha = gtk_scrolled_window_get_hadjustment (ps->scroll);
    GtkAdjustment *va = gtk_scrolled_window_get_vadjustment (ps->scroll);
    if (ha)
        gtk_adjustment_set_value (ha, ps->start_h - offset_x);
    if (va)
        gtk_adjustment_set_value (va, ps->start_v - offset_y);
}

static void
qv_attach_middle_drag_pan (GtkWidget *scroll)
{
    GtkGesture *drag = gtk_gesture_drag_new ();
    gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (drag), GDK_BUTTON_MIDDLE);
    gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (drag), GTK_PHASE_CAPTURE);
    QvPanState *ps = g_new0 (QvPanState, 1);
    ps->scroll = GTK_SCROLLED_WINDOW (scroll);
    g_signal_connect (drag, "drag-begin", G_CALLBACK (qv_pan_drag_begin), ps);
    g_signal_connect (drag, "drag-update", G_CALLBACK (qv_pan_drag_update), ps);
    g_object_set_data_full (G_OBJECT (scroll), "qv-pan-state", ps, g_free);
    gtk_widget_add_controller (scroll, GTK_EVENT_CONTROLLER (drag));
}

static const char *
qv_image_clarity_tier (int w, int h)
{
    int max_dim = MAX (w, h);
    int min_dim = MIN (w, h);
    if (max_dim >= 7680 || min_dim >= 4320) return "8K 超高清";
    if (max_dim >= 3840 || min_dim >= 2160) return "4K 超清";
    if (max_dim >= 2560 || min_dim >= 1440) return "2K 超清";
    if (max_dim >= 1920 || min_dim >= 1080) return "1080P 全高清";
    if (max_dim >= 1280 || min_dim >= 720) return "720P 高清";
    return "标清";
}

static cairo_surface_t *
qv_surface_from_texture (GdkTexture *tex)
{
    if (!tex)
        return NULL;
    int w = gdk_texture_get_width (tex);
    int h = gdk_texture_get_height (tex);
    if (w <= 0 || h <= 0)
        return NULL;
    cairo_surface_t *surf = cairo_image_surface_create (CAIRO_FORMAT_ARGB32, w, h);
    if (cairo_surface_status (surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy (surf);
        return NULL;
    }
    cairo_surface_flush (surf);
    gdk_texture_download (tex, cairo_image_surface_get_data (surf), (gsize) cairo_image_surface_get_stride (surf));
    cairo_surface_mark_dirty (surf);
    return surf;
}

static void
qv_image_draw_cb (GtkDrawingArea *area, cairo_t *cr, int width, int height, gpointer user_data)
{
    (void) area;
    QvSession *s = (QvSession *) user_data;
    if (!s || !s->img_surface || s->img_w <= 0 || s->img_h <= 0)
        return;
    double scale = 1.0;
    double ox = 0.0;
    double oy = 0.0;
    if (s->img_fit) {
        double sx = (double) width / (double) s->img_w;
        double sy = (double) height / (double) s->img_h;
        scale = MIN (sx, sy);
        if (scale > 1.0)
            scale = 1.0;
        ox = ((double) width - (double) s->img_w * scale) * 0.5;
        oy = ((double) height - (double) s->img_h * scale) * 0.5;
    } else {
        scale = s->img_zoom;
        qv_clamp_pan (&s->img_pan_x, &s->img_pan_y, (double) width, (double) height,
                      (double) s->img_w * scale, (double) s->img_h * scale);
        ox = s->img_pan_x;
        oy = s->img_pan_y;
    }

    cairo_save (cr);
    cairo_translate (cr, ox, oy);
    cairo_scale (cr, scale, scale);
    cairo_set_source_surface (cr, s->img_surface, 0.0, 0.0);
    cairo_pattern_set_filter (cairo_get_source (cr), CAIRO_FILTER_BILINEAR);
    cairo_paint (cr);
    cairo_restore (cr);
}

static void
qv_image_update_view (QvSession *s)
{
    if (!s || !s->img_area || !s->img_surface)
        return;
    gtk_widget_queue_draw (s->img_area);

    GFile *gf = g_file_new_for_path (s->current_path);
    GFileInfo *fi = g_file_query_info (gf, G_FILE_ATTRIBUTE_STANDARD_SIZE, G_FILE_QUERY_INFO_NONE, NULL, NULL);
    goffset sz = fi ? g_file_info_get_size (fi) : 0;
    g_clear_object (&fi);
    g_object_unref (gf);

    char *sz_str = qv_format_size (sz);
    const char *tier = qv_image_clarity_tier (s->img_w, s->img_h);
    char *sub = s->img_fit
        ? g_strdup_printf ("%d×%d · %s  ·  %s  ·  适应窗口", s->img_w, s->img_h, tier, sz_str)
        : g_strdup_printf ("%d×%d · %s  ·  %s  ·  %d%%", s->img_w, s->img_h, tier, sz_str, (int) lround (s->img_zoom * 100.0));
    adw_window_title_set_subtitle (s->title_widget, sub);
    g_free (sz_str);
    g_free (sub);
}

typedef struct {
    GtkScrolledWindow *scroll;
    double target_h;
    double target_v;
} QvScrollTarget;

static gboolean
qv_apply_scroll_target_idle (gpointer data)
{
    QvScrollTarget *st = (QvScrollTarget *) data;
    if (st && st->scroll && GTK_IS_SCROLLED_WINDOW (st->scroll)) {
        GtkAdjustment *ha = gtk_scrolled_window_get_hadjustment (st->scroll);
        GtkAdjustment *va = gtk_scrolled_window_get_vadjustment (st->scroll);
        if (ha) {
            double max_h = MAX (0.0, gtk_adjustment_get_upper (ha) - gtk_adjustment_get_page_size (ha));
            gtk_adjustment_set_value (ha, CLAMP (st->target_h, 0.0, max_h));
        }
        if (va) {
            double max_v = MAX (0.0, gtk_adjustment_get_upper (va) - gtk_adjustment_get_page_size (va));
            gtk_adjustment_set_value (va, CLAMP (st->target_v, 0.0, max_v));
        }
    }
    g_free (st);
    return G_SOURCE_REMOVE;
}

static void
qv_clamp_pan (double *px, double *py, double vw, double vh, double cw, double ch)
{
    if (cw <= vw)
        *px = CLAMP (*px, 0.0, vw - cw);
    else
        *px = CLAMP (*px, vw - cw, 0.0);

    if (ch <= vh)
        *py = CLAMP (*py, 0.0, vh - ch);
    else
        *py = CLAMP (*py, vh - ch, 0.0);
}

static void
qv_canvas_drag_begin (GtkGestureDrag *gesture, double start_x, double start_y, gpointer user_data)
{
    (void) gesture;
    (void) start_x;
    (void) start_y;
    QvSession *s = (QvSession *) user_data;
    if (!s)
        return;
    if (s->kind == QV_KIND_IMAGE) {
        s->pan_drag_start_x = s->img_pan_x;
        s->pan_drag_start_y = s->img_pan_y;
    } else if (s->kind == QV_KIND_VIDEO) {
        s->pan_drag_start_x = s->vid_pan_x;
        s->pan_drag_start_y = s->vid_pan_y;
    }
}

static void
qv_canvas_drag_update (GtkGestureDrag *gesture, double offset_x, double offset_y, gpointer user_data)
{
    (void) gesture;
    QvSession *s = (QvSession *) user_data;
    if (!s)
        return;
    if (s->kind == QV_KIND_IMAGE && !s->img_fit && s->img_area) {
        int vw = gtk_widget_get_width (s->img_area);
        int vh = gtk_widget_get_height (s->img_area);
        s->img_pan_x = s->pan_drag_start_x + offset_x;
        s->img_pan_y = s->pan_drag_start_y + offset_y;
        qv_clamp_pan (&s->img_pan_x, &s->img_pan_y, (double) vw, (double) vh,
                      (double) s->img_w * s->img_zoom, (double) s->img_h * s->img_zoom);
        gtk_widget_queue_draw (s->img_area);
    } else if (s->kind == QV_KIND_VIDEO && !s->vid_fit && s->vid_area) {
        int vw = gtk_widget_get_width (s->vid_area);
        int vh = gtk_widget_get_height (s->vid_area);
        s->vid_pan_x = s->pan_drag_start_x + offset_x;
        s->vid_pan_y = s->pan_drag_start_y + offset_y;
        qv_clamp_pan (&s->vid_pan_x, &s->vid_pan_y, (double) vw, (double) vh,
                      (double) s->vid_w * s->vid_zoom, (double) s->vid_h * s->vid_zoom);
        gtk_widget_queue_draw (s->vid_area);
    }
}

static void
qv_attach_canvas_middle_drag (GtkWidget *area, QvSession *s)
{
    GtkGesture *drag = gtk_gesture_drag_new ();
    gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (drag), GDK_BUTTON_MIDDLE);
    gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (drag), GTK_PHASE_CAPTURE);
    g_signal_connect (drag, "drag-begin", G_CALLBACK (qv_canvas_drag_begin), s);
    g_signal_connect (drag, "drag-update", G_CALLBACK (qv_canvas_drag_update), s);
    gtk_widget_add_controller (area, GTK_EVENT_CONTROLLER (drag));
}

static void
qv_apply_zoom_and_scroll_now (QvSession *s, double new_zoom, gboolean update_scroll)
{
    (void) update_scroll;
    if (s->kind == QV_KIND_IMAGE && s->img_area && s->img_w > 0 && s->img_h > 0) {
        double old_zoom = s->img_zoom;
        int vw = gtk_widget_get_width (s->img_area);
        int vh = gtk_widget_get_height (s->img_area);
        double ax = s->zoom_anim_anchored ? s->zoom_anchor_px : (double) vw * 0.5;
        double ay = s->zoom_anim_anchored ? s->zoom_anchor_py : (double) vh * 0.5;
        double cw = (double) s->img_w * new_zoom;
        double ch = (double) s->img_h * new_zoom;

        if (s->zoom_anim_anchored) {
            s->img_pan_x = ax - s->zoom_anchor_u * cw;
            s->img_pan_y = ay - s->zoom_anchor_v * ch;
        } else {
            double ratio = (old_zoom > 0.0) ? (new_zoom / old_zoom) : 1.0;
            s->img_pan_x = ax - (ax - s->img_pan_x) * ratio;
            s->img_pan_y = ay - (ay - s->img_pan_y) * ratio;
        }
        if (cw <= vw && !s->zoom_anim_anchored)
            s->img_pan_x = (vw - cw) * 0.5;
        if (ch <= vh && !s->zoom_anim_anchored)
            s->img_pan_y = (vh - ch) * 0.5;
        s->img_zoom = new_zoom;
        qv_clamp_pan (&s->img_pan_x, &s->img_pan_y, (double) vw, (double) vh, cw, ch);
        qv_image_update_view (s);
    } else if (s->kind == QV_KIND_VIDEO && s->vid_area && s->vid_w > 0 && s->vid_h > 0) {
        double old_zoom = s->vid_zoom;
        int vw = gtk_widget_get_width (s->vid_area);
        int vh = gtk_widget_get_height (s->vid_area);
        double ax = s->zoom_anim_anchored ? s->zoom_anchor_px : (double) vw * 0.5;
        double ay = s->zoom_anim_anchored ? s->zoom_anchor_py : (double) vh * 0.5;
        double cw = (double) s->vid_w * new_zoom;
        double ch = (double) s->vid_h * new_zoom;

        if (s->zoom_anim_anchored) {
            s->vid_pan_x = ax - s->zoom_anchor_u * cw;
            s->vid_pan_y = ay - s->zoom_anchor_v * ch;
        } else {
            double ratio = (old_zoom > 0.0) ? (new_zoom / old_zoom) : 1.0;
            s->vid_pan_x = ax - (ax - s->vid_pan_x) * ratio;
            s->vid_pan_y = ay - (ay - s->vid_pan_y) * ratio;
        }
        if (cw <= vw && !s->zoom_anim_anchored)
            s->vid_pan_x = (vw - cw) * 0.5;
        if (ch <= vh && !s->zoom_anim_anchored)
            s->vid_pan_y = (vh - ch) * 0.5;
        s->vid_zoom = new_zoom;
        qv_clamp_pan (&s->vid_pan_x, &s->vid_pan_y, (double) vw, (double) vh, cw, ch);
        qv_video_update_view (s);
    }
}

static gboolean
qv_zoom_tick_cb (GtkWidget *widget, GdkFrameClock *frame_clock, gpointer user_data)
{
    (void) widget;
    (void) frame_clock;
    QvSession *s = (QvSession *) user_data;
    if (!s || (s->kind != QV_KIND_IMAGE && s->kind != QV_KIND_VIDEO)) {
        s->zoom_tick_id = 0;
        return G_SOURCE_REMOVE;
    }

    double cur = (s->kind == QV_KIND_IMAGE) ? s->img_zoom : s->vid_zoom;
    double target = s->zoom_target;
    double diff = target - cur;

    if (fabs (diff) < 0.001) {
        qv_apply_zoom_and_scroll_now (s, target, TRUE);
        s->zoom_tick_id = 0;
        return G_SOURCE_REMOVE;
    }

    double next = cur + diff * 0.24;
    qv_apply_zoom_and_scroll_now (s, next, TRUE);
    return G_SOURCE_CONTINUE;
}

static void
qv_start_smooth_zoom (QvSession *s, double factor, gboolean around_pointer)
{
    if (!s || (s->kind != QV_KIND_IMAGE && s->kind != QV_KIND_VIDEO))
        return;

    gboolean is_img = (s->kind == QV_KIND_IMAGE);
    int content_w = is_img ? s->img_w : s->vid_w;
    int content_h = is_img ? s->img_h : s->vid_h;
    if (content_w <= 0 || content_h <= 0)
        return;

    double min_z = is_img ? 0.1 : 0.25;
    double max_z = is_img ? 8.0 : 6.0;

    gboolean was_fit = is_img ? s->img_fit : s->vid_fit;
    double cur_zoom = is_img ? s->img_zoom : s->vid_zoom;
    GtkWidget *area = is_img ? s->img_area : s->vid_area;
    if (was_fit && area) {
        int aw = gtk_widget_get_width (area);
        int ah = gtk_widget_get_height (area);
        double fit_scale = 1.0;
        if (aw > 10 && ah > 10) {
            fit_scale = MIN ((double) aw / (double) content_w, (double) ah / (double) content_h);
            if (is_img && fit_scale > 1.0)
                fit_scale = 1.0;
        }
        cur_zoom = CLAMP (fit_scale, min_z, max_z);
        double init_px = ((double) aw - (double) content_w * cur_zoom) * 0.5;
        double init_py = ((double) ah - (double) content_h * cur_zoom) * 0.5;
        if (is_img) {
            s->img_fit = FALSE;
            s->img_zoom = cur_zoom;
            s->img_pan_x = init_px;
            s->img_pan_y = init_py;
        } else {
            s->vid_fit = FALSE;
            s->vid_zoom = cur_zoom;
            s->vid_pan_x = init_px;
            s->vid_pan_y = init_py;
        }
        s->zoom_target = cur_zoom;
    }

    if (s->zoom_tick_id == 0)
        s->zoom_target = cur_zoom;

    s->zoom_target = CLAMP (s->zoom_target * factor, min_z, max_z);

    if (around_pointer && area && s->has_pointer) {
        double px = 0.0, py = 0.0;
        if (gtk_widget_translate_coordinates (GTK_WIDGET (s->content_bin), area,
                                              s->pointer_x, s->pointer_y, &px, &py)) {
            double pan_x = is_img ? s->img_pan_x : s->vid_pan_x;
            double pan_y = is_img ? s->img_pan_y : s->vid_pan_y;
            double cw_now = (double) content_w * cur_zoom;
            double ch_now = (double) content_h * cur_zoom;
            s->zoom_anchor_u = (cw_now > 1.0) ? CLAMP ((px - pan_x) / cw_now, 0.0, 1.0) : 0.5;
            s->zoom_anchor_v = (ch_now > 1.0) ? CLAMP ((py - pan_y) / ch_now, 0.0, 1.0) : 0.5;
            s->zoom_anchor_px = px;
            s->zoom_anchor_py = py;
            s->zoom_anim_anchored = TRUE;
        }
    } else {
        s->zoom_anim_anchored = FALSE;
    }

    if (s->zoom_tick_id == 0 && s->content_bin) {
        s->zoom_tick_id = gtk_widget_add_tick_callback (
            GTK_WIDGET (s->content_bin), qv_zoom_tick_cb, s, NULL);
    }
}

static void
qv_image_zoom_by_anchored (QvSession *s, double factor, gboolean around_pointer)
{
    qv_start_smooth_zoom (s, factor, around_pointer);
}

static void
qv_image_zoom_by (QvSession *s, double factor)
{
    qv_start_smooth_zoom (s, factor, FALSE);
}

static void
qv_image_reset_fit (QvSession *s)
{
    if (!s || s->kind != QV_KIND_IMAGE)
        return;
    s->img_fit = TRUE;
    s->img_zoom = 1.0;
    qv_image_update_view (s);
}

static void
qv_on_img_zoom_out (GtkButton *btn, gpointer user_data)
{
    (void) btn;
    qv_image_zoom_by ((QvSession *) user_data, 1.0 / 1.25);
}

static void
qv_on_img_fit (GtkButton *btn, gpointer user_data)
{
    (void) btn;
    qv_image_reset_fit ((QvSession *) user_data);
}

static void
qv_on_img_zoom_in (GtkButton *btn, gpointer user_data)
{
    (void) btn;
    qv_image_zoom_by ((QvSession *) user_data, 1.25);
}

static void
qv_on_img_copy (GtkButton *btn, gpointer user_data)
{
    (void) btn;
    QvSession *s = (QvSession *) user_data;
    if (!s || !s->img_texture)
        return;
    GdkDisplay *disp = gdk_display_get_default ();
    if (disp) {
        gdk_clipboard_set_texture (gdk_display_get_clipboard (disp), s->img_texture);
        qv_show_toast (s, "已复制图片到剪贴板");
    }
}

static void
qv_render_image (QvSession *s, const char *path)
{
    GError *err = NULL;
    GdkTexture *tex = gdk_texture_new_from_filename (path, &err);
    if (!tex) {
        GdkPixbuf *pb = gdk_pixbuf_new_from_file (path, NULL);
        if (pb) {
            g_clear_error (&err);
            tex = gdk_texture_new_for_pixbuf (pb);
            g_object_unref (pb);
        }
    }
    if (!tex) {
        qv_show_status (s, "image-missing-symbolic", "图片加载失败",
                        err ? err->message : "无法解码该图片");
        g_clear_error (&err);
        return;
    }

    s->img_texture = tex;
    s->img_surface = qv_surface_from_texture (tex);
    s->img_w = gdk_texture_get_width (tex);
    s->img_h = gdk_texture_get_height (tex);
    s->img_zoom = 1.0;
    s->img_fit = TRUE;

    GtkWidget *area = gtk_drawing_area_new ();
    gtk_widget_set_hexpand (area, TRUE);
    gtk_widget_set_vexpand (area, TRUE);
    gtk_drawing_area_set_draw_func (GTK_DRAWING_AREA (area), qv_image_draw_cb, s, NULL);
    qv_attach_canvas_middle_drag (area, s);
    s->img_area = area;
    s->active_scroll = NULL;
    adw_bin_set_child (s->content_bin, area);

    GtkWidget *b_out = gtk_button_new_from_icon_name ("zoom-out-symbolic");
    gtk_widget_set_tooltip_text (b_out, "缩小 (-)");
    g_signal_connect (b_out, "clicked", G_CALLBACK (qv_on_img_zoom_out), s);

    GtkWidget *b_fit = gtk_button_new_from_icon_name ("zoom-fit-best-symbolic");
    gtk_widget_set_tooltip_text (b_fit, "适应窗口 (0)");
    g_signal_connect (b_fit, "clicked", G_CALLBACK (qv_on_img_fit), s);

    GtkWidget *b_in = gtk_button_new_from_icon_name ("zoom-in-symbolic");
    gtk_widget_set_tooltip_text (b_in, "放大 (+)");
    g_signal_connect (b_in, "clicked", G_CALLBACK (qv_on_img_zoom_in), s);

    GtkWidget *b_copy = gtk_button_new_from_icon_name ("edit-copy-symbolic");
    gtk_widget_set_tooltip_text (b_copy, "复制图片");
    g_signal_connect (b_copy, "clicked", G_CALLBACK (qv_on_img_copy), s);

    gtk_box_append (GTK_BOX (s->extra_box), b_out);
    gtk_box_append (GTK_BOX (s->extra_box), b_fit);
    gtk_box_append (GTK_BOX (s->extra_box), b_in);
    gtk_box_append (GTK_BOX (s->extra_box), b_copy);

    qv_image_update_view (s);
}

/* ------------------------------------------------------------------------- */
/* PDF Renderer (Poppler)                                                    */
/* ------------------------------------------------------------------------- */

typedef struct {
    QvSession *session;
    int page_index;
} QvPdfDrawData;

static void
qv_pdf_draw_cb (GtkDrawingArea *area, cairo_t *cr, int width, int height, gpointer user_data)
{
    (void) area;
    QvPdfDrawData *dd = (QvPdfDrawData *) user_data;
    if (!dd || !dd->session || !dd->session->pdf_doc)
        return;
    PopplerPage *page = poppler_document_get_page (dd->session->pdf_doc, dd->page_index);
    if (!page)
        return;
    cairo_set_source_rgb (cr, 1.0, 1.0, 1.0);
    cairo_rectangle (cr, 0, 0, width, height);
    cairo_fill (cr);
    cairo_scale (cr, dd->session->pdf_zoom, dd->session->pdf_zoom);
    poppler_page_render (page, cr);
    g_object_unref (page);
}

static void
qv_pdf_update_zoom (QvSession *s, double new_zoom)
{
    if (!s || !s->pdf_doc || !s->pdf_areas)
        return;
    s->pdf_zoom = CLAMP (new_zoom, 0.5, 3.0);
    for (guint i = 0; i < s->pdf_areas->len; i++) {
        GtkWidget *area = g_ptr_array_index (s->pdf_areas, i);
        PopplerPage *page = poppler_document_get_page (s->pdf_doc, (int) i);
        if (page) {
            double pw = 0, ph = 0;
            poppler_page_get_size (page, &pw, &ph);
            gtk_drawing_area_set_content_width (GTK_DRAWING_AREA (area), (int) (pw * s->pdf_zoom));
            gtk_drawing_area_set_content_height (GTK_DRAWING_AREA (area), (int) (ph * s->pdf_zoom));
            gtk_widget_queue_draw (area);
            g_object_unref (page);
        }
    }
    int n = poppler_document_get_n_pages (s->pdf_doc);
    char *sub = g_strdup_printf ("PDF  ·  共 %d 页  ·  %d%%", n, (int) lround (s->pdf_zoom * 100.0));
    adw_window_title_set_subtitle (s->title_widget, sub);
    g_free (sub);
}

static void
qv_on_pdf_zoom_out (GtkButton *b, gpointer d) { (void) b; QvSession *s = d; qv_pdf_update_zoom (s, s->pdf_zoom / 1.2); }
static void
qv_on_pdf_zoom_reset (GtkButton *b, gpointer d) { (void) b; QvSession *s = d; qv_pdf_update_zoom (s, s->pdf_fit_zoom > 0.1 ? s->pdf_fit_zoom : 1.0); }
static void
qv_on_pdf_zoom_in (GtkButton *b, gpointer d) { (void) b; QvSession *s = d; qv_pdf_update_zoom (s, s->pdf_zoom * 1.2); }

static void
qv_render_pdf (QvSession *s, const char *path)
{
    GError *err = NULL;
    char *uri = g_filename_to_uri (path, NULL, &err);
    if (!uri) {
        qv_show_status (s, "dialog-error-symbolic", "PDF 加载失败", err ? err->message : "");
        g_clear_error (&err);
        return;
    }
    PopplerDocument *doc = poppler_document_new_from_file (uri, NULL, &err);
    g_free (uri);
    if (!doc) {
        qv_show_status (s, "dialog-error-symbolic", "PDF 解析失败", err ? err->message : "");
        g_clear_error (&err);
        return;
    }

    s->pdf_doc = doc;
    double initial_zoom = 1.0;
    int total = poppler_document_get_n_pages (doc);
    if (total > 0) {
        PopplerPage *p0 = poppler_document_get_page (doc, 0);
        if (p0) {
            double pw0 = 0, ph0 = 0;
            poppler_page_get_size (p0, &pw0, &ph0);
            g_object_unref (p0);
            int dlg_w = s->dialog ? adw_dialog_get_content_width (s->dialog) : 760;
            if (pw0 > 1.0 && dlg_w > 120)
                initial_zoom = CLAMP ((double) (dlg_w - 56) / pw0, 0.4, 1.5);
        }
    }
    s->pdf_fit_zoom = initial_zoom;
    s->pdf_zoom = initial_zoom;
    s->pdf_areas = g_ptr_array_new ();

    GtkWidget *vbox = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_top (vbox, 14);
    gtk_widget_set_margin_bottom (vbox, 20);
    gtk_widget_set_margin_start (vbox, 14);
    gtk_widget_set_margin_end (vbox, 14);
    gtk_widget_set_halign (vbox, GTK_ALIGN_CENTER);

    int count = MIN (total, QV_MAX_PDF_PAGES);
    for (int i = 0; i < count; i++) {
        PopplerPage *page = poppler_document_get_page (doc, i);
        if (!page)
            continue;
        double pw = 0, ph = 0;
        poppler_page_get_size (page, &pw, &ph);
        g_object_unref (page);

        GtkWidget *area = gtk_drawing_area_new ();
        gtk_drawing_area_set_content_width (GTK_DRAWING_AREA (area), (int) (pw * s->pdf_zoom));
        gtk_drawing_area_set_content_height (GTK_DRAWING_AREA (area), (int) (ph * s->pdf_zoom));

        QvPdfDrawData *dd = g_new0 (QvPdfDrawData, 1);
        dd->session = s;
        dd->page_index = i;
        gtk_drawing_area_set_draw_func (GTK_DRAWING_AREA (area), qv_pdf_draw_cb, dd, g_free);

        GtkWidget *frame = gtk_frame_new (NULL);
        gtk_frame_set_child (GTK_FRAME (frame), area);
        gtk_box_append (GTK_BOX (vbox), frame);
        g_ptr_array_add (s->pdf_areas, area);
    }

    if (total > count) {
        char *msg = g_strdup_printf ("仅快速预览前 %d 页（共 %d 页），按 Enter 用默认应用打开全文", count, total);
        GtkWidget *lbl = gtk_label_new (msg);
        gtk_widget_add_css_class (lbl, "dim-label");
        gtk_box_append (GTK_BOX (vbox), lbl);
        g_free (msg);
    }

    GtkWidget *scroll = gtk_scrolled_window_new ();
    gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), vbox);
    gtk_widget_set_hexpand (scroll, TRUE);
    gtk_widget_set_vexpand (scroll, TRUE);
    qv_attach_middle_drag_pan (scroll);
    s->active_scroll = scroll;
    adw_bin_set_child (s->content_bin, scroll);

    GtkWidget *b_out = gtk_button_new_from_icon_name ("zoom-out-symbolic");
    gtk_widget_set_tooltip_text (b_out, "缩小 (-)");
    g_signal_connect (b_out, "clicked", G_CALLBACK (qv_on_pdf_zoom_out), s);

    GtkWidget *b_reset = gtk_button_new_from_icon_name ("zoom-original-symbolic");
    gtk_widget_set_tooltip_text (b_reset, "重置缩放 (0)");
    g_signal_connect (b_reset, "clicked", G_CALLBACK (qv_on_pdf_zoom_reset), s);

    GtkWidget *b_in = gtk_button_new_from_icon_name ("zoom-in-symbolic");
    gtk_widget_set_tooltip_text (b_in, "放大 (+)");
    g_signal_connect (b_in, "clicked", G_CALLBACK (qv_on_pdf_zoom_in), s);

    gtk_box_append (GTK_BOX (s->extra_box), b_out);
    gtk_box_append (GTK_BOX (s->extra_box), b_reset);
    gtk_box_append (GTK_BOX (s->extra_box), b_in);

    char *sub = g_strdup_printf ("PDF  ·  共 %d 页  ·  %d%%", total, (int) lround (s->pdf_zoom * 100.0));
    adw_window_title_set_subtitle (s->title_widget, sub);
    g_free (sub);
}

/* ------------------------------------------------------------------------- */
/* Markdown Renderer (libmd4c -> GtkTextBuffer)                              */
/* ------------------------------------------------------------------------- */

typedef struct {
    GtkWidget *text_view;
    GtkTextBuffer *buf;
    int table_width;
    GtkTextTag *h[7];
    GtkTextTag *bold;
    GtkTextTag *italic;
    GtkTextTag *strike;
    GtkTextTag *code;
    GtkTextTag *code_block;
    GtkTextTag *quote;
    GtkTextTag *link;
    GtkTextTag *hr;

    int heading_level;
    int in_code_block;
    int in_quote;
    int in_bold;
    int in_italic;
    int in_strike;
    int in_inline_code;
    int in_link;
    int list_depth;
    int ol_counter[16];
    int is_ol[16];
    int in_li;

    /* Native GtkGrid table accumulation */
    int in_table;
    int in_cell;
    int cell_is_header;
    GPtrArray *table_rows;   /* GPtrArray* of QvMdCell* */
    GPtrArray *current_row;  /* QvMdCell* */
    GString *cell_buf;
} QvMdCtx;

typedef struct {
    char *text;
    gboolean is_header;
} QvMdCell;

static void
qv_md_cell_free (gpointer data)
{
    QvMdCell *cell = (QvMdCell *) data;
    if (cell) {
        g_free (cell->text);
        g_free (cell);
    }
}

static void
qv_md_row_free (gpointer data)
{
    GPtrArray *row = (GPtrArray *) data;
    if (row)
        g_ptr_array_free (row, TRUE);
}

static void
qv_md_flush_table (QvMdCtx *c)
{
    if (!c->table_rows || c->table_rows->len == 0)
        return;

    GtkWidget *grid = gtk_grid_new ();
    gtk_grid_set_column_spacing (GTK_GRID (grid), 24);
    gtk_grid_set_row_spacing (GTK_GRID (grid), 8);
    gtk_widget_set_margin_top (grid, 10);
    gtk_widget_set_margin_bottom (grid, 10);
    gtk_widget_set_margin_start (grid, 16);
    gtk_widget_set_margin_end (grid, 16);
    gtk_widget_set_hexpand (grid, TRUE);

    guint max_cols = 0;
    for (guint r = 0; r < c->table_rows->len; r++) {
        GPtrArray *row = g_ptr_array_index (c->table_rows, r);
        if (row->len > max_cols)
            max_cols = row->len;
    }

    int grid_row = 0;
    for (guint r = 0; r < c->table_rows->len; r++) {
        GPtrArray *row = g_ptr_array_index (c->table_rows, r);
        gboolean is_hdr_row = FALSE;
        for (guint col = 0; col < row->len; col++) {
            QvMdCell *cell = g_ptr_array_index (row, col);
            if (cell->is_header)
                is_hdr_row = TRUE;
            GtkWidget *lbl = gtk_label_new (cell->text ? cell->text : "");
            gtk_label_set_xalign (GTK_LABEL (lbl), 0.0f);
            gtk_label_set_wrap (GTK_LABEL (lbl), FALSE);
            gtk_label_set_selectable (GTK_LABEL (lbl), TRUE);
            gtk_widget_set_hexpand (lbl, TRUE);
            if (cell->is_header)
                gtk_widget_add_css_class (lbl, "heading");
            gtk_grid_attach (GTK_GRID (grid), lbl, (int) col, grid_row, 1, 1);
        }
        grid_row++;
        if (is_hdr_row && r == 0 && c->table_rows->len > 1 && max_cols > 0) {
            GtkWidget *sep = gtk_separator_new (GTK_ORIENTATION_HORIZONTAL);
            gtk_widget_set_hexpand (sep, TRUE);
            gtk_grid_attach (GTK_GRID (grid), sep, 0, grid_row, (int) max_cols, 1);
            grid_row++;
        }
    }

    GtkWidget *hscroll = gtk_scrolled_window_new ();
    gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (hscroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_NEVER);
    gtk_scrolled_window_set_propagate_natural_width (GTK_SCROLLED_WINDOW (hscroll), TRUE);
    gtk_scrolled_window_set_propagate_natural_height (GTK_SCROLLED_WINDOW (hscroll), TRUE);
    gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (hscroll), grid);

    GtkWidget *frame = gtk_frame_new (NULL);
    gtk_frame_set_child (GTK_FRAME (frame), hscroll);
    gtk_widget_set_margin_top (frame, 4);
    gtk_widget_set_margin_bottom (frame, 8);
    if (c->table_width > 200)
        gtk_widget_set_size_request (frame, c->table_width, -1);

    GtkTextIter end;
    gtk_text_buffer_get_end_iter (c->buf, &end);
    GtkTextChildAnchor *anchor = gtk_text_buffer_create_child_anchor (c->buf, &end);
    gtk_text_view_add_child_at_anchor (GTK_TEXT_VIEW (c->text_view), frame, anchor);
    gtk_text_buffer_get_end_iter (c->buf, &end);
    gtk_text_buffer_insert (c->buf, &end, "\n\n", 2);

    g_ptr_array_free (c->table_rows, TRUE);
    c->table_rows = NULL;
}

static void
qv_md_insert (QvMdCtx *c, const char *text, gssize len)
{
    if (c->in_table && c->in_cell && c->cell_buf) {
        if (len < 0)
            g_string_append (c->cell_buf, text);
        else
            g_string_append_len (c->cell_buf, text, len);
        return;
    }

    GtkTextIter end;
    gtk_text_buffer_get_end_iter (c->buf, &end);
    gint start_off = gtk_text_iter_get_offset (&end);
    gtk_text_buffer_insert (c->buf, &end, text, (gint) len);

    GtkTextIter start;
    gtk_text_buffer_get_iter_at_offset (c->buf, &start, start_off);
    gtk_text_buffer_get_end_iter (c->buf, &end);

    if (c->heading_level >= 1 && c->heading_level <= 6)
        gtk_text_buffer_apply_tag (c->buf, c->h[c->heading_level], &start, &end);
    if (c->in_code_block)
        gtk_text_buffer_apply_tag (c->buf, c->code_block, &start, &end);
    if (c->in_quote)
        gtk_text_buffer_apply_tag (c->buf, c->quote, &start, &end);
    if (c->in_bold)
        gtk_text_buffer_apply_tag (c->buf, c->bold, &start, &end);
    if (c->in_italic)
        gtk_text_buffer_apply_tag (c->buf, c->italic, &start, &end);
    if (c->in_strike)
        gtk_text_buffer_apply_tag (c->buf, c->strike, &start, &end);
    if (c->in_inline_code)
        gtk_text_buffer_apply_tag (c->buf, c->code, &start, &end);
    if (c->in_link)
        gtk_text_buffer_apply_tag (c->buf, c->link, &start, &end);
}

static int
qv_md_enter_block (MD_BLOCKTYPE type, void *detail, void *userdata)
{
    QvMdCtx *c = (QvMdCtx *) userdata;
    switch (type) {
    case MD_BLOCK_H: {
        MD_BLOCK_H_DETAIL *d = (MD_BLOCK_H_DETAIL *) detail;
        c->heading_level = (int) CLAMP (d->level, 1, 6);
        break;
    }
    case MD_BLOCK_CODE:
        c->in_code_block++;
        break;
    case MD_BLOCK_QUOTE:
        c->in_quote++;
        break;
    case MD_BLOCK_UL:
        if (c->list_depth < 16) {
            c->is_ol[c->list_depth] = 0;
            c->ol_counter[c->list_depth] = 0;
        }
        c->list_depth++;
        break;
    case MD_BLOCK_OL:
        if (c->list_depth < 16) {
            c->is_ol[c->list_depth] = 1;
            c->ol_counter[c->list_depth] = 0;
        }
        c->list_depth++;
        break;
    case MD_BLOCK_LI: {
        c->in_li++;
        int d = MAX (0, c->list_depth - 1);
        for (int i = 0; i < d; i++)
            qv_md_insert (c, "  ", 2);
        if (d < 16 && c->is_ol[d]) {
            c->ol_counter[d]++;
            char num[24];
            int n = g_snprintf (num, sizeof (num), "%d. ", c->ol_counter[d]);
            qv_md_insert (c, num, n);
        } else {
            qv_md_insert (c, "• ", -1);
        }
        break;
    }
    case MD_BLOCK_HR: {
        GtkTextIter end;
        gtk_text_buffer_get_end_iter (c->buf, &end);
        gtk_text_buffer_insert_with_tags (c->buf, &end, "────────────────────────\n\n", -1, c->hr, NULL);
        break;
    }
    case MD_BLOCK_TABLE:
        c->in_table = 1;
        c->table_rows = g_ptr_array_new_with_free_func (qv_md_row_free);
        break;
    case MD_BLOCK_TR:
        c->current_row = g_ptr_array_new_with_free_func (qv_md_cell_free);
        break;
    case MD_BLOCK_TH:
        c->in_cell = 1;
        c->cell_is_header = 1;
        c->cell_buf = g_string_new ("");
        break;
    case MD_BLOCK_TD:
        c->in_cell = 1;
        c->cell_is_header = 0;
        c->cell_buf = g_string_new ("");
        break;
    default:
        break;
    }
    return 0;
}

static int
qv_md_leave_block (MD_BLOCKTYPE type, void *detail, void *userdata)
{
    (void) detail;
    QvMdCtx *c = (QvMdCtx *) userdata;
    switch (type) {
    case MD_BLOCK_H:
        qv_md_insert (c, "\n", 1);
        c->heading_level = 0;
        break;
    case MD_BLOCK_P:
        qv_md_insert (c, c->in_li ? "\n" : "\n\n", c->in_li ? 1 : 2);
        break;
    case MD_BLOCK_CODE:
        c->in_code_block = MAX (0, c->in_code_block - 1);
        qv_md_insert (c, "\n", 1);
        break;
    case MD_BLOCK_QUOTE:
        c->in_quote = MAX (0, c->in_quote - 1);
        qv_md_insert (c, "\n", 1);
        break;
    case MD_BLOCK_UL:
    case MD_BLOCK_OL:
        c->list_depth = MAX (0, c->list_depth - 1);
        if (c->list_depth == 0)
            qv_md_insert (c, "\n", 1);
        break;
    case MD_BLOCK_LI:
        c->in_li = MAX (0, c->in_li - 1);
        break;
    case MD_BLOCK_TH:
    case MD_BLOCK_TD:
        if (c->current_row && c->cell_buf) {
            QvMdCell *cell = g_new0 (QvMdCell, 1);
            cell->text = g_string_free (c->cell_buf, FALSE);
            cell->is_header = (c->cell_is_header != 0);
            g_ptr_array_add (c->current_row, cell);
        } else if (c->cell_buf) {
            g_string_free (c->cell_buf, TRUE);
        }
        c->cell_buf = NULL;
        c->in_cell = 0;
        break;
    case MD_BLOCK_TR:
        if (c->table_rows && c->current_row)
            g_ptr_array_add (c->table_rows, c->current_row);
        else if (c->current_row)
            g_ptr_array_free (c->current_row, TRUE);
        c->current_row = NULL;
        break;
    case MD_BLOCK_TABLE:
        c->in_table = 0;
        qv_md_flush_table (c);
        break;
    default:
        break;
    }
    return 0;
}

static int
qv_md_enter_span (MD_SPANTYPE type, void *detail, void *userdata)
{
    (void) detail;
    QvMdCtx *c = (QvMdCtx *) userdata;
    if (type == MD_SPAN_STRONG) c->in_bold++;
    else if (type == MD_SPAN_EM) c->in_italic++;
    else if (type == MD_SPAN_DEL) c->in_strike++;
    else if (type == MD_SPAN_CODE) c->in_inline_code++;
    else if (type == MD_SPAN_A) c->in_link++;
    return 0;
}

static int
qv_md_leave_span (MD_SPANTYPE type, void *detail, void *userdata)
{
    (void) detail;
    QvMdCtx *c = (QvMdCtx *) userdata;
    if (type == MD_SPAN_STRONG) c->in_bold = MAX (0, c->in_bold - 1);
    else if (type == MD_SPAN_EM) c->in_italic = MAX (0, c->in_italic - 1);
    else if (type == MD_SPAN_DEL) c->in_strike = MAX (0, c->in_strike - 1);
    else if (type == MD_SPAN_CODE) c->in_inline_code = MAX (0, c->in_inline_code - 1);
    else if (type == MD_SPAN_A) c->in_link = MAX (0, c->in_link - 1);
    return 0;
}

static int
qv_md_text (MD_TEXTTYPE type, const MD_CHAR *text, MD_SIZE size, void *userdata)
{
    QvMdCtx *c = (QvMdCtx *) userdata;
    if (type == MD_TEXT_BR || type == MD_TEXT_SOFTBR) {
        qv_md_insert (c, "\n", 1);
    } else if (size > 0) {
        qv_md_insert (c, text, (gssize) size);
    }
    return 0;
}

static void
qv_on_md_mode_toggled (GtkToggleButton *btn, gpointer user_data)
{
    QvSession *s = (QvSession *) user_data;
    if (s && s->md_stack) {
        gtk_stack_set_visible_child_name (GTK_STACK (s->md_stack),
                                          gtk_toggle_button_get_active (btn) ? "source" : "rendered");
    }
}

static void
qv_on_copy_text (GtkButton *btn, gpointer user_data)
{
    (void) btn;
    QvSession *s = (QvSession *) user_data;
    if (!s || !s->copy_text)
        return;
    GdkDisplay *disp = gdk_display_get_default ();
    if (disp) {
        gdk_clipboard_set_text (gdk_display_get_clipboard (disp), s->copy_text);
        qv_show_toast (s, "已复制到剪贴板");
    }
}

static void
qv_render_markdown (QvSession *s, const char *path, goffset file_size)
{
    char *raw = NULL;
    gsize raw_len = 0;
    GError *err = NULL;
    if (!g_file_get_contents (path, &raw, &raw_len, &err)) {
        qv_show_status (s, "dialog-error-symbolic", "读取失败", err ? err->message : "");
        g_clear_error (&err);
        return;
    }
    if (!g_utf8_validate (raw, (gssize) raw_len, NULL)) {
        char *valid = g_utf8_make_valid (raw, (gssize) raw_len);
        g_free (raw);
        raw = valid;
        raw_len = strlen (raw);
    }
    s->copy_text = g_strdup (raw);
    int line_cnt = 1;
    for (const char *p = raw; *p; p++) {
        if (*p == '\n')
            line_cnt++;
    }
    s->current_lines = line_cnt;

    gboolean dark = adw_style_manager_get_dark (adw_style_manager_get_default ());
    const char *code_bg = dark ? "#1f242c" : "#f3f4f6";
    const char *quote_fg = dark ? "#9ca3af" : "#4b5563";
    const char *link_fg = dark ? "#58a6ff" : "#0969da";
    const char *hr_fg = dark ? "#4b5563" : "#d1d5db";

    GtkWidget *rview = gtk_text_view_new ();
    gtk_text_view_set_editable (GTK_TEXT_VIEW (rview), FALSE);
    gtk_text_view_set_cursor_visible (GTK_TEXT_VIEW (rview), FALSE);
    gtk_text_view_set_wrap_mode (GTK_TEXT_VIEW (rview), GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_left_margin (GTK_TEXT_VIEW (rview), 24);
    gtk_text_view_set_right_margin (GTK_TEXT_VIEW (rview), 24);
    gtk_text_view_set_top_margin (GTK_TEXT_VIEW (rview), 16);
    gtk_text_view_set_bottom_margin (GTK_TEXT_VIEW (rview), 24);
    gtk_text_view_set_pixels_below_lines (GTK_TEXT_VIEW (rview), 3);

    GtkTextBuffer *buf = gtk_text_view_get_buffer (GTK_TEXT_VIEW (rview));
    QvMdCtx ctx;
    memset (&ctx, 0, sizeof (ctx));
    ctx.text_view = rview;
    ctx.buf = buf;
    int dlg_w = s->dialog ? adw_dialog_get_content_width (s->dialog) : 760;
    ctx.table_width = MAX (320, dlg_w - 64);

    double scales[7] = {1.0, 1.7, 1.42, 1.24, 1.12, 1.05, 1.0};
    for (int i = 1; i <= 6; i++) {
        ctx.h[i] = gtk_text_buffer_create_tag (
            buf, NULL, "weight", PANGO_WEIGHT_BOLD, "scale", scales[i],
            "pixels-above-lines", i <= 2 ? 10 : 6, "pixels-below-lines", 4, NULL);
    }
    ctx.bold = gtk_text_buffer_create_tag (buf, NULL, "weight", PANGO_WEIGHT_BOLD, NULL);
    ctx.italic = gtk_text_buffer_create_tag (buf, NULL, "style", PANGO_STYLE_ITALIC, NULL);
    ctx.strike = gtk_text_buffer_create_tag (buf, NULL, "strikethrough", TRUE, NULL);
    ctx.code = gtk_text_buffer_create_tag (buf, NULL, "family", "monospace", "background", code_bg, NULL);
    ctx.code_block = gtk_text_buffer_create_tag (
        buf, NULL, "family", "monospace", "scale", 0.92, "paragraph-background", code_bg,
        "left-margin", 32, "right-margin", 32, NULL);
    ctx.quote = gtk_text_buffer_create_tag (
        buf, NULL, "foreground", quote_fg, "style", PANGO_STYLE_ITALIC, "left-margin", 38, NULL);
    ctx.link = gtk_text_buffer_create_tag (
        buf, NULL, "foreground", link_fg, "underline", PANGO_UNDERLINE_SINGLE, NULL);
    ctx.hr = gtk_text_buffer_create_tag (buf, NULL, "foreground", hr_fg, NULL);

    MD_PARSER parser;
    memset (&parser, 0, sizeof (parser));
    parser.flags = MD_FLAG_TABLES | MD_FLAG_STRIKETHROUGH | MD_FLAG_TASKLISTS;
    parser.enter_block = qv_md_enter_block;
    parser.leave_block = qv_md_leave_block;
    parser.enter_span = qv_md_enter_span;
    parser.leave_span = qv_md_leave_span;
    parser.text = qv_md_text;
    md_parse (raw, (MD_SIZE) raw_len, &parser, &ctx);

    GtkWidget *rscroll = gtk_scrolled_window_new ();
    gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (rscroll), rview);
    gtk_widget_set_hexpand (rscroll, TRUE);
    gtk_widget_set_vexpand (rscroll, TRUE);

    /* Source view */
    GtkWidget *sview = gtk_text_view_new ();
    gtk_text_view_set_editable (GTK_TEXT_VIEW (sview), FALSE);
    gtk_text_view_set_monospace (GTK_TEXT_VIEW (sview), TRUE);
    gtk_text_view_set_wrap_mode (GTK_TEXT_VIEW (sview), GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_left_margin (GTK_TEXT_VIEW (sview), 18);
    gtk_text_view_set_right_margin (GTK_TEXT_VIEW (sview), 18);
    gtk_text_view_set_top_margin (GTK_TEXT_VIEW (sview), 14);
    gtk_text_view_set_bottom_margin (GTK_TEXT_VIEW (sview), 20);
    gtk_text_buffer_set_text (gtk_text_view_get_buffer (GTK_TEXT_VIEW (sview)), raw, (gint) raw_len);

    GtkWidget *sscroll = gtk_scrolled_window_new ();
    gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (sscroll), sview);
    gtk_widget_set_hexpand (sscroll, TRUE);
    gtk_widget_set_vexpand (sscroll, TRUE);

    GtkWidget *stack = gtk_stack_new ();
    gtk_stack_set_transition_type (GTK_STACK (stack), GTK_STACK_TRANSITION_TYPE_CROSSFADE);
    gtk_stack_add_named (GTK_STACK (stack), rscroll, "rendered");
    gtk_stack_add_named (GTK_STACK (stack), sscroll, "source");
    gtk_stack_set_visible_child_name (GTK_STACK (stack), "rendered");
    s->md_stack = stack;
    adw_bin_set_child (s->content_bin, stack);

    GtkWidget *mode_btn = gtk_toggle_button_new_with_label ("源码");
    gtk_widget_set_tooltip_text (mode_btn, "切换渲染 / 源码视图 (Tab)");
    g_signal_connect (mode_btn, "toggled", G_CALLBACK (qv_on_md_mode_toggled), s);
    s->md_toggle_btn = mode_btn;

    GtkWidget *copy_btn = gtk_button_new_from_icon_name ("edit-copy-symbolic");
    gtk_widget_set_tooltip_text (copy_btn, "复制 Markdown 原文");
    g_signal_connect (copy_btn, "clicked", G_CALLBACK (qv_on_copy_text), s);

    gtk_box_append (GTK_BOX (s->extra_box), mode_btn);
    gtk_box_append (GTK_BOX (s->extra_box), copy_btn);

    char *sz_str = qv_format_size (file_size);
    char *sub = g_strdup_printf ("Markdown  ·  %s", sz_str);
    adw_window_title_set_subtitle (s->title_widget, sub);
    g_free (sz_str);
    g_free (sub);
    g_free (raw);
}

/* ------------------------------------------------------------------------- */
/* Office & Plain Text Renderers                                             */
/* ------------------------------------------------------------------------- */

static void
qv_render_text_buffer (QvSession *s, const char *text, gboolean monospace, const char *subtitle)
{
    s->copy_text = g_strdup (text ? text : "");

    GtkWidget *view = gtk_text_view_new ();
    gtk_text_view_set_editable (GTK_TEXT_VIEW (view), FALSE);
    gtk_text_view_set_cursor_visible (GTK_TEXT_VIEW (view), FALSE);
    gtk_text_view_set_monospace (GTK_TEXT_VIEW (view), monospace);
    gtk_text_view_set_wrap_mode (GTK_TEXT_VIEW (view), monospace ? GTK_WRAP_NONE : GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_left_margin (GTK_TEXT_VIEW (view), 20);
    gtk_text_view_set_right_margin (GTK_TEXT_VIEW (view), 20);
    gtk_text_view_set_top_margin (GTK_TEXT_VIEW (view), 16);
    gtk_text_view_set_bottom_margin (GTK_TEXT_VIEW (view), 20);
    gtk_text_buffer_set_text (gtk_text_view_get_buffer (GTK_TEXT_VIEW (view)), s->copy_text, -1);

    GtkWidget *scroll = gtk_scrolled_window_new ();
    gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), view);
    gtk_widget_set_hexpand (scroll, TRUE);
    gtk_widget_set_vexpand (scroll, TRUE);
    adw_bin_set_child (s->content_bin, scroll);

    GtkWidget *copy_btn = gtk_button_new_from_icon_name ("edit-copy-symbolic");
    gtk_widget_set_tooltip_text (copy_btn, "复制文本");
    g_signal_connect (copy_btn, "clicked", G_CALLBACK (qv_on_copy_text), s);
    gtk_box_append (GTK_BOX (s->extra_box), copy_btn);

    adw_window_title_set_subtitle (s->title_widget, subtitle);
}

static void
qv_render_office (QvSession *s, const char *path, goffset file_size)
{
    static const char *py_script =
        "import csv, sys, unicodedata, zipfile, xml.etree.ElementTree as ET\n"
        "from pathlib import Path\n"
        "p = Path(sys.argv[1]); ext = p.suffix.lower()\n"
        "def disp_w(s):\n"
        "  return sum(2 if unicodedata.east_asian_width(ch) in ('W', 'F') else 1 for ch in s)\n"
        "def pad_cjk(s, width):\n"
        "  w = disp_w(s)\n"
        "  return s + (' ' * max(0, width - w))\n"
        "def fmt_tbl(rows):\n"
        "  rows = rows[:150]\n"
        "  if not rows: return '（空表格）'\n"
        "  nc = max(len(r) for r in rows)\n"
        "  w = [min(32, max((disp_w(r[i]) if i < len(r) else 0) for r in rows)) for i in range(nc)]\n"
        "  out = []\n"
        "  for idx, r in enumerate(rows):\n"
        "    out.append(' | '.join(pad_cjk((r[i] if i < len(r) else '')[:32], w[i]) for i in range(nc)))\n"
        "    if idx == 0: out.append('-+-'.join('-'*x for x in w))\n"
        "  return '\\n'.join(out)\n"
        "if ext == '.docx':\n"
        "  with zipfile.ZipFile(p) as z: root = ET.fromstring(z.read('word/document.xml'))\n"
        "  ns = {'w': 'http://schemas.openxmlformats.org/wordprocessingml/2006/main'}\n"
        "  lines = [''.join(t.text for t in par.findall('.//w:t', ns) if t.text) for par in root.findall('.//w:p', ns)]\n"
        "  print('\\n\\n'.join(l for l in lines if l) or '（空文档）')\n"
        "elif ext == '.odt':\n"
        "  with zipfile.ZipFile(p) as z: root = ET.fromstring(z.read('content.xml'))\n"
        "  lines = [''.join(e.itertext()).strip() for e in root.iter() if e.tag.split('}')[-1] in ('p','h')]\n"
        "  print('\\n\\n'.join(l for l in lines if l) or '（空文档）')\n"
        "elif ext == '.pptx':\n"
        "  with zipfile.ZipFile(p) as z:\n"
        "    slides = sorted(n for n in z.namelist() if n.startswith('ppt/slides/slide') and n.endswith('.xml'))\n"
        "    out = []\n"
        "    for i, n in enumerate(slides, 1):\n"
        "      r = ET.fromstring(z.read(n))\n"
        "      ts = [e.text.strip() for e in r.iter() if e.tag.endswith('}t') and e.text and e.text.strip()]\n"
        "      out.append(f'=== Slide {i} ===\\n' + ('\\n'.join(ts) if ts else '（无文本）'))\n"
        "    print('\\n\\n'.join(out) or '（空演示文稿）')\n"
        "elif ext == '.xlsx':\n"
        "  with zipfile.ZipFile(p) as z:\n"
        "    sh = []\n"
        "    if 'xl/sharedStrings.xml' in z.namelist():\n"
        "      sh = [''.join(si.itertext()) for si in ET.fromstring(z.read('xl/sharedStrings.xml'))]\n"
        "    sheets = sorted(n for n in z.namelist() if n.startswith('xl/worksheets/sheet') and n.endswith('.xml'))\n"
        "    out = []\n"
        "    for i, sn in enumerate(sheets[:5], 1):\n"
        "      rows = []\n"
        "      for rel in ET.fromstring(z.read(sn)).iter():\n"
        "        if not rel.tag.endswith('}row'): continue\n"
        "        rv = []\n"
        "        for c in rel:\n"
        "          if not c.tag.endswith('}c'): continue\n"
        "          v = next((ch for ch in c if ch.tag.endswith('}v')), None)\n"
        "          if v is None or v.text is None: rv.append('')\n"
        "          elif c.attrib.get('t') == 's': rv.append(sh[int(v.text)] if int(v.text) < len(sh) else v.text)\n"
        "          else: rv.append(v.text)\n"
        "        if any(rv): rows.append(rv)\n"
        "      out.append(f'=== Sheet {i} ===\\n' + fmt_tbl(rows))\n"
        "    print('\\n\\n'.join(out) or '（空工作簿）')\n"
        "else:\n"
        "  delim = '\\t' if ext == '.tsv' else ','\n"
        "  with p.open('r', encoding='utf-8', errors='replace', newline='') as f:\n"
        "    rows = [r for _, r in zip(range(151), csv.reader(f, delimiter=delim))]\n"
        "  print(fmt_tbl(rows))\n";

    const char *argv[] = {"python3", "-c", py_script, path, NULL};
    char *out = NULL;
    char *err_out = NULL;
    int status = 0;
    GError *err = NULL;
    gboolean ok = g_spawn_sync (NULL, (char **) argv, NULL, G_SPAWN_SEARCH_PATH,
                                NULL, NULL, &out, &err_out, &status, &err);

    char *ext = qv_get_ext_lower (path);
    gboolean tabular = (strcmp (ext, ".xlsx") == 0 || strcmp (ext, ".csv") == 0 || strcmp (ext, ".tsv") == 0);
    char *sz_str = qv_format_size (file_size);
    char *sub = g_strdup_printf ("%s  ·  %s", ext[0] ? ext + 1 : "doc", sz_str);

    if (ok && status == 0 && out) {
        qv_render_text_buffer (s, out, tabular, sub);
    } else {
        qv_show_status (s, "dialog-warning-symbolic", "文档解析失败",
                        err ? err->message : (err_out && *err_out ? err_out : "无法解析该文件"));
    }
    g_clear_error (&err);
    g_free (out);
    g_free (err_out);
    g_free (ext);
    g_free (sz_str);
    g_free (sub);
}

static void
qv_render_text (QvSession *s, const char *path, goffset file_size)
{
    GFile *gf = g_file_new_for_path (path);
    GError *err = NULL;
    GFileInputStream *in = g_file_read (gf, NULL, &err);
    g_object_unref (gf);
    if (!in) {
        qv_show_status (s, "dialog-error-symbolic", "读取失败", err ? err->message : "");
        g_clear_error (&err);
        return;
    }
    gsize cap = (gsize) MIN (file_size > 0 ? file_size : QV_MAX_TEXT_BYTES, QV_MAX_TEXT_BYTES);
    char *buf = g_malloc (cap + 1);
    gsize nread = 0;
    g_input_stream_read_all (G_INPUT_STREAM (in), buf, cap, &nread, NULL, NULL);
    buf[nread] = '\0';
    g_object_unref (in);

    char *valid = g_utf8_make_valid (buf, (gssize) nread);
    g_free (buf);
    int line_cnt = 1;
    for (const char *p = valid; *p; p++) {
        if (*p == '\n')
            line_cnt++;
    }
    s->current_lines = line_cnt;

    char *sz_str = qv_format_size (file_size);
    char *sub = g_strdup_printf ("文本  ·  %s", sz_str);
    qv_render_text_buffer (s, valid, TRUE, sub);
    g_free (valid);
    g_free (sz_str);
    g_free (sub);
}

/* ------------------------------------------------------------------------- */
/* Audio & Video Media Player (GtkMediaFile + GtkVideo + GtkMediaControls)   */
/* ------------------------------------------------------------------------- */

static char *
qv_format_time_sec (double sec_val)
{
    if (sec_val <= 0.0)
        return g_strdup ("0:00");
    int total_sec = (int) lround (sec_val);
    int mins = total_sec / 60;
    int secs = total_sec % 60;
    if (mins >= 60) {
        int hrs = mins / 60;
        mins = mins % 60;
        return g_strdup_printf ("%d:%02d:%02d", hrs, mins, secs);
    }
    return g_strdup_printf ("%d:%02d", mins, secs);
}

static void
qv_media_sync_play_icon (QvSession *s, gboolean playing)
{
    if (!s)
        return;
    const char *icon = playing ? "media-playback-pause-symbolic" : "media-playback-start-symbolic";
    if (s->media_play_btn)
        gtk_button_set_icon_name (GTK_BUTTON (s->media_play_btn), icon);
    if (s->media_bottom_play_btn)
        gtk_button_set_icon_name (GTK_BUTTON (s->media_bottom_play_btn), icon);
}

static void
qv_media_on_progress (double cur_sec, double dur_sec, gboolean playing, gpointer user_data)
{
    QvSession *s = (QvSession *) user_data;
    if (!s || !s->media_player)
        return;
    s->media_cur_sec = cur_sec;
    s->media_dur_sec = dur_sec;

    qv_media_sync_play_icon (s, playing);

    if (s->mpris)
        qv_mpris_update_playback (s->mpris, playing, cur_sec);
    if (s->media_cur_lbl) {
        char *cs = qv_format_time_sec (cur_sec);
        gtk_label_set_text (GTK_LABEL (s->media_cur_lbl), cs);
        g_free (cs);
    }
    if (s->media_dur_lbl) {
        char *ds = qv_format_time_sec (dur_sec);
        gtk_label_set_text (GTK_LABEL (s->media_dur_lbl), ds);
        g_free (ds);
    }
    if (s->media_scale && !s->media_seeking) {
        if (dur_sec > 0.0) {
            gtk_widget_set_sensitive (s->media_scale, TRUE);
            gtk_range_set_range (GTK_RANGE (s->media_scale), 0.0, dur_sec);
            gtk_range_set_value (GTK_RANGE (s->media_scale), CLAMP (cur_sec, 0.0, dur_sec));
        } else {
            gtk_widget_set_sensitive (s->media_scale, FALSE);
        }
    }
}

static gboolean
qv_media_on_change_value (GtkRange *range, GtkScrollType scroll, gdouble value, gpointer user_data)
{
    (void) range;
    (void) scroll;
    QvSession *s = (QvSession *) user_data;
    if (!s || !s->media_player)
        return FALSE;
    qv_media_player_seek (s->media_player, value);
    if (s->mpris)
        qv_mpris_emit_seeked (s->mpris, value);
    return FALSE;
}

static void
qv_media_toggle_play (QvSession *s)
{
    if (!s || !s->media_player)
        return;
    gboolean playing = qv_media_player_get_playing (s->media_player);
    qv_media_player_set_playing (s->media_player, !playing);
    qv_media_sync_play_icon (s, !playing);
}

static void
qv_media_on_play_clicked (GtkButton *btn, gpointer user_data)
{
    (void) btn;
    qv_media_toggle_play ((QvSession *) user_data);
}

static void
qv_media_on_mute_toggled (GtkToggleButton *btn, gpointer user_data)
{
    QvSession *s = (QvSession *) user_data;
    if (!s || !s->media_player)
        return;
    gboolean muted = gtk_toggle_button_get_active (btn);
    if (muted)
        gtk_widget_add_css_class (GTK_WIDGET (btn), "suggested-action");
    else
        gtk_widget_remove_css_class (GTK_WIDGET (btn), "suggested-action");
    qv_media_player_set_muted (s->media_player, muted);
    if (s->mpris)
        qv_mpris_update_muted (s->mpris, muted);
    gtk_button_set_icon_name (GTK_BUTTON (btn),
                              muted ? "audio-volume-muted-symbolic" : "audio-volume-high-symbolic");
}

static void
qv_media_on_loop_toggled (GtkToggleButton *btn, gpointer user_data)
{
    QvSession *s = (QvSession *) user_data;
    if (!s || !s->media_player)
        return;
    gboolean active = gtk_toggle_button_get_active (btn);
    if (active)
        gtk_widget_add_css_class (GTK_WIDGET (btn), "suggested-action");
    else
        gtk_widget_remove_css_class (GTK_WIDGET (btn), "suggested-action");
    qv_media_player_set_loop (s->media_player, active);
    if (s->mpris)
        qv_mpris_update_loop (s->mpris, active);
}

static void
qv_mpris_cb_play_pause (gpointer d) {
    QvSession *s = (QvSession *) d;
    qv_media_toggle_play (s);
    if (s && s->mpris && s->media_player)
        qv_mpris_update_playback (s->mpris, qv_media_player_get_playing (s->media_player), s->media_cur_sec);
}
static void
qv_mpris_cb_play (gpointer d) {
    QvSession *s = (QvSession *) d;
    if (s && s->media_player) {
        qv_media_player_set_playing (s->media_player, TRUE);
        qv_media_sync_play_icon (s, TRUE);
        if (s->mpris)
            qv_mpris_update_playback (s->mpris, TRUE, s->media_cur_sec);
    }
}
static void
qv_mpris_cb_pause (gpointer d) {
    QvSession *s = (QvSession *) d;
    if (s && s->media_player) {
        qv_media_player_set_playing (s->media_player, FALSE);
        qv_media_sync_play_icon (s, FALSE);
        if (s->mpris)
            qv_mpris_update_playback (s->mpris, FALSE, s->media_cur_sec);
    }
}
static void
qv_mpris_cb_stop (gpointer d) {
    QvSession *s = (QvSession *) d;
    if (s && s->media_player) {
        qv_media_player_set_playing (s->media_player, FALSE);
        qv_media_player_seek (s->media_player, 0.0);
        qv_media_sync_play_icon (s, FALSE);
        if (s->mpris)
            qv_mpris_update_playback (s->mpris, FALSE, 0.0);
    }
}
static void
qv_mpris_cb_next (gpointer d) { qv_navigate ((QvSession *) d, 1); }
static void
qv_mpris_cb_prev (gpointer d) { qv_navigate ((QvSession *) d, -1); }
static void
qv_mpris_cb_seek_delta (gint64 offset_us, gpointer d) {
    QvSession *s = (QvSession *) d;
    if (s && s->media_player) {
        double target = MAX (0.0, s->media_cur_sec + (double) offset_us / 1000000.0);
        qv_media_player_seek (s->media_player, target);
        if (s->mpris) qv_mpris_emit_seeked (s->mpris, target);
    }
}
static void
qv_mpris_cb_set_pos (gint64 pos_us, gpointer d) {
    QvSession *s = (QvSession *) d;
    if (s && s->media_player) {
        double target = MAX (0.0, (double) pos_us / 1000000.0);
        qv_media_player_seek (s->media_player, target);
        if (s->mpris) qv_mpris_emit_seeked (s->mpris, target);
    }
}
static void
qv_mpris_cb_set_loop (gboolean loop, gpointer d) {
    QvSession *s = (QvSession *) d;
    if (s && s->media_loop_btn)
        gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (s->media_loop_btn), loop);
}
static void
qv_mpris_cb_set_muted (gboolean muted, gpointer d) {
    QvSession *s = (QvSession *) d;
    if (s && s->media_mute_btn)
        gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (s->media_mute_btn), muted);
}
static void
qv_mpris_cb_raise (gpointer d) {
    QvSession *s = (QvSession *) d;
    if (s && s->dialog) {
        GtkWindow *win = qv_find_active_nautilus_window ();
        if (win) gtk_window_present (win);
    }
}

static void
qv_media_seek_delta (QvSession *s, gint64 delta_sec)
{
    if (!s || !s->media_player)
        return;
    double target = s->media_cur_sec + (double) delta_sec;
    qv_media_player_seek (s->media_player, target);
}

static void
qv_video_draw_cb (GtkDrawingArea *area, cairo_t *cr, int width, int height, gpointer user_data)
{
    (void) area;
    QvSession *s = (QvSession *) user_data;
    if (!s || !s->vid_surface || s->vid_w <= 0 || s->vid_h <= 0)
        return;
    double scale = 1.0;
    double ox = 0.0;
    double oy = 0.0;
    if (s->vid_fit) {
        double sx = (double) width / (double) s->vid_w;
        double sy = (double) height / (double) s->vid_h;
        scale = MIN (sx, sy);
        ox = ((double) width - (double) s->vid_w * scale) * 0.5;
        oy = ((double) height - (double) s->vid_h * scale) * 0.5;
    } else {
        scale = s->vid_zoom;
        qv_clamp_pan (&s->vid_pan_x, &s->vid_pan_y, (double) width, (double) height,
                      (double) s->vid_w * scale, (double) s->vid_h * scale);
        ox = s->vid_pan_x;
        oy = s->vid_pan_y;
    }

    cairo_save (cr);
    cairo_translate (cr, ox, oy);
    cairo_scale (cr, scale, scale);
    cairo_set_source_surface (cr, s->vid_surface, 0.0, 0.0);
    cairo_pattern_set_filter (cairo_get_source (cr), CAIRO_FILTER_BILINEAR);
    cairo_paint (cr);
    cairo_restore (cr);
}

static void
qv_on_video_frame (GBytes *bgra_bytes, int w, int h, int stride, gpointer user_data)
{
    QvSession *s = (QvSession *) user_data;
    if (!s || !s->vid_area || !bgra_bytes || w <= 0 || h <= 0)
        return;
    gsize sz = 0;
    const guint8 *src = g_bytes_get_data (bgra_bytes, &sz);
    if (!src)
        return;
    if (!s->vid_surface ||
        cairo_image_surface_get_width (s->vid_surface) != w ||
        cairo_image_surface_get_height (s->vid_surface) != h) {
        g_clear_pointer (&s->vid_surface, cairo_surface_destroy);
        s->vid_surface = cairo_image_surface_create (CAIRO_FORMAT_ARGB32, w, h);
    }
    cairo_surface_flush (s->vid_surface);
    guint8 *dst = cairo_image_surface_get_data (s->vid_surface);
    int dst_stride = cairo_image_surface_get_stride (s->vid_surface);
    int copy_bytes = MIN (stride, dst_stride);
    for (int y = 0; y < h; y++) {
        memcpy (dst + y * dst_stride, src + y * stride, (size_t) copy_bytes);
    }
    cairo_surface_mark_dirty (s->vid_surface);
    gtk_widget_queue_draw (s->vid_area);
}

static void
qv_video_update_view (QvSession *s)
{
    if (!s || !s->vid_area)
        return;
    gtk_widget_queue_draw (s->vid_area);
}

static void
qv_video_zoom_by_anchored (QvSession *s, double factor, gboolean around_pointer)
{
    qv_start_smooth_zoom (s, factor, around_pointer);
}

static void
qv_video_zoom_by (QvSession *s, double factor)
{
    qv_start_smooth_zoom (s, factor, FALSE);
}

static void
qv_video_reset_fit (QvSession *s)
{
    if (!s || s->kind != QV_KIND_VIDEO)
        return;
    s->vid_fit = TRUE;
    s->vid_zoom = 1.0;
    qv_video_update_view (s);
}

static void
qv_on_vid_zoom_out (GtkButton *b, gpointer d) { (void) b; qv_video_zoom_by ((QvSession *) d, 1.0 / 1.25); }
static void
qv_on_vid_fit (GtkButton *b, gpointer d) { (void) b; qv_video_reset_fit ((QvSession *) d); }
static void
qv_on_vid_zoom_in (GtkButton *b, gpointer d) { (void) b; qv_video_zoom_by ((QvSession *) d, 1.25); }

static void
qv_render_media (QvSession *s, const char *path, goffset file_size, gboolean is_video)
{
    GtkWidget *root_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand (root_box, TRUE);
    gtk_widget_set_vexpand (root_box, TRUE);

    GtkWidget *audio_meta_lbl = NULL;
    if (is_video) {
        GtkWidget *area = gtk_drawing_area_new ();
        gtk_widget_set_hexpand (area, TRUE);
        gtk_widget_set_vexpand (area, TRUE);
        gtk_drawing_area_set_draw_func (GTK_DRAWING_AREA (area), qv_video_draw_cb, s, NULL);
        qv_attach_canvas_middle_drag (area, s);
        s->vid_area = area;
        s->vid_fit = TRUE;
        s->vid_zoom = 1.0;
        s->active_scroll = NULL;
        gtk_box_append (GTK_BOX (root_box), area);
    } else {
        GtkWidget *center = gtk_box_new (GTK_ORIENTATION_VERTICAL, 14);
        gtk_widget_set_valign (center, GTK_ALIGN_CENTER);
        gtk_widget_set_halign (center, GTK_ALIGN_CENTER);
        gtk_widget_set_vexpand (center, TRUE);
        gtk_widget_set_margin_top (center, 20);
        gtk_widget_set_margin_bottom (center, 12);
        gtk_widget_set_margin_start (center, 28);
        gtk_widget_set_margin_end (center, 28);

        GtkWidget *icon = gtk_image_new_from_icon_name ("audio-x-generic-symbolic");
        gtk_image_set_pixel_size (GTK_IMAGE (icon), 88);
        gtk_widget_add_css_class (icon, "dim-label");
        gtk_box_append (GTK_BOX (center), icon);

        char *base = g_path_get_basename (path);
        GtkWidget *name_lbl = gtk_label_new (base);
        glong char_len = g_utf8_strlen (base, -1);
        double font_scale = 1.35;
        if (char_len > 48)
            font_scale = 0.85;
        else if (char_len > 30)
            font_scale = 0.98;
        else if (char_len > 18)
            font_scale = 1.15;

        PangoAttrList *attrs = pango_attr_list_new ();
        pango_attr_list_insert (attrs, pango_attr_weight_new (PANGO_WEIGHT_BOLD));
        pango_attr_list_insert (attrs, pango_attr_scale_new (font_scale));
        gtk_label_set_attributes (GTK_LABEL (name_lbl), attrs);
        pango_attr_list_unref (attrs);

        gtk_label_set_wrap (GTK_LABEL (name_lbl), TRUE);
        gtk_label_set_lines (GTK_LABEL (name_lbl), 2);
        gtk_label_set_ellipsize (GTK_LABEL (name_lbl), PANGO_ELLIPSIZE_MIDDLE);
        gtk_label_set_max_width_chars (GTK_LABEL (name_lbl), 38);
        gtk_label_set_justify (GTK_LABEL (name_lbl), GTK_JUSTIFY_CENTER);
        gtk_box_append (GTK_BOX (center), name_lbl);
        g_free (base);

        audio_meta_lbl = gtk_label_new ("");
        gtk_widget_add_css_class (audio_meta_lbl, "dim-label");
        gtk_box_append (GTK_BOX (center), audio_meta_lbl);

        gtk_box_append (GTK_BOX (root_box), center);
    }

    char *err_msg = NULL;
    QvMediaPlayer *mp = qv_media_player_new (
        path, is_video, is_video ? qv_on_video_frame : NULL, qv_media_on_progress, s, &err_msg);
    if (!mp) {
        qv_show_status (s, "dialog-error-symbolic", "媒体加载失败",
                        err_msg ? err_msg : "无法解码该媒体文件");
        g_free (err_msg);
        return;
    }
    s->media_player = mp;
    if (is_video)
        qv_media_player_get_video_size (mp, &s->vid_w, &s->vid_h);
    double dur = qv_media_player_get_duration (mp);
    s->media_dur_sec = dur;

    QvMprisCallbacks mpris_cbs = {
        .on_play_pause = qv_mpris_cb_play_pause,
        .on_play = qv_mpris_cb_play,
        .on_pause = qv_mpris_cb_pause,
        .on_stop = qv_mpris_cb_stop,
        .on_next = qv_mpris_cb_next,
        .on_prev = qv_mpris_cb_prev,
        .on_seek_delta = qv_mpris_cb_seek_delta,
        .on_set_position = qv_mpris_cb_set_pos,
        .on_set_loop = qv_mpris_cb_set_loop,
        .on_set_muted = qv_mpris_cb_set_muted,
        .on_raise = qv_mpris_cb_raise,
    };
    s->mpris = qv_mpris_new (&mpris_cbs, s);
    char *mtitle = g_path_get_basename (path);
    char *muri = g_filename_to_uri (path, NULL, NULL);
    qv_mpris_set_media (s->mpris, mtitle, NULL, muri, dur);
    g_free (mtitle);
    g_free (muri);

    int sr = 0, ch = 0;
    qv_media_player_get_audio_info (mp, &sr, &ch);
    if (audio_meta_lbl) {
        char *ext = qv_get_ext_lower (path);
        char *sz_str = qv_format_size (file_size);
        char *meta = sr > 0
            ? g_strdup_printf ("%s 音频  ·  %.1f kHz  ·  %s", ext[0] ? ext + 1 : "audio", sr / 1000.0, sz_str)
            : g_strdup_printf ("%s 音频  ·  %s", ext[0] ? ext + 1 : "audio", sz_str);
        gtk_label_set_text (GTK_LABEL (audio_meta_lbl), meta);
        g_free (ext);
        g_free (sz_str);
        g_free (meta);
    }

    /* Custom bottom control bar with explicit current time + seek bar + total duration */
    GtkWidget *bar = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_add_css_class (bar, "toolbar");
    gtk_widget_set_margin_start (bar, 16);
    gtk_widget_set_margin_end (bar, 16);
    gtk_widget_set_margin_top (bar, 6);
    gtk_widget_set_margin_bottom (bar, 14);

    GtkWidget *b_play = gtk_button_new_from_icon_name ("media-playback-pause-symbolic");
    gtk_widget_add_css_class (b_play, "flat");
    gtk_widget_set_tooltip_text (b_play, "播放/暂停 (K)");
    g_signal_connect (b_play, "clicked", G_CALLBACK (qv_media_on_play_clicked), s);
    s->media_bottom_play_btn = b_play;

    GtkWidget *cur_lbl = gtk_label_new ("0:00");
    gtk_widget_add_css_class (cur_lbl, "numeric");
    gtk_widget_add_css_class (cur_lbl, "dim-label");
    s->media_cur_lbl = cur_lbl;

    GtkWidget *scale = gtk_scale_new_with_range (
        GTK_ORIENTATION_HORIZONTAL, 0.0, dur > 0.0 ? dur : 1.0, 0.1);
    gtk_scale_set_draw_value (GTK_SCALE (scale), FALSE);
    gtk_widget_set_hexpand (scale, TRUE);
    gtk_widget_set_sensitive (scale, dur > 0.0);
    g_signal_connect (scale, "change-value", G_CALLBACK (qv_media_on_change_value), s);
    s->media_scale = scale;

    char *dur_str = qv_format_time_sec (dur);
    GtkWidget *dur_lbl = gtk_label_new (dur_str);
    g_free (dur_str);
    gtk_widget_add_css_class (dur_lbl, "numeric");
    gtk_widget_add_css_class (dur_lbl, "dim-label");
    s->media_dur_lbl = dur_lbl;

    gtk_box_append (GTK_BOX (bar), b_play);
    gtk_box_append (GTK_BOX (bar), cur_lbl);
    gtk_box_append (GTK_BOX (bar), scale);
    gtk_box_append (GTK_BOX (bar), dur_lbl);
    gtk_box_append (GTK_BOX (root_box), bar);

    adw_bin_set_child (s->content_bin, root_box);

    s->media_play_btn = NULL;

    GtkWidget *loop_btn = gtk_toggle_button_new ();
    gtk_button_set_icon_name (GTK_BUTTON (loop_btn), "media-playlist-repeat-symbolic");
    gtk_widget_set_tooltip_text (loop_btn, "循环播放 (L)");
    g_signal_connect (loop_btn, "toggled", G_CALLBACK (qv_media_on_loop_toggled), s);
    s->media_loop_btn = loop_btn;

    GtkWidget *mute_btn = gtk_toggle_button_new ();
    gtk_button_set_icon_name (GTK_BUTTON (mute_btn), "audio-volume-high-symbolic");
    gtk_widget_set_tooltip_text (mute_btn, "静音 (M)");
    g_signal_connect (mute_btn, "toggled", G_CALLBACK (qv_media_on_mute_toggled), s);
    s->media_mute_btn = mute_btn;

    gtk_box_append (GTK_BOX (s->extra_box), loop_btn);
    gtk_box_append (GTK_BOX (s->extra_box), mute_btn);
    if (is_video) {
        GtkWidget *vb_out = gtk_button_new_from_icon_name ("zoom-out-symbolic");
        gtk_widget_set_tooltip_text (vb_out, "缩小 (- / Ctrl+滚轮)");
        g_signal_connect (vb_out, "clicked", G_CALLBACK (qv_on_vid_zoom_out), s);

        GtkWidget *vb_fit = gtk_button_new_from_icon_name ("zoom-fit-best-symbolic");
        gtk_widget_set_tooltip_text (vb_fit, "适应窗口 (0)");
        g_signal_connect (vb_fit, "clicked", G_CALLBACK (qv_on_vid_fit), s);

        GtkWidget *vb_in = gtk_button_new_from_icon_name ("zoom-in-symbolic");
        gtk_widget_set_tooltip_text (vb_in, "放大 (+ / Ctrl+滚轮)");
        g_signal_connect (vb_in, "clicked", G_CALLBACK (qv_on_vid_zoom_in), s);

        gtk_box_append (GTK_BOX (s->extra_box), vb_out);
        gtk_box_append (GTK_BOX (s->extra_box), vb_fit);
        gtk_box_append (GTK_BOX (s->extra_box), vb_in);
    }

    char *sz_str = qv_format_size (file_size);
    char *dur_sub = qv_format_time_sec (dur);
    char *sub = NULL;
    if (is_video && s->vid_w > 0 && s->vid_h > 0) {
        sub = sr > 0
            ? g_strdup_printf ("视频  ·  %d×%d  ·  %s  ·  %.1f kHz  ·  %s", s->vid_w, s->vid_h, dur_sub, sr / 1000.0, sz_str)
            : g_strdup_printf ("视频  ·  %d×%d  ·  %s  ·  %s", s->vid_w, s->vid_h, dur_sub, sz_str);
    } else {
        sub = sr > 0
            ? g_strdup_printf ("%s  ·  %s  ·  %.1f kHz  ·  %s", is_video ? "视频" : "音频", dur_sub, sr / 1000.0, sz_str)
            : g_strdup_printf ("%s  ·  %s  ·  %s", is_video ? "视频" : "音频", dur_sub, sz_str);
    }
    adw_window_title_set_subtitle (s->title_widget, sub);
    g_free (sz_str);
    g_free (dur_sub);
    g_free (sub);
}

/* ------------------------------------------------------------------------- */
/* Directory Sibling Navigation & Session Management                         */
/* ------------------------------------------------------------------------- */

static int
qv_cmp_str_ptr (gconstpointer a, gconstpointer b)
{
    const char *sa = *(const char *const *) a;
    const char *sb = *(const char *const *) b;
    return g_ascii_strcasecmp (sa, sb);
}

static void
qv_refresh_siblings (QvSession *s, const char *path)
{
    if (s->siblings) {
        g_ptr_array_free (s->siblings, TRUE);
        s->siblings = NULL;
    }
    s->siblings = g_ptr_array_new_with_free_func (g_free);
    s->sibling_index = -1;

    char *dir_path = g_path_get_dirname (path);
    GDir *dir = g_dir_open (dir_path, 0, NULL);
    if (dir) {
        const char *name;
        while ((name = g_dir_read_name (dir)) != NULL) {
            if (name[0] == '.')
                continue;
            char *full = g_build_filename (dir_path, name, NULL);
            if (g_file_test (full, G_FILE_TEST_IS_REGULAR))
                g_ptr_array_add (s->siblings, full);
            else
                g_free (full);
        }
        g_dir_close (dir);
    }
    g_free (dir_path);
    g_ptr_array_sort (s->siblings, qv_cmp_str_ptr);

    for (guint i = 0; i < s->siblings->len; i++) {
        if (strcmp ((const char *) g_ptr_array_index (s->siblings, i), path) == 0) {
            s->sibling_index = (int) i;
            break;
        }
    }
    gboolean can_nav = (s->siblings->len > 1 && s->sibling_index >= 0);
    gtk_widget_set_sensitive (s->prev_btn, can_nav);
    gtk_widget_set_sensitive (s->next_btn, can_nav);
}

static void
qv_navigate (QvSession *s, int delta)
{
    if (!s || !s->siblings || s->siblings->len <= 1 || s->sibling_index < 0)
        return;
    int n = (int) s->siblings->len;
    int next_idx = (s->sibling_index + delta + n) % n;
    char *target = g_strdup ((const char *) g_ptr_array_index (s->siblings, next_idx));
    qv_session_load_path (s, target);
    g_free (target);
}

static void
qv_open_external (QvSession *s)
{
    if (!s || !s->current_path)
        return;
    char *uri = g_filename_to_uri (s->current_path, NULL, NULL);
    if (uri) {
        g_app_info_launch_default_for_uri (uri, NULL, NULL);
        g_free (uri);
        if (s->dialog)
            adw_dialog_close (s->dialog);
    }
}

static void
qv_info_add_row (GtkGrid *grid, int *row, const char *key, const char *val)
{
    GtkWidget *k = gtk_label_new (key);
    gtk_label_set_xalign (GTK_LABEL (k), 0.0f);
    gtk_widget_add_css_class (k, "dim-label");

    GtkWidget *v = gtk_label_new (val ? val : "-");
    gtk_label_set_xalign (GTK_LABEL (v), 0.0f);
    gtk_label_set_selectable (GTK_LABEL (v), TRUE);
    gtk_label_set_wrap (GTK_LABEL (v), TRUE);
    gtk_label_set_max_width_chars (GTK_LABEL (v), 36);

    gtk_grid_attach (grid, k, 0, *row, 1, 1);
    gtk_grid_attach (grid, v, 1, *row, 1, 1);
    (*row)++;
}

static void
qv_populate_info_popover (QvSession *s)
{
    if (!s || !s->info_popover || !s->current_path)
        return;

    GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_margin_top (box, 12);
    gtk_widget_set_margin_bottom (box, 12);
    gtk_widget_set_margin_start (box, 14);
    gtk_widget_set_margin_end (box, 14);

    GtkWidget *hdr = gtk_label_new ("文件详细信息");
    gtk_label_set_xalign (GTK_LABEL (hdr), 0.0f);
    gtk_widget_add_css_class (hdr, "heading");
    gtk_box_append (GTK_BOX (box), hdr);

    GtkWidget *grid = gtk_grid_new ();
    gtk_grid_set_column_spacing (GTK_GRID (grid), 14);
    gtk_grid_set_row_spacing (GTK_GRID (grid), 6);
    int row = 0;

    char *base = g_path_get_basename (s->current_path);
    char *dir = g_path_get_dirname (s->current_path);
    char *sz_str = qv_format_size (s->current_size);
    char *sz_full = g_strdup_printf ("%s (%" G_GOFFSET_FORMAT " 字节)", sz_str, s->current_size);

    char *mtime_str = g_strdup ("未知");
    if (s->current_mtime > 0) {
        GDateTime *dt = g_date_time_new_from_unix_local (s->current_mtime);
        if (dt) {
            g_free (mtime_str);
            mtime_str = g_date_time_format (dt, "%Y-%m-%d %H:%M:%S");
            g_date_time_unref (dt);
        }
    }

    qv_info_add_row (GTK_GRID (grid), &row, "名称", base);
    qv_info_add_row (GTK_GRID (grid), &row, "位置", dir);
    qv_info_add_row (GTK_GRID (grid), &row, "大小", sz_full);
    qv_info_add_row (GTK_GRID (grid), &row, "MIME 类型", s->current_mime ? s->current_mime : "未知");
    qv_info_add_row (GTK_GRID (grid), &row, "修改日期", mtime_str);

    /* File-type-specific important info */
    if (s->kind == QV_KIND_IMAGE && s->img_w > 0 && s->img_h > 0) {
        double mpix = ((double) s->img_w * (double) s->img_h) / 1000000.0;
        const char *tier = qv_image_clarity_tier (s->img_w, s->img_h);
        char *res = g_strdup_printf ("%d × %d px (%.2f MP · %s)", s->img_w, s->img_h, mpix, tier);
        qv_info_add_row (GTK_GRID (grid), &row, "图片清晰度", res);
        g_free (res);
    } else if (s->kind == QV_KIND_VIDEO) {
        if (s->vid_w > 0 && s->vid_h > 0) {
            char *res = g_strdup_printf ("%d × %d px", s->vid_w, s->vid_h);
            qv_info_add_row (GTK_GRID (grid), &row, "视频分辨率", res);
            g_free (res);
        }
        char *dur = qv_format_time_sec (s->media_dur_sec);
        qv_info_add_row (GTK_GRID (grid), &row, "总时长", dur);
        g_free (dur);
        if (s->mpris) {
        qv_mpris_free (s->mpris);
        s->mpris = NULL;
    }
    if (s->media_player) {
            int sr = 0, ch = 0;
            qv_media_player_get_audio_info (s->media_player, &sr, &ch);
            if (sr > 0) {
                char *sr_str = g_strdup_printf ("%d Hz (%.1f kHz · %d 声道)", sr, sr / 1000.0, ch);
                qv_info_add_row (GTK_GRID (grid), &row, "音频采样率", sr_str);
                g_free (sr_str);
            }
        }
    } else if (s->kind == QV_KIND_AUDIO) {
        char *dur = qv_format_time_sec (s->media_dur_sec);
        qv_info_add_row (GTK_GRID (grid), &row, "音频时长", dur);
        g_free (dur);
        if (s->mpris) {
        qv_mpris_free (s->mpris);
        s->mpris = NULL;
    }
    if (s->media_player) {
            int sr = 0, ch = 0;
            qv_media_player_get_audio_info (s->media_player, &sr, &ch);
            if (sr > 0) {
                char *sr_str = g_strdup_printf ("%d Hz (%.1f kHz · %d 声道)", sr, sr / 1000.0, ch);
                qv_info_add_row (GTK_GRID (grid), &row, "采样率", sr_str);
                g_free (sr_str);
            }
        }
    } else if (s->kind == QV_KIND_PDF && s->pdf_doc) {
        char *pages = g_strdup_printf ("%d 页", poppler_document_get_n_pages (s->pdf_doc));
        qv_info_add_row (GTK_GRID (grid), &row, "PDF 页数", pages);
        g_free (pages);
    } else if ((s->kind == QV_KIND_MARKDOWN || s->kind == QV_KIND_TEXT) && s->current_lines > 0) {
        char *lines = g_strdup_printf ("%d 行", s->current_lines);
        qv_info_add_row (GTK_GRID (grid), &row, "文本行数", lines);
        g_free (lines);
    } else if (s->kind == QV_KIND_OFFICE) {
        char *ext = qv_get_ext_lower (s->current_path);
        qv_info_add_row (GTK_GRID (grid), &row, "文档格式", ext[0] ? ext + 1 : "Office");
        g_free (ext);
    }

    gtk_box_append (GTK_BOX (box), grid);
    gtk_popover_set_child (GTK_POPOVER (s->info_popover), box);

    g_free (base);
    g_free (dir);
    g_free (sz_str);
    g_free (sz_full);
    g_free (mtime_str);
}

static void
qv_on_info_popover_show (GtkWidget *popover, gpointer user_data)
{
    (void) popover;
    qv_populate_info_popover ((QvSession *) user_data);
}

static void
qv_session_load_path (QvSession *s, const char *path)
{
    qv_session_clear_renderer_state (s);
    qv_clear_extra_controls (s);

    g_free (s->current_path);
    s->current_path = g_strdup (path);
    qv_refresh_siblings (s, path);

    char *base = g_path_get_basename (path);
    adw_window_title_set_title (s->title_widget, base);
    adw_dialog_set_title (s->dialog, base);
    g_free (base);

    if (!g_file_test (path, G_FILE_TEST_EXISTS)) {
        adw_window_title_set_subtitle (s->title_widget, "");
        qv_show_status (s, "dialog-error-symbolic", "文件不存在", path);
        return;
    }
    if (g_file_test (path, G_FILE_TEST_IS_DIR)) {
        adw_window_title_set_subtitle (s->title_widget, "文件夹");
        qv_show_status (s, "folder-symbolic", adw_dialog_get_title (s->dialog), "按 Enter 打开文件夹");
        return;
    }

    GFile *gf = g_file_new_for_path (path);
    GFileInfo *fi = g_file_query_info (
        gf,
        G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE "," G_FILE_ATTRIBUTE_STANDARD_SIZE "," G_FILE_ATTRIBUTE_TIME_MODIFIED,
        G_FILE_QUERY_INFO_NONE, NULL, NULL);
    g_object_unref (gf);

    const char *ctype = fi ? g_file_info_get_content_type (fi) : NULL;
    char *mime = ctype ? g_content_type_get_mime_type (ctype) : NULL;
    goffset fsize = fi ? g_file_info_get_size (fi) : 0;
    gint64 mtime = fi ? (gint64) g_file_info_get_attribute_uint64 (fi, G_FILE_ATTRIBUTE_TIME_MODIFIED) : 0;
    g_clear_object (&fi);

    g_free (s->current_mime);
    s->current_mime = g_strdup (mime);
    s->current_size = fsize;
    s->current_mtime = mtime;

    s->kind = qv_detect_kind (path, mime);
    switch (s->kind) {
    case QV_KIND_IMAGE:
        qv_render_image (s, path);
        break;
    case QV_KIND_VIDEO:
        qv_render_media (s, path, fsize, TRUE);
        break;
    case QV_KIND_AUDIO:
        qv_render_media (s, path, fsize, FALSE);
        break;
    case QV_KIND_PDF:
        qv_render_pdf (s, path);
        break;
    case QV_KIND_MARKDOWN:
        qv_render_markdown (s, path, fsize);
        break;
    case QV_KIND_OFFICE:
        qv_render_office (s, path, fsize);
        break;
    case QV_KIND_TEXT:
        qv_render_text (s, path, fsize);
        break;
    default: {
        char *sz_str = qv_format_size (fsize);
        char *sub = g_strdup_printf ("%s  ·  %s", mime ? mime : "未知类型", sz_str);
        adw_window_title_set_subtitle (s->title_widget, sub);
        char *desc = g_strdup_printf ("类型：%s\n大小：%s\n\n按 Enter 用默认应用打开",
                                      mime ? mime : "未知", sz_str);
        qv_show_status (s, "application-x-executable-symbolic", adw_dialog_get_title (s->dialog), desc);
        g_free (sz_str);
        g_free (sub);
        g_free (desc);
        break;
    }
    }
    g_free (mime);
}

static void
qv_on_prev_clicked (GtkButton *b, gpointer d) { (void) b; qv_navigate ((QvSession *) d, -1); }
static void
qv_on_next_clicked (GtkButton *b, gpointer d) { (void) b; qv_navigate ((QvSession *) d, 1); }

static gboolean
qv_on_header_scroll_event (GtkEventControllerScroll *ctrl, double dx, double dy, gpointer user_data)
{
    (void) ctrl;
    (void) dx;
    QvSession *s = (QvSession *) user_data;
    if (!s || fabs (dy) < 0.01)
        return FALSE;
    gint64 now = g_get_monotonic_time ();
    if (now - s->last_scroll_nav_us >= 180000) {
        s->last_scroll_nav_us = now;
        qv_navigate (s, dy > 0 ? 1 : -1);
    }
    return TRUE;
}

static void
qv_on_pointer_motion (GtkEventControllerMotion *ctrl, double x, double y, gpointer user_data)
{
    (void) ctrl;
    QvSession *s = (QvSession *) user_data;
    if (!s)
        return;
    s->pointer_x = x;
    s->pointer_y = y;
    s->has_pointer = TRUE;
}

static gboolean
qv_on_scroll_event (GtkEventControllerScroll *ctrl, double dx, double dy, gpointer user_data)
{
    (void) dx;
    QvSession *s = (QvSession *) user_data;
    if (!s || fabs (dy) < 0.01)
        return FALSE;

    GdkModifierType mods = gtk_event_controller_get_current_event_state (GTK_EVENT_CONTROLLER (ctrl));
    if (mods & GDK_CONTROL_MASK) {
        double clamped_dy = CLAMP (dy, -2.5, 2.5);
        double factor = pow (1.14, -clamped_dy);
        if (s->kind == QV_KIND_IMAGE) {
            qv_image_zoom_by_anchored (s, factor, TRUE);
            return TRUE;
        }
        if (s->kind == QV_KIND_VIDEO) {
            qv_video_zoom_by_anchored (s, factor, TRUE);
            return TRUE;
        }
        if (s->kind == QV_KIND_PDF) {
            double old_z = s->pdf_zoom;
            double new_z = CLAMP (old_z * factor, 0.5, 3.0);
            qv_pdf_update_zoom (s, new_z);
            if (s->active_scroll && s->has_pointer && old_z > 0.0) {
                GtkScrolledWindow *sw = GTK_SCROLLED_WINDOW (s->active_scroll);
                GtkAdjustment *ha = gtk_scrolled_window_get_hadjustment (sw);
                GtkAdjustment *va = gtk_scrolled_window_get_vadjustment (sw);
                double ox = ha ? gtk_adjustment_get_value (ha) : 0.0;
                double oy = va ? gtk_adjustment_get_value (va) : 0.0;
                double px = 0.0, py = 0.0;
                if (gtk_widget_translate_coordinates (GTK_WIDGET (s->content_bin), s->active_scroll,
                                                      s->pointer_x, s->pointer_y, &px, &py)) {
                    QvScrollTarget *st = g_new0 (QvScrollTarget, 1);
                    st->scroll = sw;
                    st->target_h = MAX (0.0, (ox + px) * (new_z / old_z) - px);
                    st->target_v = MAX (0.0, (oy + py) * (new_z / old_z) - py);
                    g_idle_add_full (G_PRIORITY_DEFAULT_IDLE, qv_apply_scroll_target_idle, st, NULL);
                }
            }
            return TRUE;
        }
        return FALSE;
    }

    /* Normal scroll (no Ctrl): switch prev/next file when fit; scroll canvas when zoomed */
    if (s->kind == QV_KIND_IMAGE && !s->img_fit && s->img_area) {
        int vw = gtk_widget_get_width (s->img_area);
        int vh = gtk_widget_get_height (s->img_area);
        double cw = (double) s->img_w * s->img_zoom;
        double ch = (double) s->img_h * s->img_zoom;
        if (cw > vw || ch > vh) {
            s->img_pan_x -= dx * 48.0;
            s->img_pan_y -= dy * 48.0;
            qv_clamp_pan (&s->img_pan_x, &s->img_pan_y, (double) vw, (double) vh, cw, ch);
            gtk_widget_queue_draw (s->img_area);
            return TRUE;
        }
    } else if (s->kind == QV_KIND_VIDEO && !s->vid_fit && s->vid_area) {
        int vw = gtk_widget_get_width (s->vid_area);
        int vh = gtk_widget_get_height (s->vid_area);
        double cw = (double) s->vid_w * s->vid_zoom;
        double ch = (double) s->vid_h * s->vid_zoom;
        if (cw > vw || ch > vh) {
            s->vid_pan_x -= dx * 48.0;
            s->vid_pan_y -= dy * 48.0;
            qv_clamp_pan (&s->vid_pan_x, &s->vid_pan_y, (double) vw, (double) vh, cw, ch);
            gtk_widget_queue_draw (s->vid_area);
            return TRUE;
        }
    }

    gboolean should_switch = FALSE;
    if (s->kind == QV_KIND_IMAGE)
        should_switch = TRUE;
    else if (s->kind == QV_KIND_VIDEO)
        should_switch = TRUE;
    else if (s->kind == QV_KIND_AUDIO || s->kind == QV_KIND_UNKNOWN)
        should_switch = TRUE;

    if (should_switch) {
        gint64 now = g_get_monotonic_time ();
        if (now - s->last_scroll_nav_us >= 180000) {
            s->last_scroll_nav_us = now;
            qv_navigate (s, dy > 0 ? 1 : -1);
        }
        return TRUE;
    }
    return FALSE;
}

static gboolean
qv_on_key_pressed (GtkEventControllerKey *ctrl, guint keyval, guint keycode, GdkModifierType state, gpointer user_data)
{
    (void) ctrl;
    (void) keycode;
    (void) state;
    QvSession *s = (QvSession *) user_data;
    if (!s || !s->dialog)
        return FALSE;

    if (keyval == GDK_KEY_Escape || keyval == GDK_KEY_space) {
        adw_dialog_close (s->dialog);
        return TRUE;
    }
    if (keyval == GDK_KEY_Left) {
        qv_navigate (s, -1);
        return TRUE;
    }
    if (keyval == GDK_KEY_Right) {
        qv_navigate (s, 1);
        return TRUE;
    }
    if (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter) {
        qv_open_external (s);
        return TRUE;
    }
    if (s->kind == QV_KIND_IMAGE) {
        if (keyval == GDK_KEY_plus || keyval == GDK_KEY_equal || keyval == GDK_KEY_KP_Add) {
            qv_image_zoom_by (s, 1.25);
            return TRUE;
        }
        if (keyval == GDK_KEY_minus || keyval == GDK_KEY_KP_Subtract) {
            qv_image_zoom_by (s, 1.0 / 1.25);
            return TRUE;
        }
        if (keyval == GDK_KEY_0 || keyval == GDK_KEY_KP_0) {
            qv_image_reset_fit (s);
            return TRUE;
        }
    } else if (s->kind == QV_KIND_PDF) {
        if (keyval == GDK_KEY_plus || keyval == GDK_KEY_equal || keyval == GDK_KEY_KP_Add) {
            qv_pdf_update_zoom (s, s->pdf_zoom * 1.2);
            return TRUE;
        }
        if (keyval == GDK_KEY_minus || keyval == GDK_KEY_KP_Subtract) {
            qv_pdf_update_zoom (s, s->pdf_zoom / 1.2);
            return TRUE;
        }
        if (keyval == GDK_KEY_0 || keyval == GDK_KEY_KP_0) {
            qv_pdf_update_zoom (s, s->pdf_fit_zoom > 0.1 ? s->pdf_fit_zoom : 1.0);
            return TRUE;
        }
    } else if (s->kind == QV_KIND_MARKDOWN && keyval == GDK_KEY_Tab && s->md_toggle_btn) {
        gboolean act = gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (s->md_toggle_btn));
        gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (s->md_toggle_btn), !act);
        return TRUE;
    } else if (s->kind == QV_KIND_VIDEO || s->kind == QV_KIND_AUDIO) {
        if (s->kind == QV_KIND_VIDEO) {
            if (keyval == GDK_KEY_plus || keyval == GDK_KEY_equal || keyval == GDK_KEY_KP_Add) {
                qv_video_zoom_by (s, 1.25);
                return TRUE;
            }
            if (keyval == GDK_KEY_minus || keyval == GDK_KEY_KP_Subtract) {
                qv_video_zoom_by (s, 1.0 / 1.25);
                return TRUE;
            }
            if (keyval == GDK_KEY_0 || keyval == GDK_KEY_KP_0) {
                qv_video_reset_fit (s);
                return TRUE;
            }
        }
        if (keyval == GDK_KEY_k || keyval == GDK_KEY_K || keyval == GDK_KEY_p || keyval == GDK_KEY_P) {
            qv_media_toggle_play (s);
            return TRUE;
        }
        if (keyval == GDK_KEY_m || keyval == GDK_KEY_M) {
            if (s->media_mute_btn) {
                gboolean act = gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (s->media_mute_btn));
                gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (s->media_mute_btn), !act);
            }
            return TRUE;
        }
        if (keyval == GDK_KEY_l || keyval == GDK_KEY_L) {
            if (s->media_loop_btn) {
                gboolean act = gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (s->media_loop_btn));
                gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (s->media_loop_btn), !act);
            }
            return TRUE;
        }
        if (keyval == GDK_KEY_bracketleft) {
            qv_media_seek_delta (s, -5);
            return TRUE;
        }
        if (keyval == GDK_KEY_bracketright) {
            qv_media_seek_delta (s, 5);
            return TRUE;
        }
    }
    return FALSE;
}

static void
qv_on_dialog_closed (AdwDialog *dialog, gpointer user_data)
{
    (void) dialog;
    QvSession *s = (QvSession *) user_data;
    qv_session_clear_renderer_state (s);
    g_free (s->current_path);
    g_free (s->current_mime);
    if (s->siblings)
        g_ptr_array_free (s->siblings, TRUE);
    if (g_session == s)
        g_session = NULL;
    g_free (s);
}

static GtkWindow *
qv_find_active_nautilus_window (void)
{
    GApplication *app = g_application_get_default ();
    if (app && GTK_IS_APPLICATION (app)) {
        GtkWindow *win = gtk_application_get_active_window (GTK_APPLICATION (app));
        if (win && gtk_widget_get_visible (GTK_WIDGET (win)))
            return win;
        GList *wins = gtk_application_get_windows (GTK_APPLICATION (app));
        for (GList *l = wins; l != NULL; l = l->next) {
            if (GTK_IS_WINDOW (l->data) && gtk_widget_get_visible (GTK_WIDGET (l->data)))
                return GTK_WINDOW (l->data);
        }
        if (wins && GTK_IS_WINDOW (wins->data))
            return GTK_WINDOW (wins->data);
    }
    GListModel *toplevels = gtk_window_get_toplevels ();
    if (toplevels) {
        guint n = g_list_model_get_n_items (toplevels);
        GtkWindow *fallback = NULL;
        for (guint i = 0; i < n; i++) {
            gpointer item = g_list_model_get_item (toplevels, i);
            if (!item)
                continue;
            if (GTK_IS_WINDOW (item)) {
                GtkWindow *w = GTK_WINDOW (item);
                if (gtk_window_is_active (w) && gtk_widget_get_visible (GTK_WIDGET (w))) {
                    g_object_unref (item);
                    return w;
                }
                if (!fallback && gtk_widget_get_visible (GTK_WIDGET (w)))
                    fallback = w;
            }
            g_object_unref (item);
        }
        if (fallback)
            return fallback;
    }
    return NULL;
}

static void
qv_open_preview_for_path (const char *path, gboolean close_if_same)
{
    if (!path || !*path)
        return;

    if (g_session && g_session->dialog) {
        if (close_if_same && g_session->current_path && strcmp (g_session->current_path, path) == 0) {
            adw_dialog_close (g_session->dialog);
            return;
        }
        qv_session_load_path (g_session, path);
        return;
    }

    GtkWindow *parent = qv_find_active_nautilus_window ();
    if (!parent)
        return;

    QvSession *s = g_new0 (QvSession, 1);
    AdwDialog *dlg = adw_dialog_new ();
    adw_dialog_set_presentation_mode (dlg, ADW_DIALOG_BOTTOM_SHEET);
    adw_dialog_set_can_close (dlg, TRUE);

    int pw = gtk_widget_get_width (GTK_WIDGET (parent));
    int ph = gtk_widget_get_height (GTK_WIDGET (parent));
    int dw = pw > 360 ? CLAMP ((int) (pw * 0.92), 420, 1360) : 760;
    int dh = ph > 300 ? CLAMP ((int) (ph * 0.80), 280, 820) : 520;
    adw_dialog_set_content_width (dlg, dw);
    adw_dialog_set_content_height (dlg, dh);

    GtkWidget *header = adw_header_bar_new ();
    s->title_widget = ADW_WINDOW_TITLE (adw_window_title_new ("QuickView", ""));
    adw_header_bar_set_title_widget (ADW_HEADER_BAR (header), GTK_WIDGET (s->title_widget));

    s->prev_btn = gtk_button_new_from_icon_name ("go-previous-symbolic");
    gtk_widget_set_tooltip_text (s->prev_btn, "上一个文件 (← / 滚轮上滑)");
    g_signal_connect (s->prev_btn, "clicked", G_CALLBACK (qv_on_prev_clicked), s);

    s->next_btn = gtk_button_new_from_icon_name ("go-next-symbolic");
    gtk_widget_set_tooltip_text (s->next_btn, "下一个文件 (→ / 滚轮下滑)");
    g_signal_connect (s->next_btn, "clicked", G_CALLBACK (qv_on_next_clicked), s);

    GtkWidget *nav_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_append (GTK_BOX (nav_box), s->prev_btn);
    gtk_box_append (GTK_BOX (nav_box), s->next_btn);
    adw_header_bar_pack_start (ADW_HEADER_BAR (header), nav_box);

    GtkWidget *info_popover = gtk_popover_new ();
    g_signal_connect (info_popover, "show", G_CALLBACK (qv_on_info_popover_show), s);
    s->info_popover = info_popover;

    GtkWidget *info_btn = gtk_menu_button_new ();
    gtk_menu_button_set_icon_name (GTK_MENU_BUTTON (info_btn), "emblem-important-symbolic");
    gtk_widget_set_tooltip_text (info_btn, "文件详细信息");
    gtk_menu_button_set_popover (GTK_MENU_BUTTON (info_btn), info_popover);
    s->info_btn = info_btn;
    adw_header_bar_pack_end (ADW_HEADER_BAR (header), info_btn);

    s->extra_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
    adw_header_bar_pack_end (ADW_HEADER_BAR (header), s->extra_box);

    GtkEventController *hdr_scroll = gtk_event_controller_scroll_new (GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
    gtk_event_controller_set_propagation_phase (hdr_scroll, GTK_PHASE_CAPTURE);
    g_signal_connect (hdr_scroll, "scroll", G_CALLBACK (qv_on_header_scroll_event), s);
    gtk_widget_add_controller (header, hdr_scroll);

    s->content_bin = ADW_BIN (adw_bin_new ());
    gtk_widget_set_hexpand (GTK_WIDGET (s->content_bin), TRUE);
    gtk_widget_set_vexpand (GTK_WIDGET (s->content_bin), TRUE);

    s->toast_overlay = ADW_TOAST_OVERLAY (adw_toast_overlay_new ());
    adw_toast_overlay_set_child (s->toast_overlay, GTK_WIDGET (s->content_bin));

    GtkWidget *tv = adw_toolbar_view_new ();
    adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (tv), header);
    adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (tv), GTK_WIDGET (s->toast_overlay));
    adw_dialog_set_child (dlg, tv);

    GtkEventController *key_ctrl = gtk_event_controller_key_new ();
    gtk_event_controller_set_propagation_phase (key_ctrl, GTK_PHASE_CAPTURE);
    g_signal_connect (key_ctrl, "key-pressed", G_CALLBACK (qv_on_key_pressed), s);
    gtk_widget_add_controller (GTK_WIDGET (dlg), key_ctrl);

    GtkEventController *motion_ctrl = gtk_event_controller_motion_new ();
    gtk_event_controller_set_propagation_phase (motion_ctrl, GTK_PHASE_CAPTURE);
    g_signal_connect (motion_ctrl, "motion", G_CALLBACK (qv_on_pointer_motion), s);
    gtk_widget_add_controller (GTK_WIDGET (s->content_bin), motion_ctrl);

    GtkEventController *scroll_ctrl = gtk_event_controller_scroll_new (GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
    gtk_event_controller_set_propagation_phase (scroll_ctrl, GTK_PHASE_CAPTURE);
    g_signal_connect (scroll_ctrl, "scroll", G_CALLBACK (qv_on_scroll_event), s);
    gtk_widget_add_controller (GTK_WIDGET (s->content_bin), scroll_ctrl);

    s->dialog = dlg;
    g_session = s;
    g_signal_connect (dlg, "closed", G_CALLBACK (qv_on_dialog_closed), s);

    qv_session_load_path (s, path);
    adw_dialog_present (dlg, GTK_WIDGET (parent));
}

/* ------------------------------------------------------------------------- */
/* In-process D-Bus Service (intercepts Nautilus Space key!)                 */
/* ------------------------------------------------------------------------- */

typedef struct {
    char *uri;
    gboolean close_if_same;
} QvShowReq;

static gboolean
qv_idle_show_file (gpointer user_data)
{
    QvShowReq *req = (QvShowReq *) user_data;
    GFile *gf = g_file_new_for_uri (req->uri);
    char *path = g_file_get_path (gf);
    g_object_unref (gf);
    if (path) {
        qv_open_preview_for_path (path, req->close_if_same);
        g_free (path);
    }
    g_free (req->uri);
    g_free (req);
    return G_SOURCE_REMOVE;
}

static gboolean
qv_idle_close (gpointer user_data)
{
    (void) user_data;
    if (g_session && g_session->dialog)
        adw_dialog_close (g_session->dialog);
    return G_SOURCE_REMOVE;
}

static void
qv_dbus_method_call (GDBusConnection *conn,
                     const char *sender,
                     const char *object_path,
                     const char *interface_name,
                     const char *method_name,
                     GVariant *parameters,
                     GDBusMethodInvocation *invocation,
                     gpointer user_data)
{
    (void) conn; (void) sender; (void) object_path; (void) user_data;

    if (qv_is_disabled ()) {
        g_dbus_method_invocation_return_dbus_error (
            invocation, "org.freedesktop.DBus.Error.ServiceUnknown", "QuickView is disabled");
        return;
    }

    if (strcmp (method_name, "ShowFile") == 0) {
        const char *uri = NULL;
        gboolean close_if_same = FALSE;
        if (strcmp (interface_name, "org.gnome.NautilusPreviewer2") == 0) {
            const char *parent_handle = NULL;
            const char *activation_token = NULL;
            if (g_variant_is_of_type (parameters, G_VARIANT_TYPE ("(ssbs)"))) {
                g_variant_get (parameters, "(&s&sb&s)", &uri, &parent_handle, &close_if_same, &activation_token);
            } else if (g_variant_is_of_type (parameters, G_VARIANT_TYPE ("(ssb)"))) {
                g_variant_get (parameters, "(&s&sb)", &uri, &parent_handle, &close_if_same);
            }
        } else {
            gint32 xid = 0;
            if (g_variant_is_of_type (parameters, G_VARIANT_TYPE ("(sib)"))) {
                g_variant_get (parameters, "(&sib)", &uri, &xid, &close_if_same);
            }
        }
        g_dbus_method_invocation_return_value (invocation, NULL);
        if (uri && *uri) {
            QvShowReq *req = g_new0 (QvShowReq, 1);
            req->uri = g_strdup (uri);
            req->close_if_same = close_if_same;
            g_idle_add (qv_idle_show_file, req);
        }
    } else if (strcmp (method_name, "Close") == 0) {
        g_dbus_method_invocation_return_value (invocation, NULL);
        g_idle_add (qv_idle_close, NULL);
    } else {
        g_dbus_method_invocation_return_dbus_error (
            invocation, "org.freedesktop.DBus.Error.UnknownMethod", method_name);
    }
}

static const GDBusInterfaceVTable qv_dbus_vtable = {
    .method_call = qv_dbus_method_call,
    .get_property = NULL,
    .set_property = NULL,
};

static void
qv_on_bus_acquired (GDBusConnection *connection, const char *name, gpointer user_data)
{
    (void) name; (void) user_data;
    g_dbus_conn = connection;
    GDBusNodeInfo *info = g_dbus_node_info_new_for_xml (QV_INTROSPECTION_XML, NULL);
    if (!info)
        return;
    for (int i = 0; i < 2 && info->interfaces[i] != NULL; i++) {
        g_dbus_reg_ids[i] = g_dbus_connection_register_object (
            connection, QV_DBUS_PATH, info->interfaces[i],
            &qv_dbus_vtable, NULL, NULL, NULL);
    }
    g_dbus_node_info_unref (info);
}

/* ------------------------------------------------------------------------- */
/* NautilusMenuProvider (Right-click -> 快速预览)                             */
/* ------------------------------------------------------------------------- */

#define QV_TYPE_EXT (qv_ext_get_type ())
G_DECLARE_FINAL_TYPE (QvExt, qv_ext, QV, EXT, GObject)

struct _QvExt {
    GObject parent_instance;
};

static void qv_menu_provider_iface_init (NautilusMenuProviderInterface *iface);

G_DEFINE_DYNAMIC_TYPE_EXTENDED (
    QvExt, qv_ext, G_TYPE_OBJECT, 0,
    G_IMPLEMENT_INTERFACE_DYNAMIC (NAUTILUS_TYPE_MENU_PROVIDER, qv_menu_provider_iface_init))

static void
qv_ext_init (QvExt *self) { (void) self; }

static void
qv_ext_class_init (QvExtClass *klass) { (void) klass; }

static void
qv_ext_class_finalize (QvExtClass *klass) { (void) klass; }

static void
qv_on_menu_activate (NautilusMenuItem *item, gpointer user_data)
{
    (void) user_data;
    const char *uri = g_object_get_data (G_OBJECT (item), "qv-uri");
    if (!uri)
        return;
    GFile *gf = g_file_new_for_uri (uri);
    char *path = g_file_get_path (gf);
    g_object_unref (gf);
    if (path) {
        qv_open_preview_for_path (path, FALSE);
        g_free (path);
    }
}

static gboolean
qv_is_disabled (void)
{
    char *flag = g_build_filename (g_get_user_config_dir (), "nautilus-preview-plus", "disabled", NULL);
    gboolean dis = g_file_test (flag, G_FILE_TEST_EXISTS);
    g_free (flag);
    return dis;
}

static GList *
qv_get_file_items (NautilusMenuProvider *provider, GList *files)
{
    (void) provider;
    if (qv_is_disabled ())
        return NULL;
    if (!files || files->next != NULL)
        return NULL;

    NautilusFileInfo *fi = NAUTILUS_FILE_INFO (files->data);
    if (nautilus_file_info_is_directory (fi))
        return NULL;

    char *uri = nautilus_file_info_get_uri (fi);
    if (!uri || !g_str_has_prefix (uri, "file://")) {
        g_free (uri);
        return NULL;
    }

    NautilusMenuItem *item = nautilus_menu_item_new (
        "QuickView::preview",
        "快速预览 (QuickView)",
        "在当前 Nautilus 窗口内弹出预览",
        "document-preview-symbolic");
    g_object_set_data_full (G_OBJECT (item), "qv-uri", uri, g_free);
    g_signal_connect (item, "activate", G_CALLBACK (qv_on_menu_activate), NULL);
    return g_list_append (NULL, item);
}

static void
qv_menu_provider_iface_init (NautilusMenuProviderInterface *iface)
{
    iface->get_file_items = qv_get_file_items;
}

/* ------------------------------------------------------------------------- */
/* Nautilus Module Entry Points                                              */
/* ------------------------------------------------------------------------- */

static GType qv_type_list[1];

void
nautilus_module_initialize (GTypeModule *module)
{
    qv_ext_register_type (module);
    qv_type_list[0] = QV_TYPE_EXT;

    if (!qv_is_disabled () && g_bus_owner_id == 0) {
        g_bus_owner_id = g_bus_own_name (
            G_BUS_TYPE_SESSION,
            QV_DBUS_NAME,
            G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT | G_BUS_NAME_OWNER_FLAGS_REPLACE,
            qv_on_bus_acquired,
            NULL,
            NULL,
            NULL,
            NULL);
    }
}

void
nautilus_module_shutdown (void)
{
    if (g_dbus_conn) {
        for (int i = 0; i < 2; i++) {
            if (g_dbus_reg_ids[i] > 0) {
                g_dbus_connection_unregister_object (g_dbus_conn, g_dbus_reg_ids[i]);
                g_dbus_reg_ids[i] = 0;
            }
        }
        g_dbus_conn = NULL;
    }
    if (g_bus_owner_id > 0) {
        g_bus_unown_name (g_bus_owner_id);
        g_bus_owner_id = 0;
    }
}

void
nautilus_module_list_types (const GType **types, int *num_types)
{
    *types = qv_type_list;
    *num_types = 1;
}
