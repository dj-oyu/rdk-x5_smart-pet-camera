/* Camera daemon entry point and day/night switch polling. */

#define _POSIX_C_SOURCE 200809L

#include "camera_pipeline.h"
#include "camera_switcher.h"
#include "logger.h"
#include "switch_signal.h"
#include "tcp_relay.h"
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <stdatomic.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>

#define DEFAULT_FPS           30
#define DEFAULT_DAY_BITRATE   600000
#define DEFAULT_NIGHT_BITRATE 750000
#define DEFAULT_OUTPUT_WIDTH  1280
#define DEFAULT_OUTPUT_HEIGHT 720

enum { CAMERA_COUNT = 2, DUAL_CAMERA = -1, NIGHT_RELAY_PORT = 9265 };

_Static_assert(ATOMIC_BOOL_LOCK_FREE == 2, "Signal handler needs a lock-free stop flag");
static atomic_bool g_running = true;
static atomic_int g_active_camera = CAMERA_MODE_DAY;
static camera_pipeline_t g_pipelines[CAMERA_COUNT];

static void signal_handler(int signum) {
    (void)signum;
    atomic_store_explicit(&g_running, false, memory_order_relaxed);
}

static void wake_pipeline(camera_pipeline_t* pipeline) {
    pthread_mutex_lock(&pipeline->switch_mutex);
    pthread_cond_signal(&pipeline->switch_cond);
    pthread_mutex_unlock(&pipeline->switch_mutex);
}

static void* pipeline_thread_fn(void* arg) {
    pipeline_run(arg, &g_running);
    return NULL;
}

// Switcher thread: reads ISP brightness directly, switches active camera
typedef struct {
    CameraSwitchController switcher;
    int poll_interval_day_ms;
    int poll_interval_night_ms;
} switcher_thread_ctx_t;

static const char* apply_switch_decision(CameraSwitchController* switcher, double value) {
    CameraSwitchDecision decision =
        camera_switcher_record_brightness(switcher, CAMERA_MODE_DAY, value);
    if (decision == CAMERA_SWITCH_DECISION_NONE) {
        return NULL;
    }

    const bool to_night = decision == CAMERA_SWITCH_DECISION_TO_NIGHT;
    const CameraMode target = to_night ? CAMERA_MODE_NIGHT : CAMERA_MODE_DAY;
    if (atomic_load_explicit(&g_active_camera, memory_order_relaxed) == (int)target) {
        return NULL;
    }

    atomic_store_explicit(&g_active_camera, target, memory_order_relaxed);
    wake_pipeline(&g_pipelines[target]);
    camera_switcher_notify_active_camera(switcher, target, to_night ? "auto-night" : "auto-day");
    LOG_INFO("Switcher", "Switch: %s (signal=%.1f)", to_night ? "DAY -> NIGHT" : "NIGHT -> DAY",
             value);
    return to_night ? "switch-to-night" : "switch-to-day";
}

static void* switcher_thread(void* arg) {
    switcher_thread_ctx_t* ctx = (switcher_thread_ctx_t*)arg;

    LOG_INFO("Switcher", "Thread started");

    // Probe log throttle: heartbeat + change-triggered records. See
    // switch_signal.h for the policy and why the old every-poll cadence
    // (~15 MB/day, unbounded) was replaced.
    switch_probe_throttle_t probe_throttle = {0};

    while (g_running) {
        // Read the switch signal from the DAY camera ISP
        switch_signal_sample_t sample = {.valid = false};
        if (g_pipelines[0].vio.isp_handle > 0) {
            switch_signal_read(g_pipelines[0].vio.isp_handle, &sample);
        }

        if (sample.valid) {
            const char* probe_event = apply_switch_decision(&ctx->switcher, sample.value);
            const int active = atomic_load_explicit(&g_active_camera, memory_order_relaxed);
            const bool night_active = active == CAMERA_MODE_NIGHT;
            struct timespec probe_now;
            clock_gettime(CLOCK_MONOTONIC, &probe_now);
            const int64_t probe_now_ms =
                (int64_t)probe_now.tv_sec * 1000 + probe_now.tv_nsec / 1000000;
            if (switch_signal_probe_should_log(&probe_throttle, sample.value, night_active,
                                               probe_event, probe_now_ms)) {
                switch_signal_probe_log(&sample, active, probe_event ? probe_event : "poll");
                switch_signal_probe_mark(&probe_throttle, sample.value, probe_now_ms);
            }
        }

        const int interval_ms =
            (g_active_camera == 0) ? ctx->poll_interval_day_ms : ctx->poll_interval_night_ms;
        usleep(interval_ms * 1000);
    }

    LOG_INFO("Switcher", "Thread stopped");
    return NULL;
}

