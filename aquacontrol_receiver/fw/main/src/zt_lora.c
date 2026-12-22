#include "zt_lora.h"
#include "utils.h"
#include "lora_protocol.h"
#include "supabase.h"
#include "ota.h"
#include "cJSON.h"
#include "mbedtls/sha256.h"
#include "mbedtls/gcm.h"
#include "esp_random.h"
#include <string.h>

static const char *wake_reason_to_str(uint8_t reason) {
    switch (reason) {
        case WAKE_REASON_LOW_BATTERY_EMERGENCY: return "low battery emergency (fixed 12h)";
        case WAKE_REASON_LINK_DOWN_EMERGENCY:    return "link down + tank critically high";
        case WAKE_REASON_LINK_DOWN:              return "link down, retrying";
        case WAKE_REASON_SENSOR_FAIL:            return "ultrasonic sensor read failed";
        case WAKE_REASON_FILLING_NEAR_FULL:      return "filling, water > 80%";
        case WAKE_REASON_FILLING_CAUTION:        return "filling, water 70-80%";
        case WAKE_REASON_FILLING_NORMAL:         return "filling, water <= 70%";
        case WAKE_REASON_SAFETY_CEILING:         return "idle, water >= 80% (safety ceiling)";
        case WAKE_REASON_IDLE_AUTO_ON:           return "idle, auto control on";
        case WAKE_REASON_IDLE_AUTO_OFF:          return "idle, auto control off";
        default:                                 return "unknown (sender firmware too old to report)";
    }
}

#define FW_PUSH_CHUNK_RETRIES 5
#define FW_PUSH_ACK_WAIT_MS 800
// Chunk 0 is the only one that makes the sender call esp_ota_begin(), which
// erases the whole target partition before it can write or ack anything --
// on-chip flash erase for a few hundred KB routinely takes well over 800ms,
// so the normal per-chunk wait is too short for just this one chunk and
// would abort the push before the sender ever gets a chance to reply.
#define FW_PUSH_FIRST_CHUNK_ACK_WAIT_MS 8000

// A near-zero empty-space reading is far more often a JSN-SR04T echo glitch
// than a genuinely full tank. Rather than acting on a single spike, ask the
// sender (via ACK_FLAG_RESEND_NOW) to immediately resend without sleeping,
// and only trust the reading once it's seen SUSPICIOUS_CONFIRM_READINGS
// times in a row -- any normal reading in between resets the streak and the
// spike is treated as noise.
#define SUSPICIOUS_DISTANCE_CM 2.0f
#define SUSPICIOUS_CONFIRM_READINGS 3
static uint8_t s_suspicious_distance_streak = 0;

// Safety net for the sender OTA push: a failed transfer or a boot-time
// rollback (sender comes back on the same old version) just dead-ends
// otherwise -- the one-shot trigger is already cleared, so nothing would
// ever try again without a human noticing the log and re-arming it by
// hand. Auto-retry a bounded number of times, then give up and report the
// failure so it's visible in Supabase instead of silently stuck.
#define FW_PUSH_MAX_ATTEMPTS 3

extern float ultrasonic_data;
int retry_count = 0;

// --- On-demand sender log dump relay state (see handle_log_chunk_packet) ---
static uint8_t *s_relay_buffer = NULL;
static size_t s_relay_buffer_size = 0;
static uint8_t s_relay_mac[6];
static uint16_t s_relay_total_chunks = 0;
static uint16_t s_relay_next_index = 0;

static void relay_buffer_reset(void) {
    if (s_relay_buffer) {
        free(s_relay_buffer);
        s_relay_buffer = NULL;
    }
    s_relay_buffer_size = 0;
    s_relay_total_chunks = 0;
    s_relay_next_index = 0;
}

// Takes ownership of a completed relay buffer and uploads it off-task, same
// reasoning as clear_sender_log_request_task/rearm_sender_ota_request_task
// below: the sender is waiting on an ACK for the last log chunk within a
// 400ms-per-attempt window, so the HTTPS round-trip (TLS handshake + the
// whole buffer write + waiting on Supabase's response) must not run inline
// on task_rx() or the sender will time out and retry while we're still busy.
typedef struct {
    uint8_t mac[6];
    uint8_t *data;
    size_t size;
} log_relay_upload_arg_t;

typedef struct {
    uint8_t battery_percent;
    float battery_voltage_v;
    float solar_voltage_v;
    uint16_t next_wake_sec;
    const char *wake_reason; // points at a static string literal, never freed
} sender_status_update_arg_t;

static void log_relay_upload_run(log_relay_upload_arg_t *arg) {
    bool ok = supabase_upload_log_relay_buffer(arg->mac, arg->data, arg->size);
    ESP_LOGI(pcTaskGetName(NULL), "Sender log dump relay complete (%lu bytes): %s",
             (unsigned long)arg->size, ok ? "uploaded" : "upload failed");
    free(arg->data);
    free(arg);
}

static void log_relay_upload_task(void *param) {
    if (g_net_crypto_mutex) xSemaphoreTake(g_net_crypto_mutex, portMAX_DELAY);
    log_relay_upload_run((log_relay_upload_arg_t *)param);
    if (g_net_crypto_mutex) xSemaphoreGive(g_net_crypto_mutex);
    vTaskDelete(NULL);
}

static void relay_buffer_dispatch_upload(void) {
    log_relay_upload_arg_t *arg = malloc(sizeof(*arg));
    if (arg) {
        memcpy(arg->mac, s_relay_mac, 6);
        arg->data = s_relay_buffer;
        arg->size = s_relay_buffer_size;
        if (xTaskCreatePinnedToCore(log_relay_upload_task, "log_relay_up", 8192, arg, 3, NULL, 0) != pdPASS) {
            ESP_LOGE(pcTaskGetName(NULL), "Failed to spawn log relay upload task, uploading inline (will delay ACK).");
            log_relay_upload_run(arg);
        }
    } else {
        ESP_LOGE(pcTaskGetName(NULL), "Failed to allocate log relay upload task arg, dropping dump.");
        free(s_relay_buffer);
    }
    // Ownership of the buffer (and its free()) has moved to the task (or was
    // dropped above) either way -- don't let relay_buffer_reset() touch it.
    s_relay_buffer = NULL;
    s_relay_buffer_size = 0;
    s_relay_total_chunks = 0;
    s_relay_next_index = 0;
}

// --- LoRa sender firmware push completion tracking (see push_sender_fw_update
// and its call site below). A completed chunk transfer only proves the
// sender finished writing the image -- it still has to reboot into the new
// partition and boot successfully. Set when the transfer finishes; checked
// against the sender's version on its very next telemetry packet (the first
// one since reboot) to tell a real success from a silent rollback.
static bool s_lora_fw_push_pending = false;
static uint8_t s_lora_fw_push_old_major = 0;
static uint8_t s_lora_fw_push_old_minor = 0;
// How many pushes of the CURRENT campaign have been attempted so far
// (transfer failure or rollback both count). Reset to 0 on a confirmed
// success or once FW_PUSH_MAX_ATTEMPTS is reached and we give up.
static int s_lora_fw_push_attempt = 0;

