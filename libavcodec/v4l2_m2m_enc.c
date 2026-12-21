/*
 * V4L2 mem2mem encoders
 *
 * Copyright (C) 2017 Alexis Ballier <aballier@gentoo.org>
 * Copyright (C) 2017 Jorge Ramirez <jorge.ramirez-ortiz@linaro.org>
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

#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <search.h>
#include "encode.h"
#include "libavcodec/avcodec.h"
#include "libavcodec/bsf.h"
#include "libavutil/imgutils.h"
#include "libavutil/mastering_display_metadata.h"
#include "libavutil/mathematics.h"
#include "libavutil/mem.h"
#include "libavutil/pixdesc.h"
#include "libavutil/pixfmt.h"
#include "libavutil/opt.h"
#include "codec_internal.h"
#include "hwconfig.h"
#include "libavutil/hwcontext.h"
#include "profiles.h"
#include "v4l2_context.h"
#include "v4l2_m2m.h"
#include "v4l2_fmt.h"

#define MPEG_CID(x) V4L2_CID_MPEG_VIDEO_##x
#define MPEG_VIDEO(x) V4L2_MPEG_VIDEO_##x

static inline void v4l2_set_timeperframe(V4L2m2mContext *s, unsigned int num, unsigned int den)
{
    struct v4l2_streamparm parm = { 0 };

    parm.type = V4L2_TYPE_IS_MULTIPLANAR(s->output.type) ? V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE : V4L2_BUF_TYPE_VIDEO_OUTPUT;
    parm.parm.output.timeperframe.denominator = den;
    parm.parm.output.timeperframe.numerator = num;

    if (ioctl(s->fd, VIDIOC_S_PARM, &parm) < 0)
        av_log(s->avctx, AV_LOG_WARNING, "Failed to set timeperframe");
}

static inline void v4l2_set_ext_ctrl(V4L2m2mContext *s, unsigned int id, signed int value, const char *name, int log_warning)
{
    struct v4l2_ext_controls ctrls = { { 0 } };
    struct v4l2_ext_control ctrl = { 0 };

    /* set ctrls */
    ctrls.ctrl_class = V4L2_CTRL_CLASS_MPEG;
    ctrls.controls = &ctrl;
    ctrls.count = 1;

    /* set ctrl*/
    ctrl.value = value;
    ctrl.id = id;

    if (ioctl(s->fd, VIDIOC_S_EXT_CTRLS, &ctrls) < 0)
        av_log(s->avctx, log_warning || errno != EINVAL ? AV_LOG_WARNING : AV_LOG_DEBUG,
               "Failed to set %s: %s\n", name, strerror(errno));
    else
        av_log(s->avctx, AV_LOG_DEBUG, "Encoder: %s = %d\n", name, value);
}

static inline int v4l2_get_ext_ctrl(V4L2m2mContext *s, unsigned int id, signed int *value, const char *name, int log_warning)
{
    struct v4l2_ext_controls ctrls = { { 0 } };
    struct v4l2_ext_control ctrl = { 0 };
    int ret;

    /* set ctrls */
    ctrls.ctrl_class = V4L2_CTRL_CLASS_MPEG;
    ctrls.controls = &ctrl;
    ctrls.count = 1;

    /* set ctrl*/
    ctrl.id = id ;

    ret = ioctl(s->fd, VIDIOC_G_EXT_CTRLS, &ctrls);
    if (ret < 0) {
        av_log(s->avctx, log_warning || errno != EINVAL ? AV_LOG_WARNING : AV_LOG_DEBUG,
               "Failed to get %s\n", name);
        return ret;
    }

    *value = ctrl.value;

    return 0;
}

