/*
 * H.266 encoding using the VVenC library
 *
 * Copyright (C) 2022, Thomas Siedel
 *
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include <vvenc/vvenc.h>
#include <vvenc/vvencCfg.h>
#include <vvenc/version.h>
#ifdef VVENC_LIVE_RATE_VERSION
#include <vvenc/vvencLiveRate.h>
#endif
#include "vvenc_live.h"
#include "libavutil/time.h"
#include <math.h>

#include "libavutil/avstring.h"
#include "libavutil/avutil.h"
#include "libavutil/common.h"
#include "libavutil/frame.h"
#include "libavutil/imgutils.h"
#include "libavutil/log.h"
#include "libavutil/mem.h"
#include "libavutil/pixdesc.h"
#include "libavutil/opt.h"

#include "avcodec.h"
#include "codec_internal.h"
#include "encode.h"
#include "internal.h"
#include "packet_internal.h"
#include "profiles.h"

#define VVENC_VERSION_INT  AV_VERSION_INT(VVENC_VERSION_MAJOR, \
                                          VVENC_VERSION_MINOR, \
                                          VVENC_VERSION_PATCH)

typedef struct VVenCContext {
    AVClass         *class;
    vvencEncoder    *encoder;
    vvencAccessUnit *au;
    bool             encode_done;
    AVFrame         *input_frame;
    int              draining;
    int   preset;
    int   qp;
    int   qpa;
    int   intra_refresh_sec;
    int   live_pts_gop;
    int   live_frame_intra;
    int   live_max_future;
    int   live_qp_feedback;
    int   live_frame_trace;
    int   live_tier, live_pictures;
    char *live_profile;
    double live_crf;
    int   live_fast_core;
    int   live_alf;
    int   live_fast_start;
    int   live_inter_threads;
    int   live_intra_qp_offset;
    int   live_strict_maxrate;
    int   live_idr_extra_pct;
    int   forced_idr;
    AVVvencOpenStats open_stats;
#ifdef VVENC_LIVE_RATE_VERSION
    vvencLiveRate *live_rate;
#endif
    int64_t live_cts[256];
    uint64_t live_index[256], live_submitted;
    uint8_t live_used[256];
    int64_t pts_queue[256];
    unsigned pts_read, pts_write, pts_count;
    int64_t pts_first, pts_last, raw_pts_last, dts_last;
    uint64_t packets_out;
    char *level;
    int   tier;
    char *stats;
    AVDictionary *vvenc_opts;
} VVenCContext;

#if defined(VVENC_LIVE_RATE_VERSION) || defined(VVENC_LIVE_PROGRESS_CALLBACK_VERSION)
static VVenCContext *live_context(AVCodecContext *ctx)
{
    return ctx && ctx->codec && ctx->priv_data && !strcmp(ctx->codec->name,"libvvenc") ? ctx->priv_data : NULL;
}
#endif

int av_vvenc_get_open_stats(AVCodecContext *ctx, AVVvencOpenStats *stats)
{
#ifdef VVENC_OPEN_STATS_VERSION
    VVenCContext *s = live_context(ctx);
    vvencOpenStats v;
    if (!stats || !s || !s->encoder || vvenc_get_open_stats(s->encoder, &v))
        return AVERROR(EINVAL);
    *stats = s->open_stats;
    stats->thread_pool_us = v.threadPoolUs;
    stats->preprocess_us = v.preprocessUs;
    stats->mctf_us = v.mctfUs;
    stats->gop_us = v.gopUs;
    stats->picture_slots_us = v.pictureSlotsUs;
    stats->thread_resources_us = v.threadResourcesUs;
    return 0;
#else
    return AVERROR(ENOSYS);
#endif
}

int av_vvenc_live_coded(AVCodecContext *ctx, int64_t pts, int64_t dts, int64_t bits, AVVvencLiveDecision *decision)
{
#ifdef VVENC_LIVE_RATE_VERSION
    VVenCContext *s = live_context(ctx);
    vvencLiveRateDecision d;
    if (!s || vvenc_live_rate_coded(s->live_rate, pts, dts, bits, &d)) return AVERROR_INVALIDDATA;
    if (decision) *decision = (AVVvencLiveDecision){d.requestedQp,d.role,d.predictedBits,d.complexity,
        d.modelKind,d.saturated,d.decisionUs,d.mediaUs,d.qualityQp,d.allowanceBits,d.coefficient,d.roomBits,d.followupBits};
    return 0;
#else
    return AVERROR(ENOSYS);
#endif
}

int av_vvenc_live_written(AVCodecContext *ctx, int64_t dts, int64_t wall, int64_t bits)
{
#ifdef VVENC_LIVE_RATE_VERSION
    VVenCContext *s = live_context(ctx);
    return s && !vvenc_live_rate_written(s->live_rate,dts,wall,bits) ? 0 : AVERROR_INVALIDDATA;
#else
    return AVERROR(ENOSYS);
#endif
}

int av_vvenc_live_pending(AVCodecContext *ctx)
{
#ifdef VVENC_LIVE_RATE_VERSION
    VVenCContext *s = live_context(ctx);
    return s && s->live_rate ? vvenc_live_rate_pending(s->live_rate) : AVERROR(EINVAL);
#else
    return AVERROR(ENOSYS);
#endif
}

int av_vvenc_live_set_wake(AVCodecContext *ctx, AVVvencLiveWakeFn fn, void *opaque)
{
#ifdef VVENC_LIVE_PROGRESS_CALLBACK_VERSION
    VVenCContext *s = live_context(ctx);
    if (!s || !s->encoder)
        return AVERROR(EINVAL);
    return vvenc_encoder_set_progress_callback(s->encoder, fn ? opaque : NULL, fn) == 0
           ? 0 : AVERROR_EXTERNAL;
#else
    return AVERROR(ENOSYS);
#endif
}

static void vvenc_log_callback(void *ctx, int level,
                               const char *fmt, va_list args)
{
    vvenc_config params;
    vvencEncoder *encoder = ctx;
    if (encoder) {
        vvenc_config_default(&params);
        vvenc_get_config(encoder, &params);
        if ((int)params.m_verbosity >= level)
            vfprintf(level == 1 ? stderr : stdout, fmt, args);
    }
}

static void vvenc_set_verbository(vvenc_config *params)
{
    int loglevel = av_log_get_level();
    params->m_verbosity = VVENC_SILENT;
    if (loglevel >= AV_LOG_DEBUG)
        params->m_verbosity = VVENC_DETAILS;
    else if (loglevel >= AV_LOG_VERBOSE)
        params->m_verbosity = VVENC_NOTICE;
    else if (loglevel >= AV_LOG_INFO)
        params->m_verbosity = VVENC_WARNING;
}

static void vvenc_set_pic_format(AVCodecContext *avctx, vvenc_config *params)
{
    params->m_internChromaFormat = VVENC_CHROMA_420;
    params->m_inputBitDepth[0]   = (avctx->pix_fmt == AV_PIX_FMT_YUV420P || avctx->pix_fmt == AV_PIX_FMT_YUVJ420P) ? 8 : 10;
}

static int vvenc_set_color_format(AVCodecContext *avctx, vvenc_config *params, int live_8bit)
{
    int have_color_meta = 0;

    params->m_colourPrimaries         = 2;
    params->m_matrixCoefficients      = 2;
    params->m_transferCharacteristics = 2;
    params->m_videoFullRangeFlag      = false;
    params->m_colourDescriptionPresent = false;

    if (avctx->color_primaries != AVCOL_PRI_UNSPECIFIED) {
        int pri = (int) avctx->color_primaries;
        if (pri < 0 || (pri > 12 && pri != 22))
            return AVERROR(EINVAL);
        params->m_colourPrimaries = pri;
        have_color_meta = 1;
    }
    if (avctx->colorspace != AVCOL_SPC_UNSPECIFIED) {
        int spc = (int) avctx->colorspace;
        if (spc < 0 || spc > 14)
            return AVERROR(EINVAL);
        params->m_matrixCoefficients = spc;
        have_color_meta = 1;
    }
    if (avctx->color_trc != AVCOL_TRC_UNSPECIFIED) {
        int trc = (int) avctx->color_trc;
        if (trc < 0 || trc > 18)
            return AVERROR(EINVAL);
        params->m_transferCharacteristics = trc;
        have_color_meta = 1;

        if (!live_8bit) {
            if (avctx->color_trc == AVCOL_TRC_SMPTE2084)
                params->m_HdrMode = (avctx->color_primaries == AVCOL_PRI_BT2020) ?
                                    VVENC_HDR_PQ_BT2020 : VVENC_HDR_PQ;
            else if (avctx->color_trc == AVCOL_TRC_BT2020_10 || avctx->color_trc == AVCOL_TRC_ARIB_STD_B67)
                params->m_HdrMode = (avctx->color_trc == AVCOL_TRC_BT2020_10 ||
                                     avctx->color_primaries == AVCOL_PRI_BT2020 ||
                                     avctx->colorspace == AVCOL_SPC_BT2020_NCL ||
                                     avctx->colorspace == AVCOL_SPC_BT2020_CL) ?
                                    VVENC_HDR_HLG_BT2020 : VVENC_HDR_HLG;
        }
    }

    if (avctx->color_range == AVCOL_RANGE_JPEG || avctx->pix_fmt == AV_PIX_FMT_YUVJ420P) {
        params->m_videoFullRangeFlag = true;
        have_color_meta = 1;
    } else if (avctx->color_range == AVCOL_RANGE_MPEG) {
        params->m_videoFullRangeFlag = false;
        have_color_meta = 1;
    }

    if (params->m_HdrMode == VVENC_HDR_OFF && have_color_meta) {
        params->m_vuiParametersPresent = 1;
        params->m_colourDescriptionPresent = true;
    }

    if (avctx->chroma_sample_location >= AVCHROMA_LOC_LEFT &&
        avctx->chroma_sample_location <= AVCHROMA_LOC_BOTTOM) {
        params->m_vuiParametersPresent = 1;
        params->m_chromaLocInfoPresent = 1;
        params->m_chromaSampleLocType  = (int) avctx->chroma_sample_location - 1;
    }

    if (avctx->sample_aspect_ratio.num > 0 && avctx->sample_aspect_ratio.den > 0) {
        int sw = 0, sh = 0;
        av_reduce(&sw, &sh, avctx->sample_aspect_ratio.num, avctx->sample_aspect_ratio.den, 65535);
        if (sw > 0 && sh > 0 && sw != sh) {
            params->m_vuiParametersPresent   = 1;
            params->m_aspectRatioInfoPresent = true;
            params->m_aspectRatioIdc         = 255;
            params->m_sarWidth               = sw;
            params->m_sarHeight              = sh;
        }
    }
    return 0;
}

static void vvenc_set_framerate(AVCodecContext *avctx, vvenc_config *params)
{
    if (avctx->framerate.num > 0 && avctx->framerate.den > 0) {
        params->m_FrameRate = avctx->framerate.num;
        params->m_FrameScale = avctx->framerate.den;
    } else {
        params->m_FrameRate = avctx->time_base.den;
        params->m_FrameScale = avctx->time_base.num;
    }

    params->m_TicksPerSecond = -1;   /* auto mode for ticks per frame = 1 */
}

