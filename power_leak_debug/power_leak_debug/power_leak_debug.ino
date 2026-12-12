/*
 * AquaControl Sender - Power Leak Debug Sketch
 * Target: ESP32-C3 (same board as aquacontrol_sender)
 *
 * Purpose:
 *   Standalone Arduino-IDE sketch to manually control the LoRa and
 *   ultrasonic (JSN-SR04T) power-gate MOSFETs via Serial commands, and
 *   to force the chip into deep sleep on demand, so you can clamp a
 *   multimeter/power-profiler on the battery rail and see exactly which
 *   GPIO state line is actually responsible for the ~2.78 mA sleep draw.
 *
 * Pins (copied from fw/main/inc/utils.h):
 *   GPIO9  = LORA_PWR_GPIO   (P-MOSFET gate, ACTIVE LOW = powered ON)
 *   GPIO10 = JSN_PWR_GPIO    (P-MOSFET gate, ACTIVE LOW = powered ON)
 *   GPIO8  = NC on schematic, left floating in production firmware
 *   GPIO2  = NC on schematic, left floating in production firmware
 *
 * Serial commands (115200 baud, newline-terminated):
 *   lora on       - drive GPIO9 LOW  -> LoRa powered ON
 *   lora off      - drive GPIO9 HIGH -> LoRa powered OFF
 *   jsn on        - drive GPIO10 LOW  -> Ultrasonic powered ON
 *   jsn off       - drive GPIO10 HIGH -> Ultrasonic powered OFF
 *   both on       - power on LoRa + JSN
 *   both off      - power off LoRa + JSN
 *   hold on       - enable GPIO pad hold on GPIO9/10 (keeps current state
 *                   latched through deep sleep, same as production fw)
 *   hold off      - disable GPIO pad hold
 *   float89       - reset GPIO8 and GPIO2 to floating input (matches
 *                   production fw's leakage-isolation step)
 *   status        - print current pin levels + hold state
 *   sleep <sec>   - enter deep sleep for <sec> seconds (0 = sleep forever,
 *                   wake only via reset/EN button)
 *   help          - print this command list
 *
 * Debug workflow suggestion:
 *   1. "both off" + "hold on" + "float89"  -> mimics production pre-sleep
 *      state while still awake. Measure current now; this isolates
 *      whether the MCU core/peripherals (not the power-gated rails) are
 *      the leak source.
 *   2. "sleep 30"                           -> actually enters deep sleep
 *      with that same gate configuration. Compare the current reading to
 *      step 1; a big drop confirms deep sleep itself works, a small/no
 *      drop points at brownout detector, LDO quiescent current, or a
 *      floating pin.
 *   3. Toggle "lora on"/"jsn on" individually before step 2 to see which
 *      single rail, if left on, accounts for the extra draw.
 */

#include <Arduino.h>
#include "esp_sleep.h"
#include "driver/gpio.h"

static const gpio_num_t LORA_PWR_GPIO = GPIO_NUM_9;
static const gpio_num_t JSN_PWR_GPIO  = GPIO_NUM_10;
static const gpio_num_t FLOAT_GPIO_A  = GPIO_NUM_8;
static const gpio_num_t FLOAT_GPIO_B  = GPIO_NUM_2;

static bool holdEnabled = false;

void printHelp() {
  Serial.println();
  Serial.println(F("=== AquaControl Power Leak Debug ==="));
  Serial.println(F("  lora on | lora off"));
  Serial.println(F("  jsn on  | jsn off"));
  Serial.println(F("  both on | both off"));
  Serial.println(F("  hold on | hold off"));
  Serial.println(F("  float89"));
  Serial.println(F("  status"));
  Serial.println(F("  sleep <seconds>   (0 = sleep forever, wake via reset/EN)"));
  Serial.println(F("  help"));
  Serial.println();
}

void configurePowerPins() {
  gpio_hold_dis(LORA_PWR_GPIO);
  gpio_hold_dis(JSN_PWR_GPIO);

  gpio_config_t io_conf = {};
  io_conf.mode = GPIO_MODE_OUTPUT;
  io_conf.pin_bit_mask = (1ULL << LORA_PWR_GPIO) | (1ULL << JSN_PWR_GPIO);
  io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
  io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
  io_conf.intr_type = GPIO_INTR_DISABLE;
  gpio_config(&io_conf);
}

void setLoraPower(bool on) {
  gpio_hold_dis(LORA_PWR_GPIO);
  gpio_set_level(LORA_PWR_GPIO, on ? 0 : 1); // active low
  Serial.printf("LoRa power: %s (GPIO9 = %d)\n", on ? "ON" : "OFF", on ? 0 : 1);
  if (holdEnabled) gpio_hold_en(LORA_PWR_GPIO);
}

