/*
 * camera_pipeline.c - Camera Pipeline Implementation
 */

#include "camera_pipeline.h"
#include "hb_mem_mgr.h"
#include "isp_brightness.h"
#include "logger.h"
#include <hbn_isp_api.h>
#include <errno.h>
#include <sys/file.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

_Static_assert(sizeof(hb_mem_graphic_buf_t) == HB_MEM_GRAPHIC_BUF_SIZE,
               "HB_MEM_GRAPHIC_BUF_SIZE must match sizeof(hb_mem_graphic_buf_t)");

// Keep the last published descriptor until the next successful write.
typedef struct {
    hbn_vnode_image_t slots[2];
    unsigned next;
    bool has_published;
} published_frames_t;

static bool pipeline_is_active(const camera_pipeline_t* pipeline) {
    return pipeline->active_camera && *pipeline->active_camera == pipeline->camera_index;
}

static void wait_if_inactive(camera_pipeline_t* pipeline, const atomic_bool* running_flag) {
    pthread_mutex_lock(&pipeline->switch_mutex);
    if (*running_flag && !pipeline_is_active(pipeline)) {
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_nsec += 500000000;
        if (deadline.tv_nsec >= 1000000000) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000;
        }
        pthread_cond_timedwait(&pipeline->switch_cond, &pipeline->switch_mutex, &deadline);
    }
    pthread_mutex_unlock(&pipeline->switch_mutex);
}

static void fill_buffer_metadata(ZeroCopyFrame* frame, const hb_mem_graphic_buf_t* buffer) {
    frame->width = buffer->width;
    frame->height = buffer->height;
    frame->plane_cnt = buffer->plane_cnt;
    for (int i = 0; i < buffer->plane_cnt && i < ZEROCOPY_MAX_PLANES; i++) {
        frame->share_id[i] = buffer->share_id[i];
        frame->plane_size[i] = buffer->size[i];
    }
    memcpy(frame->hb_mem_buf_data, buffer, sizeof(*buffer));
}

static void close_pipeline_shm(camera_pipeline_t* pipeline) {
    if (pipeline->shm_h265_zc) {
        shm_h265_zc_close(pipeline->shm_h265_zc);
        pipeline->shm_h265_zc = NULL;
    }

    if (pipeline->shm_yolo_zerocopy) {
        shm_zerocopy_close(pipeline->shm_yolo_zerocopy);
        pipeline->shm_yolo_zerocopy = NULL;
    }

    if (pipeline->shm_mjpeg_zc) {
        shm_zerocopy_close(pipeline->shm_mjpeg_zc);
        pipeline->shm_mjpeg_zc = NULL;
    }

    // Destroy ROI SHM (night camera only)
    const char* roi_names[] = {SHM_NAME_ROI_ZC_0, SHM_NAME_ROI_ZC_1};
    for (int i = 0; i < NUM_ROI_REGIONS; i++) {
        if (pipeline->shm_roi_zc[i]) {
            shm_roi_zc_destroy(pipeline->shm_roi_zc[i], roi_names[i]);
            close(pipeline->roi_lock_fd[i]);
            pipeline->shm_roi_zc[i] = NULL;
        }
    }
}

