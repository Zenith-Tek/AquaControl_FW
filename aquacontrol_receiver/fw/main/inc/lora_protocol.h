#ifndef __LORA_PROTOCOL_H__
#define __LORA_PROTOCOL_H__

#include <stdint.h>

#define SENDER_FW_VERSION_MAJOR 2
#define SENDER_FW_VERSION_MINOR 2

// Why calculate_sleep_duration() picked next_wake_sec -- lets the receiver
// (and the dashboard) show not just the interval but the reason for it.
#define WAKE_REASON_LOW_BATTERY_EMERGENCY 0  // batt < 10%, fixed 12h sleep
#define WAKE_REASON_LINK_DOWN_EMERGENCY    1  // missed ACKs + tank critically high
#define WAKE_REASON_LINK_DOWN              2  // missed ACKs, tank normal
#define WAKE_REASON_SENSOR_FAIL            3  // ultrasonic read failed
#define WAKE_REASON_FILLING_NEAR_FULL      4  // motor on, water > 80%
#define WAKE_REASON_FILLING_CAUTION        5  // motor on, 70-80%
#define WAKE_REASON_FILLING_NORMAL         6  // motor on, <= 70%
#define WAKE_REASON_SAFETY_CEILING         7  // motor off, water >= 80%
#define WAKE_REASON_IDLE_AUTO_ON           8  // motor off, water < 80%, auto control on
#define WAKE_REASON_IDLE_AUTO_OFF          9  // motor off, water < 80%, auto control off
#define WAKE_REASON_UNKNOWN              0xFF // sender firmware too old to report one

// Plaintext data that gets encrypted
typedef struct __attribute__((packed)) {
    float distance_cm;
    uint8_t battery_percent;
    uint8_t solar_voltage_x10;
    uint8_t flags;
    uint8_t fw_version_major;
    uint8_t fw_version_minor;
    uint16_t battery_voltage_mv; // Raw battery voltage in millivolts
    uint16_t next_wake_sec;      // Predicted seconds until next transmission
    uint8_t wake_reason;         // WAKE_REASON_* -- why next_wake_sec is what it is
    // Only meaningful when flags' reboot-reason bits (see zt_lora.c) are
    // nonzero -- i.e. this wake follows a crash. Zero/empty otherwise.
    uint32_t crash_fault_pc;    // Core dump's exception PC, 0 = unavailable
    char crash_task[8];         // Crashed task name, truncated, NUL-padded
} secure_payload_t;

// The complete physical LoRa packet structure (50 bytes)
typedef struct __attribute__((packed)) {
    // --- Plaintext Header / AAD (16 bytes) ---
    uint8_t src_mac[6];
    uint8_t dest_mac[6];
    uint32_t seq_num;

    // --- Crypto Metadata (28 bytes) ---
    uint8_t iv[12];
    uint8_t tag[16];

    // --- Ciphertext (6 bytes) ---
    uint8_t ciphertext[sizeof(secure_payload_t)];
} secure_lora_packet_t;

// Legacy (pre-wake_reason) sensor payload/packet layout -- identical to
// secure_payload_t/secure_lora_packet_t above minus the single wake_reason
// byte. Sender firmware v2.3 and earlier (anything built before this field
// existed) still sends exactly this shape. Keeping both sizes recognized
// here means the receiver and sender no longer have to be flashed in
// lockstep for this field: an old sender just gets WAKE_REASON_UNKNOWN
// until it's eventually reflashed, instead of every one of its packets
// silently failing the length check (see task_rx() in zt_lora.c).
typedef struct __attribute__((packed)) {
    float distance_cm;
    uint8_t battery_percent;
    uint8_t solar_voltage_x10;
    uint8_t flags;
    uint8_t fw_version_major;
    uint8_t fw_version_minor;
    uint16_t battery_voltage_mv;
    uint16_t next_wake_sec;
    uint32_t crash_fault_pc;
    char crash_task[8];
} secure_payload_legacy_t;

typedef struct __attribute__((packed)) {
    uint8_t src_mac[6];
    uint8_t dest_mac[6];
    uint32_t seq_num;

    uint8_t iv[12];
    uint8_t tag[16];

    uint8_t ciphertext[sizeof(secure_payload_legacy_t)];
} secure_lora_packet_legacy_t;

