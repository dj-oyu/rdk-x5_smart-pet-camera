/*
 * encoder_lowlevel.h - Low-level H.265 Encoder Abstraction
 *
 * Hardware Abstraction Layer for D-Robotics H.265 Encoder
 * Manages multimedia codec API (hb_mm_mc_*) for H.265 encoding
 */

#ifndef ENCODER_LOWLEVEL_H
#define ENCODER_LOWLEVEL_H

#include <stdint.h>
#include <stdbool.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <hb_mem_mgr.h>
#include <stddef.h>
#include "hb_media_codec.h"

/**
 * Encoder context - encapsulates H.265 encoder state
 */
typedef struct {
    media_codec_context_t codec_ctx;
    bool initialized;
    bool started;
    bool external_input;
    bool listener_ready;
    sem_t input_consumed;
    uintptr_t next_token;
    atomic_uintptr_t expected_token;

    // Configuration
    int camera_index; // Camera index (for multi-instance)
    int width;        // Frame width
    int height;       // Frame height
    int fps;          // Target frame rate
    int bitrate;      // Target bitrate (bps)
} encoder_context_t;

/**
 * Create and initialize H.265 encoder
 *
 * Creates an H.265 encoder instance with CBR rate control.
 * Configures GOP, buffer counts, and rate control parameters.
 *
 * Args:
 *   ctx: Encoder context to initialize
 *   camera_index: Camera/instance index (0 or 1)
 *   width: Frame width (e.g., 1920)
 *   height: Frame height (e.g., 1080)
 *   fps: Target frame rate (e.g., 30)
 *   bitrate: Target bitrate in bps (MAX: 700000 bps / 700 kbps)
 *
 * Returns:
 *   0 on success, negative error code on failure
 *
 * Note:
 *   - Automatically starts the encoder (ready to encode immediately)
 *   - Uses H.265 CBR mode with GOP preset 1
 *   - Buffer counts are set to 3 (required for X5 hardware)
 *   - HARDWARE LIMIT: Bitrate must be <= 700000 bps (700 kbps)
 *   - Exceeding this limit will cause encoder initialization to fail
 */
int encoder_create(encoder_context_t* ctx, int camera_index, int width, int height, int fps,
                   int bitrate);

/**
 * VPU encoder statistics (per-frame, from output_info)
 */
typedef struct {
    uint32_t intra_block_num; // Blocks encoded as intra (8x8 units)
    uint32_t skip_block_num;  // Blocks skipped (no change)
    uint32_t avg_mb_qp;       // Average macroblock QP
    uint32_t enc_pic_byte;    // Encoded frame size (bytes)
} encoder_stats_t;

/**
 * Encode result — holds VPU output buffer for zero-copy sharing
 */
typedef struct {
    uint8_t* vir_ptr;                   // Virtual address of H.265 bitstream
    uint32_t data_size;                 // Actual H.265 frame size (bytes)
    uint8_t com_buf_data[48];           // Full hb_mem_common_buf_t for cross-process import
    media_codec_buffer_t output_buffer; // VPU buffer (for release)
    encoder_stats_t stats;              // VPU encoder statistics
} encoder_output_t;

// Copy NV12 into a VPU-owned buffer and submit it. The source is no longer needed on return.
int encoder_submit_nv12(encoder_context_t* ctx, const uint8_t* nv12_y, const uint8_t* nv12_uv,
                        size_t y_size, size_t uv_size, int timeout_ms);

// Encode directly from a VSE descriptor. The caller must hold the input until success or
// a successful encoder_fallback_to_copy() (which closes the external codec first).
int encoder_encode_external(encoder_context_t* ctx, const hb_mem_graphic_buf_t* source,
                            int timeout_ms, encoder_output_t* out);

// Tear down the external codec before starting a codec with internally owned inputs.
int encoder_fallback_to_copy(encoder_context_t* ctx);

// Dequeue the encoded output. A successful call transfers the buffer to the caller.
int encoder_receive_output(encoder_context_t* ctx, encoder_output_t* out, int timeout_ms);

/**
 * Release VPU output buffer after consumer has read the data
 */
int encoder_release_output(encoder_context_t* ctx, encoder_output_t* out, int timeout_ms);

/**
 * Stop encoder
 *
 * Stops the encoder but preserves context.
 * Can be restarted if needed (though not currently implemented).
 *
 * Args:
 *   ctx: Encoder context
 */
void encoder_stop(encoder_context_t* ctx);

/**
 * Destroy encoder and cleanup resources
 *
 * Stops encoder (if running) and releases all resources.
 * ctx becomes invalid after this call.
 *
 * Args:
 *   ctx: Encoder context
 */
void encoder_destroy(encoder_context_t* ctx);

#endif // ENCODER_LOWLEVEL_H