static inline unsigned int v4l2_h264_profile_from_ff(int p)
{
    static const struct h264_profile  {
        unsigned int ffmpeg_val;
        unsigned int v4l2_val;
    } profile[] = {
        { AV_PROFILE_H264_CONSTRAINED_BASELINE, MPEG_VIDEO(H264_PROFILE_CONSTRAINED_BASELINE) },
        { AV_PROFILE_H264_HIGH_444_PREDICTIVE, MPEG_VIDEO(H264_PROFILE_HIGH_444_PREDICTIVE) },
        { AV_PROFILE_H264_HIGH_422_INTRA, MPEG_VIDEO(H264_PROFILE_HIGH_422_INTRA) },
        { AV_PROFILE_H264_HIGH_444_INTRA, MPEG_VIDEO(H264_PROFILE_HIGH_444_INTRA) },
        { AV_PROFILE_H264_HIGH_10_INTRA, MPEG_VIDEO(H264_PROFILE_HIGH_10_INTRA) },
        { AV_PROFILE_H264_HIGH_422, MPEG_VIDEO(H264_PROFILE_HIGH_422) },
        { AV_PROFILE_H264_BASELINE, MPEG_VIDEO(H264_PROFILE_BASELINE) },
        { AV_PROFILE_H264_EXTENDED, MPEG_VIDEO(H264_PROFILE_EXTENDED) },
        { AV_PROFILE_H264_HIGH_10, MPEG_VIDEO(H264_PROFILE_HIGH_10) },
        { AV_PROFILE_H264_MAIN, MPEG_VIDEO(H264_PROFILE_MAIN) },
        { AV_PROFILE_H264_HIGH, MPEG_VIDEO(H264_PROFILE_HIGH) },
    };
    int i;

    for (i = 0; i < FF_ARRAY_ELEMS(profile); i++) {
        if (profile[i].ffmpeg_val == p)
            return profile[i].v4l2_val;
    }
    return AVERROR(ENOENT);
}

static inline int v4l2_mpeg4_profile_from_ff(int p)
{
    static const struct mpeg4_profile {
        unsigned int ffmpeg_val;
        unsigned int v4l2_val;
    } profile[] = {
        { AV_PROFILE_MPEG4_ADVANCED_CODING, MPEG_VIDEO(MPEG4_PROFILE_ADVANCED_CODING_EFFICIENCY) },
        { AV_PROFILE_MPEG4_ADVANCED_SIMPLE, MPEG_VIDEO(MPEG4_PROFILE_ADVANCED_SIMPLE) },
        { AV_PROFILE_MPEG4_SIMPLE_SCALABLE, MPEG_VIDEO(MPEG4_PROFILE_SIMPLE_SCALABLE) },
        { AV_PROFILE_MPEG4_SIMPLE, MPEG_VIDEO(MPEG4_PROFILE_SIMPLE) },
        { AV_PROFILE_MPEG4_CORE, MPEG_VIDEO(MPEG4_PROFILE_CORE) },
    };
    int i;

    for (i = 0; i < FF_ARRAY_ELEMS(profile); i++) {
        if (profile[i].ffmpeg_val == p)
            return profile[i].v4l2_val;
    }
    return AVERROR(ENOENT);
}

static int v4l2_check_b_frame_support(V4L2m2mContext *s)
{
    if (s->avctx->max_b_frames)
        av_log(s->avctx, AV_LOG_WARNING, "Encoder does not support b-frames yet\n");

    v4l2_set_ext_ctrl(s, MPEG_CID(B_FRAMES), 0, "number of B-frames", 0);
    v4l2_get_ext_ctrl(s, MPEG_CID(B_FRAMES), &s->avctx->max_b_frames, "number of B-frames", 0);
    if (s->avctx->max_b_frames == 0)
        return 0;

    avpriv_report_missing_feature(s->avctx, "DTS/PTS calculation for V4L2 encoding");

    return AVERROR_PATCHWELCOME;
}

static inline void v4l2_subscribe_eos_event(V4L2m2mContext *s)
{
    struct v4l2_event_subscription sub;

    memset(&sub, 0, sizeof(sub));
    sub.type = V4L2_EVENT_EOS;
    if (ioctl(s->fd, VIDIOC_SUBSCRIBE_EVENT, &sub) < 0)
        av_log(s->avctx, AV_LOG_WARNING,
               "the v4l2 driver does not support end of stream VIDIOC_SUBSCRIBE_EVENT\n");
}

