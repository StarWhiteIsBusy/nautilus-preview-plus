#define _GNU_SOURCE
#include "qv-mpris.h"

#include <gio/gio.h>
#include <string.h>

#define QV_MPRIS_BUS_NAME "org.mpris.MediaPlayer2.NautilusQuickView"
#define QV_MPRIS_OBJ_PATH "/org/mpris/MediaPlayer2"
#define QV_MPRIS_TRACK_ID "/org/mpris/MediaPlayer2/Track/1"

static const char *QV_MPRIS_XML =
    "<node>"
    "  <interface name='org.mpris.MediaPlayer2'>"
    "    <method name='Raise'/>"
    "    <method name='Quit'/>"
    "    <property name='CanQuit' type='b' access='read'/>"
    "    <property name='CanRaise' type='b' access='read'/>"
    "    <property name='HasTrackList' type='b' access='read'/>"
    "    <property name='Identity' type='s' access='read'/>"
    "    <property name='DesktopEntry' type='s' access='read'/>"
    "    <property name='SupportedUriSchemes' type='as' access='read'/>"
    "    <property name='SupportedMimeTypes' type='as' access='read'/>"
    "  </interface>"
    "  <interface name='org.mpris.MediaPlayer2.Player'>"
    "    <method name='Next'/>"
    "    <method name='Previous'/>"
    "    <method name='Pause'/>"
    "    <method name='PlayPause'/>"
    "    <method name='Stop'/>"
    "    <method name='Play'/>"
    "    <method name='Seek'><arg direction='in' name='Offset' type='x'/></method>"
    "    <method name='SetPosition'>"
    "      <arg direction='in' name='TrackId' type='o'/>"
    "      <arg direction='in' name='Position' type='x'/>"
    "    </method>"
    "    <method name='OpenUri'><arg direction='in' name='Uri' type='s'/></method>"
    "    <signal name='Seeked'><arg name='Position' type='x'/></signal>"
    "    <property name='PlaybackStatus' type='s' access='read'/>"
    "    <property name='LoopStatus' type='s' access='readwrite'/>"
    "    <property name='Rate' type='d' access='readwrite'/>"
    "    <property name='Shuffle' type='b' access='readwrite'/>"
    "    <property name='Metadata' type='a{sv}' access='read'/>"
    "    <property name='Volume' type='d' access='readwrite'/>"
    "    <property name='Position' type='x' access='read'/>"
    "    <property name='MinimumRate' type='d' access='read'/>"
    "    <property name='MaximumRate' type='d' access='read'/>"
    "    <property name='CanGoNext' type='b' access='read'/>"
    "    <property name='CanGoPrevious' type='b' access='read'/>"
    "    <property name='CanPlay' type='b' access='read'/>"
    "    <property name='CanPause' type='b' access='read'/>"
    "    <property name='CanSeek' type='b' access='read'/>"
    "    <property name='CanControl' type='b' access='read'/>"
    "  </interface>"
    "</node>";

struct _QvMpris {
    QvMprisCallbacks cbs;
    gpointer user_data;

    guint owner_id;
    GDBusConnection *conn;
    guint reg_ids[2];

    char *title;
    char *artist;
    char *uri;
    gint64 length_us;
    gint64 position_us;
    gboolean playing;
    gboolean loop;
    gboolean muted;
};

static GVariant *
qv_mpris_build_metadata (QvMpris *m)
{
    GVariantBuilder b;
    g_variant_builder_init (&b, G_VARIANT_TYPE ("a{sv}"));
    g_variant_builder_add (&b, "{sv}", "mpris:trackid",
                           g_variant_new_object_path (QV_MPRIS_TRACK_ID));
    if (m->length_us > 0) {
        g_variant_builder_add (&b, "{sv}", "mpris:length",
                               g_variant_new_int64 (m->length_us));
    }
    if (m->title && *m->title) {
        g_variant_builder_add (&b, "{sv}", "xesam:title",
                               g_variant_new_string (m->title));
    }
    if (m->artist && *m->artist) {
        GVariantBuilder ab;
        g_variant_builder_init (&ab, G_VARIANT_TYPE ("as"));
        g_variant_builder_add (&ab, "s", m->artist);
        g_variant_builder_add (&b, "{sv}", "xesam:artist", g_variant_builder_end (&ab));
    }
    if (m->uri && *m->uri) {
        g_variant_builder_add (&b, "{sv}", "xesam:url",
                               g_variant_new_string (m->uri));
    }
    return g_variant_builder_end (&b);
}

