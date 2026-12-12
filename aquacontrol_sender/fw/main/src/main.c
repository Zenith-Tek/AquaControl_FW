#include "main.h"
#include "ble_ota.h"
#include "esp_core_dump.h"
#include "esp_mac.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "lora_protocol.h"
#include "log_retention.h"
#include "mbedtls/gcm.h"
#include "mbedtls/sha256.h"
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <string.h>

#define SENDER_PASSCODE "384910"

// --- On-demand log dump burst (triggered by ack flags bit 0x08) ---
// Capped well under the sender's 64KB "logs" partition so a single dump
// burst can't run the radio/CPU long enough to matter for battery life --
// a few hundred chunks at most, each a quick send + 400ms-worst-case ACK
// wait, the same rhythm the telemetry packet already uses.
#define LOG_DUMP_MAX_BYTES 6144
#define LOG_DUMP_CHUNK_RETRIES 5
#define LOG_DUMP_TIME_BUDGET_MS 150000

// --- Offline-ACK retry / high-water emergency ---
// Replaces the old 30min/2h dark-vs-light backoff tiers: a dead link (no
// ACK heard back) is now retried at a fixed cadence until it recovers,
// instead of going quiet for up to 2 hours.
#define OFFLINE_RETRY_SEC 180      // Retry cadence while ACKs are missing
#define EMERGENCY_RETRY_SEC 60     // Faster retry when the tank is also critically high
#define WATER_LEVEL_EMERGENCY_PCT 90.0f
#define WATER_EMERGENCY_FLAG 0x40  // secure_payload_t flags bit: tank critically high

// --- LoRa-pushed firmware update (receiver -> sender, replaces BLE OTA) ---
#define FW_UPDATE_CHUNK_WAIT_MS 2000   // how long to wait for one chunk before re-checking the overall deadline
#define FW_UPDATE_TIME_BUDGET_MS 20000 // reset on every chunk actually written -- an idle push this long is a stall

// --- Post-OTA self-test (see s_ota_pending_verify) ---
// How many consecutive wake cycles with no ACK, while still pending-verify,
// before giving up on the new image and rolling back to the previous one.
// Deliberately small: a working image proves itself the very first cycle
// (the ACK it's already trying to get), so this only needs to absorb a
// couple of genuinely bad-luck missed exchanges, not a real fault.
#define OTA_SELFTEST_MAX_FAILS 3
// While still pending-verify and failing, retry on a short fixed cadence
// instead of the normal (possibly multi-hour) computed sleep -- bounds how
// long a bad image gets to keep running before the rollback above kicks in.
#define OTA_SELFTEST_RETRY_SLEEP_SEC 60

extern float ultrasonic_data;
RTC_DATA_ATTR uint32_t sender_seq_num = 0;
RTC_DATA_ATTR uint8_t rtc_motor_state = 0;
RTC_DATA_ATTR uint8_t rtc_auto_control = 1;
RTC_DATA_ATTR uint32_t rtc_missed_acks = 0;
RTC_DATA_ATTR float rtc_last_sent_distance = -1.0f;
RTC_DATA_ATTR uint8_t rtc_last_sent_battery = 0;
RTC_DATA_ATTR uint32_t rtc_last_tx_timestamp = 0;
RTC_DATA_ATTR uint8_t rtc_consecutive_changes = 0;
RTC_DATA_ATTR int rtc_last_ack_rssi = -95;
RTC_DATA_ATTR uint8_t rtc_ble_enable_pending = 0;
RTC_DATA_ATTR uint8_t rtc_full_debug_mode = 0;
RTC_DATA_ATTR uint8_t rtc_log_debug_mode = 0;
RTC_DATA_ATTR float rtc_tank_height_cm = 200.0f;   // Synced from receiver's real tank config via ACK
RTC_DATA_ATTR uint8_t rtc_sensor_fail_count = 0;   // Consecutive ultrasonic read failures
// Consecutive post-OTA wake cycles with no ACK from the receiver, counted
// only while the running image is still pending-verify (see ota_selftest_*
// below). Survives deep sleep like the other rtc_* counters so the gate
// spans multiple wake cycles, not just the first one.
RTC_DATA_ATTR uint8_t rtc_ota_selftest_fails = 0;
struct timeval tv;
static uint8_t g_sender_reboot_reason_flag = 0;
// Set once per boot in app_main() if the running image is an unverified
// (just-OTA'd) one; cleared the moment task_tx() gets its first ACK and
// marks it valid, or triggers a rollback after too many failures.
static bool s_ota_pending_verify = false;
// Compact crash details for this wake only (not RTC_DATA_ATTR -- a core
// dump, when present, is recomputed from flash every boot, same as
// g_sender_reboot_reason_flag is recomputed from esp_reset_reason()).
static uint32_t g_sender_crash_fault_pc = 0;
static char g_sender_crash_task[sizeof(((secure_payload_t *)0)->crash_task)] = {0};

/** @brief If a core dump from a previous crash is present, pull a compact
 *         summary (crashed task + fault PC -- no room in a LoRa payload for
 *         a full backtrace) into the globals above, then erase the dump so
 *         it isn't resent on a later wake. Mirrors the receiver's own
 *         crash_report.c, just packed into the existing LoRa payload instead
 *         of an HTTPS upload (the sender has no internet of its own). */
static void check_and_pack_crash_summary(void) {
    if (esp_core_dump_image_check() != ESP_OK) {
        return; // no dump -- clean boot
    }

    esp_core_dump_summary_t *summary = malloc(sizeof(esp_core_dump_summary_t));
    if (summary && esp_core_dump_get_summary(summary) == ESP_OK) {
        g_sender_crash_fault_pc = summary->exc_pc;
        strncpy(g_sender_crash_task, summary->exc_task, sizeof(g_sender_crash_task) - 1);
    } else {
        ESP_LOGW("APP", "core dump present but summary unavailable");
    }
    free(summary);

    esp_core_dump_image_erase();
}

// --- Log retention: feed esp_log output into the flash ring buffer ---
static vprintf_like_t s_prev_vprintf = NULL;

static int sender_log_vprintf(const char *fmt, va_list args) {
    char line[256];
    va_list args_copy;
    va_copy(args_copy, args);
    int len = vsnprintf(line, sizeof(line), fmt, args_copy);
    va_end(args_copy);
    if (len > 0) {
        if ((size_t)len >= sizeof(line)) len = sizeof(line) - 1;
        // log_retention_append() adds its own newline.
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (len > 0) log_retention_append(line);
    }
    return s_prev_vprintf ? s_prev_vprintf(fmt, args) : vprintf(fmt, args);
}

// --- On-demand log dump burst state/helpers ---
typedef struct {
    uint8_t aes_key[32];
    uint8_t src_mac[6];
    uint8_t dest_mac[6];
    uint16_t chunk_count;
    uint32_t total_bytes;
    uint16_t next_index;
    uint32_t seq_num;
    int64_t deadline_ms;
    bool aborted;
} log_dump_ctx_t;