/* HDR10 static metadata of the input, for the encoder to put in the stream */
static void v4l2_set_hdr10(V4L2m2mContext *s)
{
    AVCodecContext *avctx = s->avctx;
    const AVFrameSideData *sd;
    struct v4l2_ext_control ctrl = { 0 };
    struct v4l2_ext_controls ctrls = { .which = V4L2_CTRL_WHICH_CUR_VAL, .count = 1, .controls = &ctrl };

    sd = av_frame_side_data_get(avctx->decoded_side_data, avctx->nb_decoded_side_data,
                                AV_FRAME_DATA_MASTERING_DISPLAY_METADATA);
    if (sd) {
        const AVMasteringDisplayMetadata *mdm = (const AVMasteringDisplayMetadata *)sd->data;
        struct v4l2_ctrl_hdr10_mastering_display m = { 0 };
        /* The SEI's order is green, blue, red; FFmpeg's red, green, blue */
        static const int order[3] = { 1, 2, 0 };
        int i;

        if (mdm->has_primaries) {
            for (i = 0; i < 3; i++) {
                m.display_primaries_x[i] = av_rescale(mdm->display_primaries[order[i]][0].num, 50000,
                                                      mdm->display_primaries[order[i]][0].den);
                m.display_primaries_y[i] = av_rescale(mdm->display_primaries[order[i]][1].num, 50000,
                                                      mdm->display_primaries[order[i]][1].den);
            }
            m.white_point_x = av_rescale(mdm->white_point[0].num, 50000, mdm->white_point[0].den);
            m.white_point_y = av_rescale(mdm->white_point[1].num, 50000, mdm->white_point[1].den);
        }
        if (mdm->has_luminance) {
            m.max_display_mastering_luminance = av_rescale(mdm->max_luminance.num, 10000, mdm->max_luminance.den);
            m.min_display_mastering_luminance = av_rescale(mdm->min_luminance.num, 10000, mdm->min_luminance.den);
        }
        ctrl.id = V4L2_CID_COLORIMETRY_HDR10_MASTERING_DISPLAY;
        ctrl.size = sizeof(m);
        ctrl.ptr = &m;
        if (ioctl(s->fd, VIDIOC_S_EXT_CTRLS, &ctrls) < 0)
            av_log(avctx, AV_LOG_WARNING, "Failed to set the mastering display metadata\n");
    }

    sd = av_frame_side_data_get(avctx->decoded_side_data, avctx->nb_decoded_side_data,
                                AV_FRAME_DATA_CONTENT_LIGHT_LEVEL);
    if (sd) {
        const AVContentLightMetadata *clm = (const AVContentLightMetadata *)sd->data;
        struct v4l2_ctrl_hdr10_cll_info cll = {
            .max_content_light_level = FFMIN(clm->MaxCLL, UINT16_MAX),
            .max_pic_average_light_level = FFMIN(clm->MaxFALL, UINT16_MAX),
        };

        ctrl.id = V4L2_CID_COLORIMETRY_HDR10_CLL_INFO;
        ctrl.size = sizeof(cll);
        ctrl.ptr = &cll;
        if (ioctl(s->fd, VIDIOC_S_EXT_CTRLS, &ctrls) < 0)
            av_log(avctx, AV_LOG_WARNING, "Failed to set the content light level\n");
    }
}