static void
qv_mpris_emit_props_changed (QvMpris *m, const char *prop_name, GVariant *prop_val)
{
    if (!m || !m->conn) {
        if (prop_val) g_variant_unref (g_variant_ref_sink (prop_val));
        return;
    }
    GVariantBuilder changed;
    g_variant_builder_init (&changed, G_VARIANT_TYPE ("a{sv}"));
    g_variant_builder_add (&changed, "{sv}", prop_name, prop_val);

    GVariantBuilder inv;
    g_variant_builder_init (&inv, G_VARIANT_TYPE ("as"));

    g_dbus_connection_emit_signal (
        m->conn, NULL, QV_MPRIS_OBJ_PATH,
        "org.freedesktop.DBus.Properties", "PropertiesChanged",
        g_variant_new ("(s@a{sv}@as)",
                       "org.mpris.MediaPlayer2.Player",
                       g_variant_builder_end (&changed),
                       g_variant_builder_end (&inv)),
        NULL);
}

static void
qv_mpris_method_call (GDBusConnection *conn, const char *sender, const char *obj_path,
                      const char *iface_name, const char *method_name,
                      GVariant *params, GDBusMethodInvocation *inv, gpointer user_data)
{
    (void) conn; (void) sender; (void) obj_path;
    QvMpris *m = (QvMpris *) user_data;

    if (strcmp (iface_name, "org.mpris.MediaPlayer2") == 0) {
        if (strcmp (method_name, "Raise") == 0 && m->cbs.on_raise)
            m->cbs.on_raise (m->user_data);
        g_dbus_method_invocation_return_value (inv, NULL);
        return;
    }

    if (strcmp (method_name, "PlayPause") == 0 && m->cbs.on_play_pause)
        m->cbs.on_play_pause (m->user_data);
    else if (strcmp (method_name, "Play") == 0 && m->cbs.on_play)
        m->cbs.on_play (m->user_data);
    else if (strcmp (method_name, "Pause") == 0 && m->cbs.on_pause)
        m->cbs.on_pause (m->user_data);
    else if (strcmp (method_name, "Stop") == 0 && m->cbs.on_stop)
        m->cbs.on_stop (m->user_data);
    else if (strcmp (method_name, "Next") == 0 && m->cbs.on_next)
        m->cbs.on_next (m->user_data);
    else if (strcmp (method_name, "Previous") == 0 && m->cbs.on_prev)
        m->cbs.on_prev (m->user_data);
    else if (strcmp (method_name, "Seek") == 0 && m->cbs.on_seek_delta) {
        gint64 offset_us = 0;
        g_variant_get (params, "(x)", &offset_us);
        m->cbs.on_seek_delta (offset_us, m->user_data);
    } else if (strcmp (method_name, "SetPosition") == 0 && m->cbs.on_set_position) {
        const char *tid = NULL;
        gint64 pos_us = 0;
        g_variant_get (params, "(&ox)", &tid, &pos_us);
        m->cbs.on_set_position (pos_us, m->user_data);
    }

    g_dbus_method_invocation_return_value (inv, NULL);
}

