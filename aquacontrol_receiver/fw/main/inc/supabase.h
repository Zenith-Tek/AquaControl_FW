#ifndef __SUPABASE_H__
#define __SUPABASE_H__

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include "main.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "cJSON.h"

#include "lwip/err.h"
#include "lwip/sys.h"

#include "esp_http_client.h"
#include "esp_mac.h" 


/* ==================================================================== */
/* ==================== CONFIGURATION ================================= */
/* ==================================================================== */

// --- Supabase Configuration ---
// These values are taken directly from your Supabase project settings.
#define SUPABASE_URL "https://nkymflkrwqwjyleburxo.supabase.co"
#define SUPABASE_ANON_KEY "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJpc3MiOiJzdXBhYmFzZSIsInJlZiI6Im5reW1mbGtyd3F3anlsZWJ1cnhvIiwicm9sZSI6ImFub24iLCJpYXQiOjE3NTI2NTcyNjcsImV4cCI6MjA2ODIzMzI2N30.6j_JRwjTcTm6hNZ2uuNhc_XBWqyhNdcr4fX798kqvN0"
#define SUPABASE_TABLE_NAME "sensor_data"
extern int motor_state;
extern int auto_control;
extern int auto_on;
extern int auto_off;
extern int tank_size_cm;
extern int auto_on_level;
extern int auto_off_level;
void send_data_to_supabase();
void ensure_device_control_row_exists(void);
void read_control_state_from_supabase();
void update_control_state_from_esp32(int new_state);
void update_auto_control_state_from_esp32(int new_state);
void sync_sender_bindings_from_supabase();
void sync_schedules_from_supabase(void);
void disable_schedule_in_supabase(int64_t schedule_id);
void sensor_data_task(void *pvParameters);
void device_control_task(void *pvParameters);
void get_mac_address(char *mac_str);
esp_err_t supabase_post_rpc(const char *function_name, const char *body);
void check_ota_updates_from_supabase();
extern TaskHandle_t heartbeat_task_handle;
void supabase_stop_websocket(void);
extern volatile bool g_ota_in_progress;
extern volatile bool g_sender_ble_enable_req;
extern volatile bool g_sender_full_debug_req;
extern volatile bool g_sender_log_debug_req;
extern volatile bool g_sender_log_dump_req;
extern volatile bool g_sender_ota_req;
void update_sender_ble_enable_in_supabase(bool enabled);
void update_sender_log_request_in_supabase(bool enabled);
void update_sender_ota_request_in_supabase(bool enabled);
const char *get_sender_ota_bin_url(void);
void update_sender_fw_version_in_supabase(const char *fw_version);
void update_sender_pairing_in_supabase(const char *sender_mac);
void update_sender_status_in_supabase(uint8_t battery_percent, float battery_voltage_v, float solar_voltage_v,
                                       uint16_t next_wake_sec, const char *wake_reason);
void report_sender_ota_status_to_supabase(const char *mac_str, uint8_t major, uint8_t minor);
void report_sender_ota_failure_to_supabase(const char *mac_str, uint8_t from_major, uint8_t from_minor,
                                            const char *reason, int attempts);
void trigger_heartbeat_now(void);
void send_heartbeat_to_supabase(void);
void supabase_heartbeat_task(void *pvParameters);
void update_receiver_log_request_in_supabase(bool enabled);
esp_err_t supabase_upload_log_report(const char *error_tag);

// On-demand sender log dump relay: receiver has no flash copy of the
// sender's retained log, so it buffers the incoming LoRa chunks locally
// (see zt_lora.c's handle_log_chunk_packet()) and uploads the complete dump
// here in one short-lived POST once the transfer finishes.
bool supabase_upload_log_relay_buffer(const uint8_t mac[6], const uint8_t *data, size_t total_bytes);

// LoRa sender firmware push: streams a .bin straight from Supabase Storage
// into LoRa chunks (see zt_lora.c's push_sender_fw_update()), never
// buffering the whole file. Reverse of the log relay upload above.
esp_http_client_handle_t supabase_open_fw_download(const char *url, uint32_t *out_total_bytes);
int supabase_read_fw_chunk(esp_http_client_handle_t client, uint8_t *buf, size_t max_len);
void supabase_close_fw_download(esp_http_client_handle_t client);

#endif