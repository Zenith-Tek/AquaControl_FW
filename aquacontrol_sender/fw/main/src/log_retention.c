#include "log_retention.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_partition.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#define TAG "log_retention"

#define PART_LABEL "logs"
#define SECTOR_SIZE 4096
#define NVS_NS "logret"
#define NVS_KEY_SECTOR "sector"

#define DUMP_CMD "DUMPLOGS"
#define CMD_LINE_MAX 32

static const esp_partition_t *s_part;
static uint32_t s_sector_count;
static uint32_t s_cur_sector;   /* sector currently being appended to */
static uint32_t s_cur_off;      /* write offset within s_cur_sector, bytes */
static bool s_wrapped;          /* true once the ring has gone all the way around */
static SemaphoreHandle_t s_lock;

static void console_listener_task(void *arg);

/** @brief Erase one sector and start writing into it at offset 0. */
static void begin_sector(uint32_t sector) {
    esp_partition_erase_range(s_part, sector * SECTOR_SIZE, SECTOR_SIZE);
    s_cur_sector = sector;
    s_cur_off = 0;
}

static void save_checkpoint(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u32(h, NVS_KEY_SECTOR, s_cur_sector);
    nvs_commit(h);
    nvs_close(h);
}

void log_retention_init(void) {
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, PART_LABEL);
    if (!s_part) {
        ESP_LOGW(TAG, "'%s' partition not found; log retention disabled", PART_LABEL);
        return;
    }
    s_sector_count = s_part->size / SECTOR_SIZE;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        s_part = NULL;
        return;
    }

    uint32_t start_sector = 0;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u32(h, NVS_KEY_SECTOR, &start_sector);
        nvs_close(h);
    }
    if (start_sector >= s_sector_count) start_sector = 0;
    /* A crash mid-sector loses at most that one sector's worth of the most
     * recent lines -- always resuming at a freshly-erased sector boundary
     * keeps the write path simple and avoids ever reading back a corrupt
     * tail from an unclean shutdown. */
    s_wrapped = (start_sector != 0);
    begin_sector(start_sector);

    ESP_LOGI(TAG, "log retention ready: %lu sectors (%lu KB), resuming at sector %lu",
             (unsigned long)s_sector_count, (unsigned long)(s_part->size / 1024),
             (unsigned long)start_sector);

    xTaskCreate(console_listener_task, "log_dump_console", 3072, NULL, 2, NULL);
}

void log_retention_append(const char *line) {
    if (!s_part || !line) return;

    size_t len = strlen(line);
    if (len == 0) return;
    if (len > SECTOR_SIZE - 1) len = SECTOR_SIZE - 1; /* never happens in practice */

    xSemaphoreTake(s_lock, portMAX_DELAY);

    if (s_cur_off + len + 1 > SECTOR_SIZE) {
        uint32_t next = s_cur_sector + 1;
        if (next >= s_sector_count) {
            next = 0;
            s_wrapped = true;
        }
        begin_sector(next);
        save_checkpoint();
    }

    esp_partition_write(s_part, s_cur_sector * SECTOR_SIZE + s_cur_off, line, len);
    esp_partition_write(s_part, s_cur_sector * SECTOR_SIZE + s_cur_off + len, "\n", 1);
    s_cur_off += len + 1;

    xSemaphoreGive(s_lock);
}

/**
 * @brief Feed one sector's valid content to `sink` in chunks, stopping at the
 *        first erased (0xFF) byte -- log text is always printable ASCII +
 *        '\n', so 0xFF only ever appears past whatever was actually written.
 *        A "stop within this sector" (hit the erased tail) is NOT the same
 *        as "abort the whole multi-sector walk": every completed sector can
 *        have its own unused trailing gap (rollover happens before a write
 *        that wouldn't fit, not exactly at the sector boundary), so callers
 *        must keep walking later sectors regardless. Only `sink` returning
 *        false means "stop everything" (propagated up as this function's
 *        own false return).
 */
