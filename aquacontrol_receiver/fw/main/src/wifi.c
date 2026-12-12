#include "wifi.h"

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_netif.h"
#include <sys/time.h>

// Define a local TAG for this file for logging
static const char *TAG_WIFI = "WIFI_MANAGER";

// These are now internal to this file
const int WIFI_CONNECTED_EVENT = BIT0;
EventGroupHandle_t wifi_event_group;

void connect_wifi()
{
    bool provision_status = false;
    /* Initialize NVS partition */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* NVS partition was truncated
         * and needs to be erased */
        ESP_ERROR_CHECK(nvs_flash_erase());

        /* Retry nvs_flash_init */
        ESP_ERROR_CHECK(nvs_flash_init());
    }
    wifi_init();

    provision_status = provisioning_init();

    /* If device is not yet provisioned start provisioning service */
    if (!provision_status) {
        do_provisioning();
        /* Don't block here: provisioning (and the user bringing a phone
         * onto the SoftAP to send credentials) can take an unbounded time.
         * Blocking app_main() here previously froze LoRa/relay control for
         * the entire duration. Return immediately and let the rest of
         * app_main() start up normally; WIFI_CONNECTED_EVENT is set later
         * by prov_event_handler() once provisioning completes and an IP is
         * acquired, and supabase_is_online() picks that up dynamically. */
        return;
    } else {
        ESP_LOGI(TAG_WIFI, "Already provisioned, starting Wi-Fi STA");
        /* We don't need the manager as device is already provisioned,
         * so let's release it's resources */
        wifi_prov_mgr_deinit();
        /* Start Wi-Fi station */
        wifi_init_sta();
        /* Wait for Wi-Fi connection */
        ESP_LOGI(TAG_WIFI,"WAITING FOR WIFI_CONNECTED_EVENT");
        xEventGroupWaitBits(wifi_event_group, WIFI_CONNECTED_EVENT, false, true, WIFI_CONNECTED_EVENT_TIMEOUT);
    }
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    int netif_retries = 50; // 5 seconds max wait for netif to initialize
    while ((netif == NULL || !esp_netif_is_netif_up(netif)) && netif_retries-- > 0) {
        vTaskDelay(100 / portTICK_PERIOD_MS);
        netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    }

    if (netif != NULL && esp_netif_is_netif_up(netif)) {
        ESP_LOGI(TAG_WIFI, "Waiting up to 10 seconds for IP address from DHCP...");
        EventBits_t bits = xEventGroupWaitBits(wifi_event_group, WIFI_CONNECTED_EVENT, false, true, 10000 / portTICK_PERIOD_MS);
        if (bits & WIFI_CONNECTED_EVENT) {
            ESP_LOGI(TAG_WIFI, "IP address acquired! Proceeding with online application setup.");
        } else {
            ESP_LOGW(TAG_WIFI, "DHCP IP acquisition timed out. Proceeding in offline mode.");
        }
    } else {
        ESP_LOGW(TAG_WIFI, "Wi-Fi interface not ready. Proceeding in offline mode.");
    }
}

void wifi_init_sta(void)
{
    /* Start Wi-Fi in station mode */
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
}

void wifi_init(void)
{
    /* Initialize TCP/IP */
    ESP_ERROR_CHECK(esp_netif_init());

    /* Initialize the event loop */
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    wifi_event_group = xEventGroupCreate();

    /* Register our event handler for Wi-Fi, IP and Provisioning related events */
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_PROV_EVENT, ESP_EVENT_ANY_ID, &prov_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(PROTOCOMM_SECURITY_SESSION_EVENT, ESP_EVENT_ANY_ID, &prov_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &prov_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &prov_event_handler, NULL));

    /* Initialize Wi-Fi including netif with default config */
    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
}

bool supabase_is_online(void)
{
    if (wifi_event_group == NULL) return false;
    EventBits_t bits = xEventGroupGetBits(wifi_event_group);
    return (bits & WIFI_CONNECTED_EVENT) != 0;
}