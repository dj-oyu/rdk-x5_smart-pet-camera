/*
 * encoder_thread.c - Threaded H.265 Encoder (Zero-Copy Output)
 *
 * VSE frame → VPU encode → share_id via SHM → Go imports directly.
 * No h265_buffer malloc, no memcpy of bitstream data.
 */

#include "encoder_thread.h"
#include "logger.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static int64_t monotonic_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int encode_input(encoder_thread_t* ctx, encoder_frame_t* frame, encoder_output_t* output) {
    const int timeout_ms = 2000;
    const hb_mem_graphic_buf_t* buffer = &frame->vse_frame.buffer;
    if (ctx->encoder->external_input) {
        int ret = encoder_encode_external(ctx->encoder, buffer, timeout_ms, output);
        if (ret == 0) {
            hbn_vnode_releaseframe(ctx->vse_handle, 0, &frame->vse_frame);
            return 0;
        }

        LOG_WARN("EncoderThread", "Camera %d external input failed (%d); retrying with a copy",
                 frame->camera_id, ret);
        if (ctx->prev_enc_out.vir_ptr) {
            encoder_release_output(ctx->encoder, &ctx->prev_enc_out, timeout_ms);
            ctx->prev_enc_out.vir_ptr = NULL;
        }
        // Keep the VSE frame pinned until the SDK has confirmed closure of the old codec.
        ret = encoder_fallback_to_copy(ctx->encoder);
        if (ret != 0) {
            LOG_ERROR("EncoderThread", "Cannot recover the encoder safely: %d", ret);
            _Exit(EXIT_FAILURE);
        }
    }

    int ret = encoder_submit_nv12(ctx->encoder, (const uint8_t*)buffer->virt_addr[0],
                                  (const uint8_t*)buffer->virt_addr[1], buffer->size[0],
                                  buffer->size[1], timeout_ms);
    hbn_vnode_releaseframe(ctx->vse_handle, 0, &frame->vse_frame);
    return ret == 0 ? encoder_receive_output(ctx->encoder, output, timeout_ms) : ret;
}

static void encode_frame(encoder_thread_t* ctx, encoder_frame_t* frame) {
    encoder_output_t enc_out;
    int ret = encode_input(ctx, frame, &enc_out);
    if (ret == 0 && enc_out.vir_ptr && enc_out.data_size > 0) {
        if (ctx->shm_h265_zc) {
            H265ZeroCopyFrame zc = {
                .frame_number = frame->frame_number,
                .timestamp = frame->timestamp,
                .camera_id = frame->camera_id,
                .width = ctx->output_width,
                .height = ctx->output_height,
                .data_size = enc_out.data_size,
            };
            memcpy(zc.hb_mem_buf_data, enc_out.com_buf_data, HB_MEM_COM_BUF_SIZE);
            shm_h265_zc_write(ctx->shm_h265_zc, &zc);
        }

        // TCP relay: stream night camera H.265 to ai-pyramid (zero-copy, non-blocking)
        if (ctx->tcp_relay && frame->camera_id == 1) {
            tcp_relay_send(ctx->tcp_relay, enc_out.vir_ptr, enc_out.data_size);
        }

        // NOW release previous VPU buffer (SHM has new share_id, prev is safe to free)
        if (ctx->prev_enc_out.vir_ptr) {
            encoder_release_output(ctx->encoder, &ctx->prev_enc_out, 2000);
        }
        ctx->prev_enc_out = enc_out;
        const uint64_t encoded =
            atomic_fetch_add_explicit(&ctx->frames_encoded, 1, memory_order_relaxed) + 1;
        if (encoded % 300 == 0) {
            const uint64_t dropped =
                atomic_load_explicit(&ctx->frames_dropped, memory_order_relaxed);
            LOG_INFO("EncoderThread", "Encoder stats: encoded=%lu, dropped=%lu (%.1f%%)", encoded,
                     dropped, (float)dropped / (encoded + dropped) * 100.0f);
        }
    } else {
        if (ret != 0) {
            LOG_WARN("EncoderThread", "Encoding failed: %d", ret);
        }
        // Release VPU output if dequeued but unusable
        if (ret == 0) {
            encoder_release_output(ctx->encoder, &enc_out, 2000);
        }
    }
}

static void* encoder_thread_worker(void* arg) {
    encoder_thread_t* ctx = (encoder_thread_t*)arg;

    LOG_INFO("EncoderThread", "Worker started (zero-copy output)");

    const bool live = ctx->max_queue_age_ms > 0;
    pthread_mutex_lock(&ctx->queue_mutex);
    while (ctx->running) {
        if (ctx->read_index == ctx->write_index) {
            pthread_cond_wait(&ctx->queue_cond, &ctx->queue_mutex);
            continue;
        }

        encoder_frame_t* frame = &ctx->queue[ctx->read_index % ENCODER_QUEUE_SIZE];
        encoder_frame_t live_frame;
        if (live) {
            // Transfer the in-flight descriptor out of the ring so a producer may evict
            // waiting frames while encoding runs.
            live_frame = *frame;
            frame = &live_frame;
            ctx->read_index++;
        }
        pthread_mutex_unlock(&ctx->queue_mutex);
        if (live && monotonic_ms() >= frame->deadline_ms) {
            hbn_vnode_releaseframe(ctx->vse_handle, 0, &frame->vse_frame);
            atomic_fetch_add_explicit(&ctx->frames_dropped, 1, memory_order_relaxed);
        } else {
            encode_frame(ctx, frame);
        }
        pthread_mutex_lock(&ctx->queue_mutex);
        if (!live) {
            ctx->read_index++;
        }
    }
    // The producer can no longer enqueue. Return any unprocessed VSE frames.
    while (ctx->read_index != ctx->write_index) {
        encoder_frame_t* frame = &ctx->queue[ctx->read_index % ENCODER_QUEUE_SIZE];
        hbn_vnode_releaseframe(ctx->vse_handle, 0, &frame->vse_frame);
        ctx->read_index++;
    }
    pthread_mutex_unlock(&ctx->queue_mutex);

    if (ctx->prev_enc_out.vir_ptr) {
        encoder_release_output(ctx->encoder, &ctx->prev_enc_out, 2000);
        ctx->prev_enc_out.vir_ptr = NULL;
    }

    LOG_INFO("EncoderThread", "Worker stopped (encoded=%lu, dropped=%lu)", ctx->frames_encoded,
             ctx->frames_dropped);
    return NULL;
}

