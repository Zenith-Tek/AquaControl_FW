#include "utils.h"
#include "wifi.h"
#include <stdio.h>
#include <time.h>
#include <sys/time.h>
#include "driver/gpio.h"
#include "esp_log.h"
#include "rc_gpio.h"
#include "esp_timer.h"  // for esp_timer_get_time()
#include "supabase.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_sntp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

binding_table_t g_binding_table;
schedule_table_t g_schedule_table;

int64_t last_lora_recv_time_ms = 0;
int64_t last_local_relay_cmd_time_us = 0;
char *TAG = "RECEIVER";
int water_level_percent_int;
int rx_battery_percent = 100;
float rx_solar_voltage = 0.0f;
char rx_alert_message[128] = "Normal";

float ultrasonic_data = 0.0f;  // define here
uint32_t tick = 0;             // define here


float water_level_percentage;

SemaphoreHandle_t g_net_crypto_mutex = NULL;
void net_crypto_mutex_init(void) {
    g_net_crypto_mutex = xSemaphoreCreateMutex();
}

void initialize_sntp(void)
{
    ESP_LOGI(TAG, "Initializing SNTP...");
    setenv("TZ", "IST-5:30", 1);
    tzset();
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_init();
}

// send_data_to_supabase() is a blocking HTTPS POST (TLS handshake + request +
// response, up to its 10s timeout) -- process_lora_data() runs inline on
// task_rx() right after the telemetry ACK goes out, so calling it directly
// here leaves task_rx() unable to call lora_receive()/lora_received() for as
// long as the POST takes. That's exactly the window the sender hammers chunk
// 0 of a just-requested log dump burst in, so an inline call here can eat the
// whole retry budget and silently drop the burst. Same off-task reasoning as
// clear_sender_log_request_task/log_relay_upload_task elsewhere.
static void send_data_to_supabase_task(void *param) {
    (void)param;
    if (g_net_crypto_mutex) xSemaphoreTake(g_net_crypto_mutex, portMAX_DELAY);
    send_data_to_supabase();
    if (g_net_crypto_mutex) xSemaphoreGive(g_net_crypto_mutex);
    vTaskDelete(NULL);
}

static void send_data_to_supabase_async(void) {
    // Pinned to core 0: now that mbedTLS AES/SHA run in software (pure CPU
    // work, not a hardware-lock wait), an unpinned copy of this task could
    // land on core 1 and occupy the CPU there for seconds during its TLS
    // handshake, stalling task_rx exactly as the old hardware-lock contention
    // did. Keep it off task_rx's core entirely.
    if (xTaskCreatePinnedToCore(send_data_to_supabase_task, "sensor_upload", 8192, NULL, 3, NULL, 0) != pdPASS) {
        ESP_LOGE(TAG, "Failed to spawn sensor upload task, uploading inline (will delay next LoRa RX).");
        send_data_to_supabase();
    }
}