static GVariant *
qv_mpris_get_prop (GDBusConnection *conn, const char *sender, const char *obj_path,
                   const char *iface_name, const char *prop_name,
                   GError **error, gpointer user_data)
{
    (void) conn; (void) sender; (void) obj_path; (void) error;
    QvMpris *m = (QvMpris *) user_data;

    if (strcmp (iface_name, "org.mpris.MediaPlayer2") == 0) {
        if (strcmp (prop_name, "CanQuit") == 0) return g_variant_new_boolean (FALSE);
        if (strcmp (prop_name, "CanRaise") == 0) return g_variant_new_boolean (TRUE);
        if (strcmp (prop_name, "HasTrackList") == 0) return g_variant_new_boolean (FALSE);
        if (strcmp (prop_name, "Identity") == 0) return g_variant_new_string ("Nautilus QuickView");
        if (strcmp (prop_name, "DesktopEntry") == 0) return g_variant_new_string ("org.gnome.Nautilus");
        if (strcmp (prop_name, "SupportedUriSchemes") == 0) {
            const char *s[] = {"file", NULL};
            return g_variant_new_strv (s, -1);
        }
        if (strcmp (prop_name, "SupportedMimeTypes") == 0) {
            const char *s[] = {"audio/mpeg", "audio/flac", "audio/mp4", "video/mp4", "video/x-matroska", NULL};
            return g_variant_new_strv (s, -1);
        }
        return NULL;
    }

    if (strcmp (prop_name, "PlaybackStatus") == 0)
        return g_variant_new_string (m->playing ? "Playing" : "Paused");
    if (strcmp (prop_name, "LoopStatus") == 0)
        return g_variant_new_string (m->loop ? "Track" : "None");
    if (strcmp (prop_name, "Rate") == 0 || strcmp (prop_name, "MinimumRate") == 0 || strcmp (prop_name, "MaximumRate") == 0)
        return g_variant_new_double (1.0);
    if (strcmp (prop_name, "Shuffle") == 0)
        return g_variant_new_boolean (FALSE);
    if (strcmp (prop_name, "Metadata") == 0)
        return qv_mpris_build_metadata (m);
    if (strcmp (prop_name, "Volume") == 0)
        return g_variant_new_double (m->muted ? 0.0 : 1.0);
    if (strcmp (prop_name, "Position") == 0)
        return g_variant_new_int64 (m->position_us);
    if (strcmp (prop_name, "CanGoNext") == 0 || strcmp (prop_name, "CanGoPrevious") == 0 ||
        strcmp (prop_name, "CanPlay") == 0 || strcmp (prop_name, "CanPause") == 0 ||
        strcmp (prop_name, "CanSeek") == 0 || strcmp (prop_name, "CanControl") == 0)
        return g_variant_new_boolean (TRUE);
    return NULL;
}

static gboolean
qv_mpris_set_prop (GDBusConnection *conn, const char *sender, const char *obj_path,
                   const char *iface_name, const char *prop_name, GVariant *value,
                   GError **error, gpointer user_data)
{
    (void) conn; (void) sender; (void) obj_path; (void) iface_name; (void) error;
    QvMpris *m = (QvMpris *) user_data;

    if (strcmp (prop_name, "LoopStatus") == 0 && m->cbs.on_set_loop) {
        const char *ls = g_variant_get_string (value, NULL);
        gboolean lp = (ls && strcmp (ls, "None") != 0);
        m->cbs.on_set_loop (lp, m->user_data);
    } else if (strcmp (prop_name, "Volume") == 0 && m->cbs.on_set_muted) {
        double v = g_variant_get_double (value);
        m->cbs.on_set_muted (v <= 0.01, m->user_data);
    }
    return TRUE;
}

static const GDBusInterfaceVTable qv_mpris_vtable = {
    .method_call = qv_mpris_method_call,
    .get_property = qv_mpris_get_prop,
    .set_property = qv_mpris_set_prop,
};

