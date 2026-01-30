#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

/**
 * @brief MinIO upload task - uploads N frames to S3 then stops
 *
 * Batch mode only (no continuous upload):
 * - g_frames_per_upload = 0: Idle, waiting for command from ThingsBoard
 * - g_frames_per_upload > 0: Upload N frames then stop
 * - Increment g_frames_upload_epoch to trigger a new batch
 *
 * Control via ThingsBoard shared attribute:
 *   {"frames_per_upload": 10}  → Upload 10 frames then stop
 *
 * @param pvParameter Unused
 */
void minio_task(void *pvParameter);

/**
 * @brief MinIO task statistics
 */
typedef struct {
    uint32_t upload_count;      // Total uploads attempted
    uint32_t upload_success;    // Successful uploads
    uint32_t upload_fail;       // Failed uploads
    uint32_t skip_no_frame;     // Skipped - no frame available
    uint32_t skip_mutex_fail;   // Skipped - couldn't get mutex
    uint32_t skip_time_invalid; // Skipped - time not synced
} minio_stats_t;

/**
 * @brief Get MinIO task statistics
 * @param stats Pointer to stats structure to fill
 */
void minio_task_get_stats(minio_stats_t *stats);

/**
 * @brief Enable or disable MinIO uploads at runtime
 * @param enabled true to enable, false to disable
 */
static inline void minio_set_enabled(bool enabled) {
    extern volatile bool g_minio_enabled;
    g_minio_enabled = enabled;
}

/**
 * @brief Check if MinIO uploads are enabled
 * @return true if enabled, false if disabled
 */
static inline bool minio_is_enabled(void) {
    extern volatile bool g_minio_enabled;
    return g_minio_enabled;
}
