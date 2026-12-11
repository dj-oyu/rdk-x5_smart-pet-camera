/*
 * encoder_lowlevel.c - Low-level H.265 Encoder Implementation
 */

#include "encoder_lowlevel.h"
#include <errno.h>
#include <time.h>
#include <stdio.h>
#include <string.h>
#include <hb_mem_mgr.h>
#include "logger.h"

static void input_consumed(void* userdata, media_codec_buffer_t* buffer) {
    encoder_context_t* ctx = userdata;
    uintptr_t token = buffer ? (uintptr_t)buffer->user_ptr : 0;
    // The SDK can report unused slots with token 0 and can deliver a notification after output.
    if (token != 0 && atomic_compare_exchange_strong(&ctx->expected_token, &token, (uintptr_t)0)) {
        sem_post(&ctx->input_consumed);
    }
}

static int close_codec(encoder_context_t* ctx) {
    encoder_stop(ctx);
    if (ctx->initialized) {
        int ret = hb_mm_mc_release(&ctx->codec_ctx);
        if (ret != 0) {
            LOG_ERROR("Encoder", "hb_mm_mc_release failed: %d", ret);
            return ret;
        }
        ctx->initialized = false;
        ctx->started = false;
    }
    if (ctx->listener_ready) {
        sem_destroy(&ctx->input_consumed);
        ctx->listener_ready = false;
    }
    return 0;
}

static int start_codec(encoder_context_t* ctx, bool external) {
    const int width = ctx->width;
    const int height = ctx->height;
    const int fps = ctx->fps;
    // The CLI is in bits per second. The H.265 rate controller takes kilobits per second.
    const int bitrate_kbps = ctx->bitrate > 0 ? (ctx->bitrate - 1) / 1000 + 1 : 0;

    media_codec_context_t* const encoder = &ctx->codec_ctx;

    memset(encoder, 0, sizeof(*encoder));
    encoder->encoder = 1;
    encoder->codec_id = MEDIA_CODEC_ID_H265;
    encoder->instance_index = -1;

    // Video encoder parameters
    encoder->video_enc_params.width = width;
    encoder->video_enc_params.height = height;
    encoder->video_enc_params.pix_fmt = MC_PIXEL_FORMAT_NV12;
    encoder->video_enc_params.external_frame_buf = external;

    // Buffer configuration (CRITICAL for encoder to work!)
    encoder->video_enc_params.bitstream_buf_size = (width * height * 3 / 2 + 0x3ff) & ~0x3ff;
    encoder->video_enc_params.frame_buf_count = 3;
    encoder->video_enc_params.bitstream_buf_count = 3;

    // GOP configuration (required for X5 hardware)
    encoder->video_enc_params.gop_params.gop_preset_idx = 1;
    encoder->video_enc_params.gop_params.decoding_refresh_type = 2;

    // Misc settings
    encoder->video_enc_params.rot_degree = 0;    // MC_CCW_0
    encoder->video_enc_params.mir_direction = 0; // MC_DIRECTION_NONE
    encoder->video_enc_params.frame_cropping_flag = 0;
    encoder->video_enc_params.enable_user_pts = 1;

    // H.265 CBR rate control
    encoder->video_enc_params.rc_params.mode = MC_AV_RC_MODE_H265CBR;
    encoder->video_enc_params.rc_params.h265_cbr_params.intra_period = fps;
    encoder->video_enc_params.rc_params.h265_cbr_params.intra_qp = 30;
    encoder->video_enc_params.rc_params.h265_cbr_params.bit_rate = bitrate_kbps;
    encoder->video_enc_params.rc_params.h265_cbr_params.frame_rate = fps;
    encoder->video_enc_params.rc_params.h265_cbr_params.initial_rc_qp = 20;
    encoder->video_enc_params.rc_params.h265_cbr_params.vbv_buffer_size = 20;
    encoder->video_enc_params.rc_params.h265_cbr_params.ctu_level_rc_enalbe = 1;
    encoder->video_enc_params.rc_params.h265_cbr_params.min_qp_I = 8;
    encoder->video_enc_params.rc_params.h265_cbr_params.max_qp_I = 50;
    encoder->video_enc_params.rc_params.h265_cbr_params.min_qp_P = 8;
    encoder->video_enc_params.rc_params.h265_cbr_params.max_qp_P = 50;
    encoder->video_enc_params.rc_params.h265_cbr_params.min_qp_B = 8;
    encoder->video_enc_params.rc_params.h265_cbr_params.max_qp_B = 50;
    encoder->video_enc_params.rc_params.h265_cbr_params.hvs_qp_enable = 1;
    encoder->video_enc_params.rc_params.h265_cbr_params.hvs_qp_scale = 2;
    encoder->video_enc_params.rc_params.h265_cbr_params.max_delta_qp = 10;
    encoder->video_enc_params.rc_params.h265_cbr_params.qp_map_enable = 0;

    int ret = hb_mm_mc_initialize(encoder);
    if (ret != 0) {
        LOG_ERROR("Encoder", "hb_mm_mc_initialize failed: %d", ret);
        return ret;
    }
    ctx->initialized = true;

    if (external) {
        if (sem_init(&ctx->input_consumed, 0, 0) != 0) {
            LOG_WARN("Encoder", "Failed to initialize input notification: %s", strerror(errno));
            return -1;
        }
        ctx->listener_ready = true;
        static const media_codec_callback_t listener = {.on_input_buffer_consumed = input_consumed};
        ret = hb_mm_mc_set_input_buffer_listener(encoder, &listener, ctx);
        if (ret != 0) {
            LOG_WARN("Encoder", "hb_mm_mc_set_input_buffer_listener failed: %d", ret);
            return ret;
        }
    }

    ret = hb_mm_mc_configure(encoder);
    if (ret != 0) {
        LOG_ERROR("Encoder", "hb_mm_mc_configure failed: %d", ret);
        return ret;
    }

    const mc_av_codec_startup_params_t startup_params = {0};
    ret = hb_mm_mc_start(encoder, &startup_params);
    if (ret != 0) {
        LOG_ERROR("Encoder", "hb_mm_mc_start failed: %d", ret);
        return ret;
    }
    ctx->started = true;
    ctx->external_input = external;
    LOG_INFO("Encoder", "Camera %d H.265 %dx%d@%dfps, %dkbps, %s input", ctx->camera_index, width,
             height, fps, bitrate_kbps, external ? "external" : "copied");
    return 0;
}