static int v4l2_prepare_encoder(V4L2m2mContext *s)
{
    AVCodecContext *avctx = s->avctx;
    int qmin_cid, qmax_cid, qmin, qmax;
    int ret, val;

    /**
     * requirements
     */
    v4l2_subscribe_eos_event(s);

    ret = v4l2_check_b_frame_support(s);
    if (ret)
        return ret;

    /**
     * settings
     */
    if (avctx->framerate.num || avctx->framerate.den)
        v4l2_set_timeperframe(s, avctx->framerate.den, avctx->framerate.num);

    /* set ext ctrls */
    /* Headers in front of the first frame, not in a packet of their own */
    v4l2_set_ext_ctrl(s, MPEG_CID(HEADER_MODE), MPEG_VIDEO(HEADER_MODE_JOINED_WITH_1ST_FRAME), "header mode", 0);
    v4l2_set_ext_ctrl(s, MPEG_CID(BITRATE) , avctx->bit_rate, "bit rate", 1);
    v4l2_set_ext_ctrl(s, MPEG_CID(FRAME_RC_ENABLE), 1, "frame level rate control", 0);
    v4l2_set_ext_ctrl(s, MPEG_CID(GOP_SIZE), avctx->gop_size,"gop size", 1);

    av_log(avctx, AV_LOG_DEBUG,
        "Encoder Context: id (%d), profile (%d), frame rate(%d/%d), number b-frames (%d), "
        "gop size (%d), bit rate (%"PRId64"), qmin (%d), qmax (%d)\n",
        avctx->codec_id, avctx->profile, avctx->framerate.num, avctx->framerate.den,
        avctx->max_b_frames, avctx->gop_size, avctx->bit_rate, avctx->qmin, avctx->qmax);

    switch (avctx->codec_id) {
    case AV_CODEC_ID_H264:
        if (avctx->profile != AV_PROFILE_UNKNOWN) {
            val = v4l2_h264_profile_from_ff(avctx->profile);
            if (val < 0)
                av_log(avctx, AV_LOG_WARNING, "h264 profile not found\n");
            else
                v4l2_set_ext_ctrl(s, MPEG_CID(H264_PROFILE), val, "h264 profile", 1);
        }
        qmin_cid = MPEG_CID(H264_MIN_QP);
        qmax_cid = MPEG_CID(H264_MAX_QP);
        qmin = 0;
        qmax = 51;
        break;
    case AV_CODEC_ID_MPEG4:
        if (avctx->profile != AV_PROFILE_UNKNOWN) {
            val = v4l2_mpeg4_profile_from_ff(avctx->profile);
            if (val < 0)
                av_log(avctx, AV_LOG_WARNING, "mpeg4 profile not found\n");
            else
                v4l2_set_ext_ctrl(s, MPEG_CID(MPEG4_PROFILE), val, "mpeg4 profile", 1);
        }
        qmin_cid = MPEG_CID(MPEG4_MIN_QP);
        qmax_cid = MPEG_CID(MPEG4_MAX_QP);
        if (avctx->flags & AV_CODEC_FLAG_QPEL)
            v4l2_set_ext_ctrl(s, MPEG_CID(MPEG4_QPEL), 1, "qpel", 1);
        qmin = 1;
        qmax = 31;
        break;
    case AV_CODEC_ID_HEVC:
        if (avctx->profile == AV_PROFILE_HEVC_MAIN)
            v4l2_set_ext_ctrl(s, MPEG_CID(HEVC_PROFILE), MPEG_VIDEO(HEVC_PROFILE_MAIN), "hevc profile", 1);
        else if (avctx->profile == AV_PROFILE_HEVC_MAIN_10)
            v4l2_set_ext_ctrl(s, MPEG_CID(HEVC_PROFILE), MPEG_VIDEO(HEVC_PROFILE_MAIN_10), "hevc profile", 1);
        v4l2_set_hdr10(s);
        qmin_cid = MPEG_CID(HEVC_MIN_QP);
        qmax_cid = MPEG_CID(HEVC_MAX_QP);
        qmin = 0;
        qmax = 51;
        break;
    case AV_CODEC_ID_H263:
        qmin_cid = MPEG_CID(H263_MIN_QP);
        qmax_cid = MPEG_CID(H263_MAX_QP);
        qmin = 1;
        qmax = 31;
        break;
    case AV_CODEC_ID_VP8:
        qmin_cid = MPEG_CID(VPX_MIN_QP);
        qmax_cid = MPEG_CID(VPX_MAX_QP);
        qmin = 0;
        qmax = 127;
        break;
    case AV_CODEC_ID_VP9:
        qmin_cid = MPEG_CID(VPX_MIN_QP);
        qmax_cid = MPEG_CID(VPX_MAX_QP);
        qmin = 0;
        qmax = 255;
        break;
    default:
        return 0;
    }

    if (avctx->qmin >= 0 && avctx->qmax >= 0 && avctx->qmin > avctx->qmax) {
        av_log(avctx, AV_LOG_WARNING, "Invalid qmin:%d qmax:%d. qmin should not "
                                      "exceed qmax\n", avctx->qmin, avctx->qmax);
    } else {
        qmin = avctx->qmin >= 0 ? avctx->qmin : qmin;
        qmax = avctx->qmax >= 0 ? avctx->qmax : qmax;
    }

    v4l2_set_ext_ctrl(s, qmin_cid, qmin, "minimum video quantizer scale",
                      avctx->qmin >= 0);
    v4l2_set_ext_ctrl(s, qmax_cid, qmax, "maximum video quantizer scale",
                      avctx->qmax >= 0);

    return 0;
}