typedef struct {
    int output_width;
    int output_height;
    int fps;
    int bitrate_override;
    int single_camera;
    int max_queue_age_ms;
    log_level_t log_level;
    CameraSwitchConfig switch_config;
} daemon_config_t;

typedef enum { PARSE_OK, PARSE_HELP, PARSE_INVALID } parse_result_t;

static parse_result_t parse_options(int argc, char* argv[], daemon_config_t* cfg) {
    enum {
        OPT_DAY_NIGHT_THRESHOLD = 1000,
        OPT_NIGHT_DAY_THRESHOLD,
        OPT_DAY_NIGHT_HOLD,
        OPT_NIGHT_DAY_HOLD,
        OPT_LIVE_MAX_QUEUE_MS,
    };

    static const struct option long_options[] = {
        {"width", required_argument, 0, 'W'},
        {"height", required_argument, 0, 'H'},
        {"fps", required_argument, 0, 'f'},
        {"bitrate", required_argument, 0, 'b'},
        {"camera", required_argument, 0, 'C'},
        {"day-night-threshold", required_argument, 0, OPT_DAY_NIGHT_THRESHOLD},
        {"night-day-threshold", required_argument, 0, OPT_NIGHT_DAY_THRESHOLD},
        {"day-night-hold", required_argument, 0, OPT_DAY_NIGHT_HOLD},
        {"night-day-hold", required_argument, 0, OPT_NIGHT_DAY_HOLD},
        {"live-max-queue-ms", required_argument, 0, OPT_LIVE_MAX_QUEUE_MS},
        {"verbose", no_argument, 0, 'v'},
        {"help", no_argument, 0, 'h'},
        {0, 0, 0, 0}};

    int opt;
    while ((opt = getopt_long(argc, argv, "W:H:f:b:C:vh", long_options, NULL)) != -1) {
        switch (opt) {
        case OPT_DAY_NIGHT_THRESHOLD:
            cfg->switch_config.day_to_night_threshold = atof(optarg);
            break;
        case OPT_NIGHT_DAY_THRESHOLD:
            cfg->switch_config.night_to_day_threshold = atof(optarg);
            break;
        case OPT_DAY_NIGHT_HOLD:
            cfg->switch_config.day_to_night_hold_seconds = atof(optarg);
            break;
        case OPT_NIGHT_DAY_HOLD:
            cfg->switch_config.night_to_day_hold_seconds = atof(optarg);
            break;
        case OPT_LIVE_MAX_QUEUE_MS: {
            char* end;
            errno = 0;
            const long value = strtol(optarg, &end, 10);
            if (errno != 0 || end == optarg || *end != '\0' || value < 0 || value > INT_MAX) {
                fprintf(stderr, "--live-max-queue-ms must be a non-negative integer\n");
                return PARSE_INVALID;
            }
            cfg->max_queue_age_ms = (int)value;
            break;
        }
        case 'W':
            cfg->output_width = atoi(optarg);
            break;
        case 'H':
            cfg->output_height = atoi(optarg);
            break;
        case 'f':
            cfg->fps = atoi(optarg);
            break;
        case 'b': {
            char* end;
            errno = 0;
            const long bitrate = strtol(optarg, &end, 10);
            if (errno != 0 || end == optarg || *end != '\0' || bitrate <= 0 || bitrate > INT_MAX) {
                fprintf(stderr, "--bitrate must be a positive integer in bps\n");
                return PARSE_INVALID;
            }
            cfg->bitrate_override = (int)bitrate;
            break;
        }
        case 'C': {
            char* end;
            const long camera = strtol(optarg, &end, 10);
            if (end == optarg || *end != '\0' || camera < DUAL_CAMERA || camera >= CAMERA_COUNT) {
                fprintf(stderr, "Invalid camera index: %s (use 0 for day or 1 for night)\n",
                        optarg);
                return PARSE_INVALID;
            }
            cfg->single_camera = (int)camera;
            break;
        }
        case 'v':
            cfg->log_level = LOG_LEVEL_DEBUG;
            break;
        case 'h':
            printf("Usage: %s [-W width] [-H height] [-f fps] [-b bitrate] [-C camera] [-v]\n",
                   argv[0]);
            printf("  -b BPS Override the H.265 bitrate for both cameras (defaults: day 0.6 Mbps, "
                   "night 0.75 Mbps)\n");
            printf("  -C N   Single camera mode (0=day, 1=night). Default: dual mode\n");
            printf("  --day-night-threshold V  Switch signal below V goes NIGHT (default 40)\n");
            printf("  --night-day-threshold V  Switch signal above V goes DAY (default 80)\n");
            printf("  --day-night-hold S       Hold seconds before DAY->NIGHT (default 0.5)\n");
            printf("  --night-day-hold S       Hold seconds before NIGHT->DAY (default 3.0)\n");
            printf("  --live-max-queue-ms N   Drop old queued frames for live viewing (default 0, "
                   "disabled)\n");
            return PARSE_HELP;
        default:
            return PARSE_INVALID;
        }
    }

    return PARSE_OK;
}

