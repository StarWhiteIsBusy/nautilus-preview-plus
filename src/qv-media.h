#pragma once

#include <gtk/gtk.h>

typedef struct _QvMediaPlayer QvMediaPlayer;

typedef void (*QvMediaProgressCb)(double cur_sec, double dur_sec, gboolean playing, gpointer user_data);
typedef void (*QvMediaFrameCb)(GBytes *bgra_bytes, int w, int h, int stride, gpointer user_data);

QvMediaPlayer *qv_media_player_new(
    const char *path,
    gboolean want_video,
    QvMediaFrameCb frame_cb,
    QvMediaProgressCb progress_cb,
    gpointer user_data,
    char **err_out);

void qv_media_player_free(QvMediaPlayer *mp);
void qv_media_player_set_playing(QvMediaPlayer *mp, gboolean playing);
gboolean qv_media_player_get_playing(QvMediaPlayer *mp);
void qv_media_player_set_muted(QvMediaPlayer *mp, gboolean muted);
void qv_media_player_set_loop(QvMediaPlayer *mp, gboolean loop);
void qv_media_player_seek(QvMediaPlayer *mp, double target_sec);
double qv_media_player_get_duration(QvMediaPlayer *mp);
void qv_media_player_get_video_size(QvMediaPlayer *mp, int *w, int *h);
void qv_media_player_get_audio_info(QvMediaPlayer *mp, int *sample_rate, int *channels);