static int v4l2_send_frame(AVCodecContext *avctx, const AVFrame *frame)
{
    V4L2m2mContext *s = ((V4L2m2mPriv*)avctx->priv_data)->context;
    V4L2Context *const output = &s->output;

#ifdef V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME
    if (frame && frame->pict_type == AV_PICTURE_TYPE_I)
        v4l2_set_ext_ctrl(s, MPEG_CID(FORCE_KEY_FRAME), 0, "force key frame", 1);
#endif

    return ff_v4l2_context_enqueue_frame(output, frame);
}

static int v4l2_output_free(const V4L2Context *output)
{
    if (!output->buffers)
        return 1;

    for (int i = 0; i < output->num_buffers; i++)
        if (output->buffers[i].status != V4L2BUF_IN_DRIVER)
            return 1;

    return 0;
}

static int v4l2_receive_packet(AVCodecContext *avctx, AVPacket *avpkt)
{
    V4L2m2mContext *s = ((V4L2m2mPriv*)avctx->priv_data)->context;
    V4L2Context *const capture = &s->capture;
    V4L2Context *const output = &s->output;
    AVFrame *frame = s->frame;
    int ret;

    if (s->draining)
        goto dequeue;

    if (!frame->buf[0]) {
        ret = ff_encode_get_frame(avctx, frame);
        if (ret < 0 && ret != AVERROR_EOF)
            return ret;

        if (ret == AVERROR_EOF)
            frame = NULL;
    }

    ret = v4l2_send_frame(avctx, frame);
    if (ret != AVERROR(EAGAIN))
        av_frame_unref(frame);

    if (ret < 0 && ret != AVERROR(EAGAIN))
        return ret;

    if (!output->streamon) {
        ret = ff_v4l2_context_set_status(output, VIDIOC_STREAMON);
        if (ret) {
            av_log(avctx, AV_LOG_ERROR, "VIDIOC_STREAMON failed on output context\n");
            return ret;
        }
    }

    if (!capture->streamon) {
        ret = ff_v4l2_context_set_status(capture, VIDIOC_STREAMON);
        if (ret) {
            av_log(avctx, AV_LOG_ERROR, "VIDIOC_STREAMON failed on capture context\n");
            return ret;
        }
    }

dequeue:
    /*
     * A mem2mem device signals POLLOUT only for an input buffer it has
     * finished with, so blocking here while input buffers are still free would
     * hold back the next frame until the current one is encoded, and the
     * device would idle while the caller prepares it. Keep frames queued ahead
     * instead, and wait only once every input buffer is in the driver.
     */
    return ff_v4l2_context_dequeue_packet(capture, avpkt,
                                          s->draining || !v4l2_output_free(output) ? -1 : 0);
}

/* The layout of the frames: DRM PRIME frames give it apart from their format */
static enum AVPixelFormat v4l2_source_format(const AVCodecContext *avctx)
{
    if (avctx->pix_fmt != AV_PIX_FMT_DRM_PRIME)
        return avctx->pix_fmt;
    if (avctx->hw_frames_ctx)
        return ((const AVHWFramesContext *)avctx->hw_frames_ctx->data)->sw_format;
    return avctx->sw_pix_fmt;
}

