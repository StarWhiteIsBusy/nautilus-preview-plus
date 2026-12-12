#define _GNU_SOURCE
#include "qv-media.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
#include <pulse/error.h>
#include <pulse/simple.h>
#include <string.h>

struct _QvMediaPlayer {
    AVFormatContext *fmt_ctx;
    int video_idx;
    int audio_idx;
    AVCodecContext *v_ctx;
    AVCodecContext *a_ctx;
    struct SwsContext *sws;
    struct SwrContext *swr;
    pa_simple *pa;

    int out_w;
    int out_h;
    double duration_sec;
    double cur_sec;

    QvMediaFrameCb frame_cb;
    QvMediaProgressCb progress_cb;
    gpointer user_data;

    GMutex lock;
    GCond cond;
    GThread *thread;
    guint timer_id;

    gboolean stop;
    gboolean playing;
    gint muted;
    gboolean loop;
    double seek_req;
    gint pending_frame;
};

typedef struct {
    QvMediaPlayer *mp;
    GBytes *bytes;
    int w;
    int h;
    int stride;
} QvVideoFrameMsg;

static gboolean
qv_media_apply_frame_idle (gpointer data)
{
    QvVideoFrameMsg *msg = (QvVideoFrameMsg *) data;
    QvMediaPlayer *mp = msg->mp;

    g_atomic_int_set (&mp->pending_frame, 0);
    if (!mp->stop && mp->frame_cb)
        mp->frame_cb (msg->bytes, msg->w, msg->h, msg->stride, mp->user_data);
    g_bytes_unref (msg->bytes);
    g_free (msg);
    return G_SOURCE_REMOVE;
}

static gboolean
qv_media_progress_timer (gpointer data)
{
    QvMediaPlayer *mp = (QvMediaPlayer *) data;
    if (mp->stop) {
        mp->timer_id = 0;
        return G_SOURCE_REMOVE;
    }
    g_mutex_lock (&mp->lock);
    double cur = mp->cur_sec;
    double dur = mp->duration_sec;
    gboolean pl = mp->playing;
    g_mutex_unlock (&mp->lock);

    if (mp->progress_cb)
        mp->progress_cb (cur, dur, pl, mp->user_data);
    return G_SOURCE_CONTINUE;
}

static void
qv_media_push_video_frame (QvMediaPlayer *mp, AVFrame *frame)
{
    if (!mp->frame_cb || !mp->sws)
        return;
    if (g_atomic_int_get (&mp->pending_frame) != 0)
        return; /* drop frame if UI hasn't consumed the previous one yet */

    int stride = mp->out_w * 4;
    size_t buf_sz = (size_t) stride * (size_t) mp->out_h;
    uint8_t *rgba = g_malloc (buf_sz);
    uint8_t *dst_data[4] = {rgba, NULL, NULL, NULL};
    int dst_linesize[4] = {stride, 0, 0, 0};

    sws_scale (mp->sws,
               (const uint8_t *const *) frame->data, frame->linesize,
               0, mp->v_ctx->height,
               dst_data, dst_linesize);

    QvVideoFrameMsg *msg = g_new0 (QvVideoFrameMsg, 1);
    msg->mp = mp;
    msg->bytes = g_bytes_new_take (rgba, buf_sz);
    msg->w = mp->out_w;
    msg->h = mp->out_h;
    msg->stride = stride;

    g_atomic_int_set (&mp->pending_frame, 1);
    g_idle_add_full (G_PRIORITY_HIGH_IDLE, qv_media_apply_frame_idle, msg, NULL);
}

static void
qv_media_play_audio_frame (QvMediaPlayer *mp, AVFrame *frame)
{
    if (!mp->pa || !mp->swr)
        return;
    int max_out = swr_get_out_samples (mp->swr, frame->nb_samples);
    if (max_out <= 0)
        return;
    int16_t *out_buf = g_malloc ((size_t) max_out * 2 * sizeof (int16_t));
    uint8_t *out_planes[1] = {(uint8_t *) out_buf};
    int converted = swr_convert (
        mp->swr, out_planes, max_out,
        (const uint8_t **) frame->data, frame->nb_samples);
    if (converted > 0) {
        size_t bytes = (size_t) converted * 2 * sizeof (int16_t);
        if (g_atomic_int_get (&mp->muted))
            memset (out_buf, 0, bytes);
        int pa_err = 0;
        pa_simple_write (mp->pa, out_buf, bytes, &pa_err);
    }
    g_free (out_buf);
}