int pipeline_create(camera_pipeline_t* pipeline, int camera_index, int sensor_width,
                    int sensor_height, int output_width, int output_height, int fps, int bitrate,
                    const _Atomic int* active_camera) {
    int ret = 0;

    if (!pipeline)
        return -1;

    memset(pipeline, 0, sizeof(camera_pipeline_t));

    snprintf(pipeline->log_module, sizeof(pipeline->log_module), "Pipeline %d", camera_index);
    pipeline->camera_index = camera_index;
    pipeline->sensor_width = sensor_width;
    pipeline->sensor_height = sensor_height;
    pipeline->output_width = output_width;
    pipeline->output_height = output_height;
    pipeline->fps = fps;
    pipeline->bitrate = bitrate;

    LOG_INFO(pipeline->log_module, "Creating pipeline for Camera %d (%dx%d@%dfps, %dkbps)",
             camera_index, output_width, output_height, fps, bitrate / 1000);

    // Active camera pointer (shared variable in same process, no SHM)
    pipeline->active_camera = active_camera;

    // Condition variable for inactive camera blocking
    ret = pthread_mutex_init(&pipeline->switch_mutex, NULL);
    if (ret != 0)
        return ret;

    ret = pthread_cond_init(&pipeline->switch_cond, NULL);
    if (ret != 0)
        goto destroy_switch_mutex;

    // Initialize memory manager
    ret = hb_mem_module_open();
    if (ret != 0) {
        LOG_ERROR(pipeline->log_module, "hb_mem_module_open failed: %d", ret);
        goto destroy_switch_cond;
    }

    // Create VIO context
    ret = vio_create(&pipeline->vio, camera_index, sensor_width, sensor_height, output_width,
                     output_height, fps);
    if (ret != 0) {
        LOG_ERROR(pipeline->log_module, "vio_create failed: %d", ret);
        goto close_memory_manager;
    }

    // Create Encoder context
    ret =
        encoder_create(&pipeline->encoder, camera_index, output_width, output_height, fps, bitrate);
    if (ret != 0) {
        LOG_ERROR(pipeline->log_module, "encoder_create failed: %d", ret);
        goto destroy_vio;
    }

    // H.265 zero-copy SHM (share_id based, no bitstream memcpy)
    pipeline->shm_h265_zc = shm_h265_zc_create(SHM_NAME_H265_ZC);
    if (!pipeline->shm_h265_zc) {
        LOG_ERROR(pipeline->log_module, "Failed to create H.265 zero-copy SHM: %s",
                  SHM_NAME_H265_ZC);
        ret = -1;
        goto error_cleanup;
    }

    // Zero-copy YOLO input (share_id based, no memcpy)
    pipeline->shm_yolo_zerocopy = shm_zerocopy_create(SHM_NAME_YOLO_ZC);
    if (!pipeline->shm_yolo_zerocopy) {
        LOG_ERROR(pipeline->log_module, "Failed to create zero-copy shared memory: %s",
                  SHM_NAME_YOLO_ZC);
        ret = -1;
        goto error_cleanup;
    }
    LOG_INFO(pipeline->log_module, "Zero-copy shared memory created: %s", SHM_NAME_YOLO_ZC);

    // MJPEG input NV12 (768x432 from VSE Channel 2, always written when active, writable by
    // web_monitor)
    pipeline->shm_mjpeg_zc = shm_zerocopy_create(SHM_NAME_MJPEG_ZC);
    if (!pipeline->shm_mjpeg_zc) {
        LOG_ERROR(pipeline->log_module, "Failed to open/create MJPEG frame shared memory: %s",
                  SHM_NAME_MJPEG_ZC);
        ret = -1;
        goto error_cleanup;
    }

    // Night camera ROI SHM: 2 pre-cropped 640x640 regions for YOLO (VSE Ch3-4)
    if (pipeline->camera_index == 1) {
        const char* const roi_names[] = {SHM_NAME_ROI_ZC_0, SHM_NAME_ROI_ZC_1};
        for (int i = 0; i < NUM_ROI_REGIONS; i++) {
            pipeline->shm_roi_zc[i] = shm_roi_zc_create(roi_names[i], &pipeline->roi_lock_fd[i]);
            if (!pipeline->shm_roi_zc[i]) {
                LOG_ERROR(pipeline->log_module, "Failed to create ROI SHM[%d]: %s", i,
                          roi_names[i]);
                ret = -1;
                goto error_cleanup;
            }
        }
        LOG_INFO(pipeline->log_module, "Night camera ROI SHM created (%d regions)",
                 NUM_ROI_REGIONS);
    }

    // Create encoder thread (writes to active H.265 shm)
    ret =
        encoder_thread_create(&pipeline->encoder_thread, &pipeline->encoder, pipeline->shm_h265_zc,
                              output_width, output_height, pipeline->vio.vse_handle);
    if (ret != 0) {
        LOG_ERROR(pipeline->log_module, "encoder_thread_create failed: %d", ret);
        goto error_cleanup;
    }

    // Night camera 3DNR is set after first frame in pipeline_run

    LOG_INFO(pipeline->log_module, "Pipeline created successfully");
    return 0;

error_cleanup:
    close_pipeline_shm(pipeline);
    encoder_destroy(&pipeline->encoder);
destroy_vio:
    vio_destroy(&pipeline->vio);
close_memory_manager:
    hb_mem_module_close();
destroy_switch_cond:
    pthread_cond_destroy(&pipeline->switch_cond);
destroy_switch_mutex:
    pthread_mutex_destroy(&pipeline->switch_mutex);
    return ret;
}