static int vvenc_parse_vvenc_params(AVCodecContext *avctx, vvenc_config *params)
{
    VVenCContext *s = avctx->priv_data;
    const AVDictionaryEntry *en = NULL;
    int parse_ret;
    int ret = 0;

    while ((en = av_dict_iterate(s->vvenc_opts, en))) {
        av_log(avctx, AV_LOG_DEBUG, "vvenc_set_param: '%s:%s'\n", en->key,
               en->value);
        parse_ret = vvenc_set_param(params, en->key, en->value);
        switch (parse_ret) {
        case VVENC_PARAM_BAD_NAME:
            av_log(avctx, AV_LOG_ERROR, "Unknown vvenc option: %s.\n", en->key);
            ret = AVERROR(EINVAL);
            break;
        case VVENC_PARAM_BAD_VALUE:
            av_log(avctx, AV_LOG_ERROR, "Invalid vvenc value for %s: %s.\n", en->key, en->value);
            ret = AVERROR(EINVAL);
            break;
        default:
            break;
        }

        if (!av_strcasecmp(en->key, "rcstatsfile")) {
            av_log(avctx, AV_LOG_ERROR, "vvenc-params 2pass option 'rcstatsfile' "
                   "not available. Use option 'passlogfile'\n");
            ret = AVERROR(EINVAL);
        }
        if (!av_strcasecmp(en->key, "passes") || !av_strcasecmp(en->key, "pass")) {
            av_log(avctx, AV_LOG_ERROR, "vvenc-params 2pass option '%s' "
                   "not available. Use option 'pass'\n", en->key);
            ret = AVERROR(EINVAL);
        }
    }
    return ret;
}