/*
 * Containers that want the stream headers up front, as Matroska does, need
 * them before the first frame, and a V4L2 encoder may only write them in
 * front of it. Encode one black frame with a second instance and keep the
 * headers that the extract_extradata filter finds in it.
 */
static av_cold int v4l2_encode_extradata(AVCodecContext *avctx)
{
    const AVBitStreamFilter *filter = av_bsf_get_by_name("extract_extradata");
    AVCodecContext *probe = NULL;
    AVBSFContext *bsf = NULL;
    AVFrame *frame = NULL;
    AVPacket *pkt = NULL;
    const uint8_t *data;
    size_t size;
    int ret;

    if (!filter)
        return AVERROR_BSF_NOT_FOUND;

    probe = avcodec_alloc_context3(avctx->codec);
    frame = av_frame_alloc();
    pkt = av_packet_alloc();
    if (!probe || !frame || !pkt) {
        ret = AVERROR(ENOMEM);
        goto out;
    }
    probe->width = avctx->width;
    probe->height = avctx->height;
    /* the probe encodes a frame of its own, in memory, of the same layout */
    probe->pix_fmt = v4l2_source_format(avctx);
    probe->time_base = avctx->time_base;
    probe->framerate = avctx->framerate;
    probe->bit_rate = avctx->bit_rate;
    probe->gop_size = avctx->gop_size;
    probe->max_b_frames = avctx->max_b_frames;
    probe->profile = avctx->profile;
    probe->level = avctx->level;
    probe->color_range = avctx->color_range;
    probe->color_primaries = avctx->color_primaries;
    probe->color_trc = avctx->color_trc;
    probe->colorspace = avctx->colorspace;
    probe->flags = avctx->flags & ~AV_CODEC_FLAG_GLOBAL_HEADER;
    /* One frame goes through: fewer buffers to set up and tear down */
    av_opt_set_int(probe->priv_data, "num_output_buffers", 2, 0);
    ret = avcodec_open2(probe, avctx->codec, NULL);
    if (ret < 0)
        goto out;

    frame->format = probe->pix_fmt;
    frame->width = avctx->width;
    frame->height = avctx->height;
    frame->pts = 0;
    ret = av_frame_get_buffer(frame, 0);
    if (ret < 0)
        goto out;
    ret = av_image_fill_black(frame->data, (const ptrdiff_t [4]){
                                  frame->linesize[0], frame->linesize[1],
                                  frame->linesize[2], frame->linesize[3] },
                              frame->format, AVCOL_RANGE_MPEG,
                              frame->width, frame->height);
    if (ret < 0)
        goto out;
    ret = avcodec_send_frame(probe, frame);
    if (ret >= 0)
        ret = avcodec_send_frame(probe, NULL);
    if (ret >= 0)
        ret = avcodec_receive_packet(probe, pkt);
    if (ret < 0)
        goto out;

    ret = av_bsf_alloc(filter, &bsf);
    if (ret < 0)
        goto out;
    ret = avcodec_parameters_from_context(bsf->par_in, probe);
    if (ret < 0)
        goto out;
    bsf->time_base_in = probe->time_base;
    ret = av_bsf_init(bsf);
    if (ret >= 0)
        ret = av_bsf_send_packet(bsf, pkt);
    if (ret >= 0)
        ret = av_bsf_receive_packet(bsf, pkt);
    if (ret < 0)
        goto out;

    data = av_packet_get_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, &size);
    if (!data || !size) {
        av_log(avctx, AV_LOG_WARNING, "no stream headers in the first frame\n");
        goto out;
    }
    avctx->extradata = av_mallocz(size + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!avctx->extradata) {
        ret = AVERROR(ENOMEM);
        goto out;
    }
    memcpy(avctx->extradata, data, size);
    avctx->extradata_size = size;
    ret = 0;