void setJsnPower(bool on) {
  gpio_hold_dis(JSN_PWR_GPIO);
  gpio_set_level(JSN_PWR_GPIO, on ? 0 : 1); // active low
  Serial.printf("JSN ultrasonic power: %s (GPIO10 = %d)\n", on ? "ON" : "OFF", on ? 0 : 1);
  if (holdEnabled) gpio_hold_en(JSN_PWR_GPIO);
}

void setHold(bool on) {
  holdEnabled = on;
  if (on) {
    gpio_hold_en(LORA_PWR_GPIO);
    gpio_hold_en(JSN_PWR_GPIO);
    gpio_deep_sleep_hold_en();
    Serial.println(F("Pad hold ENABLED on GPIO9/GPIO10 (levels will latch through deep sleep)."));
  } else {
    gpio_hold_dis(LORA_PWR_GPIO);
    gpio_hold_dis(JSN_PWR_GPIO);
    Serial.println(F("Pad hold DISABLED on GPIO9/GPIO10."));
  }
}

void floatUnusedPins() {
  gpio_reset_pin(FLOAT_GPIO_A);
  gpio_set_pull_mode(FLOAT_GPIO_A, GPIO_FLOATING);
  gpio_reset_pin(FLOAT_GPIO_B);
  gpio_set_pull_mode(FLOAT_GPIO_B, GPIO_FLOATING);
  Serial.println(F("GPIO8 and GPIO2 reset to floating input (matches production isolation step)."));
}

void printStatus() {
  Serial.println(F("--- Status ---"));
  Serial.printf("GPIO9  (LoRa PWR) level: %d  (%s)\n", gpio_get_level(LORA_PWR_GPIO),
                gpio_get_level(LORA_PWR_GPIO) == 0 ? "LoRa ON" : "LoRa OFF");
  Serial.printf("GPIO10 (JSN  PWR) level: %d  (%s)\n", gpio_get_level(JSN_PWR_GPIO),
                gpio_get_level(JSN_PWR_GPIO) == 0 ? "JSN ON" : "JSN OFF");
  Serial.printf("Pad hold enabled: %s\n", holdEnabled ? "YES" : "NO");
  Serial.printf("Last reset reason: %d\n", (int)esp_reset_reason());
  Serial.println(F("--------------"));
}

void enterSleep(uint32_t seconds) {
  Serial.flush();
  if (seconds == 0) {
    Serial.println(F("Entering deep sleep INDEFINITELY. Press EN/RESET to wake."));
    Serial.flush();
    delay(100);
    esp_deep_sleep_start();
  } else {
    Serial.printf("Entering deep sleep for %lu seconds...\n", (unsigned long)seconds);
    Serial.flush();
    esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000ULL);
    delay(100);
    esp_deep_sleep_start();
  }
  // Never returns; chip resets on wake and re-runs setup().
}

String inputLine;

void handleCommand(String cmd) {
  cmd.trim();
  cmd.toLowerCase();
  if (cmd.length() == 0) return;

  if (cmd == "help") {
    printHelp();
  } else if (cmd == "status") {
    printStatus();
  } else if (cmd == "float89") {
    floatUnusedPins();
  } else if (cmd == "lora on") {
    setLoraPower(true);
  } else if (cmd == "lora off") {
    setLoraPower(false);
  } else if (cmd == "jsn on") {
    setJsnPower(true);
  } else if (cmd == "jsn off") {
    setJsnPower(false);
  } else if (cmd == "both on") {
    setLoraPower(true);
    setJsnPower(true);
  } else if (cmd == "both off") {
    setLoraPower(false);
    setJsnPower(false);
  } else if (cmd == "hold on") {
    setHold(true);
  } else if (cmd == "hold off") {
    setHold(false);
  } else if (cmd.startsWith("sleep")) {
    uint32_t secs = 0;
    int spaceIdx = cmd.indexOf(' ');
    if (spaceIdx > 0) {
      secs = (uint32_t)cmd.substring(spaceIdx + 1).toInt();
    }
    enterSleep(secs);
  } else {
    Serial.print(F("Unknown command: "));
    Serial.println(cmd);
    printHelp();
  }
}

void setup() {
  Serial.begin(115200);
  delay(300);

  configurePowerPins();

  // Default to OFF on fresh boot, same as production fw's safe default.
  setLoraPower(false);
  setJsnPower(false);

  Serial.println();
  Serial.println(F("AquaControl Power Leak Debug Sketch ready."));
  Serial.printf("Wakeup cause: %d\n", (int)esp_sleep_get_wakeup_cause());
  printStatus();
  printHelp();
  Serial.print(F("> "));
}

void loop() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      if (inputLine.length() > 0) {
        Serial.println(inputLine);
        handleCommand(inputLine);
        inputLine = "";
        Serial.print(F("> "));
      }
    } else {
      inputLine += c;
    }
  }
}