static int vvenc_set_rc_mode(AVCodecContext *avctx, vvenc_config *params)
{
    params->m_RCNumPasses = 1;
    if ((avctx->flags & AV_CODEC_FLAG_PASS1 || avctx->flags & AV_CODEC_FLAG_PASS2)) {
        if (!avctx->bit_rate) {
            av_log(avctx, AV_LOG_ERROR, "A bitrate must be set to use two pass mode.\n");
            return AVERROR(EINVAL);
        }
        params->m_RCNumPasses = 2;
        if (avctx->flags & AV_CODEC_FLAG_PASS1)
            params->m_RCPass = 1;
        else
            params->m_RCPass = 2;
    }

    if (avctx->rc_max_rate) {
#if VVENC_VERSION_INT >= AV_VERSION_INT(1,8,0)
        params->m_RCMaxBitrate = avctx->rc_max_rate;
#endif

#if VVENC_VERSION_INT < AV_VERSION_INT(1,11,0)
        /* rc_max_rate without a bit_rate enables capped CQF mode.
        (QP + subj. optimization + max. bitrate) */
        if (!avctx->bit_rate) {
            av_log(avctx, AV_LOG_ERROR, "Capped Constant Quality Factor mode (capped CQF) "
                   "needs at least vvenc version >= 1.11.0 (current version %s)\n", vvenc_get_version());
            return AVERROR(EINVAL);
        }
#endif
    }
    return 0;
}

static int vvenc_init_extradata(AVCodecContext *avctx, VVenCContext *s)
{
    int ret;
    if (avctx->flags & AV_CODEC_FLAG_GLOBAL_HEADER) {
        ret = vvenc_get_headers(s->encoder, s->au);
        if (0 != ret) {
            av_log(avctx, AV_LOG_ERROR, "cannot get (SPS,PPS) headers: %s\n",
                   vvenc_get_last_error(s->encoder));
            return AVERROR(EINVAL);
        }

        if (s->au->payloadUsedSize <= 0) {
            return AVERROR_INVALIDDATA;
        }

        avctx->extradata_size = s->au->payloadUsedSize;
        avctx->extradata = av_mallocz(avctx->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!avctx->extradata) {
            return AVERROR(ENOMEM);
        }

        memcpy(avctx->extradata, s->au->payload, avctx->extradata_size);
    }
    return 0;
}