int encoder_fallback_to_copy(encoder_context_t* ctx) {
    int ret = close_codec(ctx);
    if (ret != 0) {
        return ret;
    }
    ctx->external_input = false;
    ret = start_codec(ctx, false);
    if (ret != 0) {
        close_codec(ctx);
    }
    return ret;
}

int encoder_create(encoder_context_t* ctx, int camera_index, int width, int height, int fps,
                   int bitrate) {
    if (!ctx) {
        return -1;
    }

    memset(ctx, 0, sizeof(*ctx));
    atomic_init(&ctx->expected_token, 0);
    ctx->camera_index = camera_index;
    ctx->width = width;
    ctx->height = height;
    ctx->fps = fps;
    ctx->bitrate = bitrate;
    int ret = start_codec(ctx, true);
    if (ret != 0) {
        LOG_WARN("Encoder", "Camera %d external input unavailable; using copied input",
                 camera_index);
        ret = encoder_fallback_to_copy(ctx);
    }
    return ret;
}

int encoder_submit_nv12(encoder_context_t* ctx, const uint8_t* nv12_y, const uint8_t* nv12_uv,
                        size_t y_size, size_t uv_size, int timeout_ms) {
    if (!ctx || !nv12_y || !nv12_uv) {
        return -1;
    }

    media_codec_buffer_t input_buffer = {0};
    // Dequeue encoder input buffer
    int ret = hb_mm_mc_dequeue_input_buffer(&ctx->codec_ctx, &input_buffer, timeout_ms);
    if (ret != 0) {
        LOG_ERROR("Encoder", "hb_mm_mc_dequeue_input_buffer failed: %d", ret);
        return ret;
    }

    // Setup input buffer parameters
    input_buffer.type = MC_VIDEO_FRAME_BUFFER;
    input_buffer.vframe_buf.width = ctx->width;
    input_buffer.vframe_buf.height = ctx->height;
    input_buffer.vframe_buf.pix_fmt = MC_PIXEL_FORMAT_NV12;
    input_buffer.vframe_buf.size = ctx->width * ctx->height * 3 / 2;

    // memcpy NV12 to VPU input buffer (unavoidable — VPU owns input buffers)
    if (input_buffer.vframe_buf.vir_ptr[0]) {
        memcpy(input_buffer.vframe_buf.vir_ptr[0], nv12_y, y_size);
    } else {
        LOG_ERROR("Encoder", "Input buffer Y plane is NULL");
        return -1;
    }
    if (input_buffer.vframe_buf.vir_ptr[1]) {
        memcpy(input_buffer.vframe_buf.vir_ptr[1], nv12_uv, uv_size);
    } else {
        LOG_ERROR("Encoder", "Input buffer UV plane is NULL");
        return -1;
    }

    // Queue input buffer for encoding
    ret = hb_mm_mc_queue_input_buffer(&ctx->codec_ctx, &input_buffer, timeout_ms);
    if (ret != 0) {
        LOG_ERROR("Encoder", "hb_mm_mc_queue_input_buffer failed: %d", ret);
        return ret;
    }

    return 0;
}