void process_lora_data(float empty_space, uint8_t battery_percent, uint8_t solar_voltage_x10, bool sender_water_emergency)
{
    if (battery_percent < 10) {
        snprintf(rx_alert_message, sizeof(rx_alert_message), "Sender battery critically low (%d%%)! Main process shutdown.", battery_percent);
        rx_battery_percent = battery_percent;
        rx_solar_voltage = (float)solar_voltage_x10 / 10.0f;

        ESP_LOGE(TAG, "EMERGENCY: Sender battery is %d%%! Turning relay OFF and uploading telemetry.", battery_percent);
        relay_off();

        if (supabase_is_online()) {
            send_data_to_supabase_async();
        }
        return;
    }

    float water_level = tank_size_cm - empty_space;
    water_level_percentage = (water_level * 100) / tank_size_cm;

    ESP_LOGI(TAG, "Empty Space: %.2f cm", empty_space);
    ESP_LOGI(TAG, "Water Level: %.2f cm", water_level);
    ESP_LOGI(TAG, "Water Level Percentage: %.2f", water_level_percentage);
    ESP_LOGI(TAG, "Tank Size : %d", tank_size_cm);
    water_level_percent_int = (int) water_level_percentage;

    // Save telemetry to globals
    rx_battery_percent = battery_percent;
    rx_solar_voltage = (float)solar_voltage_x10 / 10.0f;

    // Solar diagnostics logic using SNTP
    time_t now_epoch;
    struct tm timeinfo;
    time(&now_epoch);
    localtime_r(&now_epoch, &timeinfo);
    bool time_synced = (timeinfo.tm_year > 120);

    nvs_handle_t my_handle;
    int64_t last_solar_charge_epoch = 0;
    if (nvs_open("storage", NVS_READWRITE, &my_handle) == ESP_OK) {
        nvs_get_i64(my_handle, "sol_epoch", &last_solar_charge_epoch);
        
        if (time_synced) {
            // Is it daytime (8 AM to 5 PM)?
            if (timeinfo.tm_hour >= 8 && timeinfo.tm_hour < 17) {
                if (rx_solar_voltage >= 2.0f) {
                    last_solar_charge_epoch = (int64_t)now_epoch;
                    nvs_set_i64(my_handle, "sol_epoch", last_solar_charge_epoch);
                    nvs_commit(my_handle);
                    ESP_LOGI(TAG, "Daytime solar charging active. Saved epoch: %lld", last_solar_charge_epoch);
                }
            }

            if (last_solar_charge_epoch > 0) {
                int64_t elapsed_seconds = (int64_t)now_epoch - last_solar_charge_epoch;
                if (elapsed_seconds > 20 * 24 * 3600) {
                    snprintf(rx_alert_message, sizeof(rx_alert_message), "Contact customer care (solar hardware failure)");
                } else if (elapsed_seconds > 7 * 24 * 3600) {
                    snprintf(rx_alert_message, sizeof(rx_alert_message), "Clean solar panel (dust/debris detected)");
                } else {
                    snprintf(rx_alert_message, sizeof(rx_alert_message), "Normal");
                }
                ESP_LOGI(TAG, "Solar elapsed time: %lld seconds. Status: %s", elapsed_seconds, rx_alert_message);
            } else {
                last_solar_charge_epoch = (int64_t)now_epoch;
                nvs_set_i64(my_handle, "sol_epoch", last_solar_charge_epoch);
                nvs_commit(my_handle);
                snprintf(rx_alert_message, sizeof(rx_alert_message), "Normal");
            }
        } else {
            ESP_LOGW(TAG, "Time not synced yet, skipping solar elapsed diagnostics");
        }
        nvs_close(my_handle);
    }

    // The sender only raises this while it's also failing to hear ACKs back
    // (see WATER_LEVEL_EMERGENCY_PCT in the sender's main.c) -- i.e. the
    // link is degraded right when it matters most. Takes priority over the
    // routine solar-status message above.
    if (sender_water_emergency) {
        snprintf(rx_alert_message, sizeof(rx_alert_message),
                 "EMERGENCY: Sender reports critical water level while LoRa link is degraded!");
        ESP_LOGE(TAG, "EMERGENCY: Sender water level critical (%.1f%%) while retrying for ACK.",
                 water_level_percentage);
    }

    if (water_level_percent_int >= 0) {
        if (supabase_is_online()) {
            send_data_to_supabase_async();
        }

        // Only actually drive the relay (and fire off a Supabase write) when
        // the decision changes the current state. Calling relay_on()/relay_off()
        // again every single packet re-triggers a PATCH + Realtime round trip
        // each time even though nothing changed, which just adds more stale
        // echoes to the pipeline for RELAY_ECHO_IGNORE_WINDOW_US to filter.
        extern int motor_state;
        if (water_level_percent_int >= 100) {
            if (motor_state != 0) {
                ESP_LOGW(TAG, "Tank is 100%% full! Forcing Relay OFF for safety.");
                relay_off();
            }
        }
        else {
            if(auto_control)
            {
                if(water_level_percent_int>=auto_off_level && auto_off)
                {
                    if (motor_state != 0) relay_off();
                }
                else if (water_level_percent_int <= auto_on_level && auto_on)
                {
                    if (motor_state != 1) relay_on();
                }
            }
            else
            {
                ESP_LOGW(TAG, "AUTO CONTROL IS OFF");
            }
        }
    }
}

void control_relay(int motor_control)
{
    gpio_set_level(RELAY_GPIO, motor_control ? 1 : 0);
    ESP_LOGI(TAG, "relay %s (applied from database)", motor_control ? "on" : "off");
    trigger_heartbeat_now();
}