static av_cold int vvenc_init(AVCodecContext *avctx)
{
    int ret;
    int framerate;
    VVenCContext *s = avctx->priv_data;
    vvenc_config params;
    int64_t start = av_gettime_relative(), library_start, library_done;
    vvencPresetMode preset = (vvencPresetMode) s->preset;

    if (avctx->flags & AV_CODEC_FLAG_INTERLACED_DCT) {
        av_log(avctx, AV_LOG_ERROR, "interlaced not supported\n");
        return AVERROR(EINVAL);
    }

    vvenc_config_default(&params);

    if (avctx->framerate.num > 0 && avctx->framerate.den > 0)
        framerate = avctx->framerate.num / avctx->framerate.den;
    else
        framerate = avctx->time_base.den / avctx->time_base.num;

    vvenc_init_default(&params, avctx->width, avctx->height, framerate,
                       avctx->bit_rate, s->qp, preset);

    vvenc_set_verbository(&params);

    if (avctx->thread_count > 0)
        params.m_numThreads = avctx->thread_count;

    /* GOP settings (IDR/CRA) */
    if (avctx->flags & AV_CODEC_FLAG_CLOSED_GOP)
        params.m_DecodingRefreshType = VVENC_DRT_IDR;

    if (avctx->gop_size == 1) {
        params.m_GOPSize = 1;
        params.m_IntraPeriod = 1;
    } else
        params.m_IntraPeriodSec = s->intra_refresh_sec;

    params.m_AccessUnitDelimiter = true;
    params.m_usePerceptQPA = s->qpa;
    params.m_levelTier     = (vvencTier) s->tier;

    if (avctx->level > 0)
        params.m_level = (vvencLevel)avctx->level;

    if (s->level) {
        if (VVENC_PARAM_BAD_VALUE == vvenc_set_param(&params, "level", s->level)) {
            av_log(avctx, AV_LOG_ERROR, "Invalid level_idc: %s.\n", s->level);
            return AVERROR(EINVAL);
        }
    }

    vvenc_set_framerate(avctx, &params);

    vvenc_set_pic_format(avctx, &params);

    ret = vvenc_set_color_format(avctx, &params, 0);
    if (ret != 0)
        return ret;

    ret = vvenc_parse_vvenc_params(avctx, &params);
    if (ret != 0)
        return ret;

    ret = vvenc_set_rc_mode(avctx, &params);
    if (ret != 0)
        return ret;
    if (s->live_profile && *s->live_profile) {
#ifdef VVENC_LIVE_RATE_PROFILE_NAME_VERSION
        int resolved_tier = vvenc_live_rate_tier_from_name(s->live_profile);
        if (resolved_tier <= 0 || (s->live_tier && s->live_tier != resolved_tier))
            return AVERROR(EINVAL);
        s->live_tier = resolved_tier;
#else
        return AVERROR(ENOSYS);
#endif
    }
    if (s->live_tier) {
#ifdef VVENC_LIVE_RATE_VERSION
        if (!s->live_pts_gop || s->live_max_future != 10 || s->live_qp_feedback ||
            avctx->bit_rate || avctx->rc_max_rate < 10000 ||
            avctx->rc_max_rate > 100000000 || avctx->pix_fmt != AV_PIX_FMT_YUV420P ||
            avctx->time_base.num != 1 || avctx->time_base.den != 90000 ||
            (avctx->flags & (AV_CODEC_FLAG_PASS1 | AV_CODEC_FLAG_PASS2)) || av_dict_count(s->vvenc_opts) ||
            vvenc_live_rate_profile(&params,s->live_tier,avctx->thread_count,s->live_pictures))
            return AVERROR(EINVAL);
        ret = vvenc_set_color_format(avctx, &params, 1);
        if (ret != 0)
            return ret;
#ifdef VVENC_LIVE_FORCE_IDR_VERSION
        params.m_liveFrameIntra = s->live_frame_intra;
        if (s->live_frame_intra && !s->forced_idr)
            return AVERROR(EINVAL);
#else
        if (s->live_frame_intra)
            return AVERROR(ENOSYS);
#endif
#ifdef VVENC_LIVE_FAST_CORE_VERSION
        if (s->live_fast_core >= 0)
            params.m_liveFastCore = s->live_fast_core;
#endif
        if (s->live_alf >= 0) {
            if (s->live_alf && !params.m_liveFastCore)
                return AVERROR(EINVAL);
            params.m_alf = s->live_alf != 0;
        }
#ifdef VVENC_LIVE_FAST_FIRST_FRAME_VERSION
        params.m_liveFastFirstFrame = s->live_fast_start != 0;
#else
        if (s->live_fast_start)
            return AVERROR(ENOSYS);
#endif
        if (s->live_inter_threads) {
#ifdef VVENC_LIVE_INTER_THREADS_VERSION
            if (!params.m_liveFastCore || s->live_inter_threads < 2 ||
                s->live_inter_threads >= params.m_numThreads)
                return AVERROR(EINVAL);
            params.m_liveInterThreads = s->live_inter_threads;
#else
            return AVERROR(ENOSYS);
#endif
        }
        double crf = s->live_crf >= 0.0 ? s->live_crf : (double)s->qp;
        if (!isfinite(crf) || crf < 0.0 || crf > 63.0)
            return AVERROR(EINVAL);
        s->live_rate = vvenc_live_rate_create(&params, crf, avctx->rc_max_rate);
        if (!s->live_rate) return AVERROR(EINVAL);
#ifdef VVENC_LIVE_STRICT_MAXRATE_VERSION
        if (s->live_strict_maxrate && vvenc_live_rate_set_strict_maxrate(s->live_rate, 1))
            return AVERROR(EINVAL);
#else
        if (s->live_strict_maxrate)
            return AVERROR(ENOSYS);
#endif
#ifdef VVENC_LIVE_INTRA_QP_OFFSET_VERSION
        if (s->live_intra_qp_offset && vvenc_live_rate_set_intra_qp_offset(s->live_rate, s->live_intra_qp_offset))
            return AVERROR(EINVAL);
#else
        if (s->live_intra_qp_offset)
            return AVERROR(ENOSYS);
#endif
#ifdef VVENC_LIVE_IDR_EXTRA_VERSION
        if (s->live_idr_extra_pct >= 0 && vvenc_live_rate_set_idr_extra_pct(s->live_rate, s->live_idr_extra_pct))
            return AVERROR(EINVAL);
#else
        if (s->live_idr_extra_pct >= 0)
            return AVERROR(ENOSYS);
#endif
#else
        return AVERROR(ENOSYS);
#endif
    } else if (s->live_max_future > 4 || s->live_crf >= 0.0) {
        return AVERROR(EINVAL);
    } else {
#ifdef VVENC_LIVE_FAST_CORE_VERSION
        if (s->live_fast_core >= 0)
            return AVERROR(EINVAL);
#endif
        if (s->live_inter_threads || s->live_fast_start || s->live_alf >= 0 || s->live_intra_qp_offset || s->live_strict_maxrate || s->live_idr_extra_pct >= 0)
            return AVERROR(EINVAL);
    }
    if (s->live_max_future && (!s->live_pts_gop || avctx->bit_rate ||
        params.m_LookAhead > 0 || (params.m_maxParallelFrames && !s->live_tier) || params.m_vvencMCTF.MCTFFutureReference))
        return AVERROR(EINVAL);
    if (s->live_frame_trace && !s->live_max_future) return AVERROR(EINVAL);
    if (s->live_qp_feedback && !s->live_max_future) return AVERROR(EINVAL);
    if (s->live_max_future) {
#ifdef VVENC_LIVE_CQF_POLL_VERSION
        params.m_liveCqfPoll = 1;
#else
        return AVERROR(ENOSYS);
#endif
    }

    if (s->live_frame_intra) {
#ifdef VVENC_LIVE_FRAME_INTRA_VERSION
        if (!s->live_pts_gop) return AVERROR(EINVAL);
        params.m_liveFrameIntra = 1;
#else
        return AVERROR(ENOSYS);
#endif
    }
    if (s->live_pts_gop) {
#ifdef VVENC_LIVE_PTS_GOP_VERSION
        if (avctx->time_base.num != 1 || avctx->time_base.den < 1 ||
            avctx->time_base.den > 27000000 || avctx->framerate.num <= 0) {
            av_log(avctx, AV_LOG_ERROR, "live-pts-gop needs time_base=1/N and a nominal frame rate\n");
            return AVERROR(EINVAL);
        }
        params.m_livePtsGop = 1;
        params.m_TicksPerSecond = avctx->time_base.den;
        avctx->has_b_frames = 2;
#else
        av_log(avctx, AV_LOG_ERROR, "live-pts-gop requires the matching VVenC fork\n");
        return AVERROR(ENOSYS);
#endif
    }

    if (avctx->pix_fmt == AV_PIX_FMT_YUV420P) {
#ifdef VVENC_LIVE_INPUT8_VERSION
        if (!s->live_max_future || params.m_inputBitDepth[0] != 8 || params.m_internalBitDepth[0] != 8) {
            av_log(avctx, AV_LOG_ERROR, "byte input requires guarded live CQF with InternalBitDepth=8\n");
            return AVERROR(EINVAL);
        }
#else
        return AVERROR(ENOSYS);
#endif
    }
    s->encoder = vvenc_encoder_create();
    if (!s->encoder) {
        av_log(avctx, AV_LOG_ERROR, "cannot create libvvenc encoder\n");
        return AVERROR(ENOMEM);
    }

    vvenc_set_msg_callback(&params, s->encoder, vvenc_log_callback);
    library_start = av_gettime_relative();
    ret = vvenc_encoder_open(s->encoder, &params);
    library_done = av_gettime_relative();
    if (ret != 0) {
        av_log(avctx, AV_LOG_ERROR, "cannot open libvvenc encoder: %s\n",
               vvenc_get_last_error(s->encoder));
        return AVERROR_EXTERNAL;
    }

    vvenc_get_config(s->encoder, &params);     /* get the adapted config */

    av_log(avctx, AV_LOG_INFO, "libvvenc version: %s\n", vvenc_get_version());
    if (av_log_get_level() >= AV_LOG_VERBOSE)
        av_log(avctx, AV_LOG_INFO, "%s\n", vvenc_get_config_as_string(&params, params.m_verbosity));

    if (params.m_RCNumPasses == 2) {
        ret = vvenc_init_pass(s->encoder, params.m_RCPass - 1, s->stats);
        if (ret != 0) {
            av_log(avctx, AV_LOG_ERROR, "cannot init pass %d: %s\n",  params.m_RCPass,
                   vvenc_get_last_error(s->encoder));
            return AVERROR_EXTERNAL;
        }
    }

    s->au = vvenc_accessUnit_alloc();
    if (!s->au) {
        av_log(avctx, AV_LOG_FATAL, "cannot allocate memory for AU payload\n");
        return AVERROR(ENOMEM);
    }
    vvenc_accessUnit_alloc_payload(s->au, avctx->width * avctx->height);
    if (!s->au->payload) {
        av_log(avctx, AV_LOG_FATAL, "cannot allocate payload memory of size %d\n",
               avctx->width * avctx->height);
        return AVERROR(ENOMEM);
    }

    ret = vvenc_init_extradata(avctx, s);
    if (ret != 0)
        return ret;

    s->encode_done = false;
    s->input_frame = av_frame_alloc();
    if (!s->input_frame) return AVERROR(ENOMEM);
    s->open_stats.setup_us = library_start - start;
    s->open_stats.library_us = library_done - library_start;
    s->open_stats.post_us = av_gettime_relative() - library_done;
    return 0;
}

