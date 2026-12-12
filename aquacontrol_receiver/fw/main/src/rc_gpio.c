#include "rc_gpio.h"
#include <stdio.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "utils.h"
#include "supabase.h"
#include "provisioning.h"

static const char *TAG_GPIO = "RC_GPIO";
static QueueHandle_t gpio_evt_queue = NULL;
static int relay_state = 0;  // 0 = OFF, 1 = ON
static esp_timer_handle_t reprov_hold_timer = NULL;
// The physical momentary pushbutton on SWITCH_GPIO chatters well past the
// 50ms settle delay below -- real-world presses on this switch were seen
// generating several distinct, cleanly-settled LOW reads 50-200ms apart
// (each its own queued interrupt), toggling the relay multiple times for
// one press. A flat cooldown since the last ACCEPTED toggle (independent of
// how many queued events arrive) is what actually fixes that, since each
// bounce is a genuine falling edge, not just a dirty read the settle delay
// could catch.
static int64_t last_switch_toggle_us = 0;
#define SWITCH_DEBOUNCE_US (300 * 1000)

// Fires once REPROV_GPIO has been held continuously for REPROV_HOLD_MS.
// Double-checks the pin is still actually held (not just that the timer
// wasn't cancelled in time) before doing anything. The actual reset is
// trigger_reprovision_reset() (provisioning.c) -- see there for why it
// acts directly instead of deferring to a Wi-Fi event.
static void reprov_hold_timer_callback(void *arg) {
    if (gpio_get_level(REPROV_GPIO) == 0) {
        ESP_LOGW(TAG_GPIO, "ReProv button held for %dms. Triggering provisioning reset...", REPROV_HOLD_MS);
        // Acts directly instead of deferring to a future
        // WIFI_EVENT_STA_DISCONNECTED -- that event never arrives while
        // already sitting in provisioning/SoftAP mode (no known AP to
        // retry), which silently stranded the button there before.
        trigger_reprovision_reset();
    }
}
// ISR handler - push GPIO number to queue
static void IRAM_ATTR gpio_isr_handler(void* arg) {
    uint32_t gpio_num = (uint32_t) arg;
    xQueueSendFromISR(gpio_evt_queue, &gpio_num, NULL);
}

// Task to handle GPIO interrupts from queue
static void gpio_event_task(void* arg) {
    uint32_t io_num;
    while (1) {
        if (xQueueReceive(gpio_evt_queue, &io_num, portMAX_DELAY)) {
            // Collapse a burst of same-pin events (the ISR queues one per
            // edge, with no rate limit -- a chattering/arcing contact can
            // dump many within a few ms) into just the latest one, instead
            // of draining them one at a time with a fresh 50ms delay each,
            // which otherwise replays stale, already-settled reads for
            // hundreds of ms after the real transition (every "level: 1"
            // entry 50ms apart in a long trail is just this backlog
            // draining, not the switch actually bouncing that whole time).
            // A different pin's event is pushed back to the front instead
            // of being silently dropped -- it gets its own full pass next
            // iteration.
            uint32_t pending;
            while (xQueueReceive(gpio_evt_queue, &pending, 0) == pdTRUE) {
                if (pending == io_num) {
                    continue; // same pin still bouncing -- only the latest matters
                }
                xQueueSendToFront(gpio_evt_queue, &pending, 0);
                break;
            }

            // Small debounce delay (optional)
            vTaskDelay(pdMS_TO_TICKS(50));

            int level = gpio_get_level(io_num);
            ESP_LOGI(TAG_GPIO, "GPIO[%" PRIu32 "] interrupt, level: %d", io_num, level);

            // Trigger only on falling edge (switch press if using pull-up)
            if (level == 0 && io_num == SWITCH_GPIO) {
                int64_t now_us = esp_timer_get_time();
                if (now_us - last_switch_toggle_us < SWITCH_DEBOUNCE_US) {
                    ESP_LOGI(TAG_GPIO, "Switch press ignored (debounce, %lldms since last toggle)",
                             (long long)((now_us - last_switch_toggle_us) / 1000));
                } else {
                    last_switch_toggle_us = now_us;
                    relay_state = !relay_state;
                    gpio_set_level(RELAY_GPIO, relay_state);
                    ESP_LOGI(TAG_GPIO, "Relay toggled to: %d", relay_state);

                    extern int motor_state;
                    extern int prev_motor_state;
                    motor_state = relay_state;
                    prev_motor_state = relay_state;

                    update_control_state_from_esp32(relay_state);
                }
            }

            // Auto Mode switch: unlike the momentary relay switch above, this
            // is a persistent-position SPDT toggle, so Auto Mode is set
            // directly from whichever way it's currently flipped rather than
            // toggled on an edge -- it stays correct across every interrupt,
            // including spurious bounce, and still matches reality after a
            // reboot (see the initial read in setup_gpios() below).
            if (io_num == AUTO_SWITCH_GPIO) {
                extern int auto_control;
                int new_auto_control = (level == 0) ? 1 : 0;
                if (new_auto_control != auto_control) {
                    auto_control = new_auto_control;
                    ESP_LOGI(TAG_GPIO, "Auto Mode switch -> %d", auto_control);
                    update_auto_control_state_from_esp32(auto_control);
                }
            }

            // ReProv button: start a hold timer on press, cancel it if
            // released early. The timer callback itself re-checks the pin
            // level before acting, so a press that's released just as the
            // timer fires still can't trigger a false reset.
            if (io_num == REPROV_GPIO) {
                if (level == 0) {
                    ESP_LOGI(TAG_GPIO, "ReProv button pressed, hold for %dms to reset provisioning", REPROV_HOLD_MS);
                    esp_timer_start_once(reprov_hold_timer, (uint64_t)REPROV_HOLD_MS * 1000ULL);
                } else {
                    esp_timer_stop(reprov_hold_timer); // no-op if not running
                }
            }
        }
    }
}