int pipeline_start(camera_pipeline_t* pipeline) {
    if (!pipeline)
        return -1;

    // Start encoder thread first
    int ret = encoder_thread_start(&pipeline->encoder_thread);
    if (ret != 0) {
        LOG_ERROR(pipeline->log_module, "encoder_thread_start failed: %d", ret);
        return ret;
    }

    // Start VIO
    ret = vio_start(&pipeline->vio);
    if (ret != 0) {
        LOG_ERROR(pipeline->log_module, "vio_start failed: %d", ret);
        encoder_thread_stop(&pipeline->encoder_thread);
        return ret;
    }

    LOG_INFO(pipeline->log_module, "Pipeline started (VIO + Encoder Thread)");
    return 0;
}

static void log_yolo_buffer(const char* module, const hb_mem_graphic_buf_t* gb) {
    // Compact diagnostic for hb_mem_import debugging on the consumer side.
    LOG_DEBUG(module,
              "YOLO frame#0 buf(sz=%zu): %dx%d fmt=%d planes=%d "
              "stride=%d vstride=%d contig=%d flags=%ld "
              "fd={%d,%d,%d} share_id={%d,%d,%d} "
              "size={%lu,%lu,%lu} offset={%lu,%lu,%lu} "
              "phys={0x%lx,0x%lx,0x%lx} virt={0x%lx,0x%lx,0x%lx}",
              sizeof(hb_mem_graphic_buf_t), gb->width, gb->height, gb->format, gb->plane_cnt,
              gb->stride, gb->vstride, gb->is_contig, (long)gb->flags, gb->fd[0], gb->fd[1],
              gb->fd[2], gb->share_id[0], gb->share_id[1], gb->share_id[2],
              (unsigned long)gb->size[0], (unsigned long)gb->size[1], (unsigned long)gb->size[2],
              (unsigned long)gb->offset[0], (unsigned long)gb->offset[1],
              (unsigned long)gb->offset[2], (unsigned long)gb->phys_addr[0],
              (unsigned long)gb->phys_addr[1], (unsigned long)gb->phys_addr[2],
              (unsigned long)gb->virt_addr[0], (unsigned long)gb->virt_addr[1],
              (unsigned long)gb->virt_addr[2]);

    // First 160 bytes, grouped by four for cross-checks with the Python importer.
    const uint8_t* raw = (const uint8_t*)gb;
    const char digits[] = "0123456789abcdef";
    char dump[360];
    size_t offset = 0;
    for (size_t i = 0; i < 160; i++) {
        if (i > 0 && i % 4 == 0)
            dump[offset++] = ' ';
        dump[offset++] = digits[raw[i] >> 4];
        dump[offset++] = digits[raw[i] & 15];
    }
    dump[offset] = '\0';
    LOG_DEBUG(module, "YOLO frame#0 raw[0..159]: %s", dump);
}

enum { AUX_FRAME_BUDGET_MS = 24, AUX_CHANNEL_TIMEOUT_MS = 10 };

static int64_t monotonic_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