static av_cold int vvenc_close(AVCodecContext *avctx)
{
    VVenCContext *s = avctx->priv_data;

    int ret = 0;
    av_frame_free(&s->input_frame);
    if (s->au)
        vvenc_accessUnit_free(s->au, true);

    if (s->encoder) {
        vvenc_print_summary(s->encoder);

#ifdef VVENC_LIVE_PROGRESS_CALLBACK_VERSION
        vvenc_encoder_set_progress_callback(s->encoder, NULL, NULL);
#endif
        if (0 != vvenc_encoder_close(s->encoder)) ret = AVERROR_EXTERNAL;
    }
#ifdef VVENC_LIVE_RATE_VERSION
    vvenc_live_rate_free(s->live_rate);
    s->live_rate = NULL;
#endif
    return ret;
}

static av_cold int vvenc_frame(AVCodecContext *avctx, AVPacket *pkt, const AVFrame *frame,
                               int *got_packet, int pending)
{
    VVenCContext *s = avctx->priv_data;
    vvencYUVBuffer *pyuvbuf;
    vvencYUVBuffer yuvbuf;
    int64_t pts = frame ? frame->pts : AV_NOPTS_VALUE;
    int slot = -1;
    int ret;

    pyuvbuf = NULL;
    if (frame) {
        if (s->live_pts_gop) {
            if (pts == AV_NOPTS_VALUE || s->pts_count == FF_ARRAY_ELEMS(s->pts_queue))
                return AVERROR_INVALIDDATA;
#ifdef VVENC_LIVE_TIMING_VERSION
            /* A live rate reservation, future-depth slot and display FIFO
             * must all name the same picture before it can be reordered. */
            if (s->live_rate && (s->pts_count || s->packets_out)) {
                int64_t period = av_rescale_q(1, av_inv_q(avctx->framerate), avctx->time_base);
                if (vvenc_live_next_cts(s->raw_pts_last, s->pts_last, pts, period, 1, &pts))
                    return AVERROR_INVALIDDATA;
            }
#endif
            if ((s->pts_count || s->packets_out) && pts <= s->pts_last)
                return AVERROR_INVALIDDATA;
            if (s->live_max_future) {
                for (slot = 0; slot < FF_ARRAY_ELEMS(s->live_used) && s->live_used[slot]; slot++);
                if (slot == FF_ARRAY_ELEMS(s->live_used)) return AVERROR(ENOBUFS);
            }
        }
        vvenc_YUVBuffer_default(&yuvbuf);
        yuvbuf.liveTrace=s->live_frame_trace;
        if (avctx->pix_fmt == AV_PIX_FMT_YUV420P) {
#ifdef VVENC_LIVE_INPUT8_VERSION
            for (int i = 0; i < 3; ++i) yuvbuf.planes8[i] = frame->data[i];
#else
            return AVERROR(ENOSYS);
#endif
        } else {
            yuvbuf.planes[0].ptr = (int16_t *) frame->data[0];
            yuvbuf.planes[1].ptr = (int16_t *) frame->data[1];
            yuvbuf.planes[2].ptr = (int16_t *) frame->data[2];
        }

        yuvbuf.planes[0].width  = frame->width;
        yuvbuf.planes[0].height = frame->height;
        yuvbuf.planes[0].stride = frame->linesize[0] >> (avctx->pix_fmt != AV_PIX_FMT_YUV420P); /* stride is used in 16bit samples in vvenc */

        yuvbuf.planes[1].width  = frame->width >> 1;
        yuvbuf.planes[1].height = frame->height >> 1;
        yuvbuf.planes[1].stride = frame->linesize[1] >> (avctx->pix_fmt != AV_PIX_FMT_YUV420P);

        yuvbuf.planes[2].width  = frame->width >> 1;
        yuvbuf.planes[2].height = frame->height >> 1;
        yuvbuf.planes[2].stride = frame->linesize[2] >> (avctx->pix_fmt != AV_PIX_FMT_YUV420P);

        yuvbuf.cts = pts;
        yuvbuf.ctsValid = true;
#ifdef VVENC_LIVE_FRAME_INTRA_VERSION
        yuvbuf.forceIntra = s->live_frame_intra && frame->pict_type == AV_PICTURE_TYPE_I;
#ifdef VVENC_LIVE_FORCE_IDR_VERSION
        if (s->live_tier)
            yuvbuf.forceIntra = s->forced_idr && frame->pict_type == AV_PICTURE_TYPE_I;
#endif
#endif
#ifdef VVENC_LIVE_QP_OFFSET_VERSION
        if (s->live_qp_feedback) {
            const AVDictionaryEntry *entry = av_dict_get(frame->metadata, "naki_qp_offset", NULL, 0);
            char *end = NULL;
            long delta = entry ? strtol(entry->value, &end, 10) : 100;
            if (!entry || !end || *end || delta < -63 || delta > 63) return AVERROR_INVALIDDATA;
            yuvbuf.liveQpOffset = delta;
        }
#else
        if (s->live_qp_feedback) return AVERROR(ENOSYS);
#endif
#ifdef VVENC_LIVE_RATE_VERSION
        if (s->live_rate && vvenc_live_rate_submit(s->live_rate,&yuvbuf,av_gettime_relative()))
            return AVERROR_INVALIDDATA;
#endif
        pyuvbuf = &yuvbuf;
    }

    if (!s->encode_done) {
        int status;
#ifdef VVENC_LIVE_CQF_POLL_VERSION
        status = pending ? vvenc_encode_pending(s->encoder, s->au) :
                           vvenc_encode(s->encoder, pyuvbuf, s->au, &s->encode_done);
#else
        status = vvenc_encode(s->encoder, pyuvbuf, s->au, &s->encode_done);
#endif
        if (status != 0) {
            av_log(avctx, AV_LOG_ERROR, "libvvenc encode: %s\n", vvenc_get_last_error(s->encoder));
            return AVERROR_EXTERNAL;
        }
    } else
        return 0;

    if (frame && s->live_pts_gop) {
        if (slot >= 0) {
            s->live_used[slot] = 1;
            s->live_cts[slot] = pts;
            s->live_index[slot] = s->live_submitted++;
        }
        if (!s->pts_count && !s->packets_out)
            s->pts_first = pts;
        s->raw_pts_last = frame->pts;
        s->pts_last = pts;
        s->pts_queue[s->pts_write++ % FF_ARRAY_ELEMS(s->pts_queue)] = pts;
        s->pts_count++;
    }
    if (s->au->payloadUsedSize > 0) {
        int future = -1;
        if (s->live_max_future) {
            for (slot = 0; slot < FF_ARRAY_ELEMS(s->live_used); slot++)
                if (s->live_used[slot] && s->live_cts[slot] == s->au->cts) break;
            if (slot == FF_ARRAY_ELEMS(s->live_used)) return AVERROR_INVALIDDATA;
            future = s->live_submitted - 1 - s->live_index[slot];
            s->live_used[slot] = 0;
            if (future > s->live_max_future) {
                av_log(avctx, AV_LOG_ERROR, "live future bound exceeded: %d > %d\n", future, s->live_max_future);
                return AVERROR(ENOBUFS);
            }
        }
        ret = ff_get_encode_buffer(avctx, pkt, s->au->payloadUsedSize, 0);
        if (ret < 0)
            return ret;

        memcpy(pkt->data, s->au->payload, s->au->payloadUsedSize);
        if (future >= 0) {
            AVDictionary *info = NULL;
            size_t size;
            uint8_t *data;
            av_dict_set_int(&info, "live_future_frames", future, 0);
#ifdef VVENC_LIVE_QP_OFFSET_VERSION
            if (s->live_qp_feedback || s->live_tier) av_dict_set_int(&info, "live_slice_qp", s->au->liveSliceQp, 0);
#endif
            if(s->live_frame_trace) {
                av_dict_set_int(&info,"vvenc_trace_version",VVENC_LIVE_FRAME_TRACE_VERSION,0);
                av_dict_set_int(&info,"vvenc_trace_cts",s->au->cts,0);
                av_dict_set_int(&info,"vvenc_trace_poc",s->au->poc,0);
#define PUT_TRACE(n) av_dict_set_int(&info,"vvenc_"#n,s->au->liveTrace.n,0);
                VVENC_LIVE_FRAME_TRACE_FIELDS(PUT_TRACE)
#undef PUT_TRACE
            }
            data = av_packet_pack_dictionary(info, &size);
            av_dict_free(&info);
            if (!data) return AVERROR(ENOMEM);
            ret = av_packet_add_side_data(pkt, AV_PKT_DATA_STRINGS_METADATA, data, size);
            if (ret < 0) { av_free(data); return ret; }
        }

        if (s->au->ctsValid)
            pkt->pts = s->au->cts;
        if (s->au->dtsValid)
            pkt->dts = s->au->dts;
        if (s->live_pts_gop) {
            /* Decode timestamps follow the input display timeline shifted by
             * two pictures, the maximum reordering of this GOP4 profile.
             * POC arithmetic with a nominal frame duration fails for VFR.
             * No extra frame buffer: this is a bounded timestamp FIFO. */
            if (s->packets_out < 2) {
                int64_t lead = av_rescale_q(2 - s->packets_out,
                                            av_inv_q(avctx->framerate), avctx->time_base);
                if (lead <= 0 || s->pts_first < INT64_MIN + lead)
                    return AVERROR_INVALIDDATA;
                pkt->dts = s->pts_first - lead;
            } else {
                if (!s->pts_count)
                    return AVERROR_BUG;
                pkt->dts = s->pts_queue[s->pts_read++ % FF_ARRAY_ELEMS(s->pts_queue)];
                s->pts_count--;
            }
            if ((s->au->dtsValid && pkt->dts != s->au->dts) ||
                pkt->dts > pkt->pts || (s->packets_out && pkt->dts <= s->dts_last))
                return AVERROR_INVALIDDATA;
            s->dts_last = pkt->dts;
            s->packets_out++;
        }
        pkt->flags |= AV_PKT_FLAG_KEY * s->au->rap;
        ret = ff_encode_add_stats_side_data(pkt, 0, NULL, 0,
                    s->au->sliceType == VVENC_I_SLICE ? AV_PICTURE_TYPE_I :
                    s->au->sliceType == VVENC_P_SLICE ? AV_PICTURE_TYPE_P : AV_PICTURE_TYPE_B);
        if (ret < 0) return ret;

        *got_packet = 1;
        return 0;
    }

    return 0;
}