static void
qv_mpris_on_bus_acquired (GDBusConnection *conn, const char *name, gpointer user_data)
{
    (void) name;
    QvMpris *m = (QvMpris *) user_data;
    m->conn = conn;
    GDBusNodeInfo *info = g_dbus_node_info_new_for_xml (QV_MPRIS_XML, NULL);
    if (!info)
        return;
    for (int i = 0; i < 2 && info->interfaces[i] != NULL; i++) {
        m->reg_ids[i] = g_dbus_connection_register_object (
            conn, QV_MPRIS_OBJ_PATH, info->interfaces[i],
            &qv_mpris_vtable, m, NULL, NULL);
    }
    g_dbus_node_info_unref (info);
    if (m->title && *m->title)
        qv_mpris_emit_props_changed (m, "Metadata", qv_mpris_build_metadata (m));
    qv_mpris_emit_props_changed (m, "PlaybackStatus",
                                 g_variant_new_string (m->playing ? "Playing" : "Paused"));
}

QvMpris *
qv_mpris_new (const QvMprisCallbacks *cbs, gpointer user_data)
{
    QvMpris *m = g_new0 (QvMpris, 1);
    if (cbs)
        m->cbs = *cbs;
    m->user_data = user_data;
    m->playing = TRUE;
    m->owner_id = g_bus_own_name (
        G_BUS_TYPE_SESSION,
        QV_MPRIS_BUS_NAME,
        G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT | G_BUS_NAME_OWNER_FLAGS_REPLACE,
        qv_mpris_on_bus_acquired,
        NULL, NULL, m, NULL);
    return m;
}

void
qv_mpris_free (QvMpris *m)
{
    if (!m)
        return;
    if (m->conn) {
        for (int i = 0; i < 2; i++) {
            if (m->reg_ids[i] > 0) {
                g_dbus_connection_unregister_object (m->conn, m->reg_ids[i]);
                m->reg_ids[i] = 0;
            }
        }
        m->conn = NULL;
    }
    if (m->owner_id > 0) {
        g_bus_unown_name (m->owner_id);
        m->owner_id = 0;
    }
    g_free (m->title);
    g_free (m->artist);
    g_free (m->uri);
    g_free (m);
}

void
qv_mpris_set_media (QvMpris *m, const char *title, const char *artist, const char *uri, double dur_sec)
{
    if (!m) return;
    g_free (m->title);
    g_free (m->artist);
    g_free (m->uri);
    m->title = g_strdup (title);
    m->artist = g_strdup (artist);
    m->uri = g_strdup (uri);
    m->length_us = (dur_sec > 0.0) ? (gint64) (dur_sec * 1000000.0) : 0;
    m->position_us = 0;
    qv_mpris_emit_props_changed (m, "Metadata", qv_mpris_build_metadata (m));
}

void
qv_mpris_update_playback (QvMpris *m, gboolean playing, double cur_sec)
{
    if (!m) return;
    m->position_us = (cur_sec > 0.0) ? (gint64) (cur_sec * 1000000.0) : 0;
    if (m->playing != playing) {
        m->playing = playing;
        qv_mpris_emit_props_changed (m, "PlaybackStatus",
                                     g_variant_new_string (playing ? "Playing" : "Paused"));
    }
}

void
qv_mpris_update_loop (QvMpris *m, gboolean loop)
{
    if (!m) return;
    if (m->loop != loop) {
        m->loop = loop;
        qv_mpris_emit_props_changed (m, "LoopStatus",
                                     g_variant_new_string (loop ? "Track" : "None"));
    }
}

void
qv_mpris_update_muted (QvMpris *m, gboolean muted)
{
    if (!m) return;
    if (m->muted != muted) {
        m->muted = muted;
        qv_mpris_emit_props_changed (m, "Volume",
                                     g_variant_new_double (muted ? 0.0 : 1.0));
    }
}

void
qv_mpris_emit_seeked (QvMpris *m, double pos_sec)
{
    if (!m || !m->conn) return;
    gint64 pos_us = (pos_sec > 0.0) ? (gint64) (pos_sec * 1000000.0) : 0;
    m->position_us = pos_us;
    g_dbus_connection_emit_signal (
        m->conn, NULL, QV_MPRIS_OBJ_PATH,
        "org.mpris.MediaPlayer2.Player", "Seeked",
        g_variant_new ("(x)", pos_us), NULL);
}