static int auxiliary_timeout_ms(int64_t deadline_ns, int channels_remaining) {
    const int64_t remaining_ns = deadline_ns - monotonic_ns();
    // Reserve a share of the remaining time for every channel still to be read.
    const int64_t timeout_ms = remaining_ns / (1000000 * channels_remaining);
    if (timeout_ms <= 0) {
        return 0;
    }
    return timeout_ms < AUX_CHANNEL_TIMEOUT_MS ? (int)timeout_ms : AUX_CHANNEL_TIMEOUT_MS;
}

typedef enum { PREVIEW_YOLO, PREVIEW_MJPEG } preview_channel_t;

static const hbn_frame_info_t* publish_preview(camera_pipeline_t* pipeline,
                                               published_frames_t* frames,
                                               preview_channel_t channel, uint64_t frame_number,
                                               struct timespec timestamp, float brightness,
                                               int timeout_ms) {
    if (timeout_ms <= 0) {
        return NULL;
    }
    const bool is_yolo = channel == PREVIEW_YOLO;
    hbn_vnode_image_t* current = &frames->slots[frames->next];
    memset(current, 0, sizeof(*current));
    int ret = is_yolo ? vio_get_frame_ch1(&pipeline->vio, current, timeout_ms)
                      : vio_get_frame_ch2(&pipeline->vio, current, timeout_ms);
    if (ret != 0) {
        if (frame_number % 30 == 0) {
            LOG_DEBUG(pipeline->log_module, "vio_get_frame_ch%d failed: %d", is_yolo ? 1 : 2, ret);
        }
        return NULL;
    }

    ZeroCopyFrame metadata = {
        .frame_number = frame_number,
        .timestamp = timestamp,
        .camera_id = pipeline->camera_index,
        .brightness_avg = brightness,
    };
    fill_buffer_metadata(&metadata, &current->buffer);
    if (is_yolo) {
        metadata.width = pipeline->camera_index == 1 ? 1280 : 640;
        metadata.height = pipeline->camera_index == 1 ? 720 : 360;
    }

    ZeroCopyFrameBuffer* shm = is_yolo ? pipeline->shm_yolo_zerocopy : pipeline->shm_mjpeg_zc;
    hbn_vnode_image_t* release = current;
    const bool published = shm_zerocopy_write(shm, &metadata) == 0;
    if (published) {
        frames->next ^= 1;
        release = frames->has_published ? &frames->slots[frames->next] : NULL;
        frames->has_published = true;
        if (frame_number == 0) {
            if (is_yolo) {
                log_yolo_buffer(pipeline->log_module, &current->buffer);
            } else {
                LOG_INFO(pipeline->log_module, "VSE Ch2 output: %dx%d (zero-copy, share_id=%d)",
                         metadata.width, metadata.height, metadata.share_id[0]);
            }
        }
    }

    if (release) {
        if (is_yolo)
            vio_release_frame_ch1(&pipeline->vio, release);
        else
            vio_release_frame_ch2(&pipeline->vio, release);
    }
    return published ? &current->info : NULL;
}

