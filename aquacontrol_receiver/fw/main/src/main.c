#include "main.h"
#include "crash_report.h"
#include "error_report.h"
#include "log_retention.h"
#include "ota.h"
#include "ota_selftest.h"
#include "supabase.h"
#include "wifi.h"
#include "zt_lora.h"

#define TAG_1 "Provisoning"
#define TAG_INFO "Provisoning"

struct timeval tv;
extern float ultrasonic_data;
extern uint32_t tick;

const char *G_REBOOT_REASON_STR = NULL;

void app_main() {
  // Determine reboot reason
  esp_reset_reason_t reason = esp_reset_reason();
  switch (reason) {
  case ESP_RST_POWERON:    G_REBOOT_REASON_STR = "PowerOn";             break;
  case ESP_RST_EXT:        G_REBOOT_REASON_STR = "ExternalReset";       break;
  case ESP_RST_SW:         G_REBOOT_REASON_STR = "SoftwareReset";       break;
  case ESP_RST_PANIC:      G_REBOOT_REASON_STR = "Panic";               break;
  case ESP_RST_INT_WDT:    G_REBOOT_REASON_STR = "InterruptWatchdog";   break;
  case ESP_RST_TASK_WDT:   G_REBOOT_REASON_STR = "TaskWatchdog";        break;
  case ESP_RST_WDT:        G_REBOOT_REASON_STR = "OtherWatchdog";       break;
  case ESP_RST_DEEPSLEEP:  G_REBOOT_REASON_STR = "DeepSleep";           break;
  case ESP_RST_BROWNOUT:   G_REBOOT_REASON_STR = "Brownout";            break;
  case ESP_RST_SDIO:       G_REBOOT_REASON_STR = "SDIO";                break;
  default:                 G_REBOOT_REASON_STR = "Unknown";             break;
  }

  // Before anything else spawns a task that might use it.
  net_crypto_mutex_init();

  // Initialize NVS flash before anything that reads/writes it (e.g. LoRa
  // bindings below), so recovery from flash does not depend on Wi-Fi/
  // connect_wifi() having run first.
  esp_err_t nvs_ret = nvs_flash_init();
  if (nvs_ret == ESP_ERR_NVS_NO_FREE_PAGES || nvs_ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    nvs_ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(nvs_ret);

  // Start log retention + the error-report hook as early as possible so
  // boot-time logging gets captured too (pullable later from Supabase
  // Storage without needing to be physically at the device).
  log_retention_init();
  error_report_init();

  // Initialize OTA rollback self-test
  ota_selftest_init();

  print_system_memory_status();
  setup_gpios();

  // Peripherals successfully initialized
  ota_selftest_set_peripherals_ok(true);

  load_bindings_from_nvs();
  load_schedules_from_nvs();
  connect_wifi();

  // Network checks: run self-test network checks
  ota_selftest_run_network_checks();
  if (supabase_is_online()) {
    crash_report_check_and_upload();
    read_control_state_from_supabase();
  } else {
    ESP_LOGW(
        "MAIN",
        "Offline: skipping initial crash reporting and configuration fetch");
  }
  initialize_sntp();
  initialise_lora();
  // device_control_task runs at priority 6 -- higher than task_rx's 5 -- so
  // if left unpinned it can land on the same core as task_rx and preempt it
  // outright for as long as it runs, regardless of the off-task fixes above.
  // Pinned to core 0 so it can never contend with task_rx on core 1.
  xTaskCreatePinnedToCore(&device_control_task, "Device Control Task", 16384,
                          NULL, 6, NULL, 0);
  // Pinned to core 1 (away from core 0, where ESP-IDF's WiFi/LWIP stack and
  // our own heartbeat/control/sensor tasks all run their TLS calls) so the
  // radio-critical loop isn't preempted by that activity. Even after moving
  // the known-slow Supabase/NVS calls off task_rx, bursts of short (~100-800ms)
  // stalls were still observed landing on core 0 whenever those tasks ran
  // concurrently, which was enough to make the sender miss its 400ms ACK
  // window for a log-dump chunk.
  xTaskCreatePinnedToCore(&task_rx, "RX", 16384, NULL, 5, NULL, 1);
  xTaskCreatePinnedToCore(&supabase_heartbeat_task, "Supabase Heartbeat Task",
                          16384, NULL, 3, &heartbeat_task_handle, 0);
}

void print_system_memory_status() {
  ESP_LOGI(TAG_INFO, "========== Chip Information =====================================================");
  esp_chip_info_t chip_info;
  esp_chip_info(&chip_info);
  const char *chip_model;
  switch (chip_info.model) {
  case CHIP_ESP32:      chip_model = "ESP32";     break;
  case CHIP_ESP32S2:    chip_model = "ESP32-S2";  break;
  case CHIP_ESP32S3:    chip_model = "ESP32-S3";  break;
  case CHIP_ESP32C3:    chip_model = "ESP32-C3";  break;
  case CHIP_ESP32H2:    chip_model = "ESP32-H2";  break;
  default:              chip_model = "Unknown";   break;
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
  ESP_LOGI(TAG_INFO, "========== Program Version ============================================");
  ESP_LOGI(TAG_INFO, "[APP] Name: %s", app_desc->project_name);

  ESP_LOGI(TAG_INFO, "[APP] Version: %s", APP_VERSION);
  ESP_LOGI(TAG_INFO, "[APP] Compile Date: %s", app_desc->date);
  ESP_LOGI(TAG_INFO, "[APP] Compile Time: %s", app_desc->time);
  ESP_LOGI(TAG_INFO, "========== Heap Information ===========================================");
  ESP_LOGI(TAG_INFO, "Total free heap: %lu bytes",
           (unsigned long)heap_caps_get_free_size(MALLOC_CAP_DEFAULT));
  ESP_LOGI(TAG_INFO, "Minimum free heap since boot: %lu bytes",
           (unsigned long)heap_caps_get_minimum_free_size(MALLOC_CAP_DEFAULT));
  ESP_LOGI(TAG_INFO, "Internal RAM free: %lu bytes",
           (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));

  ESP_LOGI(TAG_INFO, "========== Stack Information =========================================");
  ESP_LOGI(TAG_INFO, "Current task stack high water mark: %lu bytes",
           (unsigned long)uxTaskGetStackHighWaterMark(NULL));

  ESP_LOGI(TAG_INFO, "========== Flash Partition Information ================================");
  const esp_partition_t *part = esp_partition_find_first(
      ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, NULL);
  if (part != NULL) {
    ESP_LOGI(TAG_INFO, "App partition size: %lu bytes",
             (unsigned long)part->size);
  } else {
    ESP_LOGI(TAG_INFO, "App partition not found!");
  }

  ESP_LOGI(TAG_INFO, "=======================================================================");
}