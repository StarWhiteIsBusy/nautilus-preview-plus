#pragma once

#include <glib.h>

typedef struct _QvMpris QvMpris;

typedef struct {
    void (*on_play_pause)(gpointer user_data);
    void (*on_play)(gpointer user_data);
    void (*on_pause)(gpointer user_data);
    void (*on_stop)(gpointer user_data);
    void (*on_next)(gpointer user_data);
    void (*on_prev)(gpointer user_data);
    void (*on_seek_delta)(gint64 offset_us, gpointer user_data);
    void (*on_set_position)(gint64 pos_us, gpointer user_data);
    void (*on_set_loop)(gboolean loop, gpointer user_data);
    void (*on_set_muted)(gboolean muted, gpointer user_data);
    void (*on_raise)(gpointer user_data);
} QvMprisCallbacks;

QvMpris *qv_mpris_new(const QvMprisCallbacks *cbs, gpointer user_data);
void qv_mpris_free(QvMpris *m);

void qv_mpris_set_media(QvMpris *m, const char *title, const char *artist, const char *uri, double dur_sec);
void qv_mpris_update_playback(QvMpris *m, gboolean playing, double cur_sec);
void qv_mpris_update_loop(QvMpris *m, gboolean loop);
void qv_mpris_update_muted(QvMpris *m, gboolean muted);
void qv_mpris_emit_seeked(QvMpris *m, double pos_sec);
