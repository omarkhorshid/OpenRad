#include <Arduino.h>
#include <stdio.h>
#include "gui.h"
#include "hardware.h"
#include "geiger.h"
#include "settings.h"
#include "connectivity.h"
#include "time.h"

hw_timer_t *geigerTimer = NULL;
const char *ntp_server = "pool.ntp.org";

void IRAM_ATTR geiger_isr()
{
  geiger_loop();
}

void setup()
{
  Serial.begin(9600);
  // Diagnostics: 1=power-on 3=software 4=panic/exception 5/6/7=watchdog
  // 8=deep sleep wake 9=brownout (see esp_reset_reason_t)
  Serial.printf("Reset reason: %d\n", (int)esp_reset_reason());
  load_settings();
  // Protect the 18650: if the cell is flat (and not on USB), go back to sleep
  // before the display, tube HV or WiFi draw any current. Covers both timer
  // and button wake-ups.
  if (battery_critically_low())
    enter_low_battery_sleep(false);
  measurement_init();
  geiger_tube_init();
  wakeup_handler();
  gui_init();
  hardware_init();
  geigerTimer = timerBegin(0, 80, true);
  timerAttachInterrupt(geigerTimer, &geiger_isr, true);
  timerAlarmWrite(geigerTimer, 1000, true);
  timerAlarmEnable(geigerTimer);
  connectivity_init();
  configTime(get_timezone_offset_seconds(), 0, ntp_server);
}

int gui_timer_handler = millis();
void loop()
{
  if ((millis() - gui_timer_handler) > 5)
  {
    lv_timer_handler();
    check_low_battery();
    gui_timer_handler = millis();
  }
}