int encoder_thread_create(encoder_thread_t* ctx, encoder_context_t* encoder,
                          H265ZeroCopyBuffer* shm_h265_zc, int output_width, int output_height,
                          hbn_vnode_handle_t vse_handle) {
    if (!ctx || !encoder)
        return -1;

    memset(ctx, 0, sizeof(encoder_thread_t));

    atomic_init(&ctx->frames_encoded, 0);
    atomic_init(&ctx->frames_dropped, 0);
    ctx->encoder = encoder;
    ctx->shm_h265_zc = shm_h265_zc;
    ctx->output_width = output_width;
    ctx->output_height = output_height;
    ctx->vse_handle = vse_handle;

    int ret = pthread_mutex_init(&ctx->queue_mutex, NULL);
    if (ret != 0) {
        return ret;
    }
    ret = pthread_cond_init(&ctx->queue_cond, NULL);
    if (ret != 0) {
        pthread_mutex_destroy(&ctx->queue_mutex);
        return ret;
    }

    LOG_INFO("EncoderThread", "Created (queue_size=%d, zero-copy output)", ENCODER_QUEUE_SIZE);
    return 0;
}

int encoder_thread_start(encoder_thread_t* ctx) {
    if (!ctx)
        return -1;
    ctx->running = true;
    int ret = pthread_create(&ctx->thread, NULL, encoder_thread_worker, ctx);
    if (ret != 0) {
        LOG_ERROR("EncoderThread", "pthread_create failed: %d", ret);
        ctx->running = false;
        return ret;
    }
    LOG_INFO("EncoderThread", "Started");
    return 0;
}

int encoder_thread_push_frame(encoder_thread_t* ctx, const hbn_vnode_image_t* vse_frame,
                              uint64_t frame_number, int camera_id, struct timespec timestamp) {
    if (!ctx || !vse_frame)
        return -1;

    const bool live = ctx->max_queue_age_ms > 0;
    const int64_t deadline_ms = live ? monotonic_ms() + ctx->max_queue_age_ms : 0;
    hbn_vnode_image_t evicted_frame;

    pthread_mutex_lock(&ctx->queue_mutex);
    const bool full = ctx->write_index - ctx->read_index >= ENCODER_QUEUE_SIZE;
    if (!ctx->running || (full && !live)) {
        atomic_fetch_add_explicit(&ctx->frames_dropped, 1, memory_order_relaxed);
        pthread_mutex_unlock(&ctx->queue_mutex);
        return -1;
    }

    if (full) {
        evicted_frame = ctx->queue[ctx->read_index % ENCODER_QUEUE_SIZE].vse_frame;
        ctx->read_index++;
        atomic_fetch_add_explicit(&ctx->frames_dropped, 1, memory_order_relaxed);
    }

    const uint32_t slot = ctx->write_index % ENCODER_QUEUE_SIZE;
    encoder_frame_t* frame = &ctx->queue[slot];
    frame->vse_frame = *vse_frame;
    frame->frame_number = frame_number;
    frame->camera_id = camera_id;
    frame->timestamp = timestamp;
    frame->deadline_ms = deadline_ms;

    if (ctx->write_index == ctx->read_index) {
        pthread_cond_signal(&ctx->queue_cond);
    }
    ctx->write_index++;
    pthread_mutex_unlock(&ctx->queue_mutex);
    if (full) {
        hbn_vnode_releaseframe(ctx->vse_handle, 0, &evicted_frame);
    }
    return 0;
}

void encoder_thread_stop(encoder_thread_t* ctx) {
    if (!ctx || !ctx->running)
        return;
    LOG_INFO("EncoderThread", "Stopping...");
    pthread_mutex_lock(&ctx->queue_mutex);
    ctx->running = false;
    pthread_cond_signal(&ctx->queue_cond);
    pthread_mutex_unlock(&ctx->queue_mutex);
    pthread_join(ctx->thread, NULL);
    LOG_INFO("EncoderThread", "Stopped");
}

void encoder_thread_destroy(encoder_thread_t* ctx) {
    if (!ctx)
        return;
    pthread_mutex_destroy(&ctx->queue_mutex);
    pthread_cond_destroy(&ctx->queue_cond);
    memset(ctx, 0, sizeof(encoder_thread_t));
    LOG_INFO("EncoderThread", "Destroyed");
}