int encoder_encode_external(encoder_context_t* ctx, const hb_mem_graphic_buf_t* source,
                            int timeout_ms, encoder_output_t* out) {
    if (source->format != MEM_PIX_FMT_NV12 || source->plane_cnt != 2 ||
        source->width != ctx->width || source->height != ctx->height ||
        source->stride < source->width || source->vstride < source->height ||
        source->size[0] > UINT32_MAX || source->size[1] > UINT32_MAX - source->size[0]) {
        return -EINVAL;
    }
    // A contiguous VSE frame has one DMA buffer FD. The chroma plane still has its own address.
    if (source->fd[0] < 0 || (!source->is_contig && source->fd[1] < 0)) {
        return -EINVAL;
    }
    for (int plane = 0; plane < 2; plane++) {
        if (!source->virt_addr[plane] || source->phys_addr[plane] == 0 ||
            source->size[plane] == 0) {
            return -EINVAL;
        }
    }

    media_codec_buffer_t input = {0};
    int ret = hb_mm_mc_dequeue_input_buffer(&ctx->codec_ctx, &input, timeout_ms);
    if (ret != 0) {
        return ret;
    }

    input.type = MC_VIDEO_FRAME_BUFFER;
    if (++ctx->next_token == 0) {
        ctx->next_token++;
    }
    input.user_ptr = (void*)ctx->next_token;
    mc_video_frame_buffer_info_t* frame = &input.vframe_buf;
    frame->width = source->width;
    frame->height = source->height;
    frame->stride = source->stride;
    frame->vstride = source->vstride;
    frame->pix_fmt = MC_PIXEL_FORMAT_NV12;
    frame->size = source->size[0] + source->size[1];
    for (int plane = 0; plane < 2; plane++) {
        frame->vir_ptr[plane] = source->virt_addr[plane];
        frame->phy_ptr[plane] = source->phys_addr[plane];
        frame->compSize[plane] = source->size[plane];
        frame->fd[plane] = source->fd[plane];
    }
    atomic_store(&ctx->expected_token, ctx->next_token);
    ret = hb_mm_mc_queue_input_buffer(&ctx->codec_ctx, &input, timeout_ms);
    if (ret != 0) {
        return ret;
    }

    ret = encoder_receive_output(ctx, out, timeout_ms);
    if (ret != 0) {
        return ret;
    }

    // The output buffer can arrive before the SDK has finished using the input.
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += timeout_ms / 1000;
    deadline.tv_nsec += (timeout_ms % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_nsec -= 1000000000L;
        deadline.tv_sec++;
    }
    do {
        ret = sem_timedwait(&ctx->input_consumed, &deadline);
    } while (ret != 0 && errno == EINTR);
    if (ret != 0) {
        const int error = errno;
        encoder_release_output(ctx, out, timeout_ms);
        return -error;
    }
    return 0;
}

int encoder_receive_output(encoder_context_t* ctx, encoder_output_t* out, int timeout_ms) {
    if (!ctx || !out) {
        return -1;
    }

    memset(out, 0, sizeof(*out));
    media_codec_output_buffer_info_t output_info = {0};

    // Dequeue encoder output buffer (DO NOT release — caller owns it)
    int ret = hb_mm_mc_dequeue_output_buffer(&ctx->codec_ctx, &out->output_buffer, &output_info,
                                             timeout_ms);
    if (ret != 0) {
        LOG_ERROR("Encoder", "hb_mm_mc_dequeue_output_buffer failed: %d", ret);
        return ret;
    }

    // Fill output info
    out->vir_ptr = out->output_buffer.vstream_buf.vir_ptr;
    out->data_size = out->output_buffer.vstream_buf.size;

    // Get full buffer descriptor for cross-process import (same pattern as Python)
    if (out->vir_ptr) {
        hb_mem_common_buf_t com_buf = {0};
        if (hb_mem_get_com_buf_with_vaddr((uint64_t)out->vir_ptr, &com_buf) == 0) {
            memcpy(out->com_buf_data, &com_buf, sizeof(com_buf));
        }
    }

    // Extract VPU encoder statistics
    out->stats.intra_block_num = output_info.video_stream_info.intra_block_num;
    out->stats.skip_block_num = output_info.video_stream_info.skip_block_num;
    out->stats.avg_mb_qp = output_info.video_stream_info.avg_mb_qp;
    out->stats.enc_pic_byte = output_info.video_stream_info.enc_pic_byte;

    return 0;
}

int encoder_release_output(encoder_context_t* ctx, encoder_output_t* out, int timeout_ms) {
    if (!ctx || !out)
        return -1;
    return hb_mm_mc_queue_output_buffer(&ctx->codec_ctx, &out->output_buffer, timeout_ms);
}

void encoder_stop(encoder_context_t* ctx) {
    if (ctx && ctx->started) {
        int ret = hb_mm_mc_stop(&ctx->codec_ctx);
        if (ret == 0) {
            ctx->started = false;
            LOG_INFO("Encoder", "Stopped");
        } else {
            LOG_ERROR("Encoder", "hb_mm_mc_stop failed: %d", ret);
        }
    }
}

void encoder_destroy(encoder_context_t* ctx) {
    if (ctx && close_codec(ctx) == 0) {
        LOG_INFO("Encoder", "Destroyed");
    }
}