static int run_daemon(const daemon_config_t* cfg) {
    const int first = cfg->single_camera == DUAL_CAMERA ? CAMERA_MODE_DAY : cfg->single_camera;
    const int end = cfg->single_camera == DUAL_CAMERA ? CAMERA_COUNT : first + 1;
    atomic_store_explicit(&g_active_camera, first, memory_order_relaxed);

    shm_unlink(SHM_NAME_DETECTIONS);
    LatestDetectionResult* detection_shm = shm_detection_create();
    if (!detection_shm) {
        LOG_ERROR("Main", "Failed to create detection SHM");
        return EXIT_FAILURE;
    }

    int created = first;
    int started = first;
    int running = first;
    int result = EXIT_FAILURE;
    pthread_t pipeline_tids[CAMERA_COUNT];
    pthread_t switcher_tid;
    bool switcher_running = false;
    switcher_thread_ctx_t switcher = {.poll_interval_day_ms = 250, .poll_interval_night_ms = 5000};
    TcpRelay* relay = NULL;

    for (int cam = first; cam < end; cam++) {
        camera_pipeline_t* pipeline = &g_pipelines[cam];
        // High-gain noise needs more bitrate to preserve detail on the night camera.
        int bitrate = cam == CAMERA_MODE_NIGHT ? DEFAULT_NIGHT_BITRATE : DEFAULT_DAY_BITRATE;
        if (cfg->bitrate_override > 0) {
            bitrate = cfg->bitrate_override;
        }
        int ret = pipeline_create(pipeline, cam, 1920, 1080, cfg->output_width, cfg->output_height,
                                  cfg->fps, bitrate, &g_active_camera);
        if (ret != 0) {
            LOG_ERROR("Main", "Failed to create pipeline for camera %d: %d", cam, ret);
            goto cleanup;
        }
        created++;
        pipeline->encoder_thread.max_queue_age_ms = cfg->max_queue_age_ms;
        if (cam == CAMERA_MODE_NIGHT) {
            relay = tcp_relay_create(NIGHT_RELAY_PORT);
            pipeline->encoder_thread.tcp_relay = relay;
        }
        ret = pipeline_start(pipeline);
        if (ret != 0) {
            LOG_ERROR("Main", "Failed to start pipeline for camera %d: %d", cam, ret);
            goto cleanup;
        }
        started++;
    }

    if (cfg->single_camera == DUAL_CAMERA) {
        const CameraSwitchConfig* switch_cfg = &cfg->switch_config;
        camera_switcher_init(&switcher.switcher, switch_cfg);
        camera_switcher_notify_active_camera(&switcher.switcher, CAMERA_MODE_DAY, "init");
        LOG_INFO("Main", "Switch config: thresholds %.1f/%.1f, holds %.1fs/%.1fs",
                 switch_cfg->day_to_night_threshold, switch_cfg->night_to_day_threshold,
                 switch_cfg->day_to_night_hold_seconds, switch_cfg->night_to_day_hold_seconds);

        int ret = pthread_create(&switcher_tid, NULL, switcher_thread, &switcher);
        if (ret != 0) {
            camera_switcher_destroy(&switcher.switcher);
            LOG_ERROR("Main", "Failed to start switcher thread: %s", strerror(ret));
            goto cleanup;
        }
        switcher_running = true;
    } else {
        LOG_INFO("Main", "Single camera mode: camera %d", first);
    }

    for (; running < end; running++) {
        int ret = pthread_create(&pipeline_tids[running], NULL, pipeline_thread_fn,
                                 &g_pipelines[running]);
        if (ret != 0) {
            LOG_ERROR("Main", "Failed to start capture thread for camera %d: %s", running,
                      strerror(ret));
            goto cleanup;
        }
    }

    for (int cam = first; cam < running; cam++) {
        pthread_join(pipeline_tids[cam], NULL);
    }
    running = first;
    result = EXIT_SUCCESS;

cleanup:
    atomic_store_explicit(&g_running, false, memory_order_relaxed);
    for (int cam = first; cam < running; cam++) {
        wake_pipeline(&g_pipelines[cam]);
        pthread_join(pipeline_tids[cam], NULL);
    }
    if (switcher_running) {
        pthread_join(switcher_tid, NULL);
        camera_switcher_destroy(&switcher.switcher);
    }
    for (int cam = first; cam < started; cam++) {
        pipeline_stop(&g_pipelines[cam]);
    }
    tcp_relay_destroy(relay);
    for (int cam = first; cam < created; cam++) {
        pipeline_destroy(&g_pipelines[cam]);
    }
    shm_detection_destroy(detection_shm);
    return result;
}