void initialise_lora()
{
    	if (lora_init() == 0) {
		ESP_LOGE(pcTaskGetName(NULL), "Does not recognize the module");
		ESP_LOGE(pcTaskGetName(NULL), "Retrying");
		while(1) {
			printf("...");
			if(retry_count > 200)
			{
				retry_count = 0;
				esp_restart();
			}
			
			if (lora_retry() == 1)
			{
				retry_count = 0;
				break;
			} 
			retry_count++;
			vTaskDelay(100);
		}
	}
	
	ESP_LOGE(pcTaskGetName(NULL), "Recognized the module");
	
#if CONFIG_433MHZ
	ESP_LOGI(pcTaskGetName(NULL), "Frequency is 433MHz");
	lora_set_frequency(433e6); // 433MHz
#elif CONFIG_866MHZ
	ESP_LOGI(pcTaskGetName(NULL), "Frequency is 866MHz");
	lora_set_frequency(866e6); // 866MHz
#elif CONFIG_915MHZ
	ESP_LOGI(pcTaskGetName(NULL), "Frequency is 915MHz");
	lora_set_frequency(915e6); // 915MHz
#elif CONFIG_OTHER
	ESP_LOGI(pcTaskGetName(NULL), "Frequency is %dMHz", CONFIG_OTHER_FREQUENCY);
	long frequency = CONFIG_OTHER_FREQUENCY * 1000000;
	lora_set_frequency(frequency);
#endif

	lora_enable_crc();

	int cr = 1;
	int bw = 7;
	int sf = 7;
#if CONFIG_ADVANCED
	cr = CONFIG_CODING_RATE;
	bw = CONFIG_BANDWIDTH;
	sf = CONFIG_SF_RATE;
#endif

	lora_set_coding_rate(cr);
	//lora_set_coding_rate(CONFIG_CODING_RATE);
	//cr = lora_get_coding_rate();
	ESP_LOGI(pcTaskGetName(NULL), "coding_rate=%d", cr);

	lora_set_bandwidth(bw);
	//lora_set_bandwidth(CONFIG_BANDWIDTH);
	//int bw = lora_get_bandwidth();
	ESP_LOGI(pcTaskGetName(NULL), "bandwidth=%d", bw);

	lora_set_spreading_factor(sf);
	//lora_set_spreading_factor(CONFIG_SF_RATE);
	//int sf = lora_get_spreading_factor();
	ESP_LOGI(pcTaskGetName(NULL), "spreading_factor=%d", sf);
}

// Decrypts one burst chunk of a sender's on-demand log dump, copies it into
// a local buffer (allocated on chunk 0, uploaded to Supabase Storage in one
// shot on the last chunk, off-task so the ACK below isn't held up by the
// HTTPS round-trip), and sends back a normal encrypted ACK so the sender's
// burst loop knows to advance to the next chunk -- the same retry/ack-wait
// mechanism it already uses for telemetry packets.
static void handle_log_chunk_packet(secure_log_chunk_packet_t *chunk_packet)
{
    sender_binding_t *entry = NULL;
    for (int i = 0; i < g_binding_table.count; i++) {
        if (memcmp(g_binding_table.entries[i].mac, chunk_packet->src_mac, 6) == 0) {
            entry = &g_binding_table.entries[i];
            break;
        }
    }
    if (entry == NULL) {
        ESP_LOGW(pcTaskGetName(NULL), "Rejected log chunk from unauthorized Sender MAC: %02X:%02X:%02X:%02X:%02X:%02X",
                 chunk_packet->src_mac[0], chunk_packet->src_mac[1], chunk_packet->src_mac[2],
                 chunk_packet->src_mac[3], chunk_packet->src_mac[4], chunk_packet->src_mac[5]);
        return;
    }

    uint8_t aes_key[32];
    mbedtls_sha256((const unsigned char *)entry->passcode, strlen(entry->passcode), aes_key, 0);

    secure_log_chunk_payload_t chunk;
    mbedtls_gcm_context gcm_ctx;
    mbedtls_gcm_init(&gcm_ctx);
    mbedtls_gcm_setkey(&gcm_ctx, MBEDTLS_CIPHER_ID_AES, aes_key, 256);
    int ret = mbedtls_gcm_auth_decrypt(&gcm_ctx, sizeof(secure_log_chunk_payload_t),
                                       chunk_packet->iv, 12,
                                       (const unsigned char *)chunk_packet, 16,
                                       chunk_packet->tag, 16,
                                       chunk_packet->ciphertext, (unsigned char *)&chunk);
    mbedtls_gcm_free(&gcm_ctx);

    if (ret != 0) {
        ESP_LOGE(pcTaskGetName(NULL), "Log chunk GCM decryption/authentication failed, ignoring.");
        return;
    }

    if (chunk.chunk_index == 0) {
        if (s_relay_buffer) {
            // A previous transfer never reached its last chunk (lost ACK,
            // sender gave up, etc.) -- drop the partial buffer instead of
            // leaking it or mixing it with the new transfer.
            ESP_LOGW(pcTaskGetName(NULL), "Discarding incomplete previous log relay buffer (%u/%u chunks).",
                     s_relay_next_index, s_relay_total_chunks);
            relay_buffer_reset();
        }

        if (chunk.chunk_count == 0) {
            ESP_LOGI(pcTaskGetName(NULL), "Sender reports nothing retained to dump.");
        } else {
            s_relay_buffer = malloc(chunk.total_bytes);
            if (!s_relay_buffer) {
                ESP_LOGE(pcTaskGetName(NULL), "Failed to allocate %lu bytes for sender log relay buffer.",
                         (unsigned long)chunk.total_bytes);
            } else {
                s_relay_buffer_size = chunk.total_bytes;
                s_relay_total_chunks = chunk.chunk_count;
                s_relay_next_index = 0;
                memcpy(s_relay_mac, chunk_packet->src_mac, 6);
            }
        }
    }

    if (s_relay_buffer && chunk.chunk_index == s_relay_next_index && chunk.chunk_index < s_relay_total_chunks) {
        size_t offset = (size_t)chunk.chunk_index * LOG_CHUNK_DATA_MAX;
        if (offset + chunk.len <= s_relay_buffer_size) {
            memcpy(s_relay_buffer + offset, chunk.data, chunk.len);
            s_relay_next_index++;
        } else {
            ESP_LOGE(pcTaskGetName(NULL), "Log relay chunk %u would overflow buffer, aborting transfer.", chunk.chunk_index);
            relay_buffer_reset();
        }

        if (s_relay_buffer && s_relay_next_index >= s_relay_total_chunks) {
            relay_buffer_dispatch_upload();
        }
    }

    // Send a normal encrypted ACK back -- the sender's burst loop treats
    // receipt of any valid ACK the same way it treats a telemetry ACK: the
    // signal to advance (here, to the next chunk) rather than retry.
    secure_ack_packet_t ack_pkt;
    memset(&ack_pkt, 0, sizeof(ack_pkt));
    memcpy(ack_pkt.src_mac, chunk_packet->dest_mac, 6);
    memcpy(ack_pkt.dest_mac, chunk_packet->src_mac, 6);
    ack_pkt.seq_num = chunk_packet->seq_num;

    extern int motor_state;
    extern int auto_control;
    secure_ack_payload_t ack_payload;
    memset(&ack_payload, 0, sizeof(ack_payload));
    ack_payload.motor_state = (uint8_t)motor_state;
    ack_payload.auto_control_enabled = (uint8_t)auto_control;
    ack_payload.tank_height_cm = (tank_size_cm > 0 && tank_size_cm <= 255) ? (uint8_t)tank_size_cm : 0;

    esp_fill_random(ack_pkt.iv, 12);
    mbedtls_gcm_context gcm_ctx_ack;
    mbedtls_gcm_init(&gcm_ctx_ack);
    mbedtls_gcm_setkey(&gcm_ctx_ack, MBEDTLS_CIPHER_ID_AES, aes_key, 256);
    mbedtls_gcm_crypt_and_tag(&gcm_ctx_ack, MBEDTLS_GCM_ENCRYPT,
                              sizeof(secure_ack_payload_t),
                              ack_pkt.iv, 12,
                              (const unsigned char *)&ack_pkt, 16,
                              (const unsigned char *)&ack_payload, ack_pkt.ciphertext,
                              16, ack_pkt.tag);
    mbedtls_gcm_free(&gcm_ctx_ack);

    lora_send_packet((uint8_t *)&ack_pkt, sizeof(ack_pkt));
    lora_receive(); // Put radio back into continuous RX mode
}