static gpointer
qv_media_thread_func (gpointer data)
{
    QvMediaPlayer *mp = (QvMediaPlayer *) data;
    AVPacket *pkt = av_packet_alloc ();
    AVFrame *frame = av_frame_alloc ();
    int64_t last_video_us = 0;
    double last_video_pts = -1.0;

    while (TRUE) {
        g_mutex_lock (&mp->lock);
        while (!mp->stop && !mp->playing && mp->seek_req < 0.0)
            g_cond_wait (&mp->cond, &mp->lock);

        if (mp->stop) {
            g_mutex_unlock (&mp->lock);
            break;
        }

        double seek_target = mp->seek_req;
        mp->seek_req = -1.0;
        gboolean loop = mp->loop;
        g_mutex_unlock (&mp->lock);

        if (seek_target >= 0.0) {
            int64_t ts = (int64_t) (seek_target * (double) AV_TIME_BASE);
            av_seek_frame (mp->fmt_ctx, -1, ts, AVSEEK_FLAG_BACKWARD);
            if (mp->v_ctx) avcodec_flush_buffers (mp->v_ctx);
            if (mp->a_ctx) avcodec_flush_buffers (mp->a_ctx);
            last_video_us = 0;
            last_video_pts = -1.0;
            g_mutex_lock (&mp->lock);
            mp->cur_sec = seek_target;
            g_mutex_unlock (&mp->lock);
        }

        int ret = av_read_frame (mp->fmt_ctx, pkt);
        if (ret == AVERROR_EOF) {
            if (loop) {
                av_seek_frame (mp->fmt_ctx, -1, 0, AVSEEK_FLAG_BACKWARD);
                if (mp->v_ctx) avcodec_flush_buffers (mp->v_ctx);
                if (mp->a_ctx) avcodec_flush_buffers (mp->a_ctx);
                last_video_us = 0;
                last_video_pts = -1.0;
                g_mutex_lock (&mp->lock);
                mp->cur_sec = 0.0;
                g_mutex_unlock (&mp->lock);
            } else {
                if (mp->pa) {
                    int pa_err = 0;
                    pa_simple_drain (mp->pa, &pa_err);
                }
                g_mutex_lock (&mp->lock);
                mp->playing = FALSE;
                if (mp->duration_sec > 0.0)
                    mp->cur_sec = mp->duration_sec;
                g_mutex_unlock (&mp->lock);
            }
            continue;
        }
        if (ret < 0) {
            g_usleep (10000);
            continue;
        }

        if (pkt->stream_index == mp->audio_idx && mp->a_ctx) {
            if (avcodec_send_packet (mp->a_ctx, pkt) == 0) {
                while (avcodec_receive_frame (mp->a_ctx, frame) == 0) {
                    if (frame->pts != AV_NOPTS_VALUE) {
                        double t = (double) frame->pts * av_q2d (mp->fmt_ctx->streams[mp->audio_idx]->time_base);
                        g_mutex_lock (&mp->lock);
                        mp->cur_sec = t;
                        g_mutex_unlock (&mp->lock);
                    }
                    qv_media_play_audio_frame (mp, frame);
                    av_frame_unref (frame);
                }
            }
        } else if (pkt->stream_index == mp->video_idx && mp->v_ctx) {
            if (avcodec_send_packet (mp->v_ctx, pkt) == 0) {
                while (avcodec_receive_frame (mp->v_ctx, frame) == 0) {
                    double pts = 0.0;
                    if (frame->best_effort_timestamp != AV_NOPTS_VALUE) {
                        pts = (double) frame->best_effort_timestamp *
                              av_q2d (mp->fmt_ctx->streams[mp->video_idx]->time_base);
                    }
                    if (mp->audio_idx < 0) {
                        g_mutex_lock (&mp->lock);
                        mp->cur_sec = pts;
                        g_mutex_unlock (&mp->lock);
                    }
                    int64_t now_us = g_get_monotonic_time ();
                    if (last_video_us > 0 && last_video_pts >= 0.0 && pts > last_video_pts) {
                        double dt = pts - last_video_pts;
                        if (mp->audio_idx >= 0) {
                            g_mutex_lock (&mp->lock);
                            double a_cur = mp->cur_sec;
                            g_mutex_unlock (&mp->lock);
                            double ahead = pts - a_cur;
                            if (ahead > 0.005 && ahead < 0.5)
                                g_usleep ((gulong) (ahead * 1000000.0));
                        } else if (dt > 0.0 && dt < 0.5) {
                            int64_t elapsed = now_us - last_video_us;
                            int64_t wait_us = (int64_t) (dt * 1000000.0) - elapsed;
                            if (wait_us > 1000)
                                g_usleep ((gulong) wait_us);
                        }
                    }
                    last_video_us = g_get_monotonic_time ();
                    last_video_pts = pts;
                    qv_media_push_video_frame (mp, frame);
                    av_frame_unref (frame);
                }
            }
        }

        av_packet_unref (pkt);
    }

    av_frame_free (&frame);
    av_packet_free (&pkt);
    return NULL;
}