void setup_gpios(void) {
    // Configure Relay GPIO (output)
    gpio_config_t io_conf = {
        .intr_type = GPIO_INTR_DISABLE,
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = (1ULL << RELAY_GPIO),
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .pull_up_en = GPIO_PULLUP_DISABLE,
    };
    gpio_config(&io_conf);

    // Set relay initially OFF
    gpio_set_level(RELAY_GPIO, 0);
    relay_state = 0;

    // Configure Switch GPIO (input with interrupt)
    io_conf.intr_type = GPIO_INTR_ANYEDGE;
    io_conf.mode = GPIO_MODE_INPUT;
    io_conf.pin_bit_mask = (1ULL << SWITCH_GPIO);
    io_conf.pull_up_en = GPIO_PULLUP_ENABLE;
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_config(&io_conf);

    // Configure Auto Mode toggle switch GPIO (input with interrupt)
    io_conf.intr_type = GPIO_INTR_ANYEDGE;
    io_conf.mode = GPIO_MODE_INPUT;
    io_conf.pin_bit_mask = (1ULL << AUTO_SWITCH_GPIO);
    io_conf.pull_up_en = GPIO_PULLUP_ENABLE;
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_config(&io_conf);

    // Apply whatever position it's resting in right now, so Auto Mode
    // matches the physical switch immediately on boot instead of waiting
    // for the next flip. Supabase sync (if online) happens the same way a
    // later flip does.
    {
        extern int auto_control;
        auto_control = (gpio_get_level(AUTO_SWITCH_GPIO) == 0) ? 1 : 0;
        ESP_LOGI(TAG_GPIO, "Auto Mode switch initial position -> %d", auto_control);
        update_auto_control_state_from_esp32(auto_control);
    }

    // Configure ReProv GPIO (input with interrupt, separate physical
    // button from the manual on/off switch above)
    io_conf.intr_type = GPIO_INTR_ANYEDGE;
    io_conf.mode = GPIO_MODE_INPUT;
    io_conf.pin_bit_mask = (1ULL << REPROV_GPIO);
    io_conf.pull_up_en = GPIO_PULLUP_ENABLE;
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_config(&io_conf);

    const esp_timer_create_args_t reprov_timer_args = {
        .callback = &reprov_hold_timer_callback,
        .name = "reprov_hold",
    };
    esp_timer_create(&reprov_timer_args, &reprov_hold_timer);

    // Create queue for ISR events
    gpio_evt_queue = xQueueCreate(10, sizeof(uint32_t));

    // Start task to process GPIO events
    xTaskCreate(gpio_event_task, "gpio_event_task", 8192, NULL, 10, NULL);

    // Install ISR service and attach handlers
    gpio_install_isr_service(0);
    gpio_isr_handler_add(SWITCH_GPIO, gpio_isr_handler, (void*) SWITCH_GPIO);
    gpio_isr_handler_add(AUTO_SWITCH_GPIO, gpio_isr_handler, (void*) AUTO_SWITCH_GPIO);
    gpio_isr_handler_add(REPROV_GPIO, gpio_isr_handler, (void*) REPROV_GPIO);

    ESP_LOGI(TAG_GPIO, "GPIOs initialized: Relay = GPIO%d, Switch = GPIO%d, AutoSwitch = GPIO%d, ReProv = GPIO%d",
             RELAY_GPIO, SWITCH_GPIO, AUTO_SWITCH_GPIO, REPROV_GPIO);
}
