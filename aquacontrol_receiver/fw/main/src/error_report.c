#include "error_report.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

#include "supabase.h"
#include "log_retention.h"
#include "wifi.h"

#define TAG "error_report"

#define QUEUE_LEN 4
#define DEBOUNCE_MS (10 * 60 * 1000)
#define MAX_TRACKED_TAGS 8

/* Retry-with-backoff, but ONLY for an explicit MANUAL_REQUEST -- the person
 * who clicked "download logs" on the dashboard is waiting, and a transient
 * network blip shouldn't mean nothing ever shows up in Storage. */
#define MANUAL_REQUEST_MAX_ATTEMPTS 3
#define MANUAL_REQUEST_RETRY_DELAY_MS 20000

typedef struct {
    char tag[16];
} report_req_t;

typedef struct {
    char tag[16];
    uint32_t last_ms;
} tag_debounce_t;

static QueueHandle_t s_queue;
static tag_debounce_t s_debounce[MAX_TRACKED_TAGS];
static int s_debounce_count;

/* Catch-all log-hook state: if the same "unclassified" error condition fires
 * repeatedly in a short window, something is actually wrong -- upload a log
 * report automatically instead of waiting for someone to notice and ask. */
#define UNKNOWN_RING_LEN 5
#define UNKNOWN_WINDOW_MS 180000 /* 3 min */
static uint32_t s_unknown_ring[UNKNOWN_RING_LEN];
static int s_unknown_ring_pos;
static uint32_t s_unknown_ring_count;
static vprintf_like_t s_prev_vprintf;

static const char *const s_excluded_tags[] = {
    "Provisioning", "Supabase", "WIFI_MANAGER", "OTA", "OTASelfTest",
    "esp-tls", "esp-tls-mbedtls", "transport_base", "HTTP_CLIENT", "log_retention",
    "error_report",
};

static uint32_t now_ms(void) { return xTaskGetTickCount() * portTICK_PERIOD_MS; }

/** @brief Extract "E" / tag from a formatted "E (12345) TAG: message" line. */
static bool classify_log_line(const char *line, char *out_tag, size_t out_tag_len) {
    if (line[0] == 0x1B) {
        const char *m = strchr(line, 'm');
        if (!m) return false;
        line = m + 1;
    }
    if (line[0] != 'E') {
        return false;
    }
    const char *paren = strchr(line, ')');
    if (!paren) return false;
    const char *tag_start = paren + 2;
    const char *tag_end = strchr(tag_start, ':');
    if (!tag_end || tag_end <= tag_start) return false;

    size_t len = (size_t)(tag_end - tag_start);
    if (len >= out_tag_len) len = out_tag_len - 1;
    memcpy(out_tag, tag_start, len);
    out_tag[len] = '\0';
    return true;
}

static bool tag_is_excluded(const char *tag) {
    for (size_t i = 0; i < sizeof(s_excluded_tags) / sizeof(s_excluded_tags[0]); i++) {
        if (strcmp(tag, s_excluded_tags[i]) == 0) {
            return true;
        }
    }
    return false;
}

/** @brief esp_log vprintf hook: feeds log_retention, classifies for the
 *         catch-all trigger, always forwards to the previous writer
 *         unchanged so real console logging is untouched. */
static int error_report_vprintf_hook(const char *fmt, va_list args) {
    char line[160];
    va_list copy;
    va_copy(copy, args);
    vsnprintf(line, sizeof(line), fmt, copy);
    va_end(copy);

    log_retention_append(line);

    char tag[32];
    if (classify_log_line(line, tag, sizeof(tag)) && !tag_is_excluded(tag)) {
        uint32_t t = now_ms();
        uint32_t oldest = s_unknown_ring[s_unknown_ring_pos];
        s_unknown_ring[s_unknown_ring_pos] = t;
        s_unknown_ring_pos = (s_unknown_ring_pos + 1) % UNKNOWN_RING_LEN;
        if (s_unknown_ring_count < UNKNOWN_RING_LEN) {
            s_unknown_ring_count++;
        }
        if (s_unknown_ring_count >= UNKNOWN_RING_LEN && (t - oldest) <= UNKNOWN_WINDOW_MS) {
            error_report_trigger("UNKNOWN");
        }
    }

    if (s_prev_vprintf) {
        return s_prev_vprintf(fmt, args);
    }
    return vprintf(fmt, args);
}