static bool sector_walk(uint32_t sector, log_retention_sink_t sink, void *ctx) {
    uint8_t buf[256];
    uint32_t base = sector * SECTOR_SIZE;
    for (uint32_t off = 0; off < SECTOR_SIZE; off += sizeof(buf)) {
        size_t n = sizeof(buf);
        if (off + n > SECTOR_SIZE) n = SECTOR_SIZE - off;
        if (esp_partition_read(s_part, base + off, buf, n) != ESP_OK) return true;
        size_t valid = n;
        for (size_t i = 0; i < n; i++) {
            if (buf[i] == 0xFF) { valid = i; break; }
        }
        if (valid > 0 && sink && !sink(buf, valid, ctx)) return false;
        if (valid < n) return true; /* hit the erased tail for this sector */
    }
    return true;
}

/** @brief Run `sink` over every retained byte, oldest first. Shared by
 *         log_retention_dump()/_total_size()/_stream(). */
static bool walk_all(log_retention_sink_t sink, void *ctx) {
    if (!s_part) return false;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t cur_sector = s_cur_sector;
    bool wrapped = s_wrapped;
    xSemaphoreGive(s_lock);

    if (wrapped) {
        for (uint32_t i = 1; i <= s_sector_count; i++) {
            if (!sector_walk((cur_sector + i) % s_sector_count, sink, ctx)) return false;
        }
    } else {
        for (uint32_t sector = 0; sector <= cur_sector; sector++) {
            if (!sector_walk(sector, sink, ctx)) return false;
        }
    }
    return true;
}

static bool putchar_sink(const uint8_t *data, size_t len, void *ctx) {
    (void)ctx;
    for (size_t i = 0; i < len; i++) putchar(data[i]);
    return true;
}

void log_retention_dump(void) {
    printf("\n===== LOG DUMP START (%s) =====\n",
           s_part ? "ring buffer" : "unavailable");
    if (s_part) {
        walk_all(putchar_sink, NULL);
    }
    printf("\n===== LOG DUMP END =====\n");
}

static bool count_sink(const uint8_t *data, size_t len, void *ctx) {
    (void)data;
    *(size_t *)ctx += len;
    return true;
}

size_t log_retention_total_size(void) {
    size_t total = 0;
    walk_all(count_sink, &total);
    return total;
}

typedef struct {
    log_retention_sink_t inner;
    void *inner_ctx;
    size_t skip;
} skip_ctx_t;

static bool skip_sink(const uint8_t *data, size_t len, void *ctx) {
    skip_ctx_t *sc = (skip_ctx_t *)ctx;
    if (sc->skip >= len) {
        sc->skip -= len;
        return true;
    }
    const uint8_t *p = data + sc->skip;
    size_t n = len - sc->skip;
    sc->skip = 0;
    return sc->inner(p, n, sc->inner_ctx);
}

bool log_retention_stream(log_retention_sink_t sink, void *ctx, size_t max_recent_bytes) {
    if (!s_part || !sink) return false;

    size_t skip = 0;
    if (max_recent_bytes > 0) {
        size_t total = log_retention_total_size();
        if (total > max_recent_bytes) skip = total - max_recent_bytes;
    }

    skip_ctx_t sc = { .inner = sink, .inner_ctx = ctx, .skip = skip };
    return walk_all(skip_sink, &sc);
}

/** @brief Watches the console UART for a typed "DUMPLOGS" + Enter and
 *         triggers a dump -- the same connection idf.py monitor uses, no
 *         extra wiring needed. Runs regardless of whether the partition was
 *         found, so it still reports "unavailable" instead of doing nothing. */
static void console_listener_task(void *arg) {
    char line[CMD_LINE_MAX];
    for (;;) {
        if (!fgets(line, sizeof(line), stdin)) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
            line[--n] = '\0';
        }
        if (strcmp(line, DUMP_CMD) == 0) {
            log_retention_dump();
        }
    }
}