QvMediaPlayer *
qv_media_player_new (
    const char *path,
    gboolean want_video,
    QvMediaFrameCb frame_cb,
    QvMediaProgressCb progress_cb,
    gpointer user_data,
    char **err_out)
{
    AVFormatContext *fmt = NULL;
    int ret = avformat_open_input (&fmt, path, NULL, NULL);
    if (ret < 0) {
        if (err_out) {
            char buf[256];
            av_strerror (ret, buf, sizeof (buf));
            *err_out = g_strdup (buf);
        }
        return NULL;
    }
    if (avformat_find_stream_info (fmt, NULL) < 0) {
        avformat_close_input (&fmt);
        if (err_out) *err_out = g_strdup ("无法读取媒体流信息");
        return NULL;
    }

    QvMediaPlayer *mp = g_new0 (QvMediaPlayer, 1);
    mp->fmt_ctx = fmt;
    mp->video_idx = -1;
    mp->audio_idx = -1;
    mp->frame_cb = frame_cb;
    mp->progress_cb = progress_cb;
    mp->user_data = user_data;
    mp->seek_req = -1.0;
    mp->playing = TRUE;
    if (fmt->duration > 0 && fmt->duration != AV_NOPTS_VALUE)
        mp->duration_sec = (double) fmt->duration / (double) AV_TIME_BASE;

    g_mutex_init (&mp->lock);
    g_cond_init (&mp->cond);

    /* Setup video decoder if requested */
    if (want_video) {
        int vi = av_find_best_stream (fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
        if (vi >= 0) {
            const AVCodec *vc = avcodec_find_decoder (fmt->streams[vi]->codecpar->codec_id);
            if (vc) {
                AVCodecContext *vctx = avcodec_alloc_context3 (vc);
                avcodec_parameters_to_context (vctx, fmt->streams[vi]->codecpar);
                if (avcodec_open2 (vctx, vc, NULL) == 0 && vctx->width > 0 && vctx->height > 0) {
                    mp->video_idx = vi;
                    mp->v_ctx = vctx;
                    int dw = vctx->width;
                    int dh = vctx->height;
                    if (dw > 1280) {
                        dh = (int) ((double) dh * 1280.0 / (double) dw);
                        dw = 1280;
                    }
                    mp->out_w = MAX (2, dw);
                    mp->out_h = MAX (2, dh);
                    mp->sws = sws_getContext (
                        vctx->width, vctx->height, vctx->pix_fmt,
                        mp->out_w, mp->out_h, AV_PIX_FMT_BGRA,
                        SWS_BILINEAR, NULL, NULL, NULL);
                } else {
                    avcodec_free_context (&vctx);
                }
            }
        }
    }

    /* Setup audio decoder + PulseAudio output */
    int ai = av_find_best_stream (fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (ai >= 0) {
        const AVCodec *ac = avcodec_find_decoder (fmt->streams[ai]->codecpar->codec_id);
        if (ac) {
            AVCodecContext *actx = avcodec_alloc_context3 (ac);
            avcodec_parameters_to_context (actx, fmt->streams[ai]->codecpar);
            if (avcodec_open2 (actx, ac, NULL) == 0) {
                mp->audio_idx = ai;
                mp->a_ctx = actx;

                AVChannelLayout out_ch = AV_CHANNEL_LAYOUT_STEREO;
                if (swr_alloc_set_opts2 (
                        &mp->swr, &out_ch, AV_SAMPLE_FMT_S16, 44100,
                        &actx->ch_layout, actx->sample_fmt, actx->sample_rate,
                        0, NULL) == 0 && mp->swr) {
                    swr_init (mp->swr);
                }

                static const pa_sample_spec ss = {
                    .format = PA_SAMPLE_S16LE,
                    .rate = 44100,
                    .channels = 2,
                };
                static const pa_buffer_attr battr = {
                    .maxlength = (uint32_t) -1,
                    .tlength = 44100 * 2 * 2 / 10, /* ~100ms low-latency buffer */
                    .prebuf = (uint32_t) -1,
                    .minreq = (uint32_t) -1,
                    .fragsize = (uint32_t) -1,
                };
                int pa_err = 0;
                mp->pa = pa_simple_new (
                    NULL, "Nautilus QuickView", PA_STREAM_PLAYBACK,
                    NULL, "Media Preview", &ss, NULL, &battr, &pa_err);
            } else {
                avcodec_free_context (&actx);
            }
        }
    }

    if (mp->video_idx < 0 && mp->audio_idx < 0) {
        qv_media_player_free (mp);
        if (err_out) *err_out = g_strdup ("未找到可解码的音视频轨道");
        return NULL;
    }

    mp->timer_id = g_timeout_add (100, qv_media_progress_timer, mp);
    mp->thread = g_thread_new ("qv-media", qv_media_thread_func, mp);
    return mp;
}

void
qv_media_player_free (QvMediaPlayer *mp)
{
    if (!mp)
        return;

    if (mp->timer_id > 0) {
        g_source_remove (mp->timer_id);
        mp->timer_id = 0;
    }

    g_mutex_lock (&mp->lock);
    mp->stop = TRUE;
    mp->playing = FALSE;
    g_cond_broadcast (&mp->cond);
    g_mutex_unlock (&mp->lock);

    if (mp->thread) {
        g_thread_join (mp->thread);
        mp->thread = NULL;
    }

    if (mp->pa) {
        pa_simple_free (mp->pa);
        mp->pa = NULL;
    }
    if (mp->swr) swr_free (&mp->swr);
    if (mp->sws) sws_freeContext (mp->sws);
    if (mp->a_ctx) avcodec_free_context (&mp->a_ctx);
    if (mp->v_ctx) avcodec_free_context (&mp->v_ctx);
    if (mp->fmt_ctx) avformat_close_input (&mp->fmt_ctx);

    g_cond_clear (&mp->cond);
    g_mutex_clear (&mp->lock);
    g_free (mp);
}

void
qv_media_player_set_playing (QvMediaPlayer *mp, gboolean playing)
{
    if (!mp) return;
    g_mutex_lock (&mp->lock);
    if (playing && mp->duration_sec > 0.0 && mp->cur_sec >= mp->duration_sec - 0.05)
        mp->seek_req = 0.0;
    mp->playing = playing;
    g_cond_broadcast (&mp->cond);
    g_mutex_unlock (&mp->lock);
}

gboolean
qv_media_player_get_playing (QvMediaPlayer *mp)
{
    if (!mp) return FALSE;
    g_mutex_lock (&mp->lock);
    gboolean p = mp->playing;
    g_mutex_unlock (&mp->lock);
    return p;
}

void
qv_media_player_set_muted (QvMediaPlayer *mp, gboolean muted)
{
    if (!mp) return;
    g_atomic_int_set (&mp->muted, muted ? 1 : 0);
}

void
qv_media_player_set_loop (QvMediaPlayer *mp, gboolean loop)
{
    if (!mp) return;
    g_mutex_lock (&mp->lock);
    mp->loop = loop;
    if (loop && !mp->playing && mp->duration_sec > 0.0 && mp->cur_sec >= mp->duration_sec - 0.05) {
        mp->seek_req = 0.0;
        mp->playing = TRUE;
    }
    g_cond_broadcast (&mp->cond);
    g_mutex_unlock (&mp->lock);
}

void
qv_media_player_seek (QvMediaPlayer *mp, double target_sec)
{
    if (!mp) return;
    g_mutex_lock (&mp->lock);
    mp->seek_req = CLAMP (target_sec, 0.0, mp->duration_sec > 0.0 ? mp->duration_sec : target_sec);
    g_cond_broadcast (&mp->cond);
    g_mutex_unlock (&mp->lock);
}

double
qv_media_player_get_duration (QvMediaPlayer *mp)
{
    return mp ? mp->duration_sec : 0.0;
}

void
qv_media_player_get_video_size (QvMediaPlayer *mp, int *w, int *h)
{
    if (w) *w = mp ? mp->out_w : 0;
    if (h) *h = mp ? mp->out_h : 0;
}

void
qv_media_player_get_audio_info (QvMediaPlayer *mp, int *sample_rate, int *channels)
{
    if (sample_rate)
        *sample_rate = (mp && mp->a_ctx) ? mp->a_ctx->sample_rate : 0;
    if (channels)
        *channels = (mp && mp->a_ctx) ? mp->a_ctx->ch_layout.nb_channels : 0;
}