out:
    av_bsf_free(&bsf);
    av_packet_free(&pkt);
    av_frame_free(&frame);
    avcodec_free_context(&probe);
    return ret;
}

static av_cold int v4l2_encode_init(AVCodecContext *avctx)
{
    V4L2Context *capture, *output;
    V4L2m2mContext *s;
    V4L2m2mPriv *priv = avctx->priv_data;
    enum AVPixelFormat pix_fmt_output;
    uint32_t v4l2_fmt_output;
    int ret;

    ret = ff_v4l2_m2m_create_context(priv, &s);
    if (ret < 0)
        return ret;

    capture = &s->capture;
    output  = &s->output;

    /* common settings output/capture */
    output->height = capture->height = avctx->height;
    output->width = capture->width = avctx->width;

    /* output context */
    output->av_codec_id = AV_CODEC_ID_RAWVIDEO;
    output->av_pix_fmt = v4l2_source_format(avctx);
    output->dmabuf_import = avctx->pix_fmt == AV_PIX_FMT_DRM_PRIME;
    if (output->av_pix_fmt == AV_PIX_FMT_NONE) {
        av_log(avctx, AV_LOG_ERROR, "DRM PRIME frames need their layout in sw_pix_fmt "
               "or a frames context\n");
        return AVERROR(EINVAL);
    }

    /* capture context */
    capture->av_codec_id = avctx->codec_id;
    capture->av_pix_fmt = AV_PIX_FMT_NONE;

    s->avctx = avctx;
    ret = ff_v4l2_m2m_codec_init(priv);
    if (ret) {
        av_log(avctx, AV_LOG_ERROR, "can't configure encoder\n");
        return ret;
    }

    if (V4L2_TYPE_IS_MULTIPLANAR(output->type))
        v4l2_fmt_output = output->format.fmt.pix_mp.pixelformat;
    else
        v4l2_fmt_output = output->format.fmt.pix.pixelformat;

    pix_fmt_output = ff_v4l2_format_v4l2_to_avfmt(v4l2_fmt_output, AV_CODEC_ID_RAWVIDEO);
    if (pix_fmt_output != output->av_pix_fmt) {
        const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(pix_fmt_output);
        av_log(avctx, AV_LOG_ERROR, "Encoder requires %s pixel format.\n", desc->name);
        return AVERROR(EINVAL);
    }

    ret = v4l2_prepare_encoder(s);
    if (ret < 0)
        return ret;

    /* VP8 and VP9 have no stream headers to give */
    if (avctx->flags & AV_CODEC_FLAG_GLOBAL_HEADER &&
        avctx->codec_id != AV_CODEC_ID_VP8 && avctx->codec_id != AV_CODEC_ID_VP9)
        return v4l2_encode_extradata(avctx);

    return 0;
}

static av_cold int v4l2_encode_close(AVCodecContext *avctx)
{
    return ff_v4l2_m2m_codec_end(avctx->priv_data);
}

#define OFFSET(x) offsetof(V4L2m2mPriv, x)
#define FLAGS AV_OPT_FLAG_VIDEO_PARAM | AV_OPT_FLAG_ENCODING_PARAM

/*
 * Each input buffer holds a whole raw frame, 12 MiB at 4K, where a decoder's
 * hold compressed data: a few are enough to keep the device busy, and each
 * more is memory to allocate and map before the first frame. Packets keep
 * their capture buffer until the caller frees them, often after muxing them,
 * so keep enough of those that the device still has one to write to.
 */
#define V4L_M2M_CAPTURE_OPTS \
    { "num_output_buffers", "Number of buffers in the output context", \
        OFFSET(num_output_buffers), AV_OPT_TYPE_INT, {.i64 = 6 }, 2, INT_MAX, FLAGS }, \
    { "num_capture_buffers", "Number of buffers in the capture context", \
        OFFSET(num_capture_buffers), AV_OPT_TYPE_INT, {.i64 = 8 }, 4, INT_MAX, FLAGS }