// update_control_state_from_esp32() is a blocking HTTPS PATCH, same as
// send_data_to_supabase() above. relay_on()/relay_off() run inline on task_rx()
// (called from process_lora_data() right after the telemetry ACK goes out),
// so calling it directly here is exactly the blocking call that was eating
// the sender's log-dump burst: the sender starts hammering chunk 0 the
// instant it decrypts the ACK, and while task_rx() is stuck in this PATCH it
// isn't calling lora_receive()/lora_received() at all.
typedef struct { int state; } control_state_update_arg_t;

static void update_control_state_from_esp32_task(void *param) {
    control_state_update_arg_t *arg = (control_state_update_arg_t *)param;
    int state = arg->state;
    free(arg);
    if (g_net_crypto_mutex) xSemaphoreTake(g_net_crypto_mutex, portMAX_DELAY);
    update_control_state_from_esp32(state);
    if (g_net_crypto_mutex) xSemaphoreGive(g_net_crypto_mutex);
    vTaskDelete(NULL);
}

static void update_control_state_from_esp32_async(int state) {
    control_state_update_arg_t *arg = malloc(sizeof(*arg));
    if (!arg) {
        update_control_state_from_esp32(state);
        return;
    }
    arg->state = state;
    if (xTaskCreatePinnedToCore(update_control_state_from_esp32_task, "relay_state_up", 8192, arg, 3, NULL, 0) != pdPASS) {
        free(arg);
        ESP_LOGE(TAG, "Failed to spawn relay state upload task, uploading inline (will delay next LoRa RX).");
        update_control_state_from_esp32(state);
    }
}

void relay_on()
{
    gpio_set_level(RELAY_GPIO, 1);
    ESP_LOGI(TAG, "relay on");
    // Update the local mirror before the Supabase write completes a round trip
    // through Realtime, and stamp the time of this command (see
    // RELAY_ECHO_IGNORE_WINDOW_US in utils.h) so a slow/delayed echo of this
    // exact write can't be mistaken for a fresh external one later.
    extern int motor_state;
    extern int prev_motor_state;
    motor_state = 1;
    prev_motor_state = 1;
    last_local_relay_cmd_time_us = esp_timer_get_time();
    update_control_state_from_esp32_async(1);
}

void relay_off()
{
    gpio_set_level(RELAY_GPIO, 0);
    ESP_LOGI(TAG, "relay off");
    extern int motor_state;
    extern int prev_motor_state;
    motor_state = 0;
    prev_motor_state = 0;
    last_local_relay_cmd_time_us = esp_timer_get_time();
    update_control_state_from_esp32_async(0);
}

void load_bindings_from_nvs()
{
    nvs_handle_t my_handle;
    esp_err_t err = nvs_open("storage", NVS_READONLY, &my_handle);
    if (err == ESP_OK) {
        size_t required_size = sizeof(binding_table_t);
        err = nvs_get_blob(my_handle, "bindings", &g_binding_table, &required_size);
        nvs_close(my_handle);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Loaded %d LoRa bindings from NVS.", (int)g_binding_table.count);
            for (int i = 0; i < g_binding_table.count; i++) {
                ESP_LOGI(TAG, "Binding [%d]: MAC %02X:%02X:%02X:%02X:%02X:%02X, Passcode: %s, Seq: %lu",
                         i,
                         g_binding_table.entries[i].mac[0],
                         g_binding_table.entries[i].mac[1],
                         g_binding_table.entries[i].mac[2],
                         g_binding_table.entries[i].mac[3],
                         g_binding_table.entries[i].mac[4],
                         g_binding_table.entries[i].mac[5],
                         g_binding_table.entries[i].passcode,
                         (unsigned long)g_binding_table.entries[i].last_seq_num);
            }
            return;
        }
    }
    // If not found or error, initialize to empty
    g_binding_table.count = 0;
    ESP_LOGI(TAG, "No LoRa bindings found in NVS. Starting empty.");
}

void save_bindings_to_nvs()
{
    nvs_handle_t my_handle;
    esp_err_t err = nvs_open("storage", NVS_READWRITE, &my_handle);
    if (err == ESP_OK) {
        err = nvs_set_blob(my_handle, "bindings", &g_binding_table, sizeof(binding_table_t));
        if (err == ESP_OK) {
            err = nvs_commit(my_handle);
            if (err == ESP_OK) {
                ESP_LOGI(TAG, "Successfully saved %d bindings to NVS.", (int)g_binding_table.count);
            } else {
                ESP_LOGE(TAG, "Failed to commit NVS write: %s", esp_err_to_name(err));
            }
        } else {
            ESP_LOGE(TAG, "Failed to write bindings blob to NVS: %s", esp_err_to_name(err));
        }
        nvs_close(my_handle);
    } else {
        ESP_LOGE(TAG, "Failed to open NVS namespace: %s", esp_err_to_name(err));
    }
}