static void publish_roi_frames(camera_pipeline_t* pipeline, published_frames_t roi[],
                               const hbn_frame_info_t* yolo_info, uint64_t frame_number,
                               struct timespec timestamp, float brightness, int64_t deadline_ns) {
    for (int i = 0; i < NUM_ROI_REGIONS; i++) {
        if (pipeline->shm_roi_zc[i] == NULL)
            continue;

        const int timeout_ms = auxiliary_timeout_ms(deadline_ns, NUM_ROI_REGIONS - i + 1);
        if (timeout_ms == 0) {
            continue;
        }
        hbn_vnode_image_t* roi_frame = &roi[i].slots[roi[i].next];
        memset(roi_frame, 0, sizeof(*roi_frame));
        int roi_ret = vio_get_frame_roi(&pipeline->vio, i, roi_frame, timeout_ms);
        if (roi_ret == 0) {
            // VSE channels dequeue independently. A delayed crop must never
            // inherit a newer Ch1 publication's frame number and timestamp.
            if (!yolo_info || roi_frame->info.frame_id != yolo_info->frame_id) {
                vio_release_frame_roi(&pipeline->vio, i, roi_frame);
                continue;
            }
            if (frame_number == 0) {
                LOG_DEBUG(pipeline->log_module, "ROI[%d]: %dx%d, planes=%d, share_id=[%d,%d]", i,
                          roi_frame->buffer.width, roi_frame->buffer.height,
                          roi_frame->buffer.plane_cnt, roi_frame->buffer.share_id[0],
                          roi_frame->buffer.share_id[1]);
            }

            ZeroCopyFrame roi_zc = {0};
            roi_zc.frame_number = frame_number;
            roi_zc.timestamp = timestamp;
            roi_zc.camera_id = pipeline->camera_index;
            roi_zc.brightness_avg = brightness;
            fill_buffer_metadata(&roi_zc, &roi_frame->buffer);

            // A busy reader holds the previous VSE buffer for its copy. Drop
            // this candidate instead of stalling the main capture thread.
            if (flock(pipeline->roi_lock_fd[i], LOCK_EX | LOCK_NB) != 0) {
                vio_release_frame_roi(&pipeline->vio, i, roi_frame);
                continue;
            }
            shm_roi_zc_write(pipeline->shm_roi_zc[i], &roi_zc);
            roi[i].next ^= 1;
            if (roi[i].has_published)
                vio_release_frame_roi(&pipeline->vio, i, &roi[i].slots[roi[i].next]);
            roi[i].has_published = true;
            flock(pipeline->roi_lock_fd[i], LOCK_UN);
        } else if (frame_number % 30 == 0) {
            LOG_DEBUG(pipeline->log_module, "vio_get_frame_roi[%d] failed: %d", i, roi_ret);
        }
    }
}