static const AVOption mpeg4_options[] = {
    V4L_M2M_CAPTURE_OPTS,
    FF_MPEG4_PROFILE_OPTS
    { NULL },
};

static const AVOption options[] = {
    V4L_M2M_CAPTURE_OPTS,
    { NULL },
};

static const FFCodecDefault v4l2_m2m_defaults[] = {
    { "qmin", "-1" },
    { "qmax", "-1" },
    { NULL },
};

/*
 * The raw formats V4L2 encoders take, so that frames of others are converted
 * to the nearest, as 10-bit planar to P010; a device still takes what it has.
 */
static const enum AVPixelFormat v4l2_m2m_enc_pix_fmts[] = {
    AV_PIX_FMT_NV12, AV_PIX_FMT_YUV420P, AV_PIX_FMT_NV21, AV_PIX_FMT_P010LE,
    AV_PIX_FMT_NV16, AV_PIX_FMT_BGR0, AV_PIX_FMT_BGRA, AV_PIX_FMT_RGB0,
    AV_PIX_FMT_RGBA, AV_PIX_FMT_0RGB, AV_PIX_FMT_ARGB, AV_PIX_FMT_RGB24,
    AV_PIX_FMT_RGB565LE, AV_PIX_FMT_DRM_PRIME, AV_PIX_FMT_NONE
};

/* DRM PRIME frames are imported as they are, with or without a frames context */
static const AVCodecHWConfigInternal *const v4l2_m2m_enc_hw_configs[] = {
    HW_CONFIG_ENCODER(0, 1, 1, DRM_PRIME, DRM),
    NULL
};

#define M2MENC_CLASS(NAME, OPTIONS_NAME) \
    static const AVClass v4l2_m2m_ ## NAME ## _enc_class = { \
        .class_name = #NAME "_v4l2m2m_encoder", \
        .item_name  = av_default_item_name, \
        .option     = OPTIONS_NAME, \
        .version    = LIBAVUTIL_VERSION_INT, \
    };

#define M2MENC(NAME, LONGNAME, OPTIONS_NAME, CODEC) \
    M2MENC_CLASS(NAME, OPTIONS_NAME) \
    const FFCodec ff_ ## NAME ## _v4l2m2m_encoder = { \
        .p.name         = #NAME "_v4l2m2m" , \
        CODEC_LONG_NAME("V4L2 mem2mem " LONGNAME " encoder wrapper"), \
        .p.type         = AVMEDIA_TYPE_VIDEO, \
        .p.id           = CODEC , \
        .priv_data_size = sizeof(V4L2m2mPriv), \
        .p.priv_class   = &v4l2_m2m_ ## NAME ##_enc_class, \
        .init           = v4l2_encode_init, \
        FF_CODEC_RECEIVE_PACKET_CB(v4l2_receive_packet), \
        .close          = v4l2_encode_close, \
        .defaults       = v4l2_m2m_defaults, \
        .p.capabilities = AV_CODEC_CAP_HARDWARE | AV_CODEC_CAP_DELAY, \
        .color_ranges   = AVCOL_RANGE_MPEG, \
        CODEC_PIXFMTS_ARRAY(v4l2_m2m_enc_pix_fmts), \
        .hw_configs     = v4l2_m2m_enc_hw_configs, \
        .caps_internal  = FF_CODEC_CAP_INIT_CLEANUP, \
        .p.wrapper_name = "v4l2m2m", \
    }

M2MENC(mpeg4,"MPEG4", mpeg4_options, AV_CODEC_ID_MPEG4);
M2MENC(h263, "H.263", options,       AV_CODEC_ID_H263);
M2MENC(h264, "H.264", options,       AV_CODEC_ID_H264);
M2MENC(hevc, "HEVC",  options,       AV_CODEC_ID_HEVC);
M2MENC(vp8,  "VP8",   options,       AV_CODEC_ID_VP8);
M2MENC(vp9,  "VP9",   options,       AV_CODEC_ID_VP9);
M2MENC(av1,  "AV1",   options,       AV_CODEC_ID_AV1);