// Off-task PATCH of sender_ota_request back to true, for an auto-retry.
// Spawned rather than called inline so task_rx() isn't blocked on the
// HTTPS round-trip right when the next ack may need to go out (same race
// class clear_sender_log_request_task above exists for).
static void rearm_sender_ota_request_task(void *param) {
    (void)param;
    if (g_net_crypto_mutex) xSemaphoreTake(g_net_crypto_mutex, portMAX_DELAY);
    update_sender_ota_request_in_supabase(true);
    if (g_net_crypto_mutex) xSemaphoreGive(g_net_crypto_mutex);
    vTaskDelete(NULL);
}

typedef struct {
    char mac_str[18];
    uint8_t from_major;
    uint8_t from_minor;
    char reason[48];
    int attempts;
} sender_ota_giveup_t;

// Off-task report of a given-up sender OTA campaign (see giveup path in
// handle_sender_fw_push_failure below) -- same off-task reasoning as above.
static void report_sender_ota_giveup_task(void *param) {
    sender_ota_giveup_t *info = (sender_ota_giveup_t *)param;
    if (g_net_crypto_mutex) xSemaphoreTake(g_net_crypto_mutex, portMAX_DELAY);
    report_sender_ota_failure_to_supabase(info->mac_str, info->from_major, info->from_minor,
                                          info->reason, info->attempts);
    if (g_net_crypto_mutex) xSemaphoreGive(g_net_crypto_mutex);
    free(info);
    vTaskDelete(NULL);
}