bool is_sender_authorized(const uint8_t *mac)
{
    for (int i = 0; i < g_binding_table.count; i++) {
        if (memcmp(g_binding_table.entries[i].mac, mac, 6) == 0) {
            return true;
        }
    }
    return false;
}

void load_schedules_from_nvs(void)
{
    nvs_handle_t my_handle;
    esp_err_t err = nvs_open("storage", NVS_READONLY, &my_handle);
    if (err == ESP_OK) {
        size_t required_size = sizeof(schedule_table_t);
        err = nvs_get_blob(my_handle, "schedules", &g_schedule_table, &required_size);
        nvs_close(my_handle);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Loaded %d schedule(s) from NVS.", (int)g_schedule_table.count);
            return;
        }
    }
    g_schedule_table.count = 0;
    ESP_LOGI(TAG, "No schedules found in NVS. Starting empty.");
}

void save_schedules_to_nvs(void)
{
    nvs_handle_t my_handle;
    esp_err_t err = nvs_open("storage", NVS_READWRITE, &my_handle);
    if (err == ESP_OK) {
        err = nvs_set_blob(my_handle, "schedules", &g_schedule_table, sizeof(schedule_table_t));
        if (err == ESP_OK) {
            err = nvs_commit(my_handle);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Failed to commit schedules NVS write: %s", esp_err_to_name(err));
            }
        } else {
            ESP_LOGE(TAG, "Failed to write schedules blob to NVS: %s", esp_err_to_name(err));
        }
        nvs_close(my_handle);
    }
}

// Evaluates the locally-cached schedule list against the receiver's own wall
// clock (set once via SNTP, then free-running off the local crystal even
// with zero internet -- see initialize_sntp()) and drives the relay
// directly. This is the whole point of caching schedules in NVS instead of
// only checking them against a live Supabase query: as long as the receiver
// synced its schedule list and clock at least once since boot, scheduled
// on/off actions keep firing with no cloud round trip at the moment they're
// due. Called once a second from device_control_task()'s main loop, so each
// schedule can only match its "HH:MM" window for a handful of ticks --
// last_fired_yday is what stops it from re-firing on every one of those ticks.
void check_schedules(void)
{
    time_t now_epoch;
    struct tm timeinfo;
    time(&now_epoch);
    localtime_r(&now_epoch, &timeinfo);
    if (timeinfo.tm_year <= 120) {
        return; // Clock never synced yet (no internet since boot) -- nothing we can safely compare against.
    }

    char current_time[6];
    snprintf(current_time, sizeof(current_time), "%02d:%02d", timeinfo.tm_hour, timeinfo.tm_min);
    int yday = timeinfo.tm_yday;

    extern int motor_state;
    bool changed = false;

    for (int i = 0; i < g_schedule_table.count; i++) {
        schedule_entry_t *sch = &g_schedule_table.entries[i];

        bool is_once = (strcmp(sch->repeat, "once") == 0);
        if (is_once && sch->last_fired_yday != -1) continue;       // 'once' schedule already fired, ever
        if (!is_once && sch->last_fired_yday == yday) continue;    // 'daily' schedule already fired today
        if (strcmp(sch->time, current_time) != 0) continue;

        bool turn_on = (strcmp(sch->action, "on") == 0);
        ESP_LOGI(TAG, "Schedule fired locally: id=%lld time=%s action=%s repeat=%s",
                 (long long)sch->id, sch->time, sch->action, sch->repeat);

        if (turn_on) {
            if (motor_state != 1) relay_on();
        } else {
            if (motor_state != 0) relay_off();
        }

        sch->last_fired_yday = is_once ? 9999 : yday;
        changed = true;

        if (is_once) {
            // Best-effort: tell Supabase this one-time schedule is done so the
            // app's list reflects it. If we're offline right now, the local
            // last_fired_yday=9999 marker above (preserved across future
            // syncs, see sync_schedules_from_supabase()) is what actually
            // prevents it from firing again -- this call is just bookkeeping.
            extern void disable_schedule_in_supabase(int64_t schedule_id);
            disable_schedule_in_supabase(sch->id);
        }
    }

    if (changed) {
        save_schedules_to_nvs();
    }
}