#pragma once

#include <stdint.h>

// ESP32 DevKit/WROOM-32 pins. These avoid the boot-strapping pins.
#ifndef RELAY_PIN
#define RELAY_PIN 26
#endif
#ifndef TRIGGER_PIN
#define TRIGGER_PIN 27
#endif
// External indicator LED; a pause state takes precedence over Wi-Fi indication.
#ifndef STATUS_LED_PIN
#define STATUS_LED_PIN 25
#endif

// Set to 1 when the relay module energizes at logic LOW.
#ifndef RELAY_ACTIVE_LOW
#define RELAY_ACTIVE_LOW 1
#endif
#ifndef STATUS_LED_ACTIVE_LOW
#define STATUS_LED_ACTIVE_LOW 0
#endif
#ifndef STATUS_LED_BLINK_INTERVAL_MS
#define STATUS_LED_BLINK_INTERVAL_MS 500UL
#endif

#ifndef PAUSE_DURATION_SECONDS
#define PAUSE_DURATION_SECONDS 1800UL
#endif

#define RETRIGGER_RESTART 1
#define RETRIGGER_IGNORE 2
#ifndef RETRIGGER_POLICY
#define RETRIGGER_POLICY RETRIGGER_RESTART
#endif

#ifndef BUTTON_DEBOUNCE_MS
#define BUTTON_DEBOUNCE_MS 40U
#endif

#ifndef PERSIST_PAUSE
#define PERSIST_PAUSE 1
#endif
#ifndef PERSIST_INTERVAL_MS
#define PERSIST_INTERVAL_MS 60000UL
#endif

#ifndef ENABLE_WEB
#define ENABLE_WEB 1
#endif
#ifndef ENABLE_RAINMAKER
#define ENABLE_RAINMAKER 1
#endif
#ifndef ENABLE_TELEGRAM
#define ENABLE_TELEGRAM 1
#endif
#ifndef ENABLE_DS3231_RTC
#define ENABLE_DS3231_RTC 1
#endif

#ifndef RTC_SDA_PIN
#define RTC_SDA_PIN 21
#endif
#ifndef RTC_SCL_PIN
#define RTC_SCL_PIN 22
#endif

#ifndef WEB_PORT
#define WEB_PORT 80
#endif

#ifndef LOG_LEVEL
#define LOG_LEVEL 2
#endif

#define WIFI_RETRY_INITIAL_MS 2000UL
#define WIFI_RETRY_MAX_MS 60000UL
#define NTP_SERVER_1 "pool.ntp.org"
#define NTP_SERVER_2 "time.windows.com"
#define NTP_SERVER_3 "time.nist.gov"
// POSIX TZ signs are reversed: IST-5:30 means UTC+05:30.
#define LOCAL_TIMEZONE "IST-5:30"

#define RAINMAKER_SERVICE_NAME "RelayPause"
#define RAINMAKER_POP "relay123"

#define TELEGRAM_POLL_INTERVAL_MS 1500U
#define TELEGRAM_SOCKET_TIMEOUT_MS 5000U
#define TELEGRAM_TASK_STACK_BYTES 8192U
#define TELEGRAM_TASK_PRIORITY 1U
#define TELEGRAM_TASK_CORE 0

static_assert(PAUSE_DURATION_SECONDS > 0, "Pause duration must be positive");
static_assert(PAUSE_DURATION_SECONDS <= 4294967UL,
              "Pause duration must fit in the rollover-safe millisecond timer");
static_assert(RTC_SDA_PIN != RTC_SCL_PIN,
              "DS3231 SDA and SCL pins must be different");
static_assert(RETRIGGER_POLICY == RETRIGGER_RESTART ||
                  RETRIGGER_POLICY == RETRIGGER_IGNORE,
              "RETRIGGER_POLICY must be RESTART or IGNORE");