static const enum AVPixelFormat pix_fmts_vvenc[] = {
    AV_PIX_FMT_YUV420P10,
#ifdef VVENC_LIVE_INPUT8_VERSION
    AV_PIX_FMT_YUV420P,
#endif
    AV_PIX_FMT_NONE
};

static int vvenc_receive_packet(AVCodecContext *avctx, AVPacket *pkt)
{
    VVenCContext *s = avctx->priv_data;
    int ret, got = 0;
    if (s->encode_done) return AVERROR_EOF;
    if (s->live_max_future && s->live_submitted && !s->draining) {
        ret = vvenc_frame(avctx, pkt, NULL, &got, 1);
        if (ret < 0) return ret;
        if (got) return 0;
    }
    ret = ff_encode_get_frame(avctx, s->input_frame);
    if (ret == AVERROR_EOF) s->draining = 1;
    else if (ret < 0) return ret;
    ret = vvenc_frame(avctx, pkt, s->draining ? NULL : s->input_frame, &got, 0);
    av_frame_unref(s->input_frame);
    if (ret < 0) return ret;
    return got ? 0 : s->encode_done ? AVERROR_EOF : AVERROR(EAGAIN);
}

#define OFFSET(x) offsetof(VVenCContext, x)
#define VE AV_OPT_FLAG_VIDEO_PARAM | AV_OPT_FLAG_ENCODING_PARAM
static const AVOption options[] = {
    { "preset",       "set encoding preset", OFFSET(preset), AV_OPT_TYPE_INT, {.i64 = 2}, 0, 4, VE, "preset"},
    { "faster",       "0", 0, AV_OPT_TYPE_CONST, {.i64 = VVENC_FASTER}, INT_MIN, INT_MAX, VE, "preset" },
    { "fast",         "1", 0, AV_OPT_TYPE_CONST, {.i64 = VVENC_FAST},   INT_MIN, INT_MAX, VE, "preset" },
    { "medium",       "2", 0, AV_OPT_TYPE_CONST, {.i64 = VVENC_MEDIUM}, INT_MIN, INT_MAX, VE, "preset" },
    { "slow",         "3", 0, AV_OPT_TYPE_CONST, {.i64 = VVENC_SLOW},   INT_MIN, INT_MAX, VE, "preset" },
    { "slower",       "4", 0, AV_OPT_TYPE_CONST, {.i64 = VVENC_SLOWER}, INT_MIN, INT_MAX, VE, "preset" },
    { "qp",           "set quantization",          OFFSET(qp), AV_OPT_TYPE_INT,  {.i64 = 32}, -1, 63, VE },
    { "qpa",          "set subjective (perceptually motivated) optimization", OFFSET(qpa), AV_OPT_TYPE_BOOL, {.i64 = 1},  0, 1, VE},
    { "passlogfile",  "Filename for 2 pass stats", OFFSET(stats), AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, VE},
    { "stats",        "Filename for 2 pass stats", OFFSET(stats), AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, VE},
    { "period",       "set (intra) refresh period in seconds", OFFSET(intra_refresh_sec), AV_OPT_TYPE_INT,  {.i64 = 1},  1, INT_MAX, VE },
    { "live-pts-gop", "fork: PTS-grid CRA and timestamp FIFO for the live GOP4 profile", OFFSET(live_pts_gop), AV_OPT_TYPE_BOOL, {.i64 = 0}, 0, 1, VE },
    { "live-frame-trace", "fork: opt-in per-picture internal telemetry", OFFSET(live_frame_trace), AV_OPT_TYPE_BOOL, {.i64 = 0}, 0, 1, VE },
    { "live-qp-feedback", "fork: require per-picture naki_qp_offset metadata in live CQF", OFFSET(live_qp_feedback), AV_OPT_TYPE_BOOL, {.i64 = 0}, 0, 1, VE },
    { "live-max-future", "fork: fail if CQF AU release has more than N submitted future pictures (0 disables)", OFFSET(live_max_future), AV_OPT_TYPE_INT, {.i64 = 0}, 0, 10, VE },
#ifdef VVENC_LIVE_RATE_PROFILE_NAME_VERSION
    { "live-tier", "closed-loop GOP4: 0 off, 5 bvc2_fast, 7 bvc2_quality", OFFSET(live_tier), AV_OPT_TYPE_INT, {.i64=0}, 0, 7, VE },
    { "live-profile", "closed-loop GOP4: bvc2_fast (fast, fast_lite, live) or bvc2_quality (quality, fast_beat)", OFFSET(live_profile), AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, VE },
#elif defined(VVENC_LIVE_RATE_FAST_VARIANTS_VERSION)
    { "live-tier", "closed-loop GOP4 (1 Live, 2 Quality, 3 Potato, 4 Fast, 5 FastLite, 6 FastSub35, 7 FastBeat); caller reports coded and written packets", OFFSET(live_tier), AV_OPT_TYPE_INT, {.i64=0}, 0, 7, VE },
#else
    { "live-tier", "closed-loop GOP4 (1 Live, 2 Quality, 3 Potato, 4 Fast); caller reports coded and written packets", OFFSET(live_tier), AV_OPT_TYPE_INT, {.i64=0}, 0, 4, VE },
#endif
    { "live-pictures", "parallel pictures for closed-loop GOP4", OFFSET(live_pictures), AV_OPT_TYPE_INT, {.i64=4}, 4, 8, VE },
    { "live-crf", "Live GOP4: fractional CRF quality anchor (<0 uses qp)", OFFSET(live_crf), AV_OPT_TYPE_DOUBLE, {.dbl=-1.0}, -1.0, 63.0, VE },
#ifdef VVENC_LIVE_FAST_CORE_VERSION
    { "live-fast-core", "Live GOP4: Tencent-subset fast core (-1 profile default, 0 legacy, 1 fast core)", OFFSET(live_fast_core), AV_OPT_TYPE_INT, {.i64=-1}, -1, 1, VE },
#endif
    { "live-alf", "Live GOP4: inter-anchor luma ALF (-1 profile default, 0 off, 1 on)", OFFSET(live_alf), AV_OPT_TYPE_INT, {.i64=-1}, -1, 1, VE },
    { "live-fast-start", "Live GOP4: fast first-frame (poc=0) IDR startup mode", OFFSET(live_fast_start), AV_OPT_TYPE_BOOL, {.i64=0}, 0, 1, VE },
    { "live-inter-threads", "Live FastCore workers outside I pictures (0 uses all encoder threads)", OFFSET(live_inter_threads), AV_OPT_TYPE_INT, {.i64=0}, 0, 63, VE },
    { "live-strict-maxrate", "Prioritize the live rate target with less headroom for scene changes and recovery (soft limit)", OFFSET(live_strict_maxrate), AV_OPT_TYPE_BOOL, {.i64=0}, 0, 1, VE },
    { "live-intra-qp-offset", "Live GOP4: I-frame QP offset (-12..12; positive shrinks I-frame)", OFFSET(live_intra_qp_offset), AV_OPT_TYPE_INT, {.i64=0}, -12, 12, VE },
    { "live-idr-extra-pct", "Live GOP4: extra soft-cap budget for periodic IDRs (-1 profile default 8 on FastCore, 0 off, 1..25% of maxrate)", OFFSET(live_idr_extra_pct), AV_OPT_TYPE_INT, {.i64=-1}, -1, 25, VE },
#ifdef VVENC_LIVE_FORCE_IDR_VERSION
    { "forced-idr", "Live GOP4: encode a requested I picture as a closed IDR", OFFSET(forced_idr), AV_OPT_TYPE_BOOL, {.i64=1}, 0, 1, VE },
#endif
    { "live-frame-intra", "Caller schedules refreshes after startup (closed IDR in Live/Quality, ordinary I in serial live mode)", OFFSET(live_frame_intra), AV_OPT_TYPE_BOOL, {.i64 = 0}, 0, 1, VE },
    { "vvenc-params", "set the vvenc configuration using a :-separated list of key=value parameters", OFFSET(vvenc_opts), AV_OPT_TYPE_DICT, { 0 }, 0, 0, VE },
    { "level",        "Specify level (as defined by Annex A)", OFFSET(level), AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, VE},
    { "tier",         "set vvc tier", OFFSET(tier), AV_OPT_TYPE_INT, {.i64 = 0},  0, 1, VE, "tier"},
    { "main",         "main", 0, AV_OPT_TYPE_CONST, {.i64 = 0}, INT_MIN, INT_MAX, VE, "tier"},
    { "high",         "high", 0, AV_OPT_TYPE_CONST, {.i64 = 1}, INT_MIN, INT_MAX, VE, "tier"},
    {NULL}
};