static bool debounce_check(const char *tag) {
    uint32_t now = now_ms();
    for (int i = 0; i < s_debounce_count; i++) {
        if (strcmp(s_debounce[i].tag, tag) == 0) {
            if (now - s_debounce[i].last_ms < DEBOUNCE_MS) {
                return false;
            }
            s_debounce[i].last_ms = now;
            return true;
        }
    }
    if (s_debounce_count < MAX_TRACKED_TAGS) {
        strncpy(s_debounce[s_debounce_count].tag, tag, sizeof(s_debounce[0].tag) - 1);
        s_debounce[s_debounce_count].last_ms = now;
        s_debounce_count++;
    }
    return true;
}

static void worker_task(void *arg) {
    (void)arg;
    report_req_t req;
    for (;;) {
        if (xQueueReceive(s_queue, &req, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        ESP_LOGW(TAG, "log report triggered: %s", req.tag);

        if (log_retention_total_size() == 0) {
            ESP_LOGW(TAG, "%s: nothing retained to report -- skipping upload", req.tag);
            continue;
        }

        if (!supabase_is_online()) {
            ESP_LOGW(TAG, "%s: offline, skipping upload (ring buffer keeps accumulating; "
                     "retry later or re-trigger once back online)", req.tag);
            continue;
        }

        bool is_manual = (strcmp(req.tag, "MANUAL_REQUEST") == 0);
        int max_attempts = is_manual ? MANUAL_REQUEST_MAX_ATTEMPTS : 1;

        for (int attempt = 1; attempt <= max_attempts; attempt++) {
            if (supabase_upload_log_report(req.tag) == ESP_OK) {
                break;
            }
            ESP_LOGW(TAG, "log upload failed (attempt %d/%d)", attempt, max_attempts);
            if (is_manual && attempt < max_attempts) {
                vTaskDelay(pdMS_TO_TICKS(MANUAL_REQUEST_RETRY_DELAY_MS));
            }
        }
    }
}

void error_report_init(void) {
    s_queue = xQueueCreate(QUEUE_LEN, sizeof(report_req_t));
    if (!s_queue) {
        ESP_LOGE(TAG, "queue create failed; error reporting disabled");
        return;
    }
    /* HTTPS upload's TLS handshake needs several KB of stack on top of this
     * task's own JSON/URL buffers -- matches the stack size already proven
     * for the equivalent worker on Display_Audio_Project's audio_board. */
    if (xTaskCreate(worker_task, "error_report", 8192, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "task create failed; error reporting disabled");
        vQueueDelete(s_queue);
        s_queue = NULL;
        return;
    }
    s_prev_vprintf = esp_log_set_vprintf(error_report_vprintf_hook);
    ESP_LOGI(TAG, "error reporting ready (log hook installed)");
}

void error_report_trigger(const char *error_tag) {
    if (!s_queue || !error_tag) {
        return;
    }
    if (!debounce_check(error_tag)) {
        return;
    }
    report_req_t req;
    strncpy(req.tag, error_tag, sizeof(req.tag) - 1);
    req.tag[sizeof(req.tag) - 1] = '\0';
    if (xQueueSend(s_queue, &req, 0) != pdTRUE) {
        ESP_LOGW(TAG, "queue full; report for %s dropped", error_tag);
    }
}

void error_report_trigger_now(const char *error_tag) {
    if (!s_queue || !error_tag) {
        return;
    }
    report_req_t req;
    strncpy(req.tag, error_tag, sizeof(req.tag) - 1);
    req.tag[sizeof(req.tag) - 1] = '\0';
    if (xQueueSendToFront(s_queue, &req, 0) != pdTRUE) {
        ESP_LOGW(TAG, "queue full; manual report request for %s dropped", error_tag);
    }
}