int main(int argc, char* argv[]) {
    daemon_config_t cfg = {
        .output_width = DEFAULT_OUTPUT_WIDTH,
        .output_height = DEFAULT_OUTPUT_HEIGHT,
        .fps = DEFAULT_FPS,
        .single_camera = DUAL_CAMERA,
        .log_level = LOG_LEVEL_INFO,
        // Gain-normalized luminance. June 2026 probe data: darkness <15, usable daylight >90.
        .switch_config =
            {
                .day_to_night_threshold = 40.0,
                .night_to_day_threshold = 80.0,
                .day_to_night_hold_seconds = 0.5,
                .night_to_day_hold_seconds = 3.0,
                .warmup_frames = 15,
            },
    };
    parse_result_t parsed = parse_options(argc, argv, &cfg);
    if (parsed != PARSE_OK) {
        return parsed == PARSE_HELP ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    log_init(cfg.log_level, stdout, 0);
    struct sigaction sa = {.sa_handler = signal_handler};
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT, &sa, NULL) < 0 || sigaction(SIGTERM, &sa, NULL) < 0) {
        LOG_ERROR("Main", "Failed to install signal handlers: %s", strerror(errno));
        return EXIT_FAILURE;
    }

    LOG_INFO("Main", "Unified Camera Daemon Starting");
    int result = run_daemon(&cfg);
    LOG_INFO("Main", "Unified Camera Daemon Stopped");
    return result;
}