static const AVClass class = {
    .class_name = "libvvenc",
    .item_name  = av_default_item_name,
    .option     = options,
    .version    = LIBAVUTIL_VERSION_INT,
};

static const FFCodecDefault vvenc_defaults[] = {
    { "b", "0" },
    { "g", "-1" },
    { NULL },
};

const FFCodec ff_libvvenc_encoder = {
    .p.name         = "libvvenc",
    CODEC_LONG_NAME("libvvenc H.266 / VVC"),
    .p.type         = AVMEDIA_TYPE_VIDEO,
    .p.id           = AV_CODEC_ID_VVC,
    .p.capabilities = AV_CODEC_CAP_DR1 | AV_CODEC_CAP_DELAY |
                      AV_CODEC_CAP_OTHER_THREADS,
    .p.profiles     = NULL_IF_CONFIG_SMALL(ff_vvc_profiles),
    .p.priv_class   = &class,
    .p.wrapper_name = "libvvenc",
    .priv_data_size = sizeof(VVenCContext),
    CODEC_PIXFMTS_ARRAY(pix_fmts_vvenc),
    .color_ranges   = AVCOL_RANGE_MPEG | AVCOL_RANGE_JPEG,
    .init           = vvenc_init,
    FF_CODEC_RECEIVE_PACKET_CB(vvenc_receive_packet),
    .close          = vvenc_close,
    .defaults       = vvenc_defaults,
    .caps_internal  = FF_CODEC_CAP_INIT_CLEANUP | FF_CODEC_CAP_AUTO_THREADS
};
