#ifndef __UTILS_H__
#define __UTILS_H__

#include <stdint.h>
#include <esp_log.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

// Serializes the off-task Supabase/HTTPS calls spawned from task_rx's packet
// handling (see send_data_to_supabase_async() and the similar xTaskCreate
// call sites in zt_lora.c). Those calls run off task_rx's own stack, but
// their mbedTLS AES/SHA operations still contend with task_rx's own LoRa
// AES-GCM for the single shared hardware crypto lock (esp_crypto_sha_aes_lock
// in ESP-IDF) -- several of them firing at once off the same telemetry
// packet was enough to queue task_rx behind multiple TLS handshakes/record
// crypto operations, each adding tens of ms, during exactly the window a
// log-dump chunk's ACK has to go out in. Limiting them to one at a time
// bounds that queue to a single other user of the lock.
extern SemaphoreHandle_t g_net_crypto_mutex;
void net_crypto_mutex_init(void);

extern char *TAG;
// Declare variables, do NOT define them here
extern float ultrasonic_data;
extern uint32_t tick;
extern int water_level_percent_int;

#include <stdbool.h>

extern int64_t last_lora_recv_time_ms;
#define LORA_FAILSAFE_TIMEOUT_MS (400 * 1000) // 5 minutes + 100s buffer

// Timestamp (esp_timer_get_time(), us) of the last time relay_on()/relay_off()
// issued a motor_state write -- lets the Realtime handler recognize a
// just-arrived motor_state change as its own stale echo (Supabase PATCH +
// Realtime round trip has been observed taking 10s+) rather than a fresh
// external command, so a delayed echo of an already-superseded write can't
// fight the receiver's own newer auto-control decision and chatter the relay.
extern int64_t last_local_relay_cmd_time_us;
#define RELAY_ECHO_IGNORE_WINDOW_US (20 * 1000000LL) // 20 seconds

#define MAX_BINDINGS 8

typedef struct __attribute__((packed)) {
    uint8_t mac[6];
    char passcode[8];
    uint32_t last_seq_num;
} sender_binding_t;

typedef struct __attribute__((packed)) {
    int32_t count;
    sender_binding_t entries[MAX_BINDINGS];
} binding_table_t;

extern binding_table_t g_binding_table;

void load_bindings_from_nvs();
void save_bindings_to_nvs();
bool is_sender_authorized(const uint8_t *mac);

#define MAX_SCHEDULES 16

// last_fired_yday tracks whether/when this schedule last fired so
// check_schedules() (runs every second against the local wall clock, no
// network needed) only acts on it once per matching minute:
// -1          = never fired
// 0..365      = day-of-year it last fired on ('daily' schedules re-arm once
//               the day-of-year no longer matches, i.e. the next day)
// 9999        = a 'once' schedule that has already fired -- permanently done
//               until the user creates a new schedule or re-enables it.
typedef struct __attribute__((packed)) {
    int64_t id;
    char time[6];    // "HH:MM"
    char action[4];  // "on" or "off"
    char repeat[6];  // "daily" or "once"
    int16_t last_fired_yday;
} schedule_entry_t;

typedef struct __attribute__((packed)) {
    int32_t count;
    schedule_entry_t entries[MAX_SCHEDULES];
} schedule_table_t;

extern schedule_table_t g_schedule_table;

void load_schedules_from_nvs(void);
void save_schedules_to_nvs(void);
void check_schedules(void);

extern int rx_battery_percent;
extern float rx_solar_voltage;
extern char rx_alert_message[128];

void initialize_sntp(void);

// Function declaration
void process_lora_data(float empty_space, uint8_t battery_percent, uint8_t solar_voltage_x10, bool sender_water_emergency);
void process_gpios();
void relay_on();
void relay_off();
void control_relay(int motor_control);

#endif // __UTILS_H__