/** @brief Encrypts and sends one log-chunk packet, retrying (new IV/seq each
 *         try) until a normal-sized ACK comes back or the retry/time budget
 *         runs out -- same wait-for-ACK rhythm as the telemetry packet. The
 *         ACK's decrypted content is irrelevant here (it only ever carries
 *         the receiver's routine motor/tank-height state); a validly-sized
 *         ACK is itself the "chunk delivered, send the next one" signal. */
static bool send_one_log_chunk(log_dump_ctx_t *ctx, uint16_t chunk_index, const uint8_t *data, uint8_t len) {
    secure_log_chunk_payload_t payload;
    memset(&payload, 0, sizeof(payload));
    payload.chunk_index = chunk_index;
    payload.chunk_count = ctx->chunk_count;
    payload.total_bytes = ctx->total_bytes;
    payload.len = len;
    if (len) memcpy(payload.data, data, len);

    secure_log_chunk_packet_t pkt;
    memcpy(pkt.src_mac, ctx->src_mac, 6);
    memcpy(pkt.dest_mac, ctx->dest_mac, 6);

    for (int attempt = 0; attempt < LOG_DUMP_CHUNK_RETRIES; attempt++) {
        if (esp_timer_get_time() / 1000 > ctx->deadline_ms) {
            ESP_LOGW(pcTaskGetName(NULL), "Log dump burst exceeded its time budget, aborting.");
            return false;
        }

        pkt.seq_num = ctx->seq_num++;
        esp_fill_random(pkt.iv, 12);

        mbedtls_gcm_context gcm_ctx;
        mbedtls_gcm_init(&gcm_ctx);
        mbedtls_gcm_setkey(&gcm_ctx, MBEDTLS_CIPHER_ID_AES, ctx->aes_key, 256);
        mbedtls_gcm_crypt_and_tag(&gcm_ctx, MBEDTLS_GCM_ENCRYPT, sizeof(secure_log_chunk_payload_t),
                                  pkt.iv, 12, (const unsigned char *)&pkt, 16,
                                  (const unsigned char *)&payload, pkt.ciphertext, 16, pkt.tag);
        mbedtls_gcm_free(&gcm_ctx);

        lora_send_packet((uint8_t *)&pkt, sizeof(pkt));

        lora_receive();
        bool ack_received = false;
        secure_ack_packet_t ack_packet;
        int rx_timeout = 400;
        while (rx_timeout > 0) {
            if (lora_received()) {
                int rx_len = lora_receive_packet((uint8_t *)&ack_packet, sizeof(ack_packet));
                if (rx_len == sizeof(secure_ack_packet_t)) {
                    ack_received = true;
                    break;
                }
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            rx_timeout -= 10;
        }

        if (ack_received) {
            return true;
        }

        ESP_LOGW(pcTaskGetName(NULL), "No ACK for log chunk %u (attempt %d/%d), retrying...",
                 chunk_index, attempt + 1, LOG_DUMP_CHUNK_RETRIES);
    }
    return false;
}

typedef struct {
    log_dump_ctx_t *ctx;
    uint8_t buf[LOG_CHUNK_DATA_MAX];
    uint8_t buf_len;
} log_dump_stream_ctx_t;

static bool log_dump_sink(const uint8_t *data, size_t len, void *vctx) {
    log_dump_stream_ctx_t *sc = (log_dump_stream_ctx_t *)vctx;
    size_t off = 0;
    while (off < len) {
        size_t take = LOG_CHUNK_DATA_MAX - sc->buf_len;
        if (take > len - off) take = len - off;
        memcpy(sc->buf + sc->buf_len, data + off, take);
        sc->buf_len += (uint8_t)take;
        off += take;
        if (sc->buf_len == LOG_CHUNK_DATA_MAX) {
            if (!send_one_log_chunk(sc->ctx, sc->ctx->next_index, sc->buf, sc->buf_len)) {
                sc->ctx->aborted = true;
                return false;
            }
            sc->ctx->next_index++;
            sc->buf_len = 0;
        }
    }
    return true;
}

/** @brief Sends the sender's whole retained log (capped to LOG_DUMP_MAX_BYTES
 *         so the burst can't run away) to the receiver as a sequence of small
 *         LoRa packets, one at a time, waiting for a normal ACK after each
 *         before sending the next. Called instead of going to sleep, right
 *         after the ACK that requested it (ack_payload.flags & 0x08). */
static void send_log_dump_burst(const uint8_t *aes_key, const uint8_t *src_mac,
                                 const uint8_t *dest_mac, uint32_t next_seq_num) {
    size_t total = log_retention_total_size();
    size_t capped = total > LOG_DUMP_MAX_BYTES ? LOG_DUMP_MAX_BYTES : total;

    log_dump_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    memcpy(ctx.aes_key, aes_key, 32);
    memcpy(ctx.src_mac, src_mac, 6);
    memcpy(ctx.dest_mac, dest_mac, 6);
    ctx.total_bytes = (uint32_t)capped;
    ctx.chunk_count = (capped == 0) ? 0 : (uint16_t)((capped + LOG_CHUNK_DATA_MAX - 1) / LOG_CHUNK_DATA_MAX);
    ctx.next_index = 0;
    ctx.seq_num = next_seq_num;
    ctx.deadline_ms = (esp_timer_get_time() / 1000) + LOG_DUMP_TIME_BUDGET_MS;
    ctx.aborted = false;

    ESP_LOGI(pcTaskGetName(NULL), "Starting log dump burst: %u bytes retained, %u chunks",
             (unsigned)capped, ctx.chunk_count);

    if (ctx.chunk_count == 0) {
        send_one_log_chunk(&ctx, 0, NULL, 0);
        return;
    }

    log_dump_stream_ctx_t sc;
    memset(&sc, 0, sizeof(sc));
    sc.ctx = &ctx;
    log_retention_stream(log_dump_sink, &sc, LOG_DUMP_MAX_BYTES);

    if (!ctx.aborted && sc.buf_len > 0) {
        if (send_one_log_chunk(&ctx, ctx.next_index, sc.buf, sc.buf_len)) {
            ctx.next_index++;
        } else {
            ctx.aborted = true;
        }
    }

    ESP_LOGI(pcTaskGetName(NULL), "Log dump burst %s (%u/%u chunks sent).",
             ctx.aborted ? "aborted" : "complete", ctx.next_index, ctx.chunk_count);
}

#define TAG_INFO "APP"

void print_system_memory_status() {
  ESP_LOGI(TAG_INFO, "========== Chip Information "
                     "===========================================");
  esp_chip_info_t chip_info;
  esp_chip_info(&chip_info);
  const char *chip_model;
  switch (chip_info.model) {
  case CHIP_ESP32:
    chip_model = "ESP32";
    break;
  case CHIP_ESP32S2:
    chip_model = "ESP32-S2";
    break;
  case CHIP_ESP32S3:
    chip_model = "ESP32-S3";
    break;
  case CHIP_ESP32C3:
    chip_model = "ESP32-C3";
    break;
  case CHIP_ESP32H2:
    chip_model = "ESP32-H2";
    break;
  default:
    chip_model = "Unknown";
    break;
  }
  ESP_LOGI(TAG_INFO, "Chip model: %s", chip_model);

  ESP_LOGI(TAG_INFO, "CPU cores: %d", chip_info.cores);
  ESP_LOGI(TAG_INFO, "Silicon revision: %d", chip_info.revision);

  uint32_t flash_size = 0;
  esp_flash_get_size(NULL, &flash_size); // <-- updated function
  ESP_LOGI(TAG_INFO, "Flash size: %lu MB",
           (unsigned long)flash_size / (1024 * 1024));

  const esp_app_desc_t *app_desc = esp_app_get_description();
  gettimeofday(&tv, NULL);
  ESP_LOGI(TAG_INFO, "========== Program Version "
                     "============================================");
  ESP_LOGI(TAG_INFO, "[APP] Name: %s", app_desc->project_name);

  ESP_LOGI(TAG_INFO, "[APP] Version: %s", APP_VERSION);
  ESP_LOGI(TAG_INFO, "[APP] Compile Date: %s", app_desc->date);
  ESP_LOGI(TAG_INFO, "[APP] Compile Time: %s", app_desc->time);
  ESP_LOGI(TAG_INFO, "========== Heap Information "
                     "===========================================");
  ESP_LOGI(TAG_INFO, "Total free heap: %lu bytes",
           (unsigned long)heap_caps_get_free_size(MALLOC_CAP_DEFAULT));
  ESP_LOGI(TAG_INFO, "Minimum free heap since boot: %lu bytes",
           (unsigned long)heap_caps_get_minimum_free_size(MALLOC_CAP_DEFAULT));
  ESP_LOGI(TAG_INFO, "Internal RAM free: %lu bytes",
           (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));

  ESP_LOGI(TAG_INFO, "========== Stack Information "
                     "==========================================");
  ESP_LOGI(TAG_INFO, "Current task stack high water mark: %lu bytes",
           (unsigned long)uxTaskGetStackHighWaterMark(NULL));

  ESP_LOGI(TAG_INFO, "========== Flash Partition Information "
                     "================================");
  const esp_partition_t *part = esp_partition_find_first(
      ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, NULL);
  if (part != NULL) {
    ESP_LOGI(TAG_INFO, "App partition size: %lu bytes",
             (unsigned long)part->size);
  } else {
    ESP_LOGI(TAG_INFO, "App partition not found!");
  }

  ESP_LOGI(TAG_INFO, "========================================================="
                     "==============");
}

int lora_read_reg(int reg);
void lora_receive(void);

static bool is_channel_busy(void) {
  // Put transceiver in receive mode to listen to carrier
  lora_receive();
  vTaskDelay(pdMS_TO_TICKS(10)); // Allow LNA and RSSI to stabilize

  // Read RSSI register 0x1b
  int rssi_reg = lora_read_reg(0x1b);
  int rssi = rssi_reg - 164; // 433MHz offset is 164

  // If RSSI is above -95 dBm, channel is busy
  if (rssi > -95) {
    ESP_LOGW("LORA_CSMA", "Channel busy! RSSI: %d dBm", rssi);
    return true;
  }
  return false;
}

// Converts a raw ultrasonic reading into a 0-100% fill level against the
// receiver's configured tank height. Returns 0 for a failed/out-of-range
// reading rather than treating it as "empty" or "full".
static float compute_water_level_pct(float dist, float tank_height_cm) {
  float min_dist = 20.0f;
  if (dist <= 0.0f || dist >= tank_height_cm) return 0.0f;
  float pct = ((tank_height_cm - dist) / (tank_height_cm - min_dist)) * 100.0f;
  if (pct < 0.0f) pct = 0.0f;
  if (pct > 100.0f) pct = 100.0f;
  return pct;
}

// Computes the deep-sleep duration for the next cycle. Called twice per
// transmitting cycle: once BEFORE the packet is sent (to predict/report
// next_wake_sec to the receiver, using the previous cycle's motor/auto
// state since this cycle's ACK hasn't arrived yet), and once AFTER the
// ACK is processed (the real value actually used for deepsleep()). The
// two may differ slightly when the ACK changes motor/auto state mid-cycle
// -- that divergence is expected and informative, not a bug.
static uint32_t calculate_sleep_duration(uint32_t missed_acks, float dist,
                                          uint8_t motor_state,
                                          uint8_t auto_control, uint8_t batt,
                                          float tank_height_cm, bool log_details,
                                          uint8_t *out_reason) {
  uint32_t sleep_time_sec = 300; // Default 5 minutes
  uint8_t reason = WAKE_REASON_IDLE_AUTO_ON;

  // Asymmetric offline promotion: if we were actively filling last we knew,
  // don't keep blind-retrying at max TX power for 3 cycles before backing
  // off -- a single missed ACK while filling is enough to go to slow/offline
  // cadence instead of burning power on repeated max-power retransmits.
  uint32_t offline_threshold = (motor_state == 1) ? 1 : 3;

  if (missed_acks >= offline_threshold) {
    // No tiered 30min/2h backoff anymore: a dead link just gets retried at
    // a fixed cadence until it recovers. Sped up further whenever the tank
    // itself is reporting critically high, so a stuck link can't silently
    // sit on an overflow risk for a long window.
    float water_level_pct = compute_water_level_pct(dist, tank_height_cm);
    if (water_level_pct >= WATER_LEVEL_EMERGENCY_PCT) {
      sleep_time_sec = EMERGENCY_RETRY_SEC;
      reason = WAKE_REASON_LINK_DOWN_EMERGENCY;
      if (log_details) {
        ESP_LOGE(pcTaskGetName(NULL),
                 "EMERGENCY: Water level %.1f%% while link is down (missed "
                 "ACKs: %lu). Retrying every %lus.",
                 water_level_pct, (unsigned long)missed_acks,
                 (unsigned long)sleep_time_sec);
      }
    } else {
      sleep_time_sec = OFFLINE_RETRY_SEC;
      reason = WAKE_REASON_LINK_DOWN;
      if (log_details) {
        ESP_LOGW(pcTaskGetName(NULL),
                 "No ACK from receiver (missed: %lu). Retrying in %lus "
                 "until the link recovers.",
                 (unsigned long)missed_acks, (unsigned long)sleep_time_sec);
      }
    }
  } else {
    bool sensor_failed = (dist <= 0.0f);
    float water_level_pct = compute_water_level_pct(dist, tank_height_cm);

    if (sensor_failed) {
      // Dedicated short-retry tier: a transient ultrasonic glitch shouldn't
      // blind the system for a full idle-tier sleep. Bounded so a
      // permanently-dead sensor doesn't retry forever at high frequency.
      sleep_time_sec = (rtc_sensor_fail_count < 5) ? 90 : 300;
      reason = WAKE_REASON_SENSOR_FAIL;
      if (log_details) {
        ESP_LOGW(pcTaskGetName(NULL),
                 "Ultrasonic sensor read failed (%d consecutive). Retrying "
                 "in %lus.",
                 rtc_sensor_fail_count, (unsigned long)sleep_time_sec);
      }
    } else if (motor_state == 1) {
      // Active filling
      if (water_level_pct <= 70.0f) {
        sleep_time_sec = 60; // 1 minute
        reason = WAKE_REASON_FILLING_NORMAL;
      } else if (water_level_pct <= 80.0f) {
        sleep_time_sec = 30; // 30 seconds
        reason = WAKE_REASON_FILLING_CAUTION;
      } else {
        sleep_time_sec = 15; // 15 seconds
        reason = WAKE_REASON_FILLING_NEAR_FULL;
      }
    } else {
      // Pump is OFF
      if (water_level_pct < 80.0f) {
        if (auto_control == 0) {
          sleep_time_sec = 120; // 2 minutes (Auto OFF) -- was 15 minutes;
                                 // event-suppression logic still decides
                                 // whether each wake actually transmits.
          reason = WAKE_REASON_IDLE_AUTO_OFF;
        } else {
          sleep_time_sec = 300; // 5 minutes (Auto ON)
          reason = WAKE_REASON_IDLE_AUTO_ON;
        }
      } else {
        sleep_time_sec = 120; // 2 minutes (Safety ceiling near full)
        reason = WAKE_REASON_SAFETY_CEILING;
      }
    }

    // Battery-aware slowdown: once battery is low-but-not-emergency (the
    // <10% case is handled entirely separately, before this function is
    // ever called), trade some responsiveness for conserving what's left.
    if (batt < 20) {
      sleep_time_sec *= 2;
    }

    if (log_details) {
      ESP_LOGI(pcTaskGetName(NULL),
               "Normal state active. Water Level: %.1f%%", water_level_pct);
    }
  }

  if (out_reason) *out_reason = reason;
  return sleep_time_sec;
}

// Receives a LoRa-pushed firmware update burst from the receiver (triggered
// by ack flags bit ACK_FLAG_FW_UPDATE_INCOMING) and writes it straight to
// the inactive OTA partition -- same esp_ota_begin/write/end/set_boot_partition
// state machine ble_ota.c uses, just driven by secure_fw_chunk_packet_t
// bursts instead of a BLE GATT write. Only reboots on a fully completed
// transfer; a stalled/aborted push just falls back to the normal sleep
// cycle with the old firmware untouched.
static void receive_lora_fw_update(const uint8_t *aes_key, const uint8_t *own_mac,
                                    const uint8_t *dest_mac) {
  ESP_LOGW(pcTaskGetName(NULL),
           "LoRa firmware update incoming -- staying awake to receive it.");

  const esp_partition_t *update_partition = esp_ota_get_next_update_partition(NULL);
  if (!update_partition) {
    ESP_LOGE(pcTaskGetName(NULL), "No OTA partition available, aborting LoRa update.");
    return;
  }

  esp_ota_handle_t update_handle = 0;
  bool ota_started = false;
  bool fatal = false;
  uint16_t expected_index = 0;
  uint16_t total_chunks = 0;
  uint32_t bytes_written = 0;
  int64_t deadline_ms = (esp_timer_get_time() / 1000) + FW_UPDATE_TIME_BUDGET_MS;

  while ((esp_timer_get_time() / 1000) < deadline_ms) {
    lora_receive();
    secure_fw_chunk_packet_t chunk_packet;
    bool got = false;
    int rx_timeout = FW_UPDATE_CHUNK_WAIT_MS;
    while (rx_timeout > 0) {
      if (lora_received()) {
        int rx_len = lora_receive_packet((uint8_t *)&chunk_packet, sizeof(chunk_packet));
        if (rx_len == sizeof(secure_fw_chunk_packet_t)) {
          got = true;
          break;
        }
      }
      vTaskDelay(pdMS_TO_TICKS(10));
      rx_timeout -= 10;
    }
    if (!got) continue; // keep waiting until the overall deadline

    secure_fw_chunk_payload_t chunk;
    mbedtls_gcm_context gcm_ctx;
    mbedtls_gcm_init(&gcm_ctx);
    mbedtls_gcm_setkey(&gcm_ctx, MBEDTLS_CIPHER_ID_AES, aes_key, 256);
    int ret = mbedtls_gcm_auth_decrypt(
        &gcm_ctx, sizeof(secure_fw_chunk_payload_t), chunk_packet.iv, 12,
        (const unsigned char *)&chunk_packet, 16, chunk_packet.tag, 16,
        chunk_packet.ciphertext, (unsigned char *)&chunk);
    mbedtls_gcm_free(&gcm_ctx);

    if (ret == 0 && chunk.chunk_index == expected_index && !fatal) {
      if (chunk.chunk_index == 0) {
        total_chunks = chunk.chunk_count;
        esp_err_t err = esp_ota_begin(update_partition, chunk.total_bytes > 0 ? chunk.total_bytes : OTA_SIZE_UNKNOWN,
                                       &update_handle);
        if (err == ESP_OK) {
          ota_started = true;
        } else {
          ESP_LOGE(pcTaskGetName(NULL), "esp_ota_begin failed: %s", esp_err_to_name(err));
          fatal = true;
        }
      }

      if (ota_started && !fatal) {
        if (esp_ota_write(update_handle, chunk.data, chunk.len) == ESP_OK) {
          bytes_written += chunk.len;
          expected_index++;
          deadline_ms = (esp_timer_get_time() / 1000) + FW_UPDATE_TIME_BUDGET_MS;
          ESP_LOGI(pcTaskGetName(NULL), "FW chunk %u/%u written (%lu bytes total)",
                   chunk.chunk_index + 1, total_chunks, (unsigned long)bytes_written);
        } else {
          ESP_LOGE(pcTaskGetName(NULL), "esp_ota_write failed -- aborting push.");
          fatal = true;
        }
      }
    }

    // Per-chunk ack: always reports what we actually expect next, so a lost
    // ack self-heals on the sender's retry instead of needing an explicit
    // resend message.
    secure_fw_chunk_ack_packet_t ack_pkt;
    memcpy(ack_pkt.src_mac, own_mac, 6);
    memcpy(ack_pkt.dest_mac, dest_mac, 6);
    ack_pkt.seq_num = chunk_packet.seq_num;
    secure_fw_chunk_ack_payload_t ack_payload = {
        .next_expected_index = expected_index,
        .status = fatal ? 1 : 0,
    };
    esp_fill_random(ack_pkt.iv, 12);
    mbedtls_gcm_context gcm_ack;
    mbedtls_gcm_init(&gcm_ack);
    mbedtls_gcm_setkey(&gcm_ack, MBEDTLS_CIPHER_ID_AES, aes_key, 256);
    mbedtls_gcm_crypt_and_tag(
        &gcm_ack, MBEDTLS_GCM_ENCRYPT, sizeof(secure_fw_chunk_ack_payload_t),
        ack_pkt.iv, 12, (const unsigned char *)&ack_pkt, 16,
        (const unsigned char *)&ack_payload, ack_pkt.ciphertext, 16, ack_pkt.tag);
    mbedtls_gcm_free(&gcm_ack);
    lora_send_packet((uint8_t *)&ack_pkt, sizeof(ack_pkt));

    if (fatal) break;

    if (ota_started && total_chunks > 0 && expected_index >= total_chunks) {
      ESP_LOGW(pcTaskGetName(NULL), "LoRa firmware update complete (%lu bytes). Finalizing...",
               (unsigned long)bytes_written);
      esp_err_t err = esp_ota_end(update_handle);
      if (err == ESP_OK) {
        err = esp_ota_set_boot_partition(update_partition);
      }
      if (err == ESP_OK) {
        ESP_LOGW(pcTaskGetName(NULL), "Rebooting into updated firmware...");
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
      }
      ESP_LOGE(pcTaskGetName(NULL), "Failed to finalize LoRa OTA: %s", esp_err_to_name(err));
      return;
    }
  }

  if (ota_started) {
    ESP_LOGE(pcTaskGetName(NULL),
             "LoRa firmware update timed out/stalled -- aborting (old firmware untouched).");
    esp_ota_abort(update_handle);
  } else {
    ESP_LOGW(pcTaskGetName(NULL), "No firmware chunks arrived -- giving up for this cycle.");
  }
}

void task_tx(void *pvParameters) {
  ESP_LOGI(pcTaskGetName(NULL), "Start");

  // How many times in a row the receiver has asked us (via
  // ACK_FLAG_RESEND_NOW) to skip sleeping and immediately resend -- it's
  // confirming a suspicious near-zero reading before acting on it. Capped so
  // a bug or a string of bad luck can't keep the sender awake forever.
  uint8_t resend_attempts = 0;

  while (1) {
    // 1. Check battery percentage first to see if we should enter emergency low
    // power shutdown
    float batt_voltage_v = 0.0f;
  uint8_t batt = read_battery_percentage(&batt_voltage_v);
  uint8_t solar_volt_x10 = read_solar_voltage();

  if (batt < 10) {
    ESP_LOGE(pcTaskGetName(NULL),
             "Battery is critically low (%d%% < 10%%)! Entering shutdown mode.",
             batt);

    // Power ON LoRa module only (keep ultrasonic OFF to save power)
    power_lora_only_on();
    vTaskDelay(pdMS_TO_TICKS(20));

    // Derive AES key
    uint8_t aes_key[32];
    mbedtls_sha256((const unsigned char *)SENDER_PASSCODE,
                   strlen(SENDER_PASSCODE), aes_key, 0);

    secure_lora_packet_t packet;
    esp_efuse_mac_get_default(packet.src_mac);
    memset(packet.dest_mac, 0xFF, 6); // Broadcast
    packet.seq_num = sender_seq_num++;

    secure_payload_t payload;
    payload.distance_cm = -1.0f; // Invalid/emergency indicator
    payload.battery_percent = batt;
    payload.solar_voltage_x10 = solar_volt_x10;
    payload.flags = 1 |
                    ((g_sender_reboot_reason_flag & 0x07) << 1) |
                    ((rtc_full_debug_mode ? 1 : 0) << 4) |
                    ((rtc_log_debug_mode ? 1 : 0) << 5);
    payload.fw_version_major = SENDER_FW_VERSION_MAJOR;
    payload.fw_version_minor = SENDER_FW_VERSION_MINOR;
    payload.battery_voltage_mv = (uint16_t)(batt_voltage_v * 1000.0f);
    payload.next_wake_sec = 43200; // Emergency sleep is a fixed 12h, no prediction needed
    payload.wake_reason = WAKE_REASON_LOW_BATTERY_EMERGENCY;
    payload.crash_fault_pc = g_sender_crash_fault_pc;
    memcpy(payload.crash_task, g_sender_crash_task, sizeof(payload.crash_task));

    esp_fill_random(packet.iv, 12);

    mbedtls_gcm_context gcm_ctx;
    mbedtls_gcm_init(&gcm_ctx);
    mbedtls_gcm_setkey(&gcm_ctx, MBEDTLS_CIPHER_ID_AES, aes_key, 256);
    mbedtls_gcm_crypt_and_tag(
        &gcm_ctx, MBEDTLS_GCM_ENCRYPT, sizeof(secure_payload_t), packet.iv, 12,
        (const unsigned char *)&packet, 16, (const unsigned char *)&payload,
        packet.ciphertext, 16, packet.tag);
    mbedtls_gcm_free(&gcm_ctx);

    // Transmit emergency packet
    lora_send_packet((uint8_t *)&packet, sizeof(packet));
    ESP_LOGI(pcTaskGetName(NULL),
             "Sent EMERGENCY packet -> Seq: %lu, Battery: %d%%, Solar: %.1fV",
             (unsigned long)packet.seq_num, payload.battery_percent,
             (float)payload.solar_voltage_x10 / 10.0f);

    // Immediately power OFF LoRa to conserve power
    power_peripherals_off();

    // Sleep for 12 hours (43,200 seconds)
    uint32_t emergency_sleep_sec = 43200;
    // uint32_t emergency_sleep_sec = 4;
    ESP_LOGI(pcTaskGetName(NULL),
             "Entering emergency deep sleep for 12 hours...");
    deepsleep(emergency_sleep_sec);

    while (1) {
      vTaskDelay(1);
    }
  }

  // --- Normal Process (Battery >= 10%) ---
  // 2. Power ON peripherals (LoRa and JSN-SR04)
  power_peripherals_on();
  // The JSN-SR04T needs real warm-up time after power-on (its own onboard
  // MCU has to initialize) before it reliably responds to a trigger -- a
  // short 20ms delay let the LoRa/LDO rails settle but was nowhere near
  // enough for the ultrasonic sensor itself, since it's fully power-gated
  // and cold-started every single wake cycle, not just once at boot.
  vTaskDelay(pdMS_TO_TICKS(250));

  // 3. Perform the distance measurement (median filter). The sensor is
  // power-gated and cold-starts every wake, so occasionally its onboard
  // MCU isn't ready within the baseline warm-up window. Rather than
  // paying a long fixed delay on every single cycle to cover that rare
  // case, retry with extra settling time only when the first attempt
  // actually fails -- most cycles pay nothing extra.
  float dist = read_filtered_ultrasonic_distance();
  for (int ultrasonic_retry = 0; dist <= 0.0f && ultrasonic_retry < 2; ultrasonic_retry++) {
    ESP_LOGW(pcTaskGetName(NULL),
             "Ultrasonic read failed, retrying (%d/2) after extra settling time...",
             ultrasonic_retry + 1);
    vTaskDelay(pdMS_TO_TICKS(300));
    dist = read_filtered_ultrasonic_distance();
  }

  if (dist <= 0.0f) {
    if (rtc_sensor_fail_count < 255) rtc_sensor_fail_count++;
  } else {
    rtc_sensor_fail_count = 0;
  }

  // Tank level right now, independent of ACK/link state -- used both to
  // bypass the "nothing changed" transmit suppression below and to flag
  // this packet as an emergency so the receiver treats it with priority
  // whenever it does get through.
  bool water_emergency = compute_water_level_pct(dist, rtc_tank_height_cm) >= WATER_LEVEL_EMERGENCY_PCT;

  // --- Hysteresis & Event-based Check ---
  struct timeval tv_now;
  gettimeofday(&tv_now, NULL);
  uint32_t current_time = tv_now.tv_sec;

  // Also bounds how long an admin request (sender_log_request, BLE enable,
  // OTA push) can sit unserviced -- those only reach the sender riding in
  // the receiver's ACK, which only exists as a reply to a transmitted
  // packet, so a stable tank (no change_detected for hours) would otherwise
  // starve them for up to the old 7200s ceiling.
  bool force_send = (rtc_last_tx_timestamp == 0) ||
                    ((current_time - rtc_last_tx_timestamp) >= 300);
  bool battery_changed = (rtc_last_sent_battery == 0) ||
                         (abs((int)batt - (int)rtc_last_sent_battery) >= 2);

  bool distance_changed = false;
  if (rtc_last_sent_distance < 0.0f) {
    distance_changed = true;
  } else if (dist > 0.0f) {
    if (fabs(dist - rtc_last_sent_distance) >= 4.0f) {
      rtc_consecutive_changes++;
      if (rtc_consecutive_changes >= 2) {
        distance_changed = true;
      }
    } else {
      rtc_consecutive_changes = 0;
    }
  }

  bool is_filling = (rtc_motor_state == 1);
  bool change_detected = distance_changed || battery_changed;
  // Also always transmit while a just-pushed image is still pending-verify:
  // the self-test below needs this cycle's ACK (or lack of it) to resolve,
  // and the normal "nothing changed" suppression could otherwise sit on
  // that for hours. Same for a receiver-requested confirmation resend --
  // it needs a fresh reading transmitted right away, not whenever the
  // "nothing changed" debounce would otherwise next allow one.
  bool do_transmit = is_filling || change_detected || force_send || water_emergency || s_ota_pending_verify || (resend_attempts > 0);

  if (!do_transmit) {
    ESP_LOGI(pcTaskGetName(NULL),
             "Suppressing LoRa TX. Dist: %.2f (last: %.2f), Batt: %d%% (last: "
             "%d%%), Elapsed: %lu s",
             dist, rtc_last_sent_distance, batt, rtc_last_sent_battery,
             (unsigned long)(current_time - rtc_last_tx_timestamp));
    power_peripherals_off();
    goto calculate_sleep;
  }

  // Predict the next sleep duration using state as known right now (this
  // cycle's ACK hasn't arrived yet, so motor/auto-control are still last
  // cycle's values). Sent to the receiver as a heads-up only; the real
  // value used for deepsleep() is recomputed after the ACK below and may
  // differ if the ACK changes motor/auto-control state.
  uint8_t predicted_wake_reason = WAKE_REASON_IDLE_AUTO_ON;
  uint32_t predicted_sleep_sec = calculate_sleep_duration(
      rtc_missed_acks, dist, rtc_motor_state, rtc_auto_control,
      batt, rtc_tank_height_cm, false, &predicted_wake_reason);

  // Set TX Power dynamically based on last recorded RSSI (Phase 4)
  int tx_power = 20;
  if (rtc_last_ack_rssi > -70) {
    tx_power = 10;
  } else if (rtc_last_ack_rssi > -85) {
    tx_power = 14;
  } else {
    tx_power = 20;
  }
  lora_set_tx_power(tx_power);
  ESP_LOGI(pcTaskGetName(NULL),
           "Using dynamic TX Power: %d dBm (Last ACK RSSI: %d dBm)", tx_power,
           rtc_last_ack_rssi);

  // 4. CSMA/CA Carrier Sense
  int retries = 5;
  while (retries-- > 0) {
    if (!is_channel_busy()) {
      break;
    }
    uint32_t backoff = 50 + (esp_random() % 200);
    ESP_LOGI("LORA_CSMA", "Channel busy, backing off for %lu ms...",
             (unsigned long)backoff);
    vTaskDelay(pdMS_TO_TICKS(backoff));
  }

  // 5. Build, Encrypt, and Transmit Packet
  uint8_t aes_key[32];
  mbedtls_sha256((const unsigned char *)SENDER_PASSCODE,
                 strlen(SENDER_PASSCODE), aes_key, 0);

  secure_lora_packet_t packet;
  esp_efuse_mac_get_default(packet.src_mac);
  memset(packet.dest_mac, 0xFF, 6); // Broadcast destination
  packet.seq_num = sender_seq_num++;

  secure_payload_t payload;
  payload.distance_cm = dist;
  payload.battery_percent = batt;
  payload.solar_voltage_x10 = solar_volt_x10;
  payload.flags = 0 |
                  ((g_sender_reboot_reason_flag & 0x07) << 1) |
                  ((rtc_full_debug_mode ? 1 : 0) << 4) |
                  ((rtc_log_debug_mode ? 1 : 0) << 5) |
                  (water_emergency ? WATER_EMERGENCY_FLAG : 0);
  payload.fw_version_major = SENDER_FW_VERSION_MAJOR;
  payload.fw_version_minor = SENDER_FW_VERSION_MINOR;
  payload.battery_voltage_mv = (uint16_t)(batt_voltage_v * 1000.0f);
  payload.next_wake_sec = (uint16_t)predicted_sleep_sec;
  payload.wake_reason = predicted_wake_reason;
  payload.crash_fault_pc = g_sender_crash_fault_pc;
  memcpy(payload.crash_task, g_sender_crash_task, sizeof(payload.crash_task));

  esp_fill_random(packet.iv, 12);

  mbedtls_gcm_context gcm_ctx;
  mbedtls_gcm_init(&gcm_ctx);
  mbedtls_gcm_setkey(&gcm_ctx, MBEDTLS_CIPHER_ID_AES, aes_key, 256);
  mbedtls_gcm_crypt_and_tag(
      &gcm_ctx, MBEDTLS_GCM_ENCRYPT, sizeof(secure_payload_t), packet.iv, 12,
      (const unsigned char *)&packet, 16, (const unsigned char *)&payload,
      packet.ciphertext, 16, packet.tag);
  mbedtls_gcm_free(&gcm_ctx);

  if (water_emergency) {
    ESP_LOGE(pcTaskGetName(NULL),
             "EMERGENCY: Water level critical (dist=%.2fcm) -- flagging "
             "packet for priority handling.",
             dist);
  }

  // Send the secure packet over LoRa
  lora_send_packet((uint8_t *)&packet, sizeof(packet));
  ESP_LOGI(pcTaskGetName(NULL),
           "Sent secure packet -> Seq: %lu, Distance: %.2f cm, Battery: %d%%, "
           "Solar: %.1fV, MAC: %02X:%02X:%02X:%02X:%02X:%02X",
           (unsigned long)packet.seq_num, payload.distance_cm,
           payload.battery_percent, (float)payload.solar_voltage_x10 / 10.0f,
           packet.src_mac[0], packet.src_mac[1], packet.src_mac[2],
           packet.src_mac[3], packet.src_mac[4], packet.src_mac[5]);

  // Check for packet loss
  int lost = lora_packet_lost();
  if (lost != 0) {
    ESP_LOGW(pcTaskGetName(NULL), "%d packets lost", lost);
  }

  // --- Wait for ACK ---
  ESP_LOGI(pcTaskGetName(NULL), "Listening for ACK...");
  lora_receive();
  bool ack_received = false;
  secure_ack_packet_t ack_packet;
  int rx_timeout = 400; // ms (Allows 120ms LoRa Time-on-Air + Receiver processing)
  while (rx_timeout > 0) {
    if (lora_received()) {
      int rx_len =
          lora_receive_packet((uint8_t *)&ack_packet, sizeof(ack_packet));
      if (rx_len == sizeof(secure_ack_packet_t)) {
        ack_received = true;
        break;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(10));
    rx_timeout -= 10;
  }

  bool self_test_ack_ok = false;
  bool resend_now_requested = false;
  if (ack_received) {
    secure_ack_payload_t ack_payload;
    mbedtls_gcm_context gcm_ctx_ack;
    mbedtls_gcm_init(&gcm_ctx_ack);
    mbedtls_gcm_setkey(&gcm_ctx_ack, MBEDTLS_CIPHER_ID_AES, aes_key, 256);
    int ret = mbedtls_gcm_crypt_and_tag(
        &gcm_ctx_ack, MBEDTLS_GCM_DECRYPT, sizeof(secure_ack_payload_t),
        ack_packet.iv, 12, (const unsigned char *)&ack_packet, 16,
        ack_packet.ciphertext, (unsigned char *)&ack_payload, 16,
        ack_packet.tag);
    mbedtls_gcm_free(&gcm_ctx_ack);
    if (ret == 0) {
      self_test_ack_ok = true;
      rtc_motor_state = ack_payload.motor_state;
      rtc_auto_control = ack_payload.auto_control_enabled;
      rtc_missed_acks = 0; // Reset missed ACK counter

      // Sync the sleep-tier water-level math to the receiver's real
      // configured tank height, instead of relying on a hardcoded guess.
      if (ack_payload.tank_height_cm > 0) {
        rtc_tank_height_cm = (float)ack_payload.tank_height_cm;
      }

      // Update historical variables upon successful transmission and ACK
      // receipt
      rtc_last_sent_distance = dist;
      rtc_last_sent_battery = batt;
      rtc_last_tx_timestamp = current_time;
      rtc_consecutive_changes = 0;

      // Record last RSSI
      rtc_last_ack_rssi = lora_packet_rssi();

      uint8_t new_full_debug = (ack_payload.flags & 0x02) ? 1 : 0;
      uint8_t new_log_debug  = (ack_payload.flags & 0x04) ? 1 : 0;

      if (new_full_debug != rtc_full_debug_mode || new_log_debug != rtc_log_debug_mode) {
        rtc_full_debug_mode = new_full_debug;
        rtc_log_debug_mode  = new_log_debug;
        save_sender_debug_modes_to_nvs(rtc_full_debug_mode, rtc_log_debug_mode);
      }

      if (rtc_full_debug_mode || rtc_log_debug_mode) {
        esp_log_level_set("*", ESP_LOG_INFO);
      } else {
#if PRODUCTION_MODE
        esp_log_level_set("*", ESP_LOG_NONE);
#endif
      }

      ESP_LOGI(pcTaskGetName(NULL),
               "Decrypted ACK -> Motor: %d, AutoControl: %d, RSSI: %d dBm, "
               "Flags: %02X (BLE: %d, FullDebug: %d, LogDebug: %d)",
               rtc_motor_state, rtc_auto_control, rtc_last_ack_rssi,
               ack_payload.flags,
               (ack_payload.flags & 0x01) ? 1 : 0,
               rtc_full_debug_mode,
               rtc_log_debug_mode);

      if (ack_payload.flags & 0x08) {
        ESP_LOGW(pcTaskGetName(NULL),
                 "Log dump requested -- sending retained log as a burst instead of sleeping.");
        send_log_dump_burst(aes_key, packet.src_mac, packet.dest_mac, sender_seq_num);
      }

      if (ack_payload.flags & ACK_FLAG_FW_UPDATE_INCOMING) {
        receive_lora_fw_update(aes_key, packet.src_mac, packet.dest_mac);
      }

      resend_now_requested = (ack_payload.flags & ACK_FLAG_RESEND_NOW) != 0;

      if (ack_payload.flags & 0x01) {
        save_ble_pending_to_nvs(1);
        ESP_LOGW(pcTaskGetName(NULL),
                 "BLE OTA mode requested! Saved to NVS and restarting into BLE mode...");
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_restart();
      }
    } else {
      rtc_missed_acks++;       // Count GCM failure as missed ACK
      rtc_last_ack_rssi = -95; // Reset to max power on error
      ESP_LOGE(pcTaskGetName(NULL), "ACK decryption failed (code %d)!", ret);
    }
  } else {
    rtc_missed_acks++;       // Increment missed ACK counter
    rtc_last_ack_rssi = -95; // Reset to max power on error
    ESP_LOGW(pcTaskGetName(NULL),
             "No ACK received within 400ms (Consecutive missed: %lu)",
             (unsigned long)rtc_missed_acks);
  }

  // The receiver is confirming a suspicious reading -- skip sleeping and
  // loop straight back to measure + send again instead. Capped so a bug
  // (or the flag somehow never clearing) can't keep the sender awake
  // indefinitely; after the cap, fall through to the normal sleep path and
  // let the receiver decide with whatever it already has.
  if (resend_now_requested && resend_attempts < 3) {
    resend_attempts++;
    ESP_LOGW(pcTaskGetName(NULL),
             "Receiver asked for an immediate resend to confirm a suspicious reading (%u/3) -- staying awake.",
             resend_attempts);
    vTaskDelay(pdMS_TO_TICKS(300));
    continue;
  }
  resend_attempts = 0;

  // 5b. Post-OTA self-test: this cycle's ACK (or lack of it) is the proof
  // that a freshly-pushed image actually works, not just that it booted.
  if (s_ota_pending_verify) {
    if (self_test_ack_ok) {
      rtc_ota_selftest_fails = 0;
      esp_err_t mv_err = esp_ota_mark_app_valid_cancel_rollback();
      if (mv_err == ESP_OK) {
        ESP_LOGW(pcTaskGetName(NULL), "Post-OTA self-test passed (ACK from receiver) -- firmware marked VALID.");
      } else {
        ESP_LOGE(pcTaskGetName(NULL), "mark_app_valid failed: %s", esp_err_to_name(mv_err));
      }
      s_ota_pending_verify = false;
    } else {
      rtc_ota_selftest_fails++;
      ESP_LOGE(pcTaskGetName(NULL),
               "Post-OTA self-test: no valid ACK (%u/%u) since update.",
               rtc_ota_selftest_fails, OTA_SELFTEST_MAX_FAILS);
      if (rtc_ota_selftest_fails >= OTA_SELFTEST_MAX_FAILS) {
        ESP_LOGE(pcTaskGetName(NULL),
                 "Post-OTA self-test FAILED -- rolling back to previous firmware and rebooting!");
        rtc_ota_selftest_fails = 0;
        power_peripherals_off();
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_ota_mark_app_invalid_rollback_and_reboot(); // does not return
      }
    }
  }

  // 6. Power OFF peripherals to conserve energy
  power_peripherals_off();

calculate_sleep:
  // 7. Calculate Dynamic Sleep Interval (real decision, using fresh
  // motor/auto-control state from this cycle's ACK if one arrived)
  uint32_t sleep_time_sec = calculate_sleep_duration(
      rtc_missed_acks, dist, rtc_motor_state, rtc_auto_control,
      batt, rtc_tank_height_cm, true, NULL);

  // Still unverified and still failing: retry soon instead of the normal
  // (possibly multi-hour) interval, so a bad image doesn't get to keep
  // running for long before the rollback above catches it.
  if (s_ota_pending_verify && sleep_time_sec > OTA_SELFTEST_RETRY_SLEEP_SEC) {
    sleep_time_sec = OTA_SELFTEST_RETRY_SLEEP_SEC;
  }

  ESP_LOGI(pcTaskGetName(NULL), "Entering deep sleep for %lu seconds...",
           (unsigned long)sleep_time_sec);
  deepsleep(sleep_time_sec);
  }
}

void app_main(void) {
  init_sender_nvs();
  load_sender_debug_modes_from_nvs(&rtc_full_debug_mode, &rtc_log_debug_mode);

  uint8_t ble_pending = 0;
  load_ble_pending_from_nvs(&ble_pending);

  if (rtc_full_debug_mode || rtc_log_debug_mode) {
    esp_log_level_set("*", ESP_LOG_INFO);
    ESP_LOGW("APP", "RESTORED DEBUG MODE FROM NVS (FullDebug: %d, LogDebug: %d)", rtc_full_debug_mode, rtc_log_debug_mode);
  } else {
#if PRODUCTION_MODE
    esp_log_level_set("*", ESP_LOG_NONE);
#else
    esp_log_level_set("*", ESP_LOG_INFO);
#endif
  }

  if (ble_pending == 1) {
    save_ble_pending_to_nvs(0);
    ESP_LOGW("APP", "BLE OTA mode pending flag detected from NVS! Launching BLE OTA...");
    start_ble_ota_mode();
  }

  // Determine reboot reason
  esp_reset_reason_t reason = esp_reset_reason();
  if (reason == ESP_RST_SW) {
    g_sender_reboot_reason_flag = 1;
  } else if (reason == ESP_RST_PANIC) {
    g_sender_reboot_reason_flag = 2;
  } else if (reason == ESP_RST_INT_WDT || reason == ESP_RST_TASK_WDT ||
             reason == ESP_RST_WDT) {
    g_sender_reboot_reason_flag = 3;
  } else if (reason == ESP_RST_BROWNOUT) {
    g_sender_reboot_reason_flag = 4;
  } else if (reason == ESP_RST_EXT) {
    g_sender_reboot_reason_flag = 5;
  } else if (reason != ESP_RST_POWERON && reason != ESP_RST_DEEPSLEEP) {
    g_sender_reboot_reason_flag = 6;
  }
  check_and_pack_crash_summary();

  // Is the running image an unverified (just-OTA'd) one? If so, task_tx()'s
  // very first ACK exchange this boot doubles as the self-test -- see
  // OTA_SELFTEST_MAX_FAILS below. CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
  // puts a freshly-booted OTA image in ESP_OTA_IMG_PENDING_VERIFY until
  // something explicitly marks it valid or invalid.
  {
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(running, &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
      s_ota_pending_verify = true;
      ESP_LOGW("APP", "Running a pending-verify OTA image -- self-test required or rollback.");
    } else {
      rtc_ota_selftest_fails = 0; // normal/already-valid boot: nothing pending, keep the counter clean
    }
  }

  // Start log retention as early as possible so boot-time logging gets
  // captured too (pullable later on demand over LoRa via send_log_dump_burst()).
  log_retention_init();
  s_prev_vprintf = esp_log_set_vprintf(sender_log_vprintf);

  print_system_memory_status();

  if (lora_init() == 0) {
    ESP_LOGE(pcTaskGetName(NULL), "Does not recognize the module");
    while (1) {
      vTaskDelay(1);
    }
  }

  ESP_LOGI(pcTaskGetName(NULL), "Frequency is 433MHz");
  lora_set_frequency(433e6); // 433MHz
  lora_enable_crc();

  int cr = 1;
  int bw = 7;
  int sf = 7;

  lora_set_coding_rate(cr);
  ESP_LOGI(pcTaskGetName(NULL), "coding_rate=%d", cr);

  lora_set_bandwidth(bw);
  ESP_LOGI(pcTaskGetName(NULL), "bandwidth=%d", bw);

  lora_set_spreading_factor(sf);
  ESP_LOGI(pcTaskGetName(NULL), "spreading_factor=%d", sf);

  ultrasonic_init();
  // Bumped from 4KB: the on-demand log dump burst (send_log_dump_burst ->
  // log_retention_stream -> sector_walk -> send_one_log_chunk) adds several
  // more call layers, each with its own packet/GCM-context locals, on top
  // of whatever this task already had in use for the telemetry send -- the
  // old 4KB stack overflowed and panicked here (crash report: task=TX).
  xTaskCreate(&task_tx, "TX", 1024 * 8, NULL, 5, NULL);
}