// Called whenever a sender FW push attempt is known to have NOT landed --
// either the transfer itself failed, or the sender came back on its old
// version (silent rollback). Auto-retries up to FW_PUSH_MAX_ATTEMPTS by
// re-arming the same one-shot trigger the user would otherwise have to
// flip by hand; once that cap is hit, gives up and reports it to Supabase
// instead of leaving the campaign silently stuck.
static void handle_sender_fw_push_failure(const uint8_t *sender_mac, const char *reason) {
    char sender_mac_str[18];
    snprintf(sender_mac_str, sizeof(sender_mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
             sender_mac[0], sender_mac[1], sender_mac[2],
             sender_mac[3], sender_mac[4], sender_mac[5]);

    if (s_lora_fw_push_attempt < FW_PUSH_MAX_ATTEMPTS) {
        extern volatile bool g_sender_ota_req;
        g_sender_ota_req = true;
        ESP_LOGW(pcTaskGetName(NULL),
                 "Sender FW push failed (%s) -- auto-retrying (attempt %d/%d).",
                 reason, s_lora_fw_push_attempt + 1, FW_PUSH_MAX_ATTEMPTS);
        if (xTaskCreatePinnedToCore(rearm_sender_ota_request_task, "rearm_ota", 8192, NULL, 3, NULL, 0) != pdPASS) {
            update_sender_ota_request_in_supabase(true);
        }
    } else {
        ESP_LOGE(pcTaskGetName(NULL),
                 "Sender FW push failed (%s) after %d attempts -- giving up until manually re-armed.",
                 reason, s_lora_fw_push_attempt);
        sender_ota_giveup_t *info = calloc(1, sizeof(sender_ota_giveup_t));
        if (info) {
            strncpy(info->mac_str, sender_mac_str, sizeof(info->mac_str) - 1);
            info->from_major = s_lora_fw_push_old_major;
            info->from_minor = s_lora_fw_push_old_minor;
            strncpy(info->reason, reason, sizeof(info->reason) - 1);
            info->attempts = s_lora_fw_push_attempt;
            if (xTaskCreatePinnedToCore(report_sender_ota_giveup_task, "ota_giveup", 8192, info, 3, NULL, 0) != pdPASS) {
                report_sender_ota_failure_to_supabase(info->mac_str, info->from_major, info->from_minor,
                                                      info->reason, info->attempts);
                free(info);
            }
        }
        s_lora_fw_push_attempt = 0;
    }
}

// Pushes a firmware image down to the sender over LoRa -- reverse direction
// of handle_log_chunk_packet() above. Triggered by sender_ota_request in
// Supabase; the caller already told the sender to stay awake (ack flags bit
// ACK_FLAG_FW_UPDATE_INCOMING) and already cleared the one-shot trigger
// before calling this. Streams the .bin straight from Supabase Storage into
// LoRa chunks, never buffering the whole file. Each chunk is retried against
// the sender's secure_fw_chunk_ack_packet_t, which always reports the chunk
// index the sender's OTA writer actually expects next -- a lost ack
// self-heals on the next identical resend instead of needing an explicit
// resync message.
static bool push_sender_fw_update(sender_binding_t *entry, const uint8_t *aes_key,
                                   const uint8_t *sender_mac, const uint8_t *receiver_mac) {
    const char *url = get_sender_ota_bin_url();
    if (!ota_url_is_trusted(url)) {
        ESP_LOGE(pcTaskGetName(NULL), "Refusing to push sender FW update: untrusted/empty URL.");
        return false;
    }

    uint32_t total_bytes = 0;
    esp_http_client_handle_t client = supabase_open_fw_download(url, &total_bytes);
    if (!client) {
        ESP_LOGE(pcTaskGetName(NULL), "Failed to open sender FW download.");
        return false;
    }

    uint16_t chunk_count = total_bytes > 0
        ? (uint16_t)((total_bytes + FW_CHUNK_DATA_MAX - 1) / FW_CHUNK_DATA_MAX)
        : 0;
    if (chunk_count == 0) {
        ESP_LOGE(pcTaskGetName(NULL), "Sender FW download has no usable Content-Length -- aborting push.");
        supabase_close_fw_download(client);
        return false;
    }
    ESP_LOGW(pcTaskGetName(NULL), "Pushing sender FW update: %lu bytes, %u chunks.",
             (unsigned long)total_bytes, chunk_count);

    uint16_t chunk_index = 0;
    bool failed = false;
    bool done = false;

    while (!failed && !done) {
        uint8_t buf[FW_CHUNK_DATA_MAX];
        size_t filled = 0;
        while (filled < sizeof(buf)) {
            int r = supabase_read_fw_chunk(client, buf + filled, sizeof(buf) - filled);
            if (r < 0) { failed = true; break; }
            if (r == 0) break; // EOF
            filled += (size_t)r;
        }
        if (failed) break;

        secure_fw_chunk_payload_t payload;
        memset(&payload, 0, sizeof(payload));
        payload.chunk_index = chunk_index;
        payload.chunk_count = chunk_count;
        payload.total_bytes = total_bytes;
        payload.len = (uint8_t)filled;
        memcpy(payload.data, buf, filled);

        secure_fw_chunk_packet_t packet;
        memcpy(packet.src_mac, receiver_mac, 6);
        memcpy(packet.dest_mac, sender_mac, 6);
        packet.seq_num = chunk_index;

        bool chunk_acked = false;
        for (int attempt = 0; attempt < FW_PUSH_CHUNK_RETRIES && !chunk_acked && !failed; attempt++) {
            esp_fill_random(packet.iv, 12);
            mbedtls_gcm_context gcm_ctx;
            mbedtls_gcm_init(&gcm_ctx);
            mbedtls_gcm_setkey(&gcm_ctx, MBEDTLS_CIPHER_ID_AES, aes_key, 256);
            mbedtls_gcm_crypt_and_tag(
                &gcm_ctx, MBEDTLS_GCM_ENCRYPT, sizeof(secure_fw_chunk_payload_t),
                packet.iv, 12, (const unsigned char *)&packet, 16,
                (const unsigned char *)&payload, packet.ciphertext, 16, packet.tag);
            mbedtls_gcm_free(&gcm_ctx);

            lora_send_packet((uint8_t *)&packet, sizeof(packet));
            lora_receive();

            int rx_timeout = (chunk_index == 0) ? FW_PUSH_FIRST_CHUNK_ACK_WAIT_MS : FW_PUSH_ACK_WAIT_MS;
            while (rx_timeout > 0) {
                if (lora_received()) {
                    secure_fw_chunk_ack_packet_t ack_pkt;
                    int rx_len = lora_receive_packet((uint8_t *)&ack_pkt, sizeof(ack_pkt));
                    if (rx_len == sizeof(secure_fw_chunk_ack_packet_t)) {
                        secure_fw_chunk_ack_payload_t ack;
                        mbedtls_gcm_context gcm_ack;
                        mbedtls_gcm_init(&gcm_ack);
                        mbedtls_gcm_setkey(&gcm_ack, MBEDTLS_CIPHER_ID_AES, aes_key, 256);
                        int ret = mbedtls_gcm_auth_decrypt(
                            &gcm_ack, sizeof(secure_fw_chunk_ack_payload_t), ack_pkt.iv, 12,
                            (const unsigned char *)&ack_pkt, 16, ack_pkt.tag, 16,
                            ack_pkt.ciphertext, (unsigned char *)&ack);
                        mbedtls_gcm_free(&gcm_ack);
                        if (ret == 0 && ack.status == 1) {
                            ESP_LOGE(pcTaskGetName(NULL), "Sender reported a flash write error -- aborting push.");
                            failed = true;
                        } else if (ret == 0 && ack.next_expected_index == (uint16_t)(chunk_index + 1)) {
                            chunk_acked = true;
                        }
                        break;
                    }
                }
                vTaskDelay(pdMS_TO_TICKS(10));
                rx_timeout -= 10;
            }
            if (!chunk_acked && !failed) {
                ESP_LOGW(pcTaskGetName(NULL), "No ack for FW chunk %u (attempt %d/%d), retrying...",
                         chunk_index, attempt + 1, FW_PUSH_CHUNK_RETRIES);
            }
        }

        if (failed) break;
        if (!chunk_acked) {
            ESP_LOGE(pcTaskGetName(NULL), "Sender stopped acking FW chunk %u -- aborting push.", chunk_index);
            failed = true;
            break;
        }

        chunk_index++;
        if (filled < sizeof(buf) || chunk_index >= chunk_count) {
            done = true;
        }
    }

    supabase_close_fw_download(client);
    lora_receive(); // Put radio back into continuous RX mode

    if (done && !failed) {
        ESP_LOGW(pcTaskGetName(NULL), "Sender FW push complete (%u chunks) -- sender is rebooting into it.",
                 chunk_count);
    } else {
        ESP_LOGE(pcTaskGetName(NULL), "Sender FW push did not complete.");
    }
    return done && !failed;
}

void task_rx(void *pvParameters)
{
    ESP_LOGI(pcTaskGetName(NULL), "Start");

    int64_t last_loop_us = esp_timer_get_time();
    while (1) {
        int64_t now_us = esp_timer_get_time();
        int64_t gap_ms = (now_us - last_loop_us) / 1000;
        if (gap_ms > 100) {
            ESP_LOGW(pcTaskGetName(NULL), "task_rx loop stalled for %lld ms (core %d)", (long long)gap_ms, xPortGetCoreID());
        }
        last_loop_us = now_us;

        lora_receive(); // Set to receive mode

        if (lora_received()) {
            // Sized for the largest of the three wire packet types (currently
            // the log-chunk packet) -- lora_receive_packet() writes up to
            // this many bytes, so a buffer sized only for secure_lora_packet_t
            // would overflow on a larger incoming frame.
            uint8_t rx_raw[sizeof(secure_log_chunk_packet_t) > sizeof(secure_lora_packet_t)
                               ? sizeof(secure_log_chunk_packet_t)
                               : sizeof(secure_lora_packet_t)];
            int rxLen = lora_receive_packet(rx_raw, sizeof(rx_raw));

            if (rxLen == sizeof(secure_lora_packet_t) || rxLen == sizeof(secure_lora_packet_legacy_t)) {
                // Both wire formats share an identical 44-byte header
                // (src_mac/dest_mac/seq_num/iv/tag) -- only the ciphertext
                // length differs (legacy senders, FW v2.3 and earlier,
                // don't have wake_reason yet). Always work with the larger
                // (current) packet struct; for a legacy-sized packet only
                // its shorter ciphertext portion is copied in and decrypted,
                // leaving the rest unused.
                bool is_legacy_sender = (rxLen == sizeof(secure_lora_packet_legacy_t));
                secure_lora_packet_t packet;
                memcpy(&packet, rx_raw, 16 + 12 + 16); // header + iv + tag
                memcpy(packet.ciphertext, rx_raw + 44,
                       is_legacy_sender ? sizeof(secure_payload_legacy_t) : sizeof(secure_payload_t));
                // Find matching sender in the binding table
                sender_binding_t *entry = NULL;
                for (int i = 0; i < g_binding_table.count; i++) {
                    if (memcmp(g_binding_table.entries[i].mac, packet.src_mac, 6) == 0) {
                        entry = &g_binding_table.entries[i];
                        break;
                    }
                }

                if (entry != NULL) {
                    // Check replay protection: incoming sequence number must be greater than last received,
                    // unless seq_num == 0 (indicating the Sender was power-cycled/rebooted).
                    if (packet.seq_num <= entry->last_seq_num && entry->last_seq_num != 0 && packet.seq_num != 0) {
                        ESP_LOGW(pcTaskGetName(NULL), "Rejected replayed packet! MAC: %02X:%02X:%02X:%02X:%02X:%02X, Seq: %lu (last: %lu)",
                                 packet.src_mac[0], packet.src_mac[1], packet.src_mac[2],
                                 packet.src_mac[3], packet.src_mac[4], packet.src_mac[5],
                                 (unsigned long)packet.seq_num, (unsigned long)entry->last_seq_num);
                    } else {
                        // Derive the 256-bit AES key from the passcode using SHA-256
                        uint8_t aes_key[32];
                        mbedtls_sha256((const unsigned char *)entry->passcode, strlen(entry->passcode), aes_key, 0);

                        // Decrypt and authenticate the payload
                        secure_payload_t payload;
                        mbedtls_gcm_context gcm_ctx;
                        mbedtls_gcm_init(&gcm_ctx);
                        mbedtls_gcm_setkey(&gcm_ctx, MBEDTLS_CIPHER_ID_AES, aes_key, 256);

                        // Plaintext header is first 16 bytes: src_mac (6) + dest_mac (6) + seq_num (4)
                        int ret;
                        if (is_legacy_sender) {
                            secure_payload_legacy_t legacy_payload;
                            ret = mbedtls_gcm_auth_decrypt(&gcm_ctx, sizeof(secure_payload_legacy_t),
                                                           packet.iv, 12,
                                                           (const unsigned char *)&packet, 16,
                                                           packet.tag, 16,
                                                           packet.ciphertext, (unsigned char *)&legacy_payload);
                            if (ret == 0) {
                                // Promote to the current layout -- an old sender simply
                                // has no opinion on wake_reason yet.
                                payload.distance_cm = legacy_payload.distance_cm;
                                payload.battery_percent = legacy_payload.battery_percent;
                                payload.solar_voltage_x10 = legacy_payload.solar_voltage_x10;
                                payload.flags = legacy_payload.flags;
                                payload.fw_version_major = legacy_payload.fw_version_major;
                                payload.fw_version_minor = legacy_payload.fw_version_minor;
                                payload.battery_voltage_mv = legacy_payload.battery_voltage_mv;
                                payload.next_wake_sec = legacy_payload.next_wake_sec;
                                payload.wake_reason = WAKE_REASON_UNKNOWN;
                                payload.crash_fault_pc = legacy_payload.crash_fault_pc;
                                memcpy(payload.crash_task, legacy_payload.crash_task, sizeof(payload.crash_task));
                            }
                        } else {
                            ret = mbedtls_gcm_auth_decrypt(&gcm_ctx, sizeof(secure_payload_t),
                                                           packet.iv, 12,
                                                           (const unsigned char *)&packet, 16,
                                                           packet.tag, 16,
                                                           packet.ciphertext, (unsigned char *)&payload);
                        }
                        mbedtls_gcm_free(&gcm_ctx);

                        if (ret == 0) {
                            uint8_t sender_full_debug = (payload.flags & 0x10) ? 1 : 0;
                            uint8_t sender_log_debug  = (payload.flags & 0x20) ? 1 : 0;
                            bool sender_water_emergency = (payload.flags & 0x40) ? true : false;

                            if (sender_water_emergency) {
                                ESP_LOGE(pcTaskGetName(NULL),
                                         "Sender reports EMERGENCY water level while retrying for ACK (seq %lu)!",
                                         (unsigned long)packet.seq_num);
                            }

                            ESP_LOGI(pcTaskGetName(NULL), "Decrypted packet from authorized MAC %02X:%02X:%02X:%02X:%02X:%02X, Seq: %lu, Distance: %.2f cm, Battery: %u%% (%.2fV), Solar: %.1fV, SenderDebug: (Full:%d, Log:%d), SenderFW: v%u.%u, NextWake: %us (%s)",
                                     packet.src_mac[0], packet.src_mac[1], packet.src_mac[2],
                                     packet.src_mac[3], packet.src_mac[4], packet.src_mac[5],
                                     (unsigned long)packet.seq_num, payload.distance_cm, payload.battery_percent,
                                     (float)payload.battery_voltage_mv / 1000.0f,
                                     (float)payload.solar_voltage_x10 / 10.0f,
                                     sender_full_debug, sender_log_debug,
                                     payload.fw_version_major, payload.fw_version_minor,
                                     payload.next_wake_sec, wake_reason_to_str(payload.wake_reason));

                            char sender_ver_str[16];
                            snprintf(sender_ver_str, sizeof(sender_ver_str), "v%u.%u", payload.fw_version_major, payload.fw_version_minor);
                            // update_sender_fw_version_in_supabase() is a blocking HTTPS PATCH
                            // and this call sits BEFORE the ACK is even prepared -- unlike the
                            // other Supabase calls here, a slow run of this one delays the
                            // ACK itself, not just a follow-up burst. Same off-task reasoning
                            // as send_data_to_supabase_async() in utils.c.
                            void update_sender_fw_version_task(void *param);
                            char *sender_ver_copy = strdup(sender_ver_str);
                            if (sender_ver_copy == NULL ||
                                xTaskCreatePinnedToCore(update_sender_fw_version_task, "upd_snd_fw", 8192, sender_ver_copy, 3, NULL, 0) != pdPASS) {
                                free(sender_ver_copy);
                                update_sender_fw_version_in_supabase(sender_ver_str);
                            }

                            // Same off-task reasoning: denormalize the bound sender's MAC
                            // into device_control.pair_with_sender_id (dedups internally
                            // after the first report, same as fw_version above).
                            char decoded_sender_mac_str[18];
                            snprintf(decoded_sender_mac_str, sizeof(decoded_sender_mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
                                     packet.src_mac[0], packet.src_mac[1], packet.src_mac[2],
                                     packet.src_mac[3], packet.src_mac[4], packet.src_mac[5]);
                            void update_sender_pairing_task(void *param);
                            char *sender_mac_copy = strdup(decoded_sender_mac_str);
                            if (sender_mac_copy == NULL ||
                                xTaskCreatePinnedToCore(update_sender_pairing_task, "upd_snd_pair", 4096, sender_mac_copy, 3, NULL, 0) != pdPASS) {
                                free(sender_mac_copy);
                                update_sender_pairing_in_supabase(decoded_sender_mac_str);
                            }

                            // Same off-task reasoning: report the sender's battery/solar
                            // status and last-seen time into device_control so the
                            // dashboard can show them live, without blocking task_rx.
                            void update_sender_status_task(void *param);
                            sender_status_update_arg_t *status_arg = malloc(sizeof(*status_arg));
                            if (status_arg) {
                                status_arg->battery_percent = payload.battery_percent;
                                status_arg->battery_voltage_v = (float)payload.battery_voltage_mv / 1000.0f;
                                status_arg->solar_voltage_v = (float)payload.solar_voltage_x10 / 10.0f;
                                status_arg->next_wake_sec = payload.next_wake_sec;
                                status_arg->wake_reason = wake_reason_to_str(payload.wake_reason);
                            }
                            if (status_arg == NULL ||
                                xTaskCreatePinnedToCore(update_sender_status_task, "upd_snd_stat", 8192, status_arg, 3, NULL, 0) != pdPASS) {
                                if (status_arg) {
                                    update_sender_status_in_supabase(status_arg->battery_percent, status_arg->battery_voltage_v, status_arg->solar_voltage_v,
                                                                      status_arg->next_wake_sec, status_arg->wake_reason);
                                    free(status_arg);
                                }
                            }

                            if (s_lora_fw_push_pending) {
                                // This is the sender's first telemetry packet since the
                                // push finished transferring -- the transfer completing
                                // only proved the write succeeded, not that the new image
                                // actually boots. Comparing the version it reports now
                                // against what it was running before tells success from
                                // a silent rollback to the old partition.
                                s_lora_fw_push_pending = false;
                                char sender_mac_str[18];
                                snprintf(sender_mac_str, sizeof(sender_mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
                                         packet.src_mac[0], packet.src_mac[1], packet.src_mac[2],
                                         packet.src_mac[3], packet.src_mac[4], packet.src_mac[5]);
                                if (payload.fw_version_major != s_lora_fw_push_old_major ||
                                    payload.fw_version_minor != s_lora_fw_push_old_minor) {
                                    s_lora_fw_push_attempt = 0;
                                    report_sender_ota_status_to_supabase(sender_mac_str, payload.fw_version_major, payload.fw_version_minor);
                                    ESP_LOGW(pcTaskGetName(NULL),
                                             "LoRa OTA Completed! Sender confirmed booted into FW v%u.%u (was v%u.%u).",
                                             payload.fw_version_major, payload.fw_version_minor,
                                             s_lora_fw_push_old_major, s_lora_fw_push_old_minor);
                                } else {
                                    ESP_LOGE(pcTaskGetName(NULL),
                                             "LoRa OTA push finished transferring, but the sender came back on the SAME FW v%u.%u -- it likely failed to boot the new image and rolled back.",
                                             payload.fw_version_major, payload.fw_version_minor);
                                    handle_sender_fw_push_failure(packet.src_mac, "sender rolled back to previous firmware");
                                }
                            }

                            extern volatile bool g_sender_ble_enable_req;
                            if (g_sender_ble_enable_req) {
                                g_sender_ble_enable_req = false;
                                update_sender_ble_enable_in_supabase(false);
                                char sender_mac_str[18];
                                snprintf(sender_mac_str, sizeof(sender_mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
                                         packet.src_mac[0], packet.src_mac[1], packet.src_mac[2],
                                         packet.src_mac[3], packet.src_mac[4], packet.src_mac[5]);
                                report_sender_ota_status_to_supabase(sender_mac_str, payload.fw_version_major, payload.fw_version_minor);
                                ESP_LOGI(pcTaskGetName(NULL), "Sender OTA Completed! Updated Supabase DB with FW v%u.%u and cleared BLE request.", payload.fw_version_major, payload.fw_version_minor);
                            }

                            // Update sequence counter and save to NVS (rate-limited to protect
                            // flash wear). NVS writes that trigger a sector erase/compaction can
                            // disable both cores for well over a second on this chip -- measured
                            // task_rx stalls of ~2.3s lining up exactly with this save landing on
                            // the same packet as a log-dump request. Same off-task reasoning as
                            // send_data_to_supabase_async() in utils.c.
                            entry->last_seq_num = packet.seq_num;
                            static int64_t last_nvs_save_time = 0;
                            int64_t now_sec = esp_timer_get_time() / 1000000;
                            if (now_sec - last_nvs_save_time >= 60) {
                                void save_bindings_to_nvs_task(void *param);
                                if (xTaskCreatePinnedToCore(save_bindings_to_nvs_task, "save_bindings", 8192, NULL, 3, NULL, 0) != pdPASS) {
                                    save_bindings_to_nvs();
                                }
                                last_nvs_save_time = now_sec;
                            }

                            // Prepare and Send Encrypted ACK IMMEDIATELY so Sender receives it within 50ms window
                            secure_ack_packet_t ack_pkt;
                            memset(&ack_pkt, 0, sizeof(ack_pkt));
                            
                            memcpy(ack_pkt.src_mac, packet.dest_mac, 6);
                            memcpy(ack_pkt.dest_mac, packet.src_mac, 6);
                            ack_pkt.seq_num = packet.seq_num;

                            extern int motor_state;
                            extern int auto_control;
                            secure_ack_payload_t ack_payload;
                            ack_payload.motor_state = (uint8_t)motor_state;
                            ack_payload.auto_control_enabled = (uint8_t)auto_control;
                            
                            extern volatile bool g_sender_ble_enable_req;
                            extern volatile bool g_sender_full_debug_req;
                            extern volatile bool g_sender_log_debug_req;
                            extern volatile bool g_sender_log_dump_req;
                            extern volatile bool g_sender_ota_req;

                            uint8_t flags = 0;
                            if (g_sender_ble_enable_req)  flags |= 0x01;
                            if (g_sender_full_debug_req) flags |= 0x02;
                            if (g_sender_log_debug_req)  flags |= 0x04;
                            if (g_sender_log_dump_req)   flags |= 0x08;
                            if (g_sender_ota_req)        flags |= ACK_FLAG_FW_UPDATE_INCOMING;

                            // Decide whether this packet's distance reading needs
                            // confirming before we act on it (see comment at
                            // SUSPICIOUS_DISTANCE_CM above).
                            bool skip_water_decision = false;
                            bool distance_suspicious = (payload.distance_cm >= 0.0f &&
                                                         payload.distance_cm < SUSPICIOUS_DISTANCE_CM);
                            if (distance_suspicious) {
                                s_suspicious_distance_streak++;
                                if (s_suspicious_distance_streak < SUSPICIOUS_CONFIRM_READINGS) {
                                    flags |= ACK_FLAG_RESEND_NOW;
                                    skip_water_decision = true;
                                    ESP_LOGW(pcTaskGetName(NULL),
                                             "Suspicious near-zero distance (%.2f cm) -- asking sender to resend for confirmation (%u/%u).",
                                             payload.distance_cm, s_suspicious_distance_streak, SUSPICIOUS_CONFIRM_READINGS);
                                } else {
                                    ESP_LOGW(pcTaskGetName(NULL),
                                             "Confirmed %u consecutive suspicious readings -- treating as real.",
                                             SUSPICIOUS_CONFIRM_READINGS);
                                    s_suspicious_distance_streak = 0;
                                }
                            } else {
                                s_suspicious_distance_streak = 0;
                            }
                            ack_payload.flags = flags;

                            // Let the sender sync its sleep-tier water-level
                            // math to the real configured tank height instead
                            // of a hardcoded guess. 0 = "unknown, keep your
                            // default" if not yet configured or out of range.
                            ack_payload.tank_height_cm =
                                (tank_size_cm > 0 && tank_size_cm <= 255)
                                    ? (uint8_t)tank_size_cm
                                    : 0;

                            esp_fill_random(ack_pkt.iv, 12);

                            mbedtls_gcm_context gcm_ctx_ack;
                            mbedtls_gcm_init(&gcm_ctx_ack);
                            mbedtls_gcm_setkey(&gcm_ctx_ack, MBEDTLS_CIPHER_ID_AES, aes_key, 256);
                            
                            mbedtls_gcm_crypt_and_tag(&gcm_ctx_ack, MBEDTLS_GCM_ENCRYPT,
                                                      sizeof(secure_ack_payload_t),
                                                      ack_pkt.iv, 12,
                                                      (const unsigned char *)&ack_pkt, 16,
                                                      (const unsigned char *)&ack_payload, ack_pkt.ciphertext,
                                                      16, ack_pkt.tag);
                            mbedtls_gcm_free(&gcm_ctx_ack);

                            lora_send_packet((uint8_t *)&ack_pkt, sizeof(ack_pkt));
                            lora_receive(); // Put radio back into continuous RX mode
                            ESP_LOGI(pcTaskGetName(NULL), "Sent encrypted ACK -> Motor: %d, AutoControl: %d, BLE: %d, FullDebug: %d, LogDebug: %d, TankHeight: %ucm",
                                     ack_payload.motor_state, ack_payload.auto_control_enabled,
                                     (ack_payload.flags & 0x01) ? 1 : 0,
                                     (ack_payload.flags & 0x02) ? 1 : 0,
                                     (ack_payload.flags & 0x04) ? 1 : 0,
                                     ack_payload.tank_height_cm);

                            if (ack_payload.flags & 0x01) {
                                g_sender_ble_enable_req = false;
                                update_sender_ble_enable_in_supabase(false);
                            }

                            if (ack_payload.flags & 0x08) {
                                // One-shot trigger: the sender has now been told to start
                                // its log dump burst, so clear it here (same pattern as
                                // the BLE request above) rather than waiting for the
                                // dump itself to finish.
                                //
                                // Unlike the FW push, the sender starts hammering chunk 0
                                // the instant it decrypts this ACK -- it doesn't wait for
                                // the receiver to open anything first. update_sender_log_
                                // request_in_supabase() is a blocking HTTPS PATCH (can take
                                // ~1-2s), and while task_rx() is stuck in it, it isn't
                                // calling lora_receive()/lora_received() at all, so the
                                // sender's first retries land in a window where nobody's
                                // listening. Clearing the flag off-task keeps the radio
                                // loop responsive right when the burst starts.
                                g_sender_log_dump_req = false;
                                void clear_sender_log_request_task(void *param);
                                if (xTaskCreatePinnedToCore(clear_sender_log_request_task, "clr_log_req", 8192, NULL, 3, NULL, 0) != pdPASS) {
                                    update_sender_log_request_in_supabase(false);
                                }
                                ESP_LOGI(pcTaskGetName(NULL), "Sender log dump requested -- expecting a burst of log-chunk packets next.");
                            }

                            if (ack_payload.flags & ACK_FLAG_FW_UPDATE_INCOMING) {
                                // One-shot trigger, same pattern as above -- clear it before
                                // the (possibly multi-minute) push rather than after.
                                g_sender_ota_req = false;
                                update_sender_ota_request_in_supabase(false);
                                ESP_LOGW(pcTaskGetName(NULL), "Sender told to stay awake -- pushing LoRa firmware update now.");
                                s_lora_fw_push_old_major = payload.fw_version_major;
                                s_lora_fw_push_old_minor = payload.fw_version_minor;
                                s_lora_fw_push_attempt++;
                                bool fw_push_ok = push_sender_fw_update(entry, aes_key, packet.src_mac, packet.dest_mac);
                                if (fw_push_ok) {
                                    s_lora_fw_push_pending = true;
                                } else {
                                    s_lora_fw_push_pending = false;
                                    handle_sender_fw_push_failure(packet.src_mac, "transfer failed");
                                }
                            }

                            // Process parsed sensor measurements and upload telemetry to Supabase.
                            // Skipped while a suspicious reading is still waiting on the
                            // sender's confirmation resends -- acting on it now (relay
                            // decision, Supabase write) would just be acting on noise.
                            last_lora_recv_time_ms = esp_timer_get_time() / 1000;
                            tick = packet.seq_num;
                            ultrasonic_data = payload.distance_cm;

                            if (!skip_water_decision) {
                                process_lora_data(payload.distance_cm, payload.battery_percent, payload.solar_voltage_x10, sender_water_emergency);
                            }

                            // Check reboot reason from Sender
                            uint8_t sender_reboot_reason = (payload.flags >> 1) & 0x07;
                            if (sender_reboot_reason != 0) {
                                char sender_mac_str[18];
                                snprintf(sender_mac_str, sizeof(sender_mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
                                         packet.src_mac[0], packet.src_mac[1], packet.src_mac[2],
                                         packet.src_mac[3], packet.src_mac[4], packet.src_mac[5]);
                                const char *reason_str = "Unknown";
                                switch (sender_reboot_reason) {
                                    case 1: reason_str = "SoftwareReset"; break;
                                    case 2: reason_str = "Panic"; break;
                                    case 3: reason_str = "Watchdog"; break;
                                    case 4: reason_str = "Brownout"; break;
                                    case 5: reason_str = "ExternalReset"; break;
                                    case 6: reason_str = "Other"; break;
                                }
                                ESP_LOGW(pcTaskGetName(NULL), "Sender %s reported reboot/crash: %s (task=%.8s pc=0x%08lx)",
                                         sender_mac_str, reason_str, payload.crash_task,
                                         (unsigned long)payload.crash_fault_pc);

                                cJSON *root_crash = cJSON_CreateObject();
                                cJSON_AddStringToObject(root_crash, "p_device_id", sender_mac_str);
                                cJSON_AddStringToObject(root_crash, "p_firmware_version", "Sender-FW");
                                cJSON_AddStringToObject(root_crash, "p_reboot_reason", reason_str);
                                if (payload.crash_task[0]) {
                                    char crashed_task[9];
                                    memcpy(crashed_task, payload.crash_task, 8);
                                    crashed_task[8] = '\0';
                                    cJSON_AddStringToObject(root_crash, "p_crashed_task", crashed_task);
                                } else {
                                    cJSON_AddNullToObject(root_crash, "p_crashed_task");
                                }
                                if (payload.crash_fault_pc != 0) {
                                    char pc_str[16];
                                    snprintf(pc_str, sizeof(pc_str), "0x%08lx", (unsigned long)payload.crash_fault_pc);
                                    cJSON_AddStringToObject(root_crash, "p_fault_pc", pc_str);
                                } else {
                                    cJSON_AddNullToObject(root_crash, "p_fault_pc");
                                }
                                // Sender's compact crash packet has no room for a full
                                // backtrace (LoRa airtime budget) -- just the fault PC.
                                cJSON_AddNullToObject(root_crash, "p_backtrace");
                                cJSON_AddNullToObject(root_crash, "p_uptime_before_crash");
                                char *body_crash = cJSON_PrintUnformatted(root_crash);
                                
                                void upload_sender_crash_task(void *param);
                                if (xTaskCreatePinnedToCore(upload_sender_crash_task, "up_snd_crash", 16384, body_crash, 3, NULL, 0) != pdPASS) {
                                    free(body_crash);
                                }
                                cJSON_Delete(root_crash);
                            }
                        } else {
                            ESP_LOGE(pcTaskGetName(NULL), "GCM decryption/authentication failed! Packet tampered or wrong passcode.");
                        }
                    }
                } else {
                    ESP_LOGW(pcTaskGetName(NULL), "Rejected packet from unauthorized Sender MAC: %02X:%02X:%02X:%02X:%02X:%02X",
                             packet.src_mac[0], packet.src_mac[1], packet.src_mac[2],
                             packet.src_mac[3], packet.src_mac[4], packet.src_mac[5]);
                }
            } else if (rxLen == sizeof(secure_log_chunk_packet_t)) {
                secure_log_chunk_packet_t chunk_packet;
                memcpy(&chunk_packet, rx_raw, sizeof(chunk_packet));
                handle_log_chunk_packet(&chunk_packet);
            } else {
                ESP_LOGW(pcTaskGetName(NULL), "Invalid packet length received: %d (expected %d)", rxLen, (int)sizeof(secure_lora_packet_t));
            }
        }

        vTaskDelay(1); // Avoid watchdog timer issues
    }
}

void save_bindings_to_nvs_task(void *param) {
    (void)param;
    save_bindings_to_nvs();
    vTaskDelete(NULL);
}

void update_sender_fw_version_task(void *param) {
    char *fw_version = (char *)param;
    if (g_net_crypto_mutex) xSemaphoreTake(g_net_crypto_mutex, portMAX_DELAY);
    update_sender_fw_version_in_supabase(fw_version);
    if (g_net_crypto_mutex) xSemaphoreGive(g_net_crypto_mutex);
    free(fw_version);
    vTaskDelete(NULL);
}

void update_sender_status_task(void *param) {
    sender_status_update_arg_t *arg = (sender_status_update_arg_t *)param;
    if (g_net_crypto_mutex) xSemaphoreTake(g_net_crypto_mutex, portMAX_DELAY);
    update_sender_status_in_supabase(arg->battery_percent, arg->battery_voltage_v, arg->solar_voltage_v,
                                      arg->next_wake_sec, arg->wake_reason);
    if (g_net_crypto_mutex) xSemaphoreGive(g_net_crypto_mutex);
    free(arg);
    vTaskDelete(NULL);
}

void update_sender_pairing_task(void *param) {
    char *sender_mac = (char *)param;
    if (g_net_crypto_mutex) xSemaphoreTake(g_net_crypto_mutex, portMAX_DELAY);
    update_sender_pairing_in_supabase(sender_mac);
    if (g_net_crypto_mutex) xSemaphoreGive(g_net_crypto_mutex);
    free(sender_mac);
    vTaskDelete(NULL);
}

void upload_sender_crash_task(void *param) {
    char *body = (char *)param;
    if (body) {
        extern esp_err_t supabase_post_rpc(const char *function_name, const char *body);
        if (g_net_crypto_mutex) xSemaphoreTake(g_net_crypto_mutex, portMAX_DELAY);
        supabase_post_rpc("report_crash", body);
        if (g_net_crypto_mutex) xSemaphoreGive(g_net_crypto_mutex);
        free(body);
    }
    vTaskDelete(NULL);
}

// Off-task so task_rx() isn't blocked on this PATCH's HTTPS round-trip right
// when the sender starts its log-dump burst (see the call site above).
void clear_sender_log_request_task(void *param) {
    (void)param;
    if (g_net_crypto_mutex) xSemaphoreTake(g_net_crypto_mutex, portMAX_DELAY);
    update_sender_log_request_in_supabase(false);
    if (g_net_crypto_mutex) xSemaphoreGive(g_net_crypto_mutex);
    vTaskDelete(NULL);
}