int pipeline_run(camera_pipeline_t* pipeline, const atomic_bool* running_flag) {
    if (!pipeline || !running_flag)
        return -1;

    uint64_t frame_number = 0; // Per-pipeline frame counter
    struct timespec start_time, current_time, frame_timestamp;
    clock_gettime(CLOCK_MONOTONIC, &start_time);

    hbn_vnode_image_t vio_frame = {0};

    published_frames_t yolo = {0};
    published_frames_t mjpeg = {0};
    published_frames_t roi[NUM_ROI_REGIONS] = {0};

    // Night camera AWB flag: set after ISP has processed enough frames to
    // fully initialize its AWB algorithm. Setting too early gets overwritten.
    bool night_awb_applied = (pipeline->camera_index != 1);

    LOG_INFO(pipeline->log_module, "Starting capture loop (threaded encoder, NV12+H.265)...");

    // Per-pipeline state (not static — each thread has its own pipeline)
    isp_brightness_result_t cached_brightness = {.valid = false};
    bool prev_active = false;

    while (*running_flag) {
        int ret;

        if (!pipeline_is_active(pipeline)) {
            prev_active = false;
            wait_if_inactive(pipeline, running_flag);
            continue;
        }

        // Get NV12 frame from VIO
        ret = vio_get_frame(&pipeline->vio, &vio_frame, 2000);
        if (ret != 0) {
            // Error -43 (HBN_STATUS_NODE_DEQUE_ERROR) is transient during camera
            // switches - the VIO buffer isn't ready yet. Use DEBUG level to avoid log
            // spam. Non-active cameras may also fail to get frames.
            bool is_active = pipeline_is_active(pipeline);
            if (is_active && ret != -43) {
                LOG_WARN(pipeline->log_module, "vio_get_frame failed: %d", ret);
            } else {
                LOG_DEBUG(pipeline->log_module, "vio_get_frame failed: %d (active=%d)", ret,
                          is_active);
            }
            continue;
        }

        // Night camera: set 3DNR after first frame (ISP needs to be running)
        if (frame_number == 1 && pipeline->camera_index == 1) {
            hbn_isp_3dnr_attr_t tnr_attr = {0};
            tnr_attr.mode = HBN_ISP_MODE_MANUAL;
            tnr_attr.manual_attr.tnr_strength = 128;
            int nr_ret = hbn_isp_set_3dnr_attr(pipeline->vio.isp_handle, &tnr_attr);
            if (nr_ret != 0) {
                LOG_WARN(pipeline->log_module, "Night 3DNR setup failed: %d (retrying at frame 30)",
                         nr_ret);
            } else {
                LOG_INFO(pipeline->log_module, "Night camera 3DNR set to 128 (max)");
            }
        }
        // Retry 3DNR at frame 30 if first attempt failed
        if (frame_number == 30 && pipeline->camera_index == 1) {
            hbn_isp_3dnr_attr_t tnr_attr = {0};
            tnr_attr.mode = HBN_ISP_MODE_MANUAL;
            tnr_attr.manual_attr.tnr_strength = 128;
            hbn_isp_set_3dnr_attr(pipeline->vio.isp_handle, &tnr_attr);
        }

        // Refresh immediately on activation, then every 8 day or 128 night frames.
        const unsigned brightness_mask = pipeline->camera_index == 0 ? 7 : 127;
        if (!prev_active || (frame_number & brightness_mask) == 0) {
            isp_get_brightness(pipeline->vio.isp_handle, &cached_brightness);
        }
        prev_active = true;

        // Debug: log flags every 30 frames
        if (frame_number % 30 == 0) {
            LOG_DEBUG(pipeline->log_module, "Brightness=%.1f lux=%u zone=%d",
                      cached_brightness.brightness_avg, cached_brightness.brightness_lux,
                      cached_brightness.zone);
        }

        clock_gettime(CLOCK_REALTIME, &frame_timestamp);

        // A successful enqueue transfers ownership of VSE Ch0 to the encoder.
        ret = encoder_thread_push_frame(&pipeline->encoder_thread, &vio_frame, frame_number,
                                        pipeline->camera_index, frame_timestamp);
        if (ret != 0) {
            LOG_WARN(pipeline->log_module, "Encoder queue full, frame %" PRIu64 " dropped",
                     frame_number);
            vio_release_frame(&pipeline->vio, &vio_frame);
        }

        const bool night = pipeline->camera_index == 1;
        const int channel_count = 2 + (night ? NUM_ROI_REGIONS : 0);
        const int64_t deadline_ns = monotonic_ns() + AUX_FRAME_BUDGET_MS * 1000000;
        const hbn_frame_info_t* yolo_info = publish_preview(
            pipeline, &yolo, PREVIEW_YOLO, frame_number, frame_timestamp,
            cached_brightness.brightness_avg, auxiliary_timeout_ms(deadline_ns, channel_count));
        if (night) {
            publish_roi_frames(pipeline, roi, yolo_info, frame_number, frame_timestamp,
                               cached_brightness.brightness_avg, deadline_ns);
        }
        publish_preview(pipeline, &mjpeg, PREVIEW_MJPEG, frame_number, frame_timestamp,
                        cached_brightness.brightness_avg, auxiliary_timeout_ms(deadline_ns, 1));

        frame_number++;

        // Night camera: fix AWB to Manual after ISP has stabilized (~1 sec).
        // Auto AWB cannot converge on IR scenes and causes purple/blue drift.
        // See docs/awb_tuning_report.md for test results and tuning tool usage.
        if (!night_awb_applied && frame_number == 30) {
            hbn_isp_awb_attr_t awb_attr = {0};
            int awb_ret = hbn_isp_get_awb_attr(pipeline->vio.isp_handle, &awb_attr);
            if (awb_ret == 0) {
                awb_attr.mode = HBN_ISP_MODE_MANUAL;
                awb_attr.manual_attr.gain.rgain = 1.8f;
                awb_attr.manual_attr.gain.grgain = 1.8f;
                awb_attr.manual_attr.gain.gbgain = 1.8f;
                awb_attr.manual_attr.gain.bgain = 2.34f;
                awb_ret = hbn_isp_set_awb_attr(pipeline->vio.isp_handle, &awb_attr);
            }
            if (awb_ret != 0) {
                LOG_WARN(pipeline->log_module, "Failed to set night AWB: %d", awb_ret);
            } else {
                LOG_INFO(pipeline->log_module,
                         "Night camera AWB fixed: R=1.8 G=1.8 B=2.34 (frame %" PRIu64 ")",
                         frame_number);
            }
            night_awb_applied = true;
        }

        // Print FPS every 30 frames
        if (frame_number % 30 == 0) {
            clock_gettime(CLOCK_MONOTONIC, &current_time);
            double elapsed = (current_time.tv_sec - start_time.tv_sec) +
                             (current_time.tv_nsec - start_time.tv_nsec) / 1e9;
            double fps = frame_number / elapsed;
            LOG_DEBUG(pipeline->log_module,
                      "Frame %" PRIu64 ", FPS: %.2f, H.265 encoded: %lu, dropped: %lu",
                      frame_number, fps, pipeline->encoder_thread.frames_encoded,
                      pipeline->encoder_thread.frames_dropped);
        }
    }

    // Release any pending zero-copy frames on exit
    if (yolo.has_published) {
        vio_release_frame_ch1(&pipeline->vio, &yolo.slots[yolo.next ^ 1]);
    }
    if (mjpeg.has_published) {
        vio_release_frame_ch2(&pipeline->vio, &mjpeg.slots[mjpeg.next ^ 1]);
    }

    for (int i = 0; i < NUM_ROI_REGIONS; i++) {
        if (!roi[i].has_published)
            continue;
        int ret;
        do {
            ret = flock(pipeline->roi_lock_fd[i], LOCK_EX);
        } while (ret < 0 && errno == EINTR);
        if (ret < 0) {
            LOG_ERROR(pipeline->log_module, "ROI[%d] shutdown lock failed: %s", i, strerror(errno));
            continue;
        }
        pipeline->shm_roi_zc[i]->frame.version = 0;
        vio_release_frame_roi(&pipeline->vio, i, &roi[i].slots[roi[i].next ^ 1]);
        flock(pipeline->roi_lock_fd[i], LOCK_UN);
    }

    // Final statistics
    clock_gettime(CLOCK_MONOTONIC, &current_time);
    double total_elapsed = (current_time.tv_sec - start_time.tv_sec) +
                           (current_time.tv_nsec - start_time.tv_nsec) / 1e9;
    double avg_fps = frame_number / total_elapsed;
    LOG_INFO(pipeline->log_module, "Completed: %" PRIu64 " frames in %.2f seconds (avg FPS: %.2f)",
             frame_number, total_elapsed, avg_fps);
    LOG_INFO(pipeline->log_module, "H.265 encoded: %lu, dropped: %lu",
             pipeline->encoder_thread.frames_encoded, pipeline->encoder_thread.frames_dropped);

    return 0;
}

void pipeline_stop(camera_pipeline_t* pipeline) {
    if (!pipeline)
        return;

    encoder_thread_stop(&pipeline->encoder_thread);
    vio_stop(&pipeline->vio);
    encoder_stop(&pipeline->encoder);

    LOG_INFO(pipeline->log_module, "Pipeline stopped");
}

void pipeline_destroy(camera_pipeline_t* pipeline) {
    if (!pipeline)
        return;

    // Destroy encoder thread
    encoder_thread_destroy(&pipeline->encoder_thread);

    // Destroy encoder
    encoder_destroy(&pipeline->encoder);

    // Destroy VIO
    vio_destroy(&pipeline->vio);

    close_pipeline_shm(pipeline);

    // Destroy condition variable for inactive camera blocking
    pthread_mutex_destroy(&pipeline->switch_mutex);
    pthread_cond_destroy(&pipeline->switch_cond);

    // Close memory manager
    hb_mem_module_close();

    LOG_INFO(pipeline->log_module, "Pipeline destroyed");
    memset(pipeline, 0, sizeof(camera_pipeline_t));
}
