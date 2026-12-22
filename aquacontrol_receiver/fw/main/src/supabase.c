#include "supabase.h"
#include "esp_crt_bundle.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "ota.h"
#include "utils.h"
#include "wifi.h"
#include "log_retention.h"
#include "error_report.h"
#include <sys/time.h>
#include <time.h>
#define TAG_DB "Supabase"

int motor_state;
int auto_control;
volatile bool g_sender_ble_enable_req = false;
volatile bool g_sender_full_debug_req = false;
volatile bool g_sender_log_debug_req = false;
volatile bool g_sender_log_dump_req = false;
volatile bool g_sender_ota_req = false;
static char s_sender_ota_bin_url[256] = {0};
int auto_on;
int auto_off;
int tank_size_cm;
int auto_on_level;
int auto_off_level;
int prev_motor_state = 0;
// --- Function to send data to Supabase ---
void send_data_to_supabase() {
  // Get the device's MAC address to use as a unique ID
  char mac_str[18];
  get_mac_address(mac_str);

  // 1. Create a JSON object with your data
  cJSON *root = cJSON_CreateObject();

  extern int rx_battery_percent;
  extern float rx_solar_voltage;
  extern char rx_alert_message[128];

  // --- MODIFIED: Use the MAC address string as the device_id ---
  cJSON_AddStringToObject(root, "device_id", mac_str);
  cJSON_AddNumberToObject(root, "Water_Level", water_level_percent_int);
  cJSON_AddNumberToObject(root, "battery_percent", rx_battery_percent);
  cJSON_AddNumberToObject(root, "solar_voltage", rx_solar_voltage);
  cJSON_AddStringToObject(root, "alert_message", rx_alert_message);

  char *json_string = cJSON_PrintUnformatted(root);

  // 2. Configure the HTTP client
  char url[256];
  snprintf(url, sizeof(url), "%s/rest/v1/%s", SUPABASE_URL,
           SUPABASE_TABLE_NAME);

  char bearer[256];
  snprintf(bearer, sizeof(bearer), "Bearer %s", SUPABASE_ANON_KEY);

  esp_http_client_config_t config = {
      .url = url,
      .method = HTTP_METHOD_POST,
      .timeout_ms = 10000,
      .buffer_size = 4096,
      .buffer_size_tx = 4096,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t client = esp_http_client_init(&config);

  // 3. Set headers required by Supabase
  esp_http_client_set_header(client, "apikey", SUPABASE_ANON_KEY);
  esp_http_client_set_header(client, "Authorization", bearer);
  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_header(client, "Prefer", "return=minimal");

  // 4. Set the JSON payload for the POST request
  esp_http_client_set_post_field(client, json_string, strlen(json_string));

  // 5. Perform the request and check the result
  esp_err_t err = esp_http_client_perform(client);
  if (err == ESP_OK) {
    int status_code = esp_http_client_get_status_code(client);
    if (status_code == 201) {
      ESP_LOGI(TAG_DB, "[Sensor Task] Sensor data sent successfully");
    } else {
      ESP_LOGW(TAG_DB, "[Sensor Task] Data sent, but Supabase returned status: %d",
               status_code);
    }
  } else {
    ESP_LOGE(TAG_DB, "[Sensor Task] Failed to send sensor data: %s", esp_err_to_name(err));
  }

  // 6. Clean up resources
  esp_http_client_cleanup(client);
  cJSON_Delete(root);
  free(json_string);
}

// --- Make sure device_control's single row (id=1) exists before anything
// else tries to read or PATCH it. PATCH silently matches 0 rows and still
// returns 200 if the row was ever deleted, so without this, every future
// status update (battery/solar/wake_reason/etc.) would succeed-but-do-nothing
// forever. Delegates to the ensure_device_control_row() SQL function
// (SECURITY DEFINER, see DB/functions.sql) instead of looking up user_id
// ourselves: user_devices' RLS policies restrict reads to the authenticated
// owner, and the firmware only ever holds the anon key, so a direct GET from
// here would always come back empty and the row would be created with
// user_id left NULL. The RPC runs server-side with elevated rights for this
// one narrow insert-if-missing purpose, matching this receiver's own MAC
// against user_devices.mac_id to find the right user_id. ---
void ensure_device_control_row_exists(void) {
  char mac_str[18];
  get_mac_address(mac_str);

  cJSON *root = cJSON_CreateObject();
  cJSON_AddStringToObject(root, "p_device_mac", mac_str);
  char *json_string = cJSON_PrintUnformatted(root);

  esp_err_t err = supabase_post_rpc("ensure_device_control_row", json_string);
  if (err != ESP_OK) {
    ESP_LOGE(TAG_DB, "[Control Task] ensure_device_control_row RPC failed: %s", esp_err_to_name(err));
  }

  cJSON_Delete(root);
  free(json_string);
}

// --- Function to READ control data FROM Supabase ---
// --- Function to READ control data FROM Supabase ---
void read_control_state_from_supabase() {
  char url[256];
  snprintf(
      url, sizeof(url),
      "%s/rest/v1/device_control?select=*&id=eq.1",
      SUPABASE_URL);

  esp_http_client_config_t config = {
      .url = url,
      .method = HTTP_METHOD_GET,
      .timeout_ms = 10000,
      .buffer_size = 4096,
      .buffer_size_tx = 4096,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t client = esp_http_client_init(&config);

  // Set headers
  esp_http_client_set_header(client, "apikey", SUPABASE_ANON_KEY);
  char bearer[256];
  snprintf(bearer, sizeof(bearer), "Bearer %s", SUPABASE_ANON_KEY);
  esp_http_client_set_header(client, "Authorization", bearer);

  esp_err_t err = esp_http_client_open(client, 0);
  if (err != ESP_OK) {
    ESP_LOGE(TAG_DB, "[Control Task] Failed to open HTTP connection for control state: %s",
             esp_err_to_name(err));
    esp_http_client_cleanup(client);
    return;
  }

  esp_http_client_fetch_headers(client);
  int status_code = esp_http_client_get_status_code(client);

  if (status_code == 200) {
    // device_control has 15+ columns; select=* on it comes back well over
    // 512 bytes, which silently truncated the JSON here and made this fetch
    // fail to parse on every single boot (tank_size_cm and friends stayed at
    // their zero-initialized defaults until the Realtime full-sync arrived).
    char response_buffer[2048] = {0};
    int read_len = esp_http_client_read_response(client, response_buffer,
                                                 sizeof(response_buffer) - 1);
    if (read_len > 0) {
      cJSON *root = cJSON_Parse(response_buffer);
      if (cJSON_IsArray(root) && cJSON_GetArraySize(root) > 0) {
        cJSON *first_element = cJSON_GetArrayItem(root, 0);
        cJSON *motor_state_json =
            cJSON_GetObjectItem(first_element, "motor_state");
        cJSON *auto_control_json =
            cJSON_GetObjectItem(first_element, "auto_control_enabled");
        cJSON *auto_on_json =
            cJSON_GetObjectItem(first_element, "auto_on_enabled");
        cJSON *auto_off_json =
            cJSON_GetObjectItem(first_element, "auto_off_enabled");
        cJSON *tank_size_cm_json =
            cJSON_GetObjectItem(first_element, "tank_size_cm");
        cJSON *auto_on_level_json =
            cJSON_GetObjectItem(first_element, "auto_on_level");
        cJSON *auto_off_level_json =
            cJSON_GetObjectItem(first_element, "auto_off_level");
        cJSON *sender_ble_enable_json =
            cJSON_GetObjectItem(first_element, "sender_ble_enable");
        cJSON *sender_full_debug_json =
            cJSON_GetObjectItem(first_element, "sender_full_debug");
        cJSON *sender_log_debug_json =
            cJSON_GetObjectItem(first_element, "sender_log_debug");

        if (cJSON_IsBool(motor_state_json) && cJSON_IsBool(auto_control_json) &&
            cJSON_IsBool(auto_on_json) && cJSON_IsBool(auto_off_json)) {

          motor_state = cJSON_IsTrue(motor_state_json) ? 1 : 0;
          auto_control = cJSON_IsTrue(auto_control_json) ? 1 : 0;
          auto_on = cJSON_IsTrue(auto_on_json) ? 1 : 0;
          auto_off = cJSON_IsTrue(auto_off_json) ? 1 : 0;

          if (cJSON_IsNumber(tank_size_cm_json)) tank_size_cm = (int)tank_size_cm_json->valuedouble;
          if (cJSON_IsNumber(auto_on_level_json)) auto_on_level = (int)auto_on_level_json->valuedouble;
          if (cJSON_IsNumber(auto_off_level_json)) auto_off_level = (int)auto_off_level_json->valuedouble;
          
          if (cJSON_IsBool(sender_ble_enable_json)) {
            g_sender_ble_enable_req = cJSON_IsTrue(sender_ble_enable_json);
          }
          if (cJSON_IsBool(sender_full_debug_json)) {
            g_sender_full_debug_req = cJSON_IsTrue(sender_full_debug_json);
          }
          if (cJSON_IsBool(sender_log_debug_json)) {
            g_sender_log_debug_req = cJSON_IsTrue(sender_log_debug_json);
          }

          ESP_LOGI(TAG_DB, "[Control Task] Fetched control state from Supabase (BLE Enable: %d, Full Debug: %d, Log Debug: %d)",
                   g_sender_ble_enable_req, g_sender_full_debug_req, g_sender_log_debug_req);
        }

      } else {
        ESP_LOGE(TAG_DB, "[Control Task] Failed to parse JSON or JSON array is empty.");
      }
      cJSON_Delete(root);
    } else {
      ESP_LOGE(TAG_DB, "[Control Task] Failed to read response body, read_len = %d", read_len);
    }
  } else {
    ESP_LOGE(TAG_DB, "[Control Task] Failed to fetch control state, status = %d", status_code);
  }

  esp_http_client_close(client);
  esp_http_client_cleanup(client);

  if (prev_motor_state != motor_state) {
    if ((esp_timer_get_time() - last_local_relay_cmd_time_us) < RELAY_ECHO_IGNORE_WINDOW_US) {
      ESP_LOGW(TAG_DB, "[Control Task] Ignoring motor_state=%d from boot-time fetch -- looks like a stale echo of our own recent relay command.", motor_state);
    } else {
      prev_motor_state = motor_state;
      control_relay(prev_motor_state);
    }
  }
}

void update_control_state_from_esp32(int new_state) {
  if (!supabase_is_online()) {
    ESP_LOGI(TAG_DB, "[Control Task] Offline: skipping control state update to Supabase.");
    return;
  }

  // 1. Create JSON payload: {"led_state": <new_state>}
  cJSON *root = cJSON_CreateObject();
  cJSON_AddNumberToObject(root, "motor_state", new_state);
  char *json_string = cJSON_PrintUnformatted(root);

  // 2. Configure the HTTP client
  char url[256];
  // This URL targets the specific row where id=1
  snprintf(url, sizeof(url), "%s/rest/v1/device_control?id=eq.1", SUPABASE_URL);

  char bearer[256];
  snprintf(bearer, sizeof(bearer), "Bearer %s", SUPABASE_ANON_KEY);

  esp_http_client_config_t config = {
      .url = url,
      .method = HTTP_METHOD_PATCH, // PATCH is used for updating
      .timeout_ms = 10000,
      .buffer_size = 4096,
      .buffer_size_tx = 4096,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t client = esp_http_client_init(&config);

  // 3. Set headers
  esp_http_client_set_header(client, "apikey", SUPABASE_ANON_KEY);
  esp_http_client_set_header(client, "Authorization", bearer);
  esp_http_client_set_header(client, "Content-Type", "application/json");

  // 4. Set the JSON payload
  esp_http_client_set_post_field(client, json_string, strlen(json_string));

  // 5. Perform the request
  esp_err_t err = esp_http_client_perform(client);
  if (err == ESP_OK) {
    int status_code = esp_http_client_get_status_code(client);
    // A successful PATCH usually returns 204 No Content
    if (status_code == 200 || status_code == 204) {
      ESP_LOGI(TAG_DB, "[Control Task] Device state updated to %d in Supabase", new_state);
    } else {
      ESP_LOGE(TAG_DB, "[Control Task] Failed to update device state: status = %d", status_code);
    }
  } else {
    ESP_LOGE(TAG_DB, "[Control Task] Failed to update device state: %s", esp_err_to_name(err));
  }

  // 6. Clean up
  esp_http_client_cleanup(client);
  cJSON_Delete(root);
  free(json_string);
}

// Mirrors update_control_state_from_esp32() above, but for the physical Auto
// Mode toggle switch on AUTO_SWITCH_GPIO -- pushes the switch's new position
// to Supabase immediately so the next periodic read_control_state_from_
// supabase() poll doesn't stomp it back to the DB's stale value.
void update_auto_control_state_from_esp32(int new_state) {
  if (!supabase_is_online()) {
    ESP_LOGI(TAG_DB, "[Control Task] Offline: skipping auto control state update to Supabase.");
    return;
  }

  cJSON *root = cJSON_CreateObject();
  cJSON_AddBoolToObject(root, "auto_control_enabled", new_state ? true : false);
  char *json_string = cJSON_PrintUnformatted(root);

  char url[256];
  snprintf(url, sizeof(url), "%s/rest/v1/device_control?id=eq.1", SUPABASE_URL);

  char bearer[256];
  snprintf(bearer, sizeof(bearer), "Bearer %s", SUPABASE_ANON_KEY);

  esp_http_client_config_t config = {
      .url = url,
      .method = HTTP_METHOD_PATCH,
      .timeout_ms = 10000,
      .buffer_size = 4096,
      .buffer_size_tx = 4096,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t client = esp_http_client_init(&config);

  esp_http_client_set_header(client, "apikey", SUPABASE_ANON_KEY);
  esp_http_client_set_header(client, "Authorization", bearer);
  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_post_field(client, json_string, strlen(json_string));

  esp_err_t err = esp_http_client_perform(client);
  if (err == ESP_OK) {
    int status_code = esp_http_client_get_status_code(client);
    if (status_code == 200 || status_code == 204) {
      ESP_LOGI(TAG_DB, "[Control Task] Auto Mode state updated to %d in Supabase", new_state);
    } else {
      ESP_LOGE(TAG_DB, "[Control Task] Failed to update Auto Mode state: status = %d", status_code);
    }
  } else {
    ESP_LOGE(TAG_DB, "[Control Task] Failed to update Auto Mode state: %s", esp_err_to_name(err));
  }

  esp_http_client_cleanup(client);
  cJSON_Delete(root);
  free(json_string);
}

/**
 * @brief Task to handle device control state.
 * Reads state every 1 second.
 */
static int parse_mac(const char *mac_str, uint8_t *mac_bytes) {
  unsigned int mac[6];
  int parsed = sscanf(mac_str, "%02X:%02X:%02X:%02X:%02X:%02X", &mac[0],
                      &mac[1], &mac[2], &mac[3], &mac[4], &mac[5]);
  if (parsed == 6) {
    for (int i = 0; i < 6; i++) {
      mac_bytes[i] = (uint8_t)mac[i];
    }
    return 0;
  }
  parsed = sscanf(mac_str, "%02x:%02x:%02x:%02x:%02x:%02x", &mac[0], &mac[1],
                  &mac[2], &mac[3], &mac[4], &mac[5]);
  if (parsed == 6) {
    for (int i = 0; i < 6; i++) {
      mac_bytes[i] = (uint8_t)mac[i];
    }
    return 0;
  }
  return -1;
}

void sync_sender_bindings_from_supabase() {
  uint8_t mac[6] = {0};
  esp_efuse_mac_get_default(mac);
  char mac_str[18];
  snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0],
           mac[1], mac[2], mac[3], mac[4], mac[5]);

  char url[320];
  snprintf(url, sizeof(url),
           "%s/rest/v1/"
           "sender_bindings?select=sender_mac,passcode&receiver_mac=eq.%s",
           SUPABASE_URL, mac_str);

  esp_http_client_config_t config = {
      .url = url,
      .method = HTTP_METHOD_GET,
      .timeout_ms = 10000,
      .buffer_size = 4096,
      .buffer_size_tx = 4096,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t client = esp_http_client_init(&config);

  // Set headers
  esp_http_client_set_header(client, "apikey", SUPABASE_ANON_KEY);
  char bearer[256];
  snprintf(bearer, sizeof(bearer), "Bearer %s", SUPABASE_ANON_KEY);
  esp_http_client_set_header(client, "Authorization", bearer);

  esp_err_t err = esp_http_client_open(client, 0);
  if (err != ESP_OK) {
    ESP_LOGE(TAG_DB, "[Control Task] Failed to open HTTP connection for bindings: %s",
             esp_err_to_name(err));
    esp_http_client_cleanup(client);
    return;
  }

  esp_http_client_fetch_headers(client);
  int status_code = esp_http_client_get_status_code(client);

  if (status_code == 200) {
    char response_buffer[1024] = {0};
    int read_len = esp_http_client_read_response(client, response_buffer,
                                                 sizeof(response_buffer) - 1);
    if (read_len > 0) {
      cJSON *root = cJSON_Parse(response_buffer);
      if (cJSON_IsArray(root)) {
        int size = cJSON_GetArraySize(root);
        if (size > MAX_BINDINGS)
          size = MAX_BINDINGS;

        binding_table_t new_table;
        new_table.count = 0;

        for (int i = 0; i < size; i++) {
          cJSON *item = cJSON_GetArrayItem(root, i);
          cJSON *sender_mac_json = cJSON_GetObjectItem(item, "sender_mac");
          cJSON *passcode_json = cJSON_GetObjectItem(item, "passcode");
          if (cJSON_IsString(sender_mac_json) &&
              cJSON_IsString(passcode_json)) {
            uint8_t sender_mac_bytes[6];
            if (parse_mac(sender_mac_json->valuestring, sender_mac_bytes) ==
                0) {
              memcpy(new_table.entries[new_table.count].mac, sender_mac_bytes,
                     6);
              strncpy(new_table.entries[new_table.count].passcode,
                      passcode_json->valuestring,
                      sizeof(new_table.entries[new_table.count].passcode) - 1);
              new_table.entries[new_table.count].passcode
                  [sizeof(new_table.entries[new_table.count].passcode) - 1] =
                  '\0';

              // Look up existing last_seq_num to preserve it
              uint32_t existing_seq = 0;
              for (int j = 0; j < g_binding_table.count; j++) {
                if (memcmp(g_binding_table.entries[j].mac, sender_mac_bytes,
                           6) == 0) {
                  existing_seq = g_binding_table.entries[j].last_seq_num;
                  break;
                }
              }
              new_table.entries[new_table.count].last_seq_num = existing_seq;
              new_table.count++;
            }
          }
        }

        bool changed = false;
        if (new_table.count != g_binding_table.count) {
          changed = true;
        } else {
          for (int i = 0; i < new_table.count; i++) {
            if (memcmp(g_binding_table.entries[i].mac, new_table.entries[i].mac,
                       6) != 0 ||
                strcmp(g_binding_table.entries[i].passcode,
                       new_table.entries[i].passcode) != 0) {
              changed = true;
              break;
            }
          }
        }

        if (changed) {
          ESP_LOGI(TAG_DB, "[Control Task] Bindings updated. Saving %d entries to NVS.",
                   (int)new_table.count);
          g_binding_table = new_table;
          save_bindings_to_nvs();
        } else {
          ESP_LOGI(TAG_DB, "[Control Task] Local bindings cache is up to date.");
        }
      }
      if (root) {
        cJSON_Delete(root);
      }
    }
  } else {
    ESP_LOGE(TAG_DB, "[Control Task] Failed to fetch bindings, status = %d", status_code);
  }

  esp_http_client_cleanup(client);
}

volatile bool g_ota_in_progress = false;

static esp_websocket_client_handle_t ws_client = NULL;
static bool ws_connected = false;
// Set the first time esp_websocket_client_is_connected() is seen false after
// having been true; cleared once it reports true again. Backstops a real
// failure mode seen in the field: after "Connection terminated while waiting
// for clean TCP close" the client can go quiet forever -- no further
// WEBSOCKET_EVENT_DISCONNECTED/ERROR, no auto-reconnect -- leaving Realtime
// updates (motor state, OTA triggers, etc.) dead until the device reboots.
static int64_t ws_down_since_ms = 0;

void supabase_stop_websocket(void) {
  if (ws_client) {
    ESP_LOGW(TAG_DB, "[Control Task] Stopping and destroying WebSocket client to free heap for OTA...");
    esp_websocket_client_stop(ws_client);
    esp_websocket_client_destroy(ws_client);
    ws_client = NULL;
    ws_connected = false;
  }
}

static void parse_realtime_payload(cJSON *payload) {
  if (!payload)
    return;
  cJSON *data = cJSON_GetObjectItem(payload, "data");
  if (!data)
    return;
  cJSON *record = cJSON_GetObjectItem(data, "record");
  if (!record)
    return;

  cJSON *motor_state_json = cJSON_GetObjectItem(record, "motor_state");
  if (motor_state_json && cJSON_IsBool(motor_state_json)) {
    motor_state = cJSON_IsTrue(motor_state_json) ? 1 : 0;
    ESP_LOGW(TAG_DB, "[Realtime Task] REALTIME: Motor State -> %d", motor_state);
    if (prev_motor_state != motor_state) {
      if ((esp_timer_get_time() - last_local_relay_cmd_time_us) < RELAY_ECHO_IGNORE_WINDOW_US) {
        // The PATCH + Realtime round trip for our own relay_on()/relay_off()
        // writes has been observed taking 10s+, so a motor_state delivered
        // shortly after our own last command is almost always a delayed echo
        // of a write process_lora_data()'s fresher decision has already
        // superseded -- applying it anyway flips the relay back and forth
        // for no reason. A genuine external (app/dashboard) toggle landing
        // in this same narrow window is the rare case we accept missing;
        // auto-control re-asserts the correct state on the very next packet.
        ESP_LOGW(TAG_DB, "[Realtime Task] Ignoring motor_state=%d -- looks like a stale echo of our own recent relay command.", motor_state);
      } else {
        prev_motor_state = motor_state;
        control_relay(prev_motor_state);
      }
    }
  }

  cJSON *auto_control_json =
      cJSON_GetObjectItem(record, "auto_control_enabled");
  if (auto_control_json && cJSON_IsBool(auto_control_json)) {
    auto_control = cJSON_IsTrue(auto_control_json) ? 1 : 0;
    ESP_LOGW(TAG_DB, "[Realtime Task] REALTIME: Auto Control Enabled -> %d", auto_control);
  }

  cJSON *auto_on_json = cJSON_GetObjectItem(record, "auto_on_enabled");
  if (auto_on_json && cJSON_IsBool(auto_on_json)) {
    auto_on = cJSON_IsTrue(auto_on_json) ? 1 : 0;
    ESP_LOGW(TAG_DB, "[Realtime Task] REALTIME: Auto ON Enabled -> %d", auto_on);
  }

  cJSON *auto_off_json = cJSON_GetObjectItem(record, "auto_off_enabled");
  if (auto_off_json && cJSON_IsBool(auto_off_json)) {
    auto_off = cJSON_IsTrue(auto_off_json) ? 1 : 0;
    ESP_LOGW(TAG_DB, "[Realtime Task] REALTIME: Auto OFF Enabled -> %d", auto_off);
  }

  cJSON *tank_size_cm_json = cJSON_GetObjectItem(record, "tank_size_cm");
  if (tank_size_cm_json && cJSON_IsNumber(tank_size_cm_json)) {
    tank_size_cm = (int)tank_size_cm_json->valuedouble;
    ESP_LOGW(TAG_DB, "[Realtime Task] REALTIME: Tank Size -> %d cm", tank_size_cm);
  }

  cJSON *auto_on_level_json = cJSON_GetObjectItem(record, "auto_on_level");
  if (auto_on_level_json && cJSON_IsNumber(auto_on_level_json)) {
    auto_on_level = (int)auto_on_level_json->valuedouble;
    ESP_LOGW(TAG_DB, "[Realtime Task] REALTIME: Auto ON Level -> %d", auto_on_level);
  }

  cJSON *auto_off_level_json = cJSON_GetObjectItem(record, "auto_off_level");
  if (auto_off_level_json && cJSON_IsNumber(auto_off_level_json)) {
    auto_off_level = (int)auto_off_level_json->valuedouble;
    ESP_LOGW(TAG_DB, "[Realtime Task] REALTIME: Auto OFF Level -> %d", auto_off_level);
  }

  cJSON *sender_ble_enable_json = cJSON_GetObjectItem(record, "sender_ble_enable");
  if (sender_ble_enable_json && cJSON_IsBool(sender_ble_enable_json)) {
    g_sender_ble_enable_req = cJSON_IsTrue(sender_ble_enable_json);
    ESP_LOGW(TAG_DB, "[Realtime Task] REALTIME: Sender BLE Enable -> %d", g_sender_ble_enable_req);
  }

  cJSON *sender_full_debug_json = cJSON_GetObjectItem(record, "sender_full_debug");
  if (sender_full_debug_json && cJSON_IsBool(sender_full_debug_json)) {
    g_sender_full_debug_req = cJSON_IsTrue(sender_full_debug_json);
    ESP_LOGW(TAG_DB, "[Realtime Task] REALTIME: Sender Full Debug -> %d", g_sender_full_debug_req);
  }

  cJSON *sender_log_debug_json = cJSON_GetObjectItem(record, "sender_log_debug");
  if (sender_log_debug_json && cJSON_IsBool(sender_log_debug_json)) {
    g_sender_log_debug_req = cJSON_IsTrue(sender_log_debug_json);
    ESP_LOGW(TAG_DB, "[Realtime Task] REALTIME: Sender Log Debug -> %d", g_sender_log_debug_req);
  }

  cJSON *sender_log_request_json = cJSON_GetObjectItem(record, "sender_log_request");
  if (sender_log_request_json && cJSON_IsBool(sender_log_request_json)) {
    g_sender_log_dump_req = cJSON_IsTrue(sender_log_request_json);
    ESP_LOGW(TAG_DB, "[Realtime Task] REALTIME: Sender Log Request -> %d", g_sender_log_dump_req);
  }

  // LoRa sender firmware push target: cache the URL first so it's always
  // current by the time the request flag below is seen true.
  cJSON *sender_ota_bin_url_json = cJSON_GetObjectItem(record, "sender_ota_bin_url");
  if (sender_ota_bin_url_json && cJSON_IsString(sender_ota_bin_url_json)) {
    strncpy(s_sender_ota_bin_url, sender_ota_bin_url_json->valuestring, sizeof(s_sender_ota_bin_url) - 1);
    s_sender_ota_bin_url[sizeof(s_sender_ota_bin_url) - 1] = '\0';
  }

  cJSON *sender_ota_request_json = cJSON_GetObjectItem(record, "sender_ota_request");
  if (sender_ota_request_json && cJSON_IsBool(sender_ota_request_json)) {
    g_sender_ota_req = cJSON_IsTrue(sender_ota_request_json);
    ESP_LOGW(TAG_DB, "[Realtime Task] REALTIME: Sender LoRa OTA Request -> %d", g_sender_ota_req);
  }

  // Remote "download receiver logs" button: upload the retained log ring
  // buffer to Supabase Storage right now, then flip the trigger back off
  // (one-shot, same pattern as sender_ble_enable above).
  cJSON *receiver_log_request_json = cJSON_GetObjectItem(record, "receiver_log_request");
  if (receiver_log_request_json && cJSON_IsBool(receiver_log_request_json) &&
      cJSON_IsTrue(receiver_log_request_json)) {
    ESP_LOGW(TAG_DB, "[Realtime Task] REALTIME: Receiver log request received");
    error_report_trigger_now("MANUAL_REQUEST");
    update_receiver_log_request_in_supabase(false);
  }
}

static void websocket_event_handler(void *handler_args, esp_event_base_t base,
                                    int32_t event_id, void *event_data) {
  esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;
  switch (event_id) {
  case WEBSOCKET_EVENT_CONNECTED: {
    ESP_LOGI(TAG_DB, "[Realtime Task] WebSocket Connected. Joining Topics...");
    ws_connected = true;
    // Join the Phoenix channel for realtime database changes
    char join_msg[512];
    // Also subscribed here: system_control (receiver's own OTA trigger row),
    // on the same channel/topic, so it arrives instantly like device_control
    // changes instead of waiting on the old 5-minute poll -- see the
    // "system_control" table check in WEBSOCKET_EVENT_DATA below.
    snprintf(join_msg, sizeof(join_msg),
             "{\"topic\":\"realtime:public:device_control\","
             "\"event\":\"phx_join\","
             "\"payload\":{\"config\":{\"postgres_changes\":[{\"event\":\"*\","
             "\"schema\":\"public\",\"table\":\"device_control\"},{\"event\":\"*\","
             "\"schema\":\"public\",\"table\":\"system_control\"}]}},"
             "\"ref\":\"1\"}");
    esp_websocket_client_send_text(data->client, join_msg, strlen(join_msg),
                                   portMAX_DELAY);
    break;
  }
  case WEBSOCKET_EVENT_DISCONNECTED:
    ESP_LOGE(TAG_DB, "[Realtime Task] WebSocket Disconnected");
    ws_connected = false;
    break;
  case WEBSOCKET_EVENT_DATA:
    if (data->op_code == 0x01 && data->data_ptr != NULL) { // Text frame
      // Skip fragmented messages - only process when we have the complete
      // payload
      if (data->payload_offset != 0 || data->data_len != data->payload_len) {
        ESP_LOGW(TAG_DB,
                 "[Realtime Task] WS fragmented msg: offset=%d, data_len=%d, payload_len=%d "
                 "(skipped)",
                 data->payload_offset, data->data_len, data->payload_len);
        break;
      }
      cJSON *root = cJSON_ParseWithLength(data->data_ptr, data->data_len);
      if (root) {
        cJSON *topic = cJSON_GetObjectItem(root, "topic");
        cJSON *event = cJSON_GetObjectItem(root, "event");
        cJSON *payload = cJSON_GetObjectItem(root, "payload");

        if (cJSON_IsString(topic) &&
            strcmp(topic->valuestring, "realtime:public:device_control") == 0) {
          if (cJSON_IsString(event) &&
              strcmp(event->valuestring, "postgres_changes") == 0) {
            // Both device_control and system_control changes arrive on this
            // one channel/topic (joined together above) -- the table name
            // inside payload.data is what tells them apart.
            cJSON *pg_data = cJSON_GetObjectItem(payload, "data");
            cJSON *table = pg_data ? cJSON_GetObjectItem(pg_data, "table") : NULL;
            if (cJSON_IsString(table) &&
                strcmp(table->valuestring, "system_control") == 0) {
              ESP_LOGW(TAG_DB, "[Realtime Task] REALTIME: system_control change -- checking for OTA trigger");
              ota_handle_system_control_record(cJSON_GetObjectItem(pg_data, "record"));
            } else {
              parse_realtime_payload(payload);
            }
          }
        }
        cJSON_Delete(root);
      }
    }
    break;
  case WEBSOCKET_EVENT_ERROR:
    ESP_LOGE(TAG_DB, "[Realtime Task] WebSocket Error!");
    break;
  }
}

// Pulls this device's enabled schedules via the get_device_schedules RPC
// (SECURITY DEFINER -- schedules' RLS only grants SELECT to the owning
// authenticated user, and the receiver only ever holds the anon key, same
// reasoning as ensure_device_control_row) and caches them to NVS. The cache,
// not this call, is what check_schedules() actually acts on every second --
// this just needs to succeed at least once since boot for offline schedule
// firing to work from then on.
void sync_schedules_from_supabase(void) {
  char mac_str[18];
  get_mac_address(mac_str);

  cJSON *body_json = cJSON_CreateObject();
  cJSON_AddStringToObject(body_json, "p_device_mac", mac_str);
  char *body = cJSON_PrintUnformatted(body_json);

  char url[256];
  snprintf(url, sizeof(url), "%s/rest/v1/rpc/get_device_schedules", SUPABASE_URL);

  char bearer[256];
  snprintf(bearer, sizeof(bearer), "Bearer %s", SUPABASE_ANON_KEY);

  esp_http_client_config_t config = {
      .url = url,
      .method = HTTP_METHOD_POST,
      .timeout_ms = 10000,
      .buffer_size = 4096,
      .buffer_size_tx = 4096,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (!client) {
    cJSON_Delete(body_json);
    free(body);
    return;
  }

  esp_http_client_set_header(client, "apikey", SUPABASE_ANON_KEY);
  esp_http_client_set_header(client, "Authorization", bearer);
  esp_http_client_set_header(client, "Content-Type", "application/json");

  int body_len = strlen(body);
  esp_err_t err = esp_http_client_open(client, body_len);
  if (err == ESP_OK) {
    esp_http_client_write(client, body, body_len);
    esp_http_client_fetch_headers(client);
    int status_code = esp_http_client_get_status_code(client);

    if (status_code == 200) {
      char response_buffer[2048] = {0};
      int read_len = esp_http_client_read_response(client, response_buffer, sizeof(response_buffer) - 1);
      if (read_len > 0) {
        cJSON *root = cJSON_Parse(response_buffer);
        if (cJSON_IsArray(root)) {
          int size = cJSON_GetArraySize(root);
          if (size > MAX_SCHEDULES) size = MAX_SCHEDULES;

          schedule_table_t new_table;
          new_table.count = 0;

          for (int i = 0; i < size; i++) {
            cJSON *item = cJSON_GetArrayItem(root, i);
            cJSON *id_json = cJSON_GetObjectItem(item, "id");
            cJSON *time_json = cJSON_GetObjectItem(item, "time");
            cJSON *action_json = cJSON_GetObjectItem(item, "action");
            cJSON *repeat_json = cJSON_GetObjectItem(item, "repeat");

            if (cJSON_IsNumber(id_json) && cJSON_IsString(time_json) &&
                cJSON_IsString(action_json) && cJSON_IsString(repeat_json)) {
              schedule_entry_t *entry = &new_table.entries[new_table.count];
              entry->id = (int64_t)id_json->valuedouble;
              strncpy(entry->time, time_json->valuestring, sizeof(entry->time) - 1);
              entry->time[sizeof(entry->time) - 1] = '\0';
              strncpy(entry->action, action_json->valuestring, sizeof(entry->action) - 1);
              entry->action[sizeof(entry->action) - 1] = '\0';
              strncpy(entry->repeat, repeat_json->valuestring, sizeof(entry->repeat) - 1);
              entry->repeat[sizeof(entry->repeat) - 1] = '\0';

              // Carry forward the fired-state of a schedule we already knew
              // about: without this, a 'once' schedule that fired while we
              // were offline (so the disable RPC below never reached
              // Supabase) would look freshly-enabled again on the very next
              // sync and fire a second time.
              entry->last_fired_yday = -1;
              for (int j = 0; j < g_schedule_table.count; j++) {
                if (g_schedule_table.entries[j].id == entry->id) {
                  entry->last_fired_yday = g_schedule_table.entries[j].last_fired_yday;
                  break;
                }
              }

              new_table.count++;
            }
          }

          g_schedule_table = new_table;
          save_schedules_to_nvs();
          ESP_LOGI(TAG_DB, "[Control Task] Synced %d schedule(s) from Supabase.", (int)new_table.count);
        }
        if (root) cJSON_Delete(root);
      }
    } else {
      ESP_LOGW(TAG_DB, "[Control Task] Failed to fetch schedules, status = %d", status_code);
    }
  } else {
    ESP_LOGE(TAG_DB, "[Control Task] Failed to open HTTP connection for schedules: %s", esp_err_to_name(err));
  }

  esp_http_client_cleanup(client);
  cJSON_Delete(body_json);
  free(body);
}

// Best-effort: marks a fired 'once' schedule disabled server-side so the
// app's list reflects it. Safe to skip when offline -- check_schedules()'s
// local last_fired_yday=9999 marker is what actually stops it from firing
// again, this is just keeping the dashboard in sync.
void disable_schedule_in_supabase(int64_t schedule_id) {
  if (!supabase_is_online()) return;

  cJSON *root = cJSON_CreateObject();
  cJSON_AddNumberToObject(root, "p_schedule_id", (double)schedule_id);
  char *json_string = cJSON_PrintUnformatted(root);

  esp_err_t err = supabase_post_rpc("disable_schedule", json_string);
  if (err != ESP_OK) {
    ESP_LOGW(TAG_DB, "[Control Task] disable_schedule RPC failed for id=%lld.", (long long)schedule_id);
  }

  cJSON_Delete(root);
  free(json_string);
}

void device_control_task(void *pvParameters) {
  ESP_LOGI(TAG_DB,
           "[Control Task] Device Control Task started. Waiting for Wi-Fi connection...");

  // Initialize last_lora_recv_time_ms to current boot time to give a fresh
  // grace period
  last_lora_recv_time_ms = esp_timer_get_time() / 1000;
  int64_t last_sync_time_ms = 0;
  int64_t last_schedule_sync_time_ms = 0;
  int64_t last_heartbeat_time_ms = 0;

  // Wait until WiFi is connected before starting WebSocket
  wifi_ap_record_t ap_info;
  while (esp_wifi_sta_get_ap_info(&ap_info) != ESP_OK) {
    vTaskDelay(1000 / portTICK_PERIOD_MS);
  }
  ESP_LOGI(
      TAG_DB,
      "[Control Task] Wi-Fi connected. Initializing Supabase Realtime WebSocket client...");

  // Initialize WebSocket connection
  char ws_url[512];
  if (strncmp(SUPABASE_URL, "https://", 8) == 0) {
    snprintf(ws_url, sizeof(ws_url),
             "wss://%s/realtime/v1/websocket?apikey=%s&vsn=1.0.0",
             SUPABASE_URL + 8, SUPABASE_ANON_KEY);
  } else if (strncmp(SUPABASE_URL, "http://", 7) == 0) {
    snprintf(ws_url, sizeof(ws_url),
             "ws://%s/realtime/v1/websocket?apikey=%s&vsn=1.0.0",
             SUPABASE_URL + 7, SUPABASE_ANON_KEY);
  } else {
    snprintf(ws_url, sizeof(ws_url),
             "wss://%s/realtime/v1/websocket?apikey=%s&vsn=1.0.0", SUPABASE_URL,
             SUPABASE_ANON_KEY);
  }

  esp_websocket_client_config_t ws_cfg = {
      .uri = ws_url,
      .crt_bundle_attach = esp_crt_bundle_attach,
      .buffer_size = 4096,
      .task_stack = 8192,
  };
  ws_client = esp_websocket_client_init(&ws_cfg);
  if (ws_client) {
    esp_websocket_register_events(ws_client, WEBSOCKET_EVENT_ANY,
                                  websocket_event_handler, NULL);
    esp_websocket_client_start(ws_client);
  } else {
    ESP_LOGE(TAG_DB, "[Control Task] Failed to initialize WebSocket client!");
  }

  // Perform an initial poll to get the current state (covers anything
  // that changed while we were offline/booting); from here on both
  // device_control and OTA (system_control) changes arrive instantly over
  // the Realtime WebSocket joined above instead of being polled.
  ensure_device_control_row_exists();
  read_control_state_from_supabase();
  check_ota_updates_from_supabase();

  while (1) {
    if (g_ota_in_progress) {
      vTaskDelay(1000 / portTICK_PERIOD_MS);
      continue;
    }
    int64_t current_time_ms = esp_timer_get_time() / 1000;

    // WebSocket heartbeat (every 25 seconds)
    if (ws_connected && (current_time_ms - last_heartbeat_time_ms > 25000 ||
                         last_heartbeat_time_ms == 0)) {
      const char *hb = "{\"topic\":\"phoenix\",\"event\":\"heartbeat\","
                       "\"payload\":{},\"ref\":\"2\"}";
      if (ws_client && esp_websocket_client_is_connected(ws_client)) {
        esp_websocket_client_send_text(ws_client, hb, strlen(hb),
                                       portMAX_DELAY);
        last_heartbeat_time_ms = current_time_ms;
      }
    }

    // Periodic bindings sync: every 30 seconds
    if (current_time_ms - last_sync_time_ms > 30000 || last_sync_time_ms == 0) {
      sync_sender_bindings_from_supabase();
      last_sync_time_ms = current_time_ms;
    }

    // Periodic schedules sync: every 60 seconds. The cache this saves to NVS
    // (not this call itself) is what check_schedules() below acts on, so
    // scheduled on/off actions keep firing with no network at all as long as
    // this has succeeded at least once since boot.
    if (current_time_ms - last_schedule_sync_time_ms > 60000 || last_schedule_sync_time_ms == 0) {
      if (supabase_is_online()) {
        sync_schedules_from_supabase();
      }
      last_schedule_sync_time_ms = current_time_ms;
    }

    // Evaluate cached schedules against the local wall clock -- entirely
    // offline, see check_schedules()'s own comment.
    check_schedules();

    // Realtime WebSocket watchdog: esp_websocket_client's own reconnect logic
    // doesn't always fire -- a connection that dies mid-close-handshake can
    // leave the client silently stuck with no further events. Query its
    // actual state directly (independent of our ws_connected flag, which
    // only updates on events) and force a restart if it's been down too long.
    if (ws_client) {
      if (!esp_websocket_client_is_connected(ws_client)) {
        if (ws_down_since_ms == 0) {
          ws_down_since_ms = current_time_ms;
        } else if (current_time_ms - ws_down_since_ms > 60000) {
          ESP_LOGW(TAG_DB,
                   "[Control Task] Realtime WebSocket has been down for over "
                   "60s with no recovery -- forcing a restart.");
          esp_websocket_client_stop(ws_client);
          esp_websocket_client_start(ws_client);
          ws_down_since_ms = current_time_ms;
        }
      } else {
        ws_down_since_ms = 0;
      }
    }

    // Communication Fail-Safe: check if sender went offline while motor is
    // running
    if (motor_state == 1 &&
        (current_time_ms - last_lora_recv_time_ms) > LORA_FAILSAFE_TIMEOUT_MS) {
      ESP_LOGE(TAG_DB,
               "[Control Task] FAILSAFE: Communication lost with Sender! No packet for %lld "
               "seconds. Shutting down motor.",
               (current_time_ms - last_lora_recv_time_ms) / 1000);
      motor_state = 0;
      prev_motor_state = 0;
      relay_off();
    }

    // Wait for 1 second before the next run
    vTaskDelay(1000 / portTICK_PERIOD_MS);
  }
}

void get_mac_address(char *mac_str) {
  uint8_t mac[6] = {0};
  esp_efuse_mac_get_default(mac);
  snprintf(mac_str, 18, "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2],
           mac[3], mac[4], mac[5]);
}

esp_err_t supabase_post_rpc(const char *function_name, const char *body) {
  if (!function_name || !body)
    return ESP_ERR_INVALID_ARG;

  char url[256];
  snprintf(url, sizeof(url), "%s/rest/v1/rpc/%s", SUPABASE_URL, function_name);

  char bearer[256];
  snprintf(bearer, sizeof(bearer), "Bearer %s", SUPABASE_ANON_KEY);

  esp_http_client_config_t config = {
      .url = url,
      .method = HTTP_METHOD_POST,
      .timeout_ms = 10000,
      .buffer_size = 4096,
      .buffer_size_tx = 4096,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (!client)
    return ESP_FAIL;

  esp_http_client_set_header(client, "apikey", SUPABASE_ANON_KEY);
  esp_http_client_set_header(client, "Authorization", bearer);
  esp_http_client_set_header(client, "Content-Type", "application/json");

  esp_http_client_set_post_field(client, body, strlen(body));

  esp_err_t err = esp_http_client_perform(client);
  int status_code = 0;
  if (err == ESP_OK) {
    status_code = esp_http_client_get_status_code(client);
    ESP_LOGI(TAG_DB, "[RPC Task] RPC '%s' response status code = %d", function_name,
             status_code);
  } else {
    ESP_LOGE(TAG_DB, "[RPC Task] RPC '%s' request failed: %s", function_name,
             esp_err_to_name(err));
  }

  esp_http_client_cleanup(client);
  return (err == ESP_OK && status_code >= 200 && status_code < 300) ? ESP_OK
                                                                    : ESP_FAIL;
}

void check_ota_updates_from_supabase() {
  ESP_LOGI(TAG_DB, "[Control Task] Checking for OTA updates from Supabase...");

  char url[256];
  snprintf(url, sizeof(url),
           "%s/rest/v1/"
           "system_control?select=version,bin_url,target_device_id&id=eq.1",
           SUPABASE_URL);

  esp_http_client_config_t config = {
      .url = url,
      .method = HTTP_METHOD_GET,
      .timeout_ms = 10000,
      .buffer_size = 4096,
      .buffer_size_tx = 4096,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (!client)
    return;

  esp_http_client_set_header(client, "apikey", SUPABASE_ANON_KEY);
  char bearer[256];
  snprintf(bearer, sizeof(bearer), "Bearer %s", SUPABASE_ANON_KEY);
  esp_http_client_set_header(client, "Authorization", bearer);

  esp_err_t err = esp_http_client_open(client, 0);
  if (err != ESP_OK) {
    esp_http_client_cleanup(client);
    return;
  }

  esp_http_client_fetch_headers(client);
  int status_code = esp_http_client_get_status_code(client);
  if (status_code == 200) {
    char response_buffer[512] = {0};
    int read_len = esp_http_client_read_response(client, response_buffer,
                                                 sizeof(response_buffer) - 1);
    if (read_len > 0) {
      cJSON *root = cJSON_Parse(response_buffer);
      if (cJSON_IsArray(root) && cJSON_GetArraySize(root) > 0) {
        cJSON *first_element = cJSON_GetArrayItem(root, 0);
        ota_handle_system_control_record(first_element);
      }
      cJSON_Delete(root);
    }
  }
  esp_http_client_close(client);
  esp_http_client_cleanup(client);
}

void send_heartbeat_to_supabase(void) {
  // Get the device's MAC address to use as device_id
  char mac_str[18];
  get_mac_address(mac_str);

  // Get Wi-Fi RSSI
  int rssi = 0;
  wifi_ap_record_t ap_info;
  if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
    rssi = ap_info.rssi;
  }
  char current_ssid[33] = {0};
  wifi_config_t wifi_cfg;
  if (esp_wifi_get_config(WIFI_IF_STA, &wifi_cfg) == ESP_OK) {
    strncpy(current_ssid, (char *)wifi_cfg.sta.ssid, sizeof(current_ssid) - 1);
  }
  // Get uptime in seconds
  int64_t uptime_sec = esp_timer_get_time() / 1000000;

  // Get reboot reason
  extern const char *G_REBOOT_REASON_STR;

  cJSON *root = cJSON_CreateObject();
  cJSON_AddStringToObject(root, "device_id", mac_str);
  cJSON_AddNumberToObject(root, "wifi_rssi", rssi);
  cJSON_AddNumberToObject(root, "uptime_seconds", uptime_sec);
  cJSON_AddStringToObject(root, "firmware_version", APP_VERSION);
  cJSON_AddStringToObject(root, "last_reboot_reason",
                          G_REBOOT_REASON_STR ? G_REBOOT_REASON_STR
                                              : "Unknown");
  cJSON_AddNumberToObject(root, "device_timestamp", (int64_t)time(NULL));

  char *json_string = cJSON_PrintUnformatted(root);
  ESP_LOGI(TAG_DB, "[Heartbeat Task] Heartbeat Payload: %s", json_string);

  char url[256];
  snprintf(url, sizeof(url), "%s/rest/v1/device_status", SUPABASE_URL);

  char bearer[256];
  snprintf(bearer, sizeof(bearer), "Bearer %s", SUPABASE_ANON_KEY);

  esp_http_client_config_t config = {
      .url = url,
      .method = HTTP_METHOD_POST,
      .timeout_ms = 10000,
      .buffer_size = 4096,
      .buffer_size_tx = 4096,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (!client) {
    cJSON_Delete(root);
    free(json_string);
    return;
  }

  esp_http_client_set_header(client, "apikey", SUPABASE_ANON_KEY);
  esp_http_client_set_header(client, "Authorization", bearer);
  esp_http_client_set_header(client, "Content-Type", "application/json");
  // resolution=merge-duplicates maps to PostgREST upsert (ON CONFLICT DO
  // UPDATE)
  esp_http_client_set_header(client, "Prefer",
                             "resolution=merge-duplicates, return=minimal");

  esp_http_client_set_post_field(client, json_string, strlen(json_string));

  esp_err_t err = esp_http_client_perform(client);
  if (err == ESP_OK) {
    ESP_LOGI(TAG_DB, "[Heartbeat Task] Heartbeat sent successfully (SSID: %s)", current_ssid);
  } else {
    ESP_LOGE(TAG_DB, "[Heartbeat Task] Heartbeat failed: %s", esp_err_to_name(err));
  }

  esp_http_client_cleanup(client);
  cJSON_Delete(root);
  free(json_string);
}

TaskHandle_t heartbeat_task_handle = NULL;

void trigger_heartbeat_now(void) {
  if (heartbeat_task_handle != NULL) {
    xTaskNotifyGive(heartbeat_task_handle);
  }
}

void supabase_heartbeat_task(void *pvParameters) {
  heartbeat_task_handle = xTaskGetCurrentTaskHandle();
  ESP_LOGI(TAG_DB, "[Heartbeat Task] Heartbeat Task started.");

  // Initial delay before starting updates
  vTaskDelay(10000 / portTICK_PERIOD_MS);

  while (1) {
    if (g_ota_in_progress) {
      vTaskDelay(1000 / portTICK_PERIOD_MS);
      continue;
    }
    if (supabase_is_online()) {
      ESP_LOGI(TAG_DB, "[Heartbeat Task] Updating device status...");
      send_heartbeat_to_supabase();
    } else {
      ESP_LOGW(TAG_DB, "[Heartbeat Task] Offline: skipping device status update.");
    }

    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(15000));
  }
}

void update_sender_ble_enable_in_supabase(bool enabled) {
  if (!supabase_is_online()) {
    ESP_LOGI(TAG_DB, "[Control Task] Offline: skipping BLE trigger status update.");
    return;
  }

  cJSON *root = cJSON_CreateObject();
  cJSON_AddBoolToObject(root, "sender_ble_enable", enabled);
  char *json_string = cJSON_PrintUnformatted(root);

  char url[256];
  snprintf(url, sizeof(url), "%s/rest/v1/device_control?id=eq.1", SUPABASE_URL);

  char bearer[256];
  snprintf(bearer, sizeof(bearer), "Bearer %s", SUPABASE_ANON_KEY);

  esp_http_client_config_t config = {
      .url = url,
      .method = HTTP_METHOD_PATCH,
      .timeout_ms = 10000,
      .buffer_size = 4096,
      .buffer_size_tx = 4096,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t client = esp_http_client_init(&config);

  esp_http_client_set_header(client, "apikey", SUPABASE_ANON_KEY);
  esp_http_client_set_header(client, "Authorization", bearer);
  esp_http_client_set_header(client, "Content-Type", "application/json");

  esp_http_client_set_post_field(client, json_string, strlen(json_string));

  esp_err_t err = esp_http_client_perform(client);
  if (err == ESP_OK) {
    int status_code = esp_http_client_get_status_code(client);
    if (status_code == 200 || status_code == 204) {
      ESP_LOGI(TAG_DB, "[Control Task] Sender BLE Enable updated to %d in Supabase", enabled);
    } else {
      ESP_LOGE(TAG_DB, "[Control Task] Failed to update Sender BLE Enable: status = %d", status_code);
    }
  } else {
    ESP_LOGE(TAG_DB, "[Control Task] Failed to update Sender BLE Enable: %s", esp_err_to_name(err));
  }

  esp_http_client_cleanup(client);
  cJSON_Delete(root);
  free(json_string);
}

void report_sender_ota_status_to_supabase(const char *mac_str, uint8_t major, uint8_t minor) {
  if (!supabase_is_online()) return;
  cJSON *root = cJSON_CreateObject();
  cJSON_AddStringToObject(root, "p_device_id", mac_str);
  cJSON_AddStringToObject(root, "p_phase", "success");
  char ver[16];
  snprintf(ver, sizeof(ver), "v%u.%u", major, minor);
  cJSON_AddStringToObject(root, "p_to_version", ver);
  char *body = cJSON_PrintUnformatted(root);
  supabase_post_rpc("report_ota_status", body);
  cJSON_Delete(root);
  free(body);
  ESP_LOGI(TAG_DB, "[RPC Task] Reported Sender OTA success (%s) to Supabase", ver);
}

// Records that a sender LoRa OTA push is being given up on (after the
// auto-retry cap) or has failed outright, via the same report_ota_status
// RPC the receiver's own OTA uses -- so it shows up in ota_status instead
// of only ever being visible in a serial log. p_to_version is intentionally
// left null: we never learn what version a failed/aborted push would have
// installed, only what the sender was already running.
void report_sender_ota_failure_to_supabase(const char *mac_str, uint8_t from_major, uint8_t from_minor,
                                            const char *reason, int attempts) {
  if (!supabase_is_online()) return;
  cJSON *root = cJSON_CreateObject();
  cJSON_AddStringToObject(root, "p_device_id", mac_str);
  char from_ver[16];
  snprintf(from_ver, sizeof(from_ver), "v%u.%u", from_major, from_minor);
  cJSON_AddStringToObject(root, "p_from_version", from_ver);
  cJSON_AddNullToObject(root, "p_to_version");
  cJSON_AddStringToObject(root, "p_phase", "failed");
  cJSON_AddStringToObject(root, "p_error", reason ? reason : "unknown");
  cJSON_AddNumberToObject(root, "p_attempt", attempts);
  char *body = cJSON_PrintUnformatted(root);
  supabase_post_rpc("report_ota_status", body);
  cJSON_Delete(root);
  free(body);
  ESP_LOGE(TAG_DB, "[RPC Task] Reported Sender OTA failure (%s, %d attempts, from %s) to Supabase",
           reason ? reason : "unknown", attempts, from_ver);
}

void update_sender_fw_version_in_supabase(const char *fw_version) {
  if (!supabase_is_online() || !fw_version) return;

  static char last_reported_ver[16] = {0};
  if (strcmp(last_reported_ver, fw_version) == 0) {
    return; // Version unchanged, skip HTTP request
  }

  cJSON *root = cJSON_CreateObject();
  cJSON_AddStringToObject(root, "sender_fw_version", fw_version);
  char *json_string = cJSON_PrintUnformatted(root);

  char url[256];
  snprintf(url, sizeof(url), "%s/rest/v1/device_control?id=eq.1", SUPABASE_URL);

  char bearer[256];
  snprintf(bearer, sizeof(bearer), "Bearer %s", SUPABASE_ANON_KEY);

  esp_http_client_config_t config = {
      .url = url,
      .method = HTTP_METHOD_PATCH,
      .timeout_ms = 10000,
      .buffer_size = 4096,
      .buffer_size_tx = 4096,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (!client) {
    cJSON_Delete(root);
    free(json_string);
    return;
  }

  esp_http_client_set_header(client, "apikey", SUPABASE_ANON_KEY);
  esp_http_client_set_header(client, "Authorization", bearer);
  esp_http_client_set_header(client, "Content-Type", "application/json");

  esp_http_client_set_post_field(client, json_string, strlen(json_string));

  esp_err_t err = esp_http_client_perform(client);
  if (err == ESP_OK) {
    int status_code = esp_http_client_get_status_code(client);
    if (status_code == 200 || status_code == 204) {
      strncpy(last_reported_ver, fw_version, sizeof(last_reported_ver) - 1);
      ESP_LOGI(TAG_DB, "[Control Task] Updated sender_fw_version to '%s' in device_control", fw_version);
    }
  }

  esp_http_client_cleanup(client);
  cJSON_Delete(root);
  free(json_string);
}

// device_control.pair_with_sender_id was declared in the schema but never
// written by anything -- the actual pairing lives in sender_bindings, which
// this receiver already reads via sync_sender_bindings_from_supabase(). This
// just denormalizes the bound sender's MAC into device_control too, once the
// receiver has decoded its first authorized packet, so the dashboard can
// show it without a join.
void update_sender_pairing_in_supabase(const char *sender_mac) {
  if (!supabase_is_online() || !sender_mac) return;

  static char last_reported_mac[18] = {0};
  if (strcmp(last_reported_mac, sender_mac) == 0) {
    return; // Already reported this sender, skip HTTP request
  }

  cJSON *root = cJSON_CreateObject();
  cJSON_AddStringToObject(root, "pair_with_sender_id", sender_mac);
  char *json_string = cJSON_PrintUnformatted(root);

  char url[256];
  snprintf(url, sizeof(url), "%s/rest/v1/device_control?id=eq.1", SUPABASE_URL);

  char bearer[256];
  snprintf(bearer, sizeof(bearer), "Bearer %s", SUPABASE_ANON_KEY);

  esp_http_client_config_t config = {
      .url = url,
      .method = HTTP_METHOD_PATCH,
      .timeout_ms = 10000,
      .buffer_size = 4096,
      .buffer_size_tx = 4096,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (!client) {
    cJSON_Delete(root);
    free(json_string);
    return;
  }

  esp_http_client_set_header(client, "apikey", SUPABASE_ANON_KEY);
  esp_http_client_set_header(client, "Authorization", bearer);
  esp_http_client_set_header(client, "Content-Type", "application/json");

  esp_http_client_set_post_field(client, json_string, strlen(json_string));

  esp_err_t err = esp_http_client_perform(client);
  if (err == ESP_OK) {
    int status_code = esp_http_client_get_status_code(client);
    if (status_code == 200 || status_code == 204) {
      strncpy(last_reported_mac, sender_mac, sizeof(last_reported_mac) - 1);
      ESP_LOGI(TAG_DB, "[Control Task] Updated pair_with_sender_id to '%s' in device_control", sender_mac);
    }
  }

  esp_http_client_cleanup(client);
  cJSON_Delete(root);
  free(json_string);
}

void update_sender_status_in_supabase(uint8_t battery_percent, float battery_voltage_v, float solar_voltage_v,
                                       uint16_t next_wake_sec, const char *wake_reason) {
  if (!supabase_is_online()) return;

  cJSON *root = cJSON_CreateObject();
  cJSON_AddNumberToObject(root, "sender_battery_percent", battery_percent);
  cJSON_AddNumberToObject(root, "sender_battery_voltage", battery_voltage_v);
  cJSON_AddNumberToObject(root, "sender_solar_voltage", solar_voltage_v);
  cJSON_AddNumberToObject(root, "sender_last_seen", (int64_t)time(NULL));
  cJSON_AddNumberToObject(root, "sender_next_wake_sec", next_wake_sec);
  cJSON_AddStringToObject(root, "sender_wake_reason", wake_reason ? wake_reason : "unknown");
  char *json_string = cJSON_PrintUnformatted(root);

  char url[256];
  snprintf(url, sizeof(url), "%s/rest/v1/device_control?id=eq.1", SUPABASE_URL);

  char bearer[256];
  snprintf(bearer, sizeof(bearer), "Bearer %s", SUPABASE_ANON_KEY);

  esp_http_client_config_t config = {
      .url = url,
      .method = HTTP_METHOD_PATCH,
      .timeout_ms = 10000,
      .buffer_size = 4096,
      .buffer_size_tx = 4096,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (!client) {
    cJSON_Delete(root);
    free(json_string);
    return;
  }

  esp_http_client_set_header(client, "apikey", SUPABASE_ANON_KEY);
  esp_http_client_set_header(client, "Authorization", bearer);
  esp_http_client_set_header(client, "Content-Type", "application/json");

  esp_http_client_set_post_field(client, json_string, strlen(json_string));

  esp_err_t err = esp_http_client_perform(client);
  if (err == ESP_OK) {
    int status_code = esp_http_client_get_status_code(client);
    if (status_code == 200 || status_code == 204) {
      ESP_LOGI(TAG_DB, "[Control Task] Updated sender status (battery %u%%, %.2fV, solar %.1fV, next wake %us: %s) in device_control",
               battery_percent, battery_voltage_v, solar_voltage_v, next_wake_sec, wake_reason ? wake_reason : "unknown");
    }
  }

  esp_http_client_cleanup(client);
  cJSON_Delete(root);
  free(json_string);
}

void update_receiver_log_request_in_supabase(bool enabled) {
  if (!supabase_is_online()) {
    ESP_LOGI(TAG_DB, "[Control Task] Offline: skipping receiver_log_request ack.");
    return;
  }

  cJSON *root = cJSON_CreateObject();
  cJSON_AddBoolToObject(root, "receiver_log_request", enabled);
  char *json_string = cJSON_PrintUnformatted(root);

  char url[256];
  snprintf(url, sizeof(url), "%s/rest/v1/device_control?id=eq.1", SUPABASE_URL);

  char bearer[256];
  snprintf(bearer, sizeof(bearer), "Bearer %s", SUPABASE_ANON_KEY);

  esp_http_client_config_t config = {
      .url = url,
      .method = HTTP_METHOD_PATCH,
      .timeout_ms = 10000,
      .buffer_size = 4096,
      .buffer_size_tx = 4096,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (!client) {
    cJSON_Delete(root);
    free(json_string);
    return;
  }

  esp_http_client_set_header(client, "apikey", SUPABASE_ANON_KEY);
  esp_http_client_set_header(client, "Authorization", bearer);
  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_post_field(client, json_string, strlen(json_string));

  esp_err_t err = esp_http_client_perform(client);
  if (err == ESP_OK) {
    int status_code = esp_http_client_get_status_code(client);
    if (status_code == 200 || status_code == 204) {
      ESP_LOGI(TAG_DB, "[Control Task] receiver_log_request acked (%d) in Supabase", enabled);
    } else {
      ESP_LOGE(TAG_DB, "[Control Task] Failed to ack receiver_log_request: status = %d", status_code);
    }
  } else {
    ESP_LOGE(TAG_DB, "[Control Task] Failed to ack receiver_log_request: %s", esp_err_to_name(err));
  }

  esp_http_client_cleanup(client);
  cJSON_Delete(root);
  free(json_string);
}

typedef struct {
    esp_http_client_handle_t client;
    bool ok;
} log_upload_ctx_t;

static bool log_upload_sink(const uint8_t *data, size_t len, void *ctx) {
  log_upload_ctx_t *uc = (log_upload_ctx_t *)ctx;
  int written = esp_http_client_write(uc->client, (const char *)data, (int)len);
  if (written < 0 || (size_t)written != len) {
    uc->ok = false;
    return false;
  }
  return true;
}

/**
 * @brief Streams the retained log ring buffer (log_retention.c) to the
 *        "device-logs" Supabase Storage bucket as a plain-text file named
 *        "<MAC>_logs_<TAG>_<DATE>.txt" (x-upsert so a same-day retrigger
 *        overwrites rather than erroring). Downloadable from the Supabase
 *        dashboard/Storage API at any time -- no need to be at the device.
 */
esp_err_t supabase_upload_log_report(const char *error_tag) {
  size_t total = log_retention_total_size();
  if (total == 0) {
    ESP_LOGI(TAG_DB, "log report upload skipped: nothing retained");
    return ESP_FAIL;
  }

  char mac[18];
  get_mac_address(mac); /* "AA:BB:CC:DD:EE:FF" */
  char mac_flat[18];
  int j = 0;
  for (int i = 0; mac[i] != '\0' && j < (int)sizeof(mac_flat) - 1; i++) {
    if (mac[i] != ':') {
      mac_flat[j++] = mac[i];
    }
  }
  mac_flat[j] = '\0';

  time_t now = time(NULL);
  struct tm tm_info;
  localtime_r(&now, &tm_info);
  char date_str[11];
  strftime(date_str, sizeof(date_str), "%Y-%m-%d", &tm_info);

  char filename[96];
  snprintf(filename, sizeof(filename), "%s_logs_%s_%s.txt",
           mac_flat, error_tag ? error_tag : "UNKNOWN", date_str);

  char url[300];
  snprintf(url, sizeof(url), "%s/storage/v1/object/device-logs/%s", SUPABASE_URL, filename);

  esp_http_client_config_t cfg = {
      .url = url,
      .method = HTTP_METHOD_POST,
      .timeout_ms = 30000,
      .buffer_size = 4096,
      .buffer_size_tx = 4096,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t cli = esp_http_client_init(&cfg);
  if (!cli) {
    return ESP_FAIL;
  }
  esp_http_client_set_header(cli, "apikey", SUPABASE_ANON_KEY);
  char bearer2[256];
  snprintf(bearer2, sizeof(bearer2), "Bearer %s", SUPABASE_ANON_KEY);
  esp_http_client_set_header(cli, "Authorization", bearer2);
  esp_http_client_set_header(cli, "Content-Type", "text/plain");
  esp_http_client_set_header(cli, "x-upsert", "true");

  esp_err_t result = ESP_FAIL;
  if (esp_http_client_open(cli, (int)total) == ESP_OK) {
    log_upload_ctx_t uc = { .client = cli, .ok = true };
    log_retention_stream(log_upload_sink, &uc, 0 /* full retained buffer */);
    if (uc.ok) {
      esp_http_client_fetch_headers(cli);
      int code = esp_http_client_get_status_code(cli);
      if (code >= 200 && code < 300) {
        result = ESP_OK;
        ESP_LOGI(TAG_DB, "log report uploaded: %s (%u bytes)", filename, (unsigned)total);
      } else {
        ESP_LOGW(TAG_DB, "log report upload HTTP %d", code);
      }
    } else {
      ESP_LOGW(TAG_DB, "log report upload: write failed mid-stream");
    }
    esp_http_client_close(cli);
  } else {
    ESP_LOGW(TAG_DB, "log report upload: could not open connection (offline?)");
  }
  esp_http_client_cleanup(cli);
  return result;
}

void update_sender_log_request_in_supabase(bool enabled) {
  if (!supabase_is_online()) {
    ESP_LOGI(TAG_DB, "[Control Task] Offline: skipping sender_log_request ack.");
    return;
  }

  cJSON *root = cJSON_CreateObject();
  cJSON_AddBoolToObject(root, "sender_log_request", enabled);
  char *json_string = cJSON_PrintUnformatted(root);

  char url[256];
  snprintf(url, sizeof(url), "%s/rest/v1/device_control?id=eq.1", SUPABASE_URL);

  char bearer[256];
  snprintf(bearer, sizeof(bearer), "Bearer %s", SUPABASE_ANON_KEY);

  esp_http_client_config_t config = {
      .url = url,
      .method = HTTP_METHOD_PATCH,
      .timeout_ms = 10000,
      .buffer_size = 4096,
      .buffer_size_tx = 4096,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (!client) {
    cJSON_Delete(root);
    free(json_string);
    return;
  }

  esp_http_client_set_header(client, "apikey", SUPABASE_ANON_KEY);
  esp_http_client_set_header(client, "Authorization", bearer);
  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_post_field(client, json_string, strlen(json_string));

  esp_err_t err = esp_http_client_perform(client);
  if (err == ESP_OK) {
    int status_code = esp_http_client_get_status_code(client);
    if (status_code == 200 || status_code == 204) {
      ESP_LOGI(TAG_DB, "[Control Task] sender_log_request acked (%d) in Supabase", enabled);
    } else {
      ESP_LOGE(TAG_DB, "[Control Task] Failed to ack sender_log_request: status = %d", status_code);
    }
  } else {
    ESP_LOGE(TAG_DB, "[Control Task] Failed to ack sender_log_request: %s", esp_err_to_name(err));
  }

  esp_http_client_cleanup(client);
  cJSON_Delete(root);
  free(json_string);
}

/**
 * @brief Uploads a sender's complete, already-assembled log dump to the
 *        device-logs Supabase Storage bucket in a single POST, named
 *        "<MAC>_logs_RELAY_<DATE>.txt". Unlike the old streaming approach
 *        (one HTTPS connection held open across the whole slow LoRa chunk
 *        trickle), the caller buffers all chunks locally first and only
 *        calls this once the full payload is in hand, so the connection is
 *        only ever open for the short, fast local-to-cloud transfer -- no
 *        more idle gaps for Supabase/Cloudflare to reset as stalled.
 */
bool supabase_upload_log_relay_buffer(const uint8_t mac[6], const uint8_t *data, size_t total_bytes) {
  if (total_bytes == 0 || data == NULL) return false;

  char mac_flat[13];
  snprintf(mac_flat, sizeof(mac_flat), "%02X%02X%02X%02X%02X%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

  time_t now = time(NULL);
  struct tm tm_info;
  localtime_r(&now, &tm_info);
  char date_str[11];
  strftime(date_str, sizeof(date_str), "%Y-%m-%d", &tm_info);

  char filename[64];
  snprintf(filename, sizeof(filename), "%s_logs_RELAY_%s.txt", mac_flat, date_str);

  char url[300];
  snprintf(url, sizeof(url), "%s/storage/v1/object/device-logs/%s", SUPABASE_URL, filename);

  esp_http_client_config_t cfg = {
      .url = url,
      .method = HTTP_METHOD_POST,
      .timeout_ms = 30000,
      .buffer_size = 4096,
      .buffer_size_tx = 4096,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t cli = esp_http_client_init(&cfg);
  if (!cli) return false;

  esp_http_client_set_header(cli, "apikey", SUPABASE_ANON_KEY);
  char bearer[256];
  snprintf(bearer, sizeof(bearer), "Bearer %s", SUPABASE_ANON_KEY);
  esp_http_client_set_header(cli, "Authorization", bearer);
  esp_http_client_set_header(cli, "Content-Type", "text/plain");
  esp_http_client_set_header(cli, "x-upsert", "true");

  if (esp_http_client_open(cli, (int)total_bytes) != ESP_OK) {
    ESP_LOGW(TAG_DB, "log relay upload: could not open connection (offline?)");
    esp_http_client_cleanup(cli);
    return false;
  }
  ESP_LOGI(TAG_DB, "log relay upload started: %s (%lu bytes)", filename, (unsigned long)total_bytes);

  size_t sent = 0;
  while (sent < total_bytes) {
    int written = esp_http_client_write(cli, (const char *)data + sent, (int)(total_bytes - sent));
    if (written < 0) {
      ESP_LOGW(TAG_DB, "log relay upload: write failed after %u/%lu bytes", (unsigned)sent, (unsigned long)total_bytes);
      esp_http_client_cleanup(cli);
      return false;
    }
    sent += (size_t)written;
  }

  bool ok = false;
  esp_http_client_fetch_headers(cli);
  int code = esp_http_client_get_status_code(cli);
  if (code >= 200 && code < 300) {
    ok = true;
    ESP_LOGI(TAG_DB, "log relay upload complete (HTTP %d)", code);
  } else {
    ESP_LOGW(TAG_DB, "log relay upload failed (HTTP %d)", code);
  }
  esp_http_client_close(cli);
  esp_http_client_cleanup(cli);
  return ok;
}

const char *get_sender_ota_bin_url(void) {
  return s_sender_ota_bin_url;
}

void update_sender_ota_request_in_supabase(bool enabled) {
  if (!supabase_is_online()) {
    ESP_LOGI(TAG_DB, "[Control Task] Offline: skipping sender_ota_request ack.");
    return;
  }

  cJSON *root = cJSON_CreateObject();
  cJSON_AddBoolToObject(root, "sender_ota_request", enabled);
  char *json_string = cJSON_PrintUnformatted(root);

  char url[256];
  snprintf(url, sizeof(url), "%s/rest/v1/device_control?id=eq.1", SUPABASE_URL);

  char bearer[256];
  snprintf(bearer, sizeof(bearer), "Bearer %s", SUPABASE_ANON_KEY);

  esp_http_client_config_t config = {
      .url = url,
      .method = HTTP_METHOD_PATCH,
      .timeout_ms = 10000,
      .buffer_size = 4096,
      .buffer_size_tx = 4096,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (!client) {
    cJSON_Delete(root);
    free(json_string);
    return;
  }

  esp_http_client_set_header(client, "apikey", SUPABASE_ANON_KEY);
  esp_http_client_set_header(client, "Authorization", bearer);
  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_post_field(client, json_string, strlen(json_string));

  esp_err_t err = esp_http_client_perform(client);
  if (err == ESP_OK) {
    int status_code = esp_http_client_get_status_code(client);
    if (status_code == 200 || status_code == 204) {
      ESP_LOGI(TAG_DB, "[Control Task] sender_ota_request acked (%d) in Supabase", enabled);
    } else {
      ESP_LOGE(TAG_DB, "[Control Task] Failed to ack sender_ota_request: status = %d", status_code);
    }
  } else {
    ESP_LOGE(TAG_DB, "[Control Task] Failed to ack sender_ota_request: %s", esp_err_to_name(err));
  }

  esp_http_client_cleanup(client);
  cJSON_Delete(root);
  free(json_string);
}

/**
 * @brief Opens a streaming HTTPS GET to download a sender firmware image
 *        (caller must already have validated the URL with
 *        ota_url_is_trusted()) without ever buffering the whole file --
 *        read with supabase_read_fw_chunk(), close with
 *        supabase_close_fw_download(). Reverse of the log relay upload
 *        above. *out_total_bytes is 0 if the server didn't report a
 *        Content-Length.
 */
esp_http_client_handle_t supabase_open_fw_download(const char *url, uint32_t *out_total_bytes) {
  esp_http_client_config_t config = {
      .url = url,
      .method = HTTP_METHOD_GET,
      .timeout_ms = 15000,
      .buffer_size = 4096,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (!client) return NULL;

  esp_http_client_set_header(client, "apikey", SUPABASE_ANON_KEY);
  char bearer[256];
  snprintf(bearer, sizeof(bearer), "Bearer %s", SUPABASE_ANON_KEY);
  esp_http_client_set_header(client, "Authorization", bearer);

  if (esp_http_client_open(client, 0) != ESP_OK) {
    ESP_LOGE(TAG_DB, "Failed to open sender FW download.");
    esp_http_client_cleanup(client);
    return NULL;
  }
  esp_http_client_fetch_headers(client);
  int status = esp_http_client_get_status_code(client);
  if (status != 200) {
    ESP_LOGE(TAG_DB, "Sender FW download HTTP status %d", status);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return NULL;
  }
  if (out_total_bytes) {
    int64_t len = esp_http_client_get_content_length(client);
    *out_total_bytes = (len > 0) ? (uint32_t)len : 0;
  }
  return client;
}

int supabase_read_fw_chunk(esp_http_client_handle_t client, uint8_t *buf, size_t max_len) {
  return esp_http_client_read(client, (char *)buf, max_len);
}

void supabase_close_fw_download(esp_http_client_handle_t client) {
  if (!client) return;
  esp_http_client_close(client);
  esp_http_client_cleanup(client);
}