// ACK payload sent from Receiver to Sender (4 bytes)
typedef struct __attribute__((packed)) {
    uint8_t motor_state;            // 0 = OFF, 1 = ON
    uint8_t auto_control_enabled;   // 0 = OFF, 1 = ON
    uint8_t flags;                  // Bit 0: BLE Enable, Bit 1: Full Debug,
                                     // Bit 2: Log Debug, Bit 3: Log Dump Request,
                                     // Bit 4: LoRa FW Update Incoming (see below)
    uint8_t tank_height_cm;         // Real configured tank height (0 = unknown, keep sender default)
} secure_ack_payload_t;

// Tells the sender to stay awake after this ACK instead of sleeping -- a
// secure_fw_chunk_packet_t burst is about to follow (see lora_relay_ota
// below).
#define ACK_FLAG_FW_UPDATE_INCOMING 0x10

// Tells the sender this cycle's distance reading looked suspicious (a
// near-zero spike, almost always an ultrasonic echo glitch rather than a
// genuinely full tank) -- skip sleeping and immediately measure + send
// again instead, so the receiver can confirm it over several consecutive
// reads before acting on it.
#define ACK_FLAG_RESEND_NOW 0x20

// The complete physical ACK packet structure (46 bytes)
typedef struct __attribute__((packed)) {
    // --- Plaintext Header / AAD (16 bytes) ---
    uint8_t src_mac[6];
    uint8_t dest_mac[6];
    uint32_t seq_num;

    // --- Crypto Metadata (28 bytes) ---
    uint8_t iv[12];
    uint8_t tag[16];

    // --- Ciphertext (2 bytes) ---
    uint8_t ciphertext[sizeof(secure_ack_payload_t)];
} secure_ack_packet_t;

// --- On-demand sender log dump (triggered by ack flags bit 0x08) ---
// Sent sender -> receiver as a burst of small packets once, right after the
// ack that requested it, instead of going to sleep. Distinguished from
// secure_lora_packet_t/secure_ack_packet_t purely by its distinct wire size
// (same disambiguation-by-length the other two packet types already use).
#define LOG_CHUNK_DATA_MAX 24

typedef struct __attribute__((packed)) {
    uint16_t chunk_index;   // 0-based
    uint16_t chunk_count;   // total chunks in this transfer; 0 = "nothing retained"
    uint32_t total_bytes;   // exact total size of the full dump, repeated in every chunk
    uint8_t  len;            // valid bytes in data[] (last chunk may be partial)
    uint8_t  data[LOG_CHUNK_DATA_MAX];
} secure_log_chunk_payload_t;

typedef struct __attribute__((packed)) {
    uint8_t src_mac[6];
    uint8_t dest_mac[6];
    uint32_t seq_num;

    uint8_t iv[12];
    uint8_t tag[16];

    uint8_t ciphertext[sizeof(secure_log_chunk_payload_t)];
} secure_log_chunk_packet_t;

// --- LoRa sender firmware push: receiver -> sender (reverse direction of
// the log dump burst above). Triggered by ack flags bit
// ACK_FLAG_FW_UPDATE_INCOMING. Disambiguated from every other packet type
// purely by wire size, same scheme as the others.
#define FW_CHUNK_DATA_MAX 96

typedef struct __attribute__((packed)) {
    uint16_t chunk_index;   // 0-based
    uint16_t chunk_count;   // total chunks in this update
    uint32_t total_bytes;   // exact total firmware size, repeated in every chunk
    uint8_t  len;            // valid bytes in data[] (last chunk may be partial)
    uint8_t  data[FW_CHUNK_DATA_MAX];
} secure_fw_chunk_payload_t;

typedef struct __attribute__((packed)) {
    uint8_t src_mac[6];
    uint8_t dest_mac[6];
    uint32_t seq_num;

    uint8_t iv[12];
    uint8_t tag[16];

    uint8_t ciphertext[sizeof(secure_fw_chunk_payload_t)];
} secure_fw_chunk_packet_t;

// Sender -> receiver: tiny per-chunk ack for the firmware push above. Always
// reports what the sender's OTA writer actually expects next (not just an
// echo), so a lost ack self-heals on the next retry instead of needing an
// explicit resend/resync message.
typedef struct __attribute__((packed)) {
    uint16_t next_expected_index;  // chunk index the sender wants next
    uint8_t  status;                // 0 = OK so far, 1 = fatal flash/OTA error (abort push)
} secure_fw_chunk_ack_payload_t;

typedef struct __attribute__((packed)) {
    uint8_t src_mac[6];
    uint8_t dest_mac[6];
    uint32_t seq_num;

    uint8_t iv[12];
    uint8_t tag[16];

    uint8_t ciphertext[sizeof(secure_fw_chunk_ack_payload_t)];
} secure_fw_chunk_ack_packet_t;

#endif
