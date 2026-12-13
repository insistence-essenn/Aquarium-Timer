/*
 * Arduino IDE edition of the Aquarium Relay Pause Timer.
 *
 * This file mirrors src/main.cpp's control logic, packages, interfaces, pin
 * defaults, persistence, DS3231 support, and safety behavior. The only build
 * adaptation is that Arduino IDE serves the already embedded WEB_PAGE directly
 * rather than PlatformIO's build-generated gzip asset. This keeps the sketch
 * self-contained while preserving every dashboard route and controller action.
 *
 * Keep ../include/config.h and a private ../include/secrets.h beside this
 * sketch's parent project. For the production dual-OTA/RainMaker partitioning
 * and compressed dashboard, use the PlatformIO entry point in src/main.cpp.
 */

#include <Arduino.h>
#include <atomic>
#include <ctype.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>
#include <esp_sntp.h>
#include <esp_system.h>
#include <Preferences.h>
#include <WiFi.h>
#include <ArduinoJson.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "../include/config.h"
#if ENABLE_DS3231_RTC
#include <Wire.h>
#endif

#include "../include/secrets.h"

#if ENABLE_WEB
#include <FS.h>
#include <WebServer.h>
#endif

#if ENABLE_RAINMAKER
#include <RMaker.h>
#include <WiFiProv.h>
#include <esp_rmaker_common_events.h>
#include <esp_rmaker_factory.h>
#endif

#if ENABLE_TELEGRAM
#include <WiFiClientSecure.h>
#include <UniversalTelegramBot.h>
#include <freertos/queue.h>
#endif

namespace {

enum LogLevel : uint8_t { LOG_ERROR, LOG_WARN, LOG_INFO, LOG_DEBUG };

void logMessage(LogLevel level, const char *format, ...) {
  if (level > LOG_LEVEL) return;
  static const char *const labels[] = {"E", "W", "I", "D"};
  Serial.printf("[%10lu] %s ", static_cast<unsigned long>(millis()), labels[level]);
  char message[192];
  va_list args;
  va_start(args, format);
  vsnprintf(message, sizeof(message), format, args);
  va_end(args);
  Serial.println(message);
}

portMUX_TYPE stateMux = portMUX_INITIALIZER_UNLOCKED;
bool pauseActive = false;
uint32_t pauseStartedAt = 0;
uint32_t pauseDurationMs = 0;
bool persistencePending = false;
bool restoreNeedsTimeCorrection = false;
uint64_t restoredEndEpoch = 0;
std::atomic<bool> wifiCredentialsAvailable{false};
std::atomic<bool> rainmakerConnected{false};
std::atomic<bool> telegramConnected{false};
std::atomic<uint32_t> telegramLastSuccessAt{0};
std::atomic<bool> restartRequested{false};
std::atomic<bool> adminSettingsUpdatePending{false};
std::atomic<uint32_t> configuredPauseDurationSeconds{PAUSE_DURATION_SECONDS};
std::atomic<bool> rtcDeviceDetected{false};
std::atomic<bool> rtcClockValid{false};
std::atomic<bool> networkTimeSyncPending{false};
uint32_t restartRequestedAt = 0;
uint32_t rtcLastWriteAttemptAt = 0;

class AdminSettingsUpdateGuard {
 public:
  AdminSettingsUpdateGuard() {
    bool expected = false;
    acquired_ = adminSettingsUpdatePending.compare_exchange_strong(expected, true);
  }

  ~AdminSettingsUpdateGuard() {
    if (acquired_ && !committed_) adminSettingsUpdatePending.store(false);
  }

  bool acquired() const { return acquired_; }
  void commit() { committed_ = true; }

 private:
  bool acquired_ = false;
  bool committed_ = false;
};

enum class TriggerSource : uint8_t {
  BOOT,
  PHYSICAL,
  WEB,
  RAINMAKER,
  TELEGRAM,
  TIMER
};

enum class ActionKind : uint8_t { READY, PAUSE_STARTED, PAUSE_RESTARTED, CANCELLED, EXPIRED };
TriggerSource lastTriggerSource = TriggerSource::BOOT;
ActionKind lastActionKind = ActionKind::READY;
uint32_t lastActionAt = 0;

Preferences preferences;
bool preferencesReady = false;
uint32_t lastPeriodicSaveAt = 0;
SemaphoreHandle_t persistenceMutex = nullptr;
uint32_t statusLedChangedAt = 0;
bool statusLedOn = false;

const char *triggerSourceName(TriggerSource source) {
  switch (source) {
    case TriggerSource::PHYSICAL: return "physical button";
    case TriggerSource::WEB: return "web";
    case TriggerSource::RAINMAKER: return "RainMaker";
    case TriggerSource::TELEGRAM: return "Telegram";
    case TriggerSource::TIMER: return "timer";
    default: return "boot";
  }
}

const char *actionKindName(ActionKind action) {
  switch (action) {
    case ActionKind::PAUSE_STARTED: return "pause started";
    case ActionKind::PAUSE_RESTARTED: return "pause restarted";
    case ActionKind::CANCELLED: return "pause cancelled";
    case ActionKind::EXPIRED: return "pause expired";
    default: return "ready";
  }
}

void updateLastAction(TriggerSource source, ActionKind action) {
  lastTriggerSource = source;
  lastActionKind = action;
  lastActionAt = millis();
}

void getLastAction(char *buffer, size_t capacity, uint32_t *ageSeconds = nullptr) {
  TriggerSource source;
  ActionKind action;
  uint32_t actionAt;
  portENTER_CRITICAL(&stateMux);
  source = lastTriggerSource;
  action = lastActionKind;
  actionAt = lastActionAt;
  portEXIT_CRITICAL(&stateMux);
  if (capacity > 0) {
    snprintf(buffer, capacity, "%s via %s", actionKindName(action),
             triggerSourceName(source));
  }
  if (ageSeconds != nullptr) {
    *ageSeconds = static_cast<uint32_t>(millis() - actionAt) / 1000U;
  }
}

constexpr uint32_t ADMIN_SETTINGS_MAGIC = 0x41515053;
constexpr uint16_t ADMIN_SETTINGS_VERSION = 1;
constexpr size_t ADMIN_TEXT_MAX = 256;

struct AdminSettings {
  uint32_t magic;
  uint16_t version;
  uint16_t webPort;
  uint32_t pauseDurationSeconds;
  uint32_t persistIntervalMs;
  uint16_t buttonDebounceMs;
  uint16_t statusLedBlinkMs;
  uint8_t retriggerPolicy;
  uint8_t relayPin;
  uint8_t triggerPin;
  uint8_t statusLedPin;
  uint8_t relayActiveLow;
  uint8_t statusLedActiveLow;
  uint8_t persistPause;
  uint8_t enableRainmaker;
  uint8_t enableTelegram;
  uint8_t wifiOverride;
  char webUsername[40];
  char webPassword[96];
  char wifiSsid[33];
  char wifiPassword[65];
  char telegramToken[96];
  char telegramChatIds[ADMIN_TEXT_MAX];
  char ntpServers[3][64];
  char timezone[40];
  char rainmakerService[32];
  char rainmakerPop[24];
  uint32_t checksum;
};

AdminSettings adminSettings{};

bool copyBounded(char *destination, size_t capacity, const char *source) {
  if (capacity == 0 || source == nullptr) return false;
  const size_t length = strlen(source);
  if (length >= capacity) return false;
  memcpy(destination, source, length + 1U);
  return true;
}

bool isSafeGpioPin(uint8_t pin) {
  switch (pin) {
    case 4:
    case 13:
    case 14:
    case 16:
    case 17:
    case 18:
    case 19:
    case 21:
    case 22:
    case 23:
    case 25:
    case 26:
    case 27:
    case 32:
    case 33:
      return true;
    default:
      return false;
  }
}

uint32_t adminSettingsChecksum(const AdminSettings &settings) {
  const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&settings);
  uint32_t hash = 2166136261U;
  for (size_t i = 0; i < offsetof(AdminSettings, checksum); ++i) {
    hash = (hash ^ bytes[i]) * 16777619U;
  }
  return hash;
}

bool adminSettingsValid(const AdminSettings &settings) {
  const auto isTerminated = [](const char *value, size_t capacity) {
    return memchr(value, '\0', capacity) != nullptr;
  };
  return settings.magic == ADMIN_SETTINGS_MAGIC &&
         settings.version == ADMIN_SETTINGS_VERSION &&
         settings.pauseDurationSeconds > 0 &&
         settings.pauseDurationSeconds <= 4294967UL &&
         (settings.retriggerPolicy == RETRIGGER_RESTART ||
          settings.retriggerPolicy == RETRIGGER_IGNORE) &&
         isSafeGpioPin(settings.relayPin) &&
         isSafeGpioPin(settings.triggerPin) &&
         isSafeGpioPin(settings.statusLedPin) &&
         settings.relayPin != settings.triggerPin &&
         settings.relayPin != settings.statusLedPin &&
         settings.triggerPin != settings.statusLedPin &&
         settings.relayActiveLow <= 1 &&
         settings.statusLedActiveLow <= 1 &&
         settings.persistPause <= 1 &&
         settings.enableRainmaker <= 1 &&
         settings.enableTelegram <= 1 &&
         settings.wifiOverride <= 1 &&
         settings.webPort != 0 &&
         settings.persistIntervalMs >= 10000UL &&
         settings.persistIntervalMs <= 600000UL &&
         settings.buttonDebounceMs >= 10 &&
         settings.buttonDebounceMs <= 500 &&
         settings.statusLedBlinkMs >= 100 &&
         settings.statusLedBlinkMs <= 5000 &&
         isTerminated(settings.webUsername, sizeof(settings.webUsername)) &&
         isTerminated(settings.webPassword, sizeof(settings.webPassword)) &&
         isTerminated(settings.wifiSsid, sizeof(settings.wifiSsid)) &&
         isTerminated(settings.wifiPassword, sizeof(settings.wifiPassword)) &&
         isTerminated(settings.telegramToken, sizeof(settings.telegramToken)) &&
         isTerminated(settings.telegramChatIds, sizeof(settings.telegramChatIds)) &&
         isTerminated(settings.ntpServers[0], sizeof(settings.ntpServers[0])) &&
         isTerminated(settings.ntpServers[1], sizeof(settings.ntpServers[1])) &&
         isTerminated(settings.ntpServers[2], sizeof(settings.ntpServers[2])) &&
         isTerminated(settings.timezone, sizeof(settings.timezone)) &&
         isTerminated(settings.rainmakerService, sizeof(settings.rainmakerService)) &&
         isTerminated(settings.rainmakerPop, sizeof(settings.rainmakerPop)) &&
         settings.checksum == adminSettingsChecksum(settings);
}

void initializeAdminDefaults() {
  memset(&adminSettings, 0, sizeof(adminSettings));
  adminSettings.magic = ADMIN_SETTINGS_MAGIC;
  adminSettings.version = ADMIN_SETTINGS_VERSION;
  adminSettings.webPort = WEB_PORT;
  adminSettings.pauseDurationSeconds = PAUSE_DURATION_SECONDS;
  configuredPauseDurationSeconds.store(PAUSE_DURATION_SECONDS);
  adminSettings.persistIntervalMs = PERSIST_INTERVAL_MS;
  adminSettings.buttonDebounceMs = BUTTON_DEBOUNCE_MS;
  adminSettings.statusLedBlinkMs = STATUS_LED_BLINK_INTERVAL_MS;
  adminSettings.retriggerPolicy = RETRIGGER_POLICY;
  adminSettings.relayPin = RELAY_PIN;
  adminSettings.triggerPin = TRIGGER_PIN;
  adminSettings.statusLedPin = STATUS_LED_PIN;
  adminSettings.relayActiveLow = RELAY_ACTIVE_LOW;
  adminSettings.statusLedActiveLow = STATUS_LED_ACTIVE_LOW;
  adminSettings.persistPause = PERSIST_PAUSE;
  adminSettings.enableRainmaker = ENABLE_RAINMAKER;
  adminSettings.enableTelegram = ENABLE_TELEGRAM;
  copyBounded(adminSettings.webUsername, sizeof(adminSettings.webUsername),
              WEB_USERNAME);
  copyBounded(adminSettings.webPassword, sizeof(adminSettings.webPassword),
              WEB_PASSWORD);
  copyBounded(adminSettings.wifiSsid, sizeof(adminSettings.wifiSsid), WIFI_SSID);
  copyBounded(adminSettings.wifiPassword, sizeof(adminSettings.wifiPassword),
              WIFI_PASSWORD);
  copyBounded(adminSettings.telegramToken, sizeof(adminSettings.telegramToken),
              TELEGRAM_BOT_TOKEN);
  for (size_t i = 0; i < TELEGRAM_ALLOWED_CHAT_ID_COUNT; ++i) {
    const size_t used = strlen(adminSettings.telegramChatIds);
    const int written = snprintf(adminSettings.telegramChatIds + used,
                                 sizeof(adminSettings.telegramChatIds) - used,
                                 "%s%s", used == 0 ? "" : ",",
                                 TELEGRAM_ALLOWED_CHAT_IDS[i]);
    if (written < 0 ||
        static_cast<size_t>(written) >= sizeof(adminSettings.telegramChatIds) - used) {
      adminSettings.telegramChatIds[0] = '\0';
      break;
    }
  }
  copyBounded(adminSettings.ntpServers[0], sizeof(adminSettings.ntpServers[0]),
              NTP_SERVER_1);
  copyBounded(adminSettings.ntpServers[1], sizeof(adminSettings.ntpServers[1]),
              NTP_SERVER_2);
  copyBounded(adminSettings.ntpServers[2], sizeof(adminSettings.ntpServers[2]),
              NTP_SERVER_3);
  copyBounded(adminSettings.timezone, sizeof(adminSettings.timezone),
              LOCAL_TIMEZONE);
  copyBounded(adminSettings.rainmakerService,
              sizeof(adminSettings.rainmakerService), RAINMAKER_SERVICE_NAME);
  copyBounded(adminSettings.rainmakerPop, sizeof(adminSettings.rainmakerPop),
              RAINMAKER_POP);
  adminSettings.checksum = adminSettingsChecksum(adminSettings);
}

void loadAdminSettings() {
  initializeAdminDefaults();
  if (!preferencesReady ||
      preferences.getBytesLength("admin") != sizeof(AdminSettings)) {
    return;
  }

  AdminSettings stored{};
  if (preferences.getBytes("admin", &stored, sizeof(stored)) != sizeof(stored) ||
      !adminSettingsValid(stored)) {
    logMessage(LOG_WARN, "Saved admin settings are invalid; using compiled defaults");
    return;
  }
  adminSettings = stored;
  configuredPauseDurationSeconds.store(adminSettings.pauseDurationSeconds);
#if !ENABLE_RAINMAKER
  adminSettings.enableRainmaker = 0;
#endif
#if !ENABLE_TELEGRAM
  adminSettings.enableTelegram = 0;
#endif
  logMessage(LOG_INFO, "Loaded persistent admin settings from NVS");
}

bool saveAdminSettings(AdminSettings settings) {
  if (!preferencesReady || persistenceMutex == nullptr ||
      xSemaphoreTake(persistenceMutex, portMAX_DELAY) != pdTRUE) {
    return false;
  }
  settings.magic = ADMIN_SETTINGS_MAGIC;
  settings.version = ADMIN_SETTINGS_VERSION;
  settings.checksum = adminSettingsChecksum(settings);
  const bool valid = adminSettingsValid(settings);
  const bool saved =
      valid && preferences.putBytes("admin", &settings, sizeof(settings)) ==
                   sizeof(settings);
  xSemaphoreGive(persistenceMutex);
  return saved;
}

constexpr uint64_t MIN_VALID_EPOCH = 1700000000ULL;
constexpr uint64_t MAX_VALID_EPOCH = 4102444800ULL;

// Unix epoch values remain UTC; the configured timezone affects local display
// conversions only. Reject uninitialized and implausibly future clocks.
bool validEpoch(time_t epoch) {
  return epoch >= static_cast<time_t>(MIN_VALID_EPOCH) &&
         static_cast<uint64_t>(epoch) <= MAX_VALID_EPOCH;
}

bool validSavedEndEpoch(uint64_t epoch) {
  return epoch >= MIN_VALID_EPOCH && epoch <= MAX_VALID_EPOCH;
}

#if ENABLE_DS3231_RTC
constexpr uint8_t DS3231_ADDRESS = 0x68;
constexpr uint32_t RTC_RETRY_INTERVAL_MS = 5000UL;

uint8_t fromBcd(uint8_t value) {
  return static_cast<uint8_t>((value >> 4U) * 10U + (value & 0x0FU));
}

uint8_t toBcd(uint8_t value) {
  return static_cast<uint8_t>(((value / 10U) << 4U) | (value % 10U));
}

int64_t daysFromCivil(int year, unsigned month, unsigned day) {
  // Convert the RTC's UTC calendar date without applying the local timezone.
  year -= month <= 2U;
  const int era = (year >= 0 ? year : year - 399) / 400;
  const unsigned yearOfEra = static_cast<unsigned>(year - era * 400);
  const int adjustedMonth = static_cast<int>(month) + (month > 2U ? -3 : 9);
  const unsigned dayOfYear =
      (153U * static_cast<unsigned>(adjustedMonth) + 2U) / 5U + day - 1U;
  const unsigned dayOfEra =
      yearOfEra * 365U + yearOfEra / 4U - yearOfEra / 100U + dayOfYear;
  return static_cast<int64_t>(era) * 146097LL + dayOfEra - 719468LL;
}

bool readDs3231Register(uint8_t address, uint8_t &value) {
  Wire.beginTransmission(DS3231_ADDRESS);
  Wire.write(address);
  if (Wire.endTransmission(false) != 0 ||
      Wire.requestFrom(DS3231_ADDRESS, static_cast<uint8_t>(1)) != 1 ||
      Wire.available() != 1) {
    return false;
  }
  value = static_cast<uint8_t>(Wire.read());
  return true;
}

bool readDs3231Utc(time_t &epoch) {
  Wire.beginTransmission(DS3231_ADDRESS);
  Wire.write(static_cast<uint8_t>(0));
  if (Wire.endTransmission(false) != 0 ||
      Wire.requestFrom(DS3231_ADDRESS, static_cast<uint8_t>(7)) != 7) {
    return false;
  }
  uint8_t registers[7];
  for (uint8_t &value : registers) {
    if (Wire.available() != 1) return false;
    value = static_cast<uint8_t>(Wire.read());
  }

  uint8_t status = 0;
  if (!readDs3231Register(0x0F, status) || (status & 0x80U) != 0) return false;

  const uint8_t second = fromBcd(registers[0] & 0x7FU);
  const uint8_t minute = fromBcd(registers[1] & 0x7FU);
  uint8_t hour = 0;
  if ((registers[2] & 0x40U) != 0) {
    hour = fromBcd(registers[2] & 0x1FU);
    const bool afternoon = (registers[2] & 0x20U) != 0;
    if (hour < 1 || hour > 12) return false;
    hour = static_cast<uint8_t>((hour % 12U) + (afternoon ? 12U : 0U));
  } else {
    hour = fromBcd(registers[2] & 0x3FU);
  }
  const uint8_t day = fromBcd(registers[4] & 0x3FU);
  const uint8_t month = fromBcd(registers[5] & 0x1FU);
  const uint16_t year = static_cast<uint16_t>(2000U + fromBcd(registers[6]) +
                                               ((registers[5] & 0x80U) ? 100U : 0U));
  static const uint8_t monthLengths[] =
      {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (year > 2099 || month < 1 || month > 12 || day < 1 ||
      second > 59 || minute > 59 || hour > 23) {
    return false;
  }
  const bool leapYear = (year % 4U == 0U && year % 100U != 0U) || year % 400U == 0U;
  const uint8_t maximumDay =
      month == 2 && leapYear ? 29 : monthLengths[month - 1U];
  if (day > maximumDay) return false;

  const int64_t seconds = daysFromCivil(year, month, day) * 86400LL +
                          hour * 3600LL + minute * 60LL + second;
  if (seconds < 0 || seconds > static_cast<int64_t>(MAX_VALID_EPOCH)) return false;
  epoch = static_cast<time_t>(seconds);
  return validEpoch(epoch);
}

bool writeDs3231Utc(time_t epoch) {
  if (!validEpoch(epoch)) return false;
  struct tm utc {};
  if (gmtime_r(&epoch, &utc) == nullptr || utc.tm_year < 100 ||
      utc.tm_year > 199) {
    return false;
  }
  Wire.beginTransmission(DS3231_ADDRESS);
  Wire.write(static_cast<uint8_t>(0));
  Wire.write(toBcd(static_cast<uint8_t>(utc.tm_sec)));
  Wire.write(toBcd(static_cast<uint8_t>(utc.tm_min)));
  Wire.write(toBcd(static_cast<uint8_t>(utc.tm_hour)));
  Wire.write(toBcd(static_cast<uint8_t>(utc.tm_wday + 1)));
  Wire.write(toBcd(static_cast<uint8_t>(utc.tm_mday)));
  Wire.write(toBcd(static_cast<uint8_t>(utc.tm_mon + 1)));
  Wire.write(toBcd(static_cast<uint8_t>(utc.tm_year % 100)));
  if (Wire.endTransmission() != 0) return false;

  uint8_t status = 0;
  if (!readDs3231Register(0x0F, status)) return false;
  if ((status & 0x80U) != 0) {
    Wire.beginTransmission(DS3231_ADDRESS);
    Wire.write(static_cast<uint8_t>(0x0F));
    Wire.write(static_cast<uint8_t>(status & 0x7FU));
    if (Wire.endTransmission() != 0) return false;
  }
  return true;
}

void beginDs3231() {
  if (adminSettings.relayPin == RTC_SDA_PIN ||
      adminSettings.relayPin == RTC_SCL_PIN ||
      adminSettings.triggerPin == RTC_SDA_PIN ||
      adminSettings.triggerPin == RTC_SCL_PIN ||
      adminSettings.statusLedPin == RTC_SDA_PIN ||
      adminSettings.statusLedPin == RTC_SCL_PIN) {
    logMessage(LOG_ERROR, "DS3231 disabled: its I2C pins conflict with configured GPIOs");
    return;
  }
  if (!Wire.begin(RTC_SDA_PIN, RTC_SCL_PIN)) {
    logMessage(LOG_ERROR, "Could not initialize the DS3231 I2C bus");
    return;
  }
  Wire.setTimeOut(50);
  Wire.beginTransmission(DS3231_ADDRESS);
  if (Wire.endTransmission() != 0) {
    logMessage(LOG_WARN, "DS3231 not detected; timer still uses local millis()");
    return;
  }
  rtcDeviceDetected.store(true);

  time_t rtcEpoch = 0;
  if (readDs3231Utc(rtcEpoch)) {
    struct timeval clockValue {};
    clockValue.tv_sec = rtcEpoch;
    if (settimeofday(&clockValue, nullptr) == 0) {
      rtcClockValid.store(true);
      logMessage(LOG_INFO, "System clock initialized from battery-backed DS3231");
    } else {
      logMessage(LOG_ERROR, "Could not initialize system time from DS3231");
    }
  } else {
    logMessage(LOG_WARN, "DS3231 time invalid; waiting for a valid network clock");
  }
  rtcLastWriteAttemptAt = millis();
}

void serviceDs3231Time() {
  if (!rtcDeviceDetected.load()) return;
  const uint32_t now = millis();
  const bool networkTimeSynced = networkTimeSyncPending.exchange(false);
  if (!networkTimeSynced &&
      (rtcClockValid.load() ||
       static_cast<uint32_t>(now - rtcLastWriteAttemptAt) <
           RTC_RETRY_INTERVAL_MS)) {
    return;
  }
  rtcLastWriteAttemptAt = now;

  const time_t systemEpoch = time(nullptr);
  if (!validEpoch(systemEpoch)) return;
  if (writeDs3231Utc(systemEpoch)) {
    rtcClockValid.store(true);
  } else {
    rtcClockValid.store(false);
    logMessage(LOG_WARN, "Could not update DS3231 from the system clock");
  }
}
#else
void beginDs3231() {}
void serviceDs3231Time() {}
#endif

bool validTelegramToken(const char *text) {
  if (text[0] == '\0') return false;
  bool hasColon = false;
  bool hasTokenPart = false;
  for (const char *cursor = text; *cursor != '\0'; ++cursor) {
    const unsigned char character = static_cast<unsigned char>(*cursor);
    if (character == ':') {
      if (hasColon || cursor == text || cursor[1] == '\0') return false;
      hasColon = true;
    } else if (!isalnum(character) && character != '_' && character != '-') {
      return false;
    } else if (hasColon) {
      hasTokenPart = true;
    }
  }
  return hasColon && hasTokenPart && strstr(text, "replace-with-") == nullptr;
}

bool validTelegramChatIds(const char *text) {
  if (text[0] == '\0') return false;
  size_t digits = 0;
  size_t count = 0;
  bool firstCharacter = true;
  for (const char *cursor = text;; ++cursor) {
    const char character = *cursor;
    if (character == ',' || character == '\0') {
      if (digits == 0) return false;
      ++count;
      if (count > 10) return false;
      digits = 0;
      firstCharacter = true;
      if (character == '\0') break;
    } else if (character == '-' && firstCharacter) {
      firstCharacter = false;
    } else if (character >= '0' && character <= '9') {
      firstCharacter = false;
      ++digits;
    } else {
      return false;
    }
    if (digits > 20) return false;
  }
  return true;
}

bool getPauseActiveSnapshot() {
  portENTER_CRITICAL(&stateMux);
  const bool active = pauseActive;
  portEXIT_CRITICAL(&stateMux);
  return active;
}

enum class DurationUpdateResult : uint8_t {
  UPDATED,
  INVALID,
  ACTIVE_PAUSE,
  BUSY,
  STORAGE_ERROR
};

DurationUpdateResult updateConfiguredDurationMinutes(uint32_t minutes) {
  if (minutes < 1 || minutes > 71582) return DurationUpdateResult::INVALID;
  AdminSettingsUpdateGuard updateGuard;
  if (!updateGuard.acquired()) return DurationUpdateResult::BUSY;
  if (getPauseActiveSnapshot()) return DurationUpdateResult::ACTIVE_PAUSE;

  AdminSettings next = adminSettings;
  next.pauseDurationSeconds = minutes * 60U;
  if (!saveAdminSettings(next)) return DurationUpdateResult::STORAGE_ERROR;
  configuredPauseDurationSeconds.store(next.pauseDurationSeconds);
  return DurationUpdateResult::UPDATED;
}

void writeRelay(bool on) {
  const bool outputHigh = on != (adminSettings.relayActiveLow != 0);
  digitalWrite(adminSettings.relayPin, outputHigh ? HIGH : LOW);
}

void writeStatusLed(bool on) {
  const bool outputHigh = on != (adminSettings.statusLedActiveLow != 0);
  digitalWrite(adminSettings.statusLedPin, outputHigh ? HIGH : LOW);
  statusLedOn = on;
}

void serviceStatusLed() {
  const uint32_t now = millis();
  // Keep the indicator dark throughout a pause, even if Wi-Fi is disconnected.
  if (getPauseActiveSnapshot()) {
    writeStatusLed(false);
    statusLedChangedAt = now;
    return;
  }

  if (WiFi.status() == WL_CONNECTED) {
    writeStatusLed(true);
    statusLedChangedAt = now;
    return;
  }

  if (static_cast<uint32_t>(now - statusLedChangedAt) >=
      adminSettings.statusLedBlinkMs) {
    writeStatusLed(!statusLedOn);
    statusLedChangedAt = now;
  }
}

void persistCurrentState();

#if ENABLE_TELEGRAM
QueueHandle_t telegramEvents = nullptr;

void enqueueTelegramState(bool active) {
  if (telegramEvents == nullptr) return;
  if (xQueueSend(telegramEvents, &active, 0) != pdTRUE) {
    logMessage(LOG_WARN, "Telegram notification queue full; state notification dropped");
  }
}
#else
void enqueueTelegramState(bool) {}
#endif

void servicePauseTimer();

void pauseTimerTask(void *) {
  for (;;) {
    servicePauseTimer();
    vTaskDelay(pdMS_TO_TICKS(1));
  }
}

#if ENABLE_TELEGRAM
TaskHandle_t pauseTimerTaskHandle = nullptr;
#endif

uint32_t getRemainingSeconds() {
  uint32_t started;
  uint32_t duration;
  bool active;
  portENTER_CRITICAL(&stateMux);
  active = pauseActive;
  started = pauseStartedAt;
  duration = pauseDurationMs;
  portEXIT_CRITICAL(&stateMux);
  if (!active) return 0;

  const uint32_t elapsed = millis() - started;
  if (elapsed >= duration) return 0;
  const uint32_t remainingMs = duration - elapsed;
  return remainingMs / 1000U + (remainingMs % 1000U != 0U);
}

void getLocalClock(char *buffer, size_t capacity) {
  if (capacity == 0) return;
  const time_t now = time(nullptr);
  if (!validEpoch(now)) {
    snprintf(buffer, capacity, "not synchronized");
    return;
  }
  struct tm localTime {};
  if (localtime_r(&now, &localTime) == nullptr ||
      strftime(buffer, capacity, "%Y-%m-%d %H:%M:%S %Z", &localTime) == 0) {
    snprintf(buffer, capacity, "unavailable");
  }
}

bool telegramIsOnline() {
#if ENABLE_TELEGRAM
  return adminSettings.enableTelegram && telegramConnected.load() &&
         static_cast<uint32_t>(millis() - telegramLastSuccessAt.load()) < 60000UL;
#else
  return false;
#endif
}

void formatStatusText(char *buffer, size_t capacity) {
  if (capacity == 0) return;
  const bool active = getPauseActiveSnapshot();
  const uint32_t remaining = getRemainingSeconds();
  const bool wifiOnline = WiFi.status() == WL_CONNECTED;
  char ip[20] = "unavailable";
  if (wifiOnline) {
    const String localIp = WiFi.localIP().toString();
    copyBounded(ip, sizeof(ip), localIp.c_str());
  }
  char clockText[40];
  getLocalClock(clockText, sizeof(clockText));
  const char *rtcState =
      !rtcDeviceDetected.load() ? "not detected"
      : rtcClockValid.load() ? "battery-backed clock ready"
                             : "waiting for valid time";
  char lastAction[72];
  uint32_t lastActionAge = 0;
  getLastAction(lastAction, sizeof(lastAction), &lastActionAge);
  const char *rainmakerState =
      !adminSettings.enableRainmaker ? "disabled"
      : rainmakerConnected.load() ? "connected"
                                  : "offline";
  const char *telegramState =
      !adminSettings.enableTelegram ? "disabled"
      : telegramIsOnline() ? "connected"
                           : "offline";

  snprintf(buffer, capacity,
           "Relay: %s\nPause: %s\nRemaining: %lu:%02lu\n"
           "Configured duration: %lu min\nRetrigger: %s\n"
           "Wi-Fi: %s (IP %s)\nRainMaker cloud: %s\nTelegram API: %s\n"
           "Clock: %s\nRTC: %s\nTimezone: %s\nNTP: %s, %s, %s\n"
           "Last action: %s (%lu sec ago)\n"
           "Relay GPIO: %u (%s); trigger GPIO: %u (debounce %u ms)\n"
           "LED GPIO: %u (%s, blink %u ms)\n"
           "Web: %s on port %u\nPersistence: %s (save every %lu sec)",
           active ? "OFF" : "ON", active ? "active" : "inactive",
           static_cast<unsigned long>(remaining / 60U),
           static_cast<unsigned long>(remaining % 60U),
           static_cast<unsigned long>(
               (configuredPauseDurationSeconds.load() + 59U) / 60U),
           adminSettings.retriggerPolicy == RETRIGGER_RESTART ? "restart" : "ignore",
           wifiOnline ? "connected" : "disconnected", ip, rainmakerState,
           telegramState, clockText, rtcState, adminSettings.timezone,
           adminSettings.ntpServers[0], adminSettings.ntpServers[1],
           adminSettings.ntpServers[2], lastAction,
           static_cast<unsigned long>(lastActionAge),
           static_cast<unsigned>(adminSettings.relayPin),
           adminSettings.relayActiveLow ? "active-low" : "active-high",
           static_cast<unsigned>(adminSettings.triggerPin),
           static_cast<unsigned>(adminSettings.buttonDebounceMs),
           static_cast<unsigned>(adminSettings.statusLedPin),
           adminSettings.statusLedActiveLow ? "active-low" : "active-high",
           static_cast<unsigned>(adminSettings.statusLedBlinkMs),
           ENABLE_WEB ? "enabled" : "disabled", adminSettings.webPort,
           adminSettings.persistPause ? "enabled" : "disabled",
           static_cast<unsigned long>(adminSettings.persistIntervalMs / 1000U));
}

void startPause(TriggerSource source = TriggerSource::WEB) {
  const uint32_t now = millis();
  portENTER_CRITICAL(&stateMux);
  if (adminSettingsUpdatePending.load()) {
    portEXIT_CRITICAL(&stateMux);
    logMessage(LOG_WARN, "Pause trigger ignored while admin settings are applying");
    return;
  }
  if (pauseActive && adminSettings.retriggerPolicy == RETRIGGER_IGNORE) {
    portEXIT_CRITICAL(&stateMux);
    logMessage(LOG_INFO, "Pause already active; retrigger ignored");
    return;
  }
  const bool wasActive = pauseActive;
  pauseActive = true;
  pauseStartedAt = now;
  pauseDurationMs = configuredPauseDurationSeconds.load() * 1000UL;
  persistencePending = true;
  restoreNeedsTimeCorrection = false;
  updateLastAction(source, wasActive ? ActionKind::PAUSE_RESTARTED
                                     : ActionKind::PAUSE_STARTED);
  writeRelay(false);
  portEXIT_CRITICAL(&stateMux);

  enqueueTelegramState(true);
  persistCurrentState();
  logMessage(LOG_INFO, "Pause started/restarted; relay is OFF");
}

void cancelPause(TriggerSource source = TriggerSource::WEB) {
  bool changed = false;
  portENTER_CRITICAL(&stateMux);
  if (pauseActive) {
    pauseActive = false;
    pauseStartedAt = millis();
    pauseDurationMs = 0;
    persistencePending = true;
    restoreNeedsTimeCorrection = false;
    updateLastAction(source, ActionKind::CANCELLED);
    writeRelay(true);
    changed = true;
  }
  portEXIT_CRITICAL(&stateMux);
  if (!changed) return;

  enqueueTelegramState(false);
  persistCurrentState();
  logMessage(LOG_INFO, "Pause ended; relay is ON");
}

void servicePauseTimer() {
  bool expired = false;
  portENTER_CRITICAL(&stateMux);
  if (pauseActive && (millis() - pauseStartedAt) >= pauseDurationMs) {
    pauseActive = false;
    pauseStartedAt = millis();
    pauseDurationMs = 0;
    persistencePending = true;
    restoreNeedsTimeCorrection = false;
    updateLastAction(TriggerSource::TIMER, ActionKind::EXPIRED);
    writeRelay(true);
    expired = true;
  }
  portEXIT_CRITICAL(&stateMux);
  if (expired) {
    enqueueTelegramState(false);
    persistCurrentState();
    logMessage(LOG_INFO, "Pause elapsed; relay returned ON");
  }
}

void persistCurrentState() {
  if (!preferencesReady || persistenceMutex == nullptr) return;
  if (xSemaphoreTake(persistenceMutex, portMAX_DELAY) != pdTRUE) {
    logMessage(LOG_ERROR, "Could not lock NVS persistence");
    return;
  }
  bool active;
  uint32_t remaining;
  portENTER_CRITICAL(&stateMux);
  active = pauseActive && adminSettings.persistPause;
  const uint32_t elapsed = millis() - pauseStartedAt;
  const uint32_t remainingMs = active && elapsed < pauseDurationMs
                                   ? pauseDurationMs - elapsed
                                   : 0;
  remaining = remainingMs / 1000U + (remainingMs % 1000U != 0U);
  persistencePending = false;
  portEXIT_CRITICAL(&stateMux);

  const time_t now = time(nullptr);
  const uint64_t endEpoch = active && validEpoch(now)
                                ? static_cast<uint64_t>(now) + remaining
                                : 0;
  const size_t activeBytes = preferences.putBool("active", active && remaining > 0);
  const size_t remainingBytes = preferences.putUInt("remaining", remaining);
  const size_t epochBytes = preferences.putULong64("endEpoch", endEpoch);
  if (activeBytes != sizeof(bool) || remainingBytes != sizeof(uint32_t) ||
      epochBytes != sizeof(uint64_t)) {
    logMessage(LOG_ERROR, "Could not persist complete pause state to NVS");
  }
  lastPeriodicSaveAt = millis();
  xSemaphoreGive(persistenceMutex);
}

void servicePersistence() {
  if (!preferencesReady) return;
  bool pending;
  portENTER_CRITICAL(&stateMux);
  pending = persistencePending;
  portEXIT_CRITICAL(&stateMux);

  if (pending ||
      (adminSettings.persistPause && getPauseActiveSnapshot() &&
       static_cast<uint32_t>(millis() - lastPeriodicSaveAt) >=
           adminSettings.persistIntervalMs)) {
    persistCurrentState();
  }
}

void restorePauseState() {
  if (!adminSettings.persistPause) return;
  const bool wasActive = preferences.getBool("active", false);
  if (!wasActive) return;

  const uint32_t savedRemaining = preferences.getUInt("remaining", 0);
  const uint64_t savedEndEpoch = preferences.getULong64("endEpoch", 0);
  const bool hasValidEndEpoch = validSavedEndEpoch(savedEndEpoch);
  restoredEndEpoch = hasValidEndEpoch ? savedEndEpoch : 0;
  if (savedEndEpoch != 0 && !hasValidEndEpoch) {
    logMessage(LOG_WARN,
               "Saved UTC end time is invalid; using remaining-time fallback");
  }
  const time_t now = time(nullptr);
  uint32_t remaining = savedRemaining;
  if (validEpoch(now) && hasValidEndEpoch) {
    const uint64_t remainingFromClock =
        restoredEndEpoch > static_cast<uint64_t>(now)
            ? restoredEndEpoch - static_cast<uint64_t>(now)
            : 0;
    const uint32_t configuredDuration = configuredPauseDurationSeconds.load();
    remaining = remainingFromClock > configuredDuration
                    ? configuredDuration
                    : static_cast<uint32_t>(remainingFromClock);
  } else if (hasValidEndEpoch) {
    restoreNeedsTimeCorrection = true;
  }

  const uint32_t configuredDuration = configuredPauseDurationSeconds.load();
  if (remaining > configuredDuration) {
    remaining = configuredDuration;
  }
  if (remaining == 0) {
    const size_t activeBytes = preferences.putBool("active", false);
    const size_t remainingBytes = preferences.putUInt("remaining", 0);
    const size_t epochBytes = preferences.putULong64("endEpoch", 0);
    if (activeBytes != sizeof(bool) || remainingBytes != sizeof(uint32_t) ||
        epochBytes != sizeof(uint64_t)) {
      logMessage(LOG_ERROR, "Could not clear expired pause state from NVS");
    }
    logMessage(LOG_INFO, "Stored pause already expired; starting with relay ON");
    return;
  }

  portENTER_CRITICAL(&stateMux);
  pauseActive = true;
  pauseStartedAt = millis();
  pauseDurationMs = remaining * 1000UL;
  persistencePending = false;
  updateLastAction(TriggerSource::BOOT, ActionKind::PAUSE_STARTED);
  portEXIT_CRITICAL(&stateMux);
  logMessage(LOG_INFO, "Restored pause with %lu seconds remaining",
             static_cast<unsigned long>(remaining));
}

void serviceRestoreTimeCorrection() {
  portENTER_CRITICAL(&stateMux);
  const bool needsCorrection = restoreNeedsTimeCorrection;
  portEXIT_CRITICAL(&stateMux);
  if (!needsCorrection) return;

  const time_t now = time(nullptr);
  if (!validEpoch(now)) return;

  const uint64_t epochNow = static_cast<uint64_t>(now);
  const uint64_t remainingFromClock =
      restoredEndEpoch > epochNow ? restoredEndEpoch - epochNow : 0;
  const uint32_t configuredDuration = configuredPauseDurationSeconds.load();
  const uint32_t remaining =
      remainingFromClock > configuredDuration
          ? configuredDuration
          : static_cast<uint32_t>(remainingFromClock);
  bool expired = false;
  bool corrected = false;
  portENTER_CRITICAL(&stateMux);
  if (restoreNeedsTimeCorrection) {
    restoreNeedsTimeCorrection = false;
    if (pauseActive && remaining > 0) {
      pauseStartedAt = millis();
      pauseDurationMs = remaining * 1000UL;
      persistencePending = true;
      corrected = true;
    } else if (pauseActive) {
      pauseActive = false;
      pauseStartedAt = millis();
      pauseDurationMs = 0;
      persistencePending = true;
      writeRelay(true);
      expired = true;
    }
  }
  portEXIT_CRITICAL(&stateMux);

  if (expired) {
    enqueueTelegramState(false);
    logMessage(LOG_INFO, "NTP confirmed restored pause had expired");
  } else if (corrected) {
    logMessage(LOG_INFO, "Corrected restored pause using NTP: %lu seconds",
               static_cast<unsigned long>(remaining));
  }
}

bool rawButtonHigh = true;
bool stableButtonHigh = true;
uint32_t buttonChangedAt = 0;

void serviceTriggerButton() {
  const uint32_t now = millis();
  const bool rawHigh = digitalRead(adminSettings.triggerPin) != LOW;
  if (rawHigh != rawButtonHigh) {
    rawButtonHigh = rawHigh;
    buttonChangedAt = now;
  }
  if (rawHigh != stableButtonHigh &&
      static_cast<uint32_t>(now - buttonChangedAt) >=
          adminSettings.buttonDebounceMs) {
    stableButtonHigh = rawHigh;
    if (!stableButtonHigh) startPause(TriggerSource::PHYSICAL);
  }
}

// Built-in authenticated WebServer; requests only mutate the shared state machine.
#if ENABLE_WEB
WebServer *webServer = nullptr;

const char WEB_PAGE[] PROGMEM = R"HTML(
<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<meta name="theme-color" content="#071b2b">
<title>AquaPause | Relay control</title>
<style>
:root{color-scheme:dark;--ink:#e8fbff;--muted:#9bbbc8;--aqua:#63f1d0;--blue:#48b9e8;--panel:rgba(12,43,59,.82);--line:rgba(157,225,236,.16)}
*{box-sizing:border-box}
body{min-height:100vh;margin:0;padding:32px 18px;font:15px/1.5 Inter,ui-sans-serif,system-ui,-apple-system,"Segoe UI",sans-serif;color:var(--ink);background:radial-gradient(ellipse at 50% -18%,#17627a 0,transparent 52%),radial-gradient(ellipse at 100% 80%,#103b54 0,transparent 38%),linear-gradient(155deg,#061522,#071d2b 55%,#092839);overflow-x:hidden}
body:before,body:after{content:"";position:fixed;z-index:-1;border:1px solid rgba(115,228,222,.12);border-radius:50%;pointer-events:none}
body:before{width:360px;height:360px;right:-170px;top:15%;box-shadow:0 0 0 32px rgba(80,205,202,.025),0 0 0 72px rgba(80,205,202,.02)}
body:after{width:220px;height:220px;left:-125px;bottom:8%;box-shadow:0 0 0 32px rgba(80,205,202,.025),0 0 0 72px rgba(80,205,202,.02)}
.shell{width:min(100%,720px);margin:0 auto}
.skip-link{position:absolute;z-index:10;top:-60px;left:12px;padding:10px 14px;border-radius:10px;background:var(--aqua);color:#06212b;font-weight:750}
.skip-link:focus-visible{top:12px;outline:3px solid #fff;outline-offset:3px}
.topbar{display:flex;align-items:center;justify-content:space-between;margin-bottom:58px}
.brand{display:flex;align-items:center;gap:12px;font-size:17px;font-weight:750;letter-spacing:.02em}
.brand-mark{display:grid;place-items:center;width:38px;height:38px;border:1px solid rgba(99,241,208,.28);border-radius:13px;background:linear-gradient(145deg,rgba(99,241,208,.2),rgba(72,185,232,.08));color:var(--aqua)}
.brand-mark svg{width:22px;height:22px}
.local-tag{padding:7px 11px;border:1px solid var(--line);border-radius:999px;color:#a6c8d3;font-size:10px;font-weight:700;letter-spacing:.13em}
.intro{margin-bottom:26px}
.eyebrow{display:flex;align-items:center;gap:9px;color:var(--aqua);font-size:11px;font-weight:750;letter-spacing:.18em;text-transform:uppercase}
.eyebrow:before{content:"";width:20px;height:1px;background:var(--aqua)}
h1{max-width:560px;margin:12px 0 10px;font-size:clamp(34px,7vw,54px);line-height:1.04;letter-spacing:-.045em;text-wrap:balance}
h1 span{color:var(--aqua)}
.intro p{max-width:490px;margin:0;color:var(--muted);font-size:15px}
.card{position:relative;overflow:hidden;padding:clamp(20px,5vw,34px);border:1px solid var(--line);border-radius:24px;background:linear-gradient(145deg,rgba(18,57,73,.93),var(--panel));box-shadow:0 24px 70px rgba(0,0,0,.28),inset 0 1px rgba(255,255,255,.045)}
.card:after{content:"";position:absolute;z-index:0;pointer-events:none;left:-10%;right:-10%;bottom:-95px;height:150px;border:1px solid rgba(99,241,208,.1);border-radius:50% 50% 0 0/40% 40% 0 0;background:linear-gradient(180deg,rgba(36,162,171,.08),rgba(23,117,151,.03))}
.card>*{position:relative;z-index:1}
.status-row{display:flex;align-items:center;justify-content:space-between;gap:12px}
.relay{display:flex;align-items:center;gap:12px}
.relay-light{width:11px;height:11px;border-radius:50%;background:var(--aqua);box-shadow:0 0 14px rgba(99,241,208,.72)}
.relay-light.paused{background:#ffbb69;box-shadow:0 0 14px rgba(255,187,105,.65)}
.relay-title{font-size:14px;font-weight:750;letter-spacing:.04em}
.relay-caption{display:block;color:var(--muted);font-size:12px}
.wifi{display:flex;align-items:center;gap:7px;padding:7px 10px;border:1px solid var(--line);border-radius:999px;color:#b9d1da;font-size:11px;white-space:nowrap}
.wifi-dot{width:7px;height:7px;border-radius:50%;background:var(--aqua);box-shadow:0 0 9px rgba(99,241,208,.55)}
.wifi.offline .wifi-dot{background:#ffbb69;box-shadow:none}
.timer{text-align:center;padding:35px 0 30px}
.timer-label{color:#92b5c2;font-size:10px;font-weight:750;letter-spacing:.2em}
.countdown{margin:5px 0 0;font-variant-numeric:tabular-nums;font-size:clamp(54px,13vw,78px);font-weight:730;line-height:1.15;letter-spacing:.035em;text-shadow:0 0 35px rgba(72,185,232,.2)}
.timer-caption{min-height:21px;color:var(--muted);font-size:13px}
.actions{display:grid;grid-template-columns:1.3fr 1fr;gap:12px}
button{min-height:52px;padding:12px 16px;border:1px solid transparent;border-radius:14px;font:inherit;font-weight:750;cursor:pointer;touch-action:manipulation;-webkit-tap-highlight-color:rgba(99,241,208,.18);transition:transform .15s,filter .15s,border-color .15s}
button:hover:not(:disabled){transform:translateY(-1px);filter:brightness(1.08)}
button:focus-visible{outline:3px solid rgba(99,241,208,.6);outline-offset:3px}
.pause-button{color:#06212b;background:linear-gradient(110deg,#71f1d0,#64d9e8);box-shadow:0 8px 24px rgba(68,211,198,.16)}
.cancel-button{color:#d8edf2;border-color:rgba(178,219,229,.2);background:rgba(255,255,255,.035)}
button:disabled{opacity:.42;cursor:not-allowed}
.message{min-height:23px;margin:14px 0 0;color:#a8cad3;text-align:center;font-size:12px}
.note{display:flex;justify-content:center;gap:8px;margin:19px 0 0;color:#8fb1be;font-size:12px;text-align:center}
.note svg{flex:none;width:15px;height:15px;color:var(--aqua)}
.health-grid{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:10px;margin:8px 0 22px}
.health-item{min-width:0;padding:12px;border:1px solid var(--line);border-radius:12px;background:rgba(2,20,31,.24)}
.health-label{display:block;color:#86aab7;font-size:10px;font-weight:700;letter-spacing:.1em;text-transform:uppercase}
.health-value{display:block;overflow-wrap:anywhere;margin-top:3px;color:#e3f8fa;font-size:13px;font-weight:650}
.admin{margin-top:20px;border:1px solid var(--line);border-radius:18px;background:rgba(7,29,43,.78)}
.admin summary{padding:16px 18px;color:var(--aqua);font-weight:750;cursor:pointer}
.admin summary:focus-visible{outline:3px solid rgba(99,241,208,.6);outline-offset:3px}
.admin-body{padding:0 18px 20px}
.admin-intro{color:var(--muted);font-size:13px}
.admin-grid{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:12px}
.admin-field{display:flex;flex-direction:column;gap:5px;min-width:0}
.admin-field.wide{grid-column:1/-1}
.admin-field label,.admin-label{color:#c3dce2;font-size:12px;font-weight:650}
.admin-field input,.admin-field select,.admin-field textarea{width:100%;min-height:44px;padding:10px 11px;border:1px solid rgba(157,225,236,.24);border-radius:10px;background:#092231;color:var(--ink);font:inherit}
.admin-field textarea{min-height:72px;resize:vertical}
.admin-field input:focus-visible,.admin-field select:focus-visible,.admin-field textarea:focus-visible{outline:3px solid rgba(99,241,208,.45);outline-offset:2px}
.admin-check{display:flex;align-items:flex-start;gap:10px;min-height:44px;color:#d4e9ed;font-size:13px}
.admin-check input{width:20px;height:20px;flex:none;margin:1px 0;accent-color:#63f1d0}
.admin-check input:focus-visible{outline:3px solid rgba(99,241,208,.6);outline-offset:3px}
.admin-hint{color:#8eafb9;font-size:11px}
.security-warning{margin:14px 0;padding:12px;border:1px solid rgba(255,187,105,.34);border-radius:11px;background:rgba(255,187,105,.06);color:#ffd39e;font-size:12px}
.admin-actions{display:flex;flex-wrap:wrap;gap:10px;margin-top:18px}
.admin-message{min-height:22px;margin-top:12px;color:#a8cad3;font-size:13px}
.save-button{display:inline-flex;align-items:center;justify-content:center;color:#06212b;background:linear-gradient(110deg,#71f1d0,#64d9e8)}
.spinner{display:inline-block;width:15px;height:15px;margin-right:8px;border:2px solid currentColor;border-right-color:transparent;border-radius:50%;animation:spin .8s linear infinite}
.spinner[hidden]{display:none}
@keyframes spin{to{transform:rotate(360deg)}}
.reset-button{color:#ffd39e;border-color:rgba(255,187,105,.3);background:rgba(255,187,105,.06)}
footer{margin-top:24px;color:#799ba8;font-size:11px;text-align:center}
@media(max-width:600px){body{padding:22px 14px}.topbar{margin-bottom:42px}.local-tag{font-size:9px;padding:6px 8px}.actions{grid-template-columns:1fr}.timer{padding:29px 0 24px}.admin-grid{grid-template-columns:1fr}.admin-field.wide{grid-column:auto}.health-grid{grid-template-columns:1fr 1fr}.admin-body{padding:0 14px 16px}}
@media(prefers-reduced-motion:reduce){*,*:before,*:after{scroll-behavior:auto!important;transition:none!important}.spinner{animation:none;border-right-color:currentColor}}
</style>
</head>
<body>
<div class="shell">
<a class="skip-link" href="#main-content">Skip to content</a>
<header class="topbar">
<div class="brand"><span class="brand-mark" aria-hidden="true"><svg viewBox="0 0 24 24" fill="none"><path d="M3 13c3.2-5.3 6.7-5.3 10 0s6.8 5.3 8 0M3 18c3.2-5.3 6.7-5.3 10 0s6.8 5.3 8 0" stroke="currentColor" stroke-width="1.8" stroke-linecap="round"/></svg></span>AquaPause</div>
<span class="local-tag">ESP32 · LOCAL CONTROL</span>
</header>
<main id="main-content">
<section class="intro">
<div class="eyebrow">Aquarium controller</div>
<h1>A little pause.<br><span>Right on time.</span></h1>
<p>Manage your relay from the same trusted Wi-Fi network. The ESP32 keeps the countdown locally.</p>
</section>
<section class="card" aria-label="Relay pause controls">
<div class="status-row">
<div class="relay"><span id="relayLight" class="relay-light" aria-hidden="true"></span><div><div id="relayState" class="relay-title" aria-live="polite">CONNECTING</div><span id="relayCaption" class="relay-caption">Reading device state</span></div></div>
<div id="wifiBadge" class="wifi"><span class="wifi-dot" aria-hidden="true"></span><span id="wifiStatus">Checking Wi-Fi</span></div>
</div>
<div class="timer"><div class="timer-label">TIME REMAINING</div><div id="remaining" class="countdown" role="timer" aria-live="off">--:--</div><div id="timerCaption" class="timer-caption">Connecting to your controller…</div></div>
<section class="health-grid" aria-label="Device health">
<div class="health-item"><span class="health-label">RainMaker cloud</span><span id="rainmakerStatus" class="health-value">Checking…</span></div>
<div class="health-item"><span class="health-label">Telegram bot</span><span id="telegramStatus" class="health-value">Checking…</span></div>
<div class="health-item"><span class="health-label">Device IP</span><span id="ipAddress" class="health-value">Checking…</span></div>
<div class="health-item"><span class="health-label">Device clock</span><span id="clockStatus" class="health-value">Checking…</span></div>
<div class="health-item"><span class="health-label">Battery RTC</span><span id="rtcStatus" class="health-value">Checking…</span></div>
<div class="health-item"><span class="health-label">Last action</span><span id="lastAction" class="health-value">Checking…</span></div>
<div class="health-item"><span class="health-label">Configuration</span><span id="configStatus" class="health-value">Checking…</span></div>
<div class="health-item"><span class="health-label">Uptime</span><span id="uptime" class="health-value">Checking…</span></div>
</section>
<div class="actions">
<button id="pauseButton" class="pause-button" type="button" onclick="act('/api/pause')">Start pause</button>
<button id="cancelButton" class="cancel-button" type="button" onclick="act('/api/cancel')" disabled>Cancel pause</button>
</div>
<p id="message" class="message" aria-live="polite"></p>
</section>
<details id="adminPanel" class="admin">
<summary>Administrator settings</summary>
<div class="admin-body">
<p class="admin-intro">Changes are saved in NVS and applied after an automatic reboot. Blank credential fields keep their saved values. Secrets are never sent back to this page.</p>
<form id="settingsForm" aria-label="Administrator settings">
<div class="admin-grid">
<div class="admin-field"><label for="durationMinutes">Pause duration (minutes)</label><input id="durationMinutes" name="durationMinutes" type="number" min="1" max="71582" autocomplete="off" required></div>
<div class="admin-field"><label for="retriggerPolicy">Re-trigger behavior</label><select id="retriggerPolicy" name="retriggerPolicy"><option value="restart">Restart the full pause</option><option value="ignore">Ignore while paused</option></select></div>
<div class="admin-field"><label for="relayPin">Relay GPIO</label><select id="relayPin" name="relayPin" autocomplete="off"></select></div>
<div class="admin-field"><label for="relayActiveLow">Relay active level</label><select id="relayActiveLow" name="relayActiveLow"><option value="true">Active-low</option><option value="false">Active-high</option></select></div>
<div class="admin-field"><label for="triggerPin">Trigger input GPIO</label><select id="triggerPin" name="triggerPin" autocomplete="off"></select></div>
<div class="admin-field"><label for="buttonDebounceMs">Button debounce (ms)</label><input id="buttonDebounceMs" name="buttonDebounceMs" type="number" min="10" max="500" autocomplete="off" required></div>
<div class="admin-field"><label for="statusLedPin">Status LED GPIO</label><select id="statusLedPin" name="statusLedPin" autocomplete="off"></select></div>
<div class="admin-field"><label for="statusLedActiveLow">LED active level</label><select id="statusLedActiveLow" name="statusLedActiveLow"><option value="false">Active-high</option><option value="true">Active-low</option></select></div>
<div class="admin-field"><label for="statusLedBlinkMs">LED blink interval (ms)</label><input id="statusLedBlinkMs" name="statusLedBlinkMs" type="number" min="100" max="5000" autocomplete="off" required></div>
<div class="admin-field"><label for="webPort">Web port</label><input id="webPort" name="webPort" type="number" min="1" max="65535" autocomplete="off" required></div>
<label class="admin-check wide"><input id="persistPause" name="persistPause" type="checkbox" autocomplete="off"><span>Resume pause after reboot when time data permits</span></label>
<div class="admin-field"><label for="persistIntervalSeconds">NVS save interval (seconds)</label><input id="persistIntervalSeconds" name="persistIntervalSeconds" type="number" min="10" max="600" autocomplete="off" required></div>
<div class="admin-field"><label for="timezone">POSIX time zone</label><input id="timezone" name="timezone" type="text" maxlength="39" autocomplete="off" spellcheck="false" required></div>
<div class="admin-field"><label for="ntp1">NTP server 1</label><input id="ntp1" name="ntp1" type="text" maxlength="63" autocomplete="off" spellcheck="false" required></div>
<div class="admin-field"><label for="ntp2">NTP server 2</label><input id="ntp2" name="ntp2" type="text" maxlength="63" autocomplete="off" spellcheck="false" required></div>
<div class="admin-field"><label for="ntp3">NTP server 3</label><input id="ntp3" name="ntp3" type="text" maxlength="63" autocomplete="off" spellcheck="false" required></div>
<p class="wide">RainMaker credentials from local <code>secrets.h</code> are copied into factory NVS before the agent starts. Wi-Fi connects first from the credentials below or from <code>secrets.h</code>.</p>
<label class="admin-check wide"><input id="enableRainmaker" name="enableRainmaker" type="checkbox" autocomplete="off"><span>Start RainMaker (firmware must include it)</span></label>
<label class="admin-check wide"><input id="enableTelegram" name="enableTelegram" type="checkbox" autocomplete="off"><span>Start Telegram (firmware must include it)</span></label>
<label class="admin-check wide"><input id="wifiOverride" name="wifiOverride" type="checkbox" autocomplete="off"><span>Use Wi-Fi credentials configured here instead of secrets.h (advanced)</span></label>
<div class="admin-field"><label for="wifiSsid">New Wi-Fi SSID</label><input id="wifiSsid" name="wifiSsid" type="text" maxlength="32" autocomplete="off" spellcheck="false" placeholder="Saved; enter with password to replace"></div>
<div class="admin-field"><label for="wifiPassword">New Wi-Fi password</label><input id="wifiPassword" name="wifiPassword" type="password" maxlength="64" autocomplete="new-password" spellcheck="false" placeholder="Saved; blank keeps current"></div>
<div class="admin-field"><label for="webUsername">New web username</label><input id="webUsername" name="webUsername" type="text" maxlength="39" autocomplete="username" spellcheck="false" placeholder="Saved; blank keeps current"></div>
<div class="admin-field"><label for="webPassword">New web password</label><input id="webPassword" name="webPassword" type="password" maxlength="95" autocomplete="new-password" spellcheck="false" placeholder="Saved; blank keeps current"></div>
<div class="admin-field wide"><label for="telegramToken">New Telegram bot token</label><input id="telegramToken" name="telegramToken" type="password" maxlength="95" autocomplete="new-password" spellcheck="false" placeholder="Saved; blank keeps current"></div>
<div class="admin-field wide"><label for="telegramChatIds">New allowed Telegram chat IDs</label><textarea id="telegramChatIds" name="telegramChatIds" maxlength="255" autocomplete="off" spellcheck="false" placeholder="Comma-separated IDs; saved list is never returned"></textarea></div>
<label class="admin-check"><input id="clearTelegramToken" name="clearTelegramToken" type="checkbox" autocomplete="off"><span>Clear Telegram bot token</span></label>
<label class="admin-check"><input id="clearTelegramChatIds" name="clearTelegramChatIds" type="checkbox" autocomplete="off"><span>Clear Telegram allowlist</span></label>
</div>
<div class="security-warning"><strong>HTTP security warning:</strong> this admin page is not encrypted. Passwords and tokens are hidden from status responses but are sent unencrypted when changed. Use only on a trusted private LAN; never use public/guest Wi-Fi or expose this port to the internet.</div>
<div class="admin-actions"><button class="save-button" type="submit"><span id="saveSpinner" class="spinner" aria-hidden="true" hidden></span><span id="saveLabel">Save settings and reboot</span></button><button id="resetSettings" class="reset-button" type="button">Restore compiled defaults</button></div>
<p id="adminMessage" class="admin-message" role="status" aria-live="polite"></p>
</form>
</div>
</details>
<div class="note"><svg viewBox="0 0 24 24" fill="none" aria-hidden="true"><path d="M12 3 5 6v5c0 4.7 2.8 8.2 7 10 4.2-1.8 7-5.3 7-10V6l-7-3Z" stroke="currentColor" stroke-width="1.6"/><path d="m9 12 2 2 4-4" stroke="currentColor" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round"/></svg><span>Timer runs on the ESP32—even if Wi-Fi or internet drops.</span></div>
</main>
<footer>Private local network · Authenticated access</footer>
</div>
<script>
const byId=id=>document.getElementById(id);
let settingsDirty=false,settingsSubmitting=false;
function formatTime(seconds){const m=Math.floor(seconds/60),s=seconds%60;return String(m).padStart(2,'0')+':'+String(s).padStart(2,'0');}
function setValue(id,value){byId(id).value=value;}
function fillPins(selectId,selected){const list=[4,13,14,16,17,18,19,21,22,23,25,26,27,32,33],select=byId(selectId);select.replaceChildren();for(const pin of list){const option=document.createElement('option');option.value=pin;option.textContent='GPIO '+pin;if(pin===selected)option.selected=true;select.appendChild(option);}}
function formatUptime(seconds){const d=Math.floor(seconds/86400),h=Math.floor(seconds%86400/3600),m=Math.floor(seconds%3600/60);return d?d+'d '+h+'h':h?h+'h '+m+'m':m+'m';}
async function refresh(){
try{
const r=await fetch('/api/status',{cache:'no-store'});if(!r.ok)throw Error(r.status);
const s=await r.json(),active=s.pauseActive,minutes=Math.ceil(s.durationSeconds/60);
byId('relayState').textContent=active?'RELAY PAUSED':'RELAY ON';
byId('relayCaption').textContent=active?'Relay output is OFF':'Normal operation';
byId('relayLight').classList.toggle('paused',active);
byId('remaining').textContent=formatTime(s.remainingSeconds);
byId('timerCaption').textContent=active?'Relay returns ON when the timer ends':'Ready for a new pause';
byId('pauseButton').textContent=active
?(s.retriggerPolicy==='restart'?'Restart pause · '+minutes+' min':'Pause already active')
:'Pause for '+minutes+' min';
byId('pauseButton').disabled=active&&s.retriggerPolicy==='ignore';
byId('cancelButton').disabled=!active;
byId('wifiStatus').textContent=s.wifiConnected?'Wi-Fi connected':'Wi-Fi offline';
byId('wifiBadge').classList.toggle('offline',!s.wifiConnected);
byId('rainmakerStatus').textContent=s.rainmakerEnabled?(s.rainmakerConnected?'Connected':'Offline'):'Disabled';
byId('telegramStatus').textContent=s.telegramEnabled?(s.telegramOnline?'Connected':'Offline / not configured'):'Disabled';
byId('ipAddress').textContent=s.wifiConnected?s.ip:'Not connected';
byId('clockStatus').textContent=s.localTime;
byId('rtcStatus').textContent=s.rtcDetected?(s.rtcTimeValid?'Ready':'Waiting for valid time'):'Not detected';
byId('lastAction').textContent=s.lastAction+' · '+s.lastActionAgeSeconds+'s ago';
byId('configStatus').textContent='GPIO '+s.relayPin+' / '+s.triggerPin+' / '+s.statusLedPin+' · '+s.retriggerPolicy;
byId('uptime').textContent=formatUptime(s.uptimeSeconds);
byId('message').textContent='';
}catch(e){
byId('message').textContent='Device status unavailable. The on-device timer continues independently.';
byId('wifiStatus').textContent='Link unavailable';
byId('wifiBadge').classList.add('offline');
}
}
async function act(path){
byId('message').textContent='Sending command…';
try{const r=await fetch(path,{method:'POST',cache:'no-store'});if(!r.ok)throw Error(r.status);byId('message').textContent='Controller updated.';await refresh();}
catch(e){byId('message').textContent='Command failed. Check your connection and try again.';}
}
async function loadAdminSettings(){
try{
const r=await fetch('/api/settings',{cache:'no-store'});if(!r.ok)throw Error(r.status);
const s=await r.json();
setValue('durationMinutes',Math.ceil(s.pauseDurationSeconds/60));
setValue('retriggerPolicy',s.retriggerPolicy);
fillPins('relayPin',s.relayPin);fillPins('triggerPin',s.triggerPin);fillPins('statusLedPin',s.statusLedPin);
setValue('relayActiveLow',String(s.relayActiveLow));setValue('statusLedActiveLow',String(s.statusLedActiveLow));
setValue('buttonDebounceMs',s.buttonDebounceMs);setValue('statusLedBlinkMs',s.statusLedBlinkMs);
setValue('webPort',s.webPort);byId('persistPause').checked=s.persistPause;
setValue('persistIntervalSeconds',s.persistIntervalSeconds);setValue('timezone',s.timezone);
setValue('ntp1',s.ntp1);setValue('ntp2',s.ntp2);setValue('ntp3',s.ntp3);
byId('enableRainmaker').checked=s.enableRainmaker;
byId('enableRainmaker').disabled=!s.rainmakerAvailable;byId('enableTelegram').checked=s.enableTelegram;
byId('enableTelegram').disabled=!s.telegramAvailable;byId('wifiOverride').checked=s.wifiOverride;
byId('adminMessage').textContent='Configured: custom Wi-Fi '+(s.customWifiConfigured?'yes':'no')+', web login '+(s.webAuthConfigured?'yes':'no')+', Telegram '+(s.telegramConfigured?'yes':'no')+'.';
}catch(e){byId('adminMessage').textContent='Could not load settings. Check the authenticated connection.';}
}
async function saveSettings(event){
event.preventDefault();if(!event.currentTarget.reportValidity())return;settingsSubmitting=true;
const submitButton=byId('settingsForm').querySelector('button[type="submit"]');
submitButton.disabled=true;submitButton.setAttribute('aria-busy','true');
byId('saveSpinner').hidden=false;byId('saveLabel').textContent='Saving settings…';
const n=id=>Number(byId(id).value),b=id=>byId(id).checked,v=id=>byId(id).value;
const body={pauseDurationMinutes:n('durationMinutes'),retriggerPolicy:v('retriggerPolicy'),
relayPin:n('relayPin'),triggerPin:n('triggerPin'),statusLedPin:n('statusLedPin'),
relayActiveLow:v('relayActiveLow')==='true',statusLedActiveLow:v('statusLedActiveLow')==='true',
buttonDebounceMs:n('buttonDebounceMs'),statusLedBlinkMs:n('statusLedBlinkMs'),webPort:n('webPort'),
persistPause:b('persistPause'),persistIntervalSeconds:n('persistIntervalSeconds'),
timezone:v('timezone'),ntp1:v('ntp1'),ntp2:v('ntp2'),ntp3:v('ntp3'),
enableRainmaker:b('enableRainmaker'),enableTelegram:b('enableTelegram'),
wifiOverride:b('wifiOverride'),wifiSsid:v('wifiSsid'),wifiPassword:v('wifiPassword'),
webUsername:v('webUsername'),webPassword:v('webPassword'),telegramToken:v('telegramToken'),
telegramChatIds:v('telegramChatIds'),clearTelegramToken:b('clearTelegramToken'),
clearTelegramChatIds:b('clearTelegramChatIds')};
byId('adminMessage').textContent='Saving settings…';
try{const r=await fetch('/api/settings',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body),cache:'no-store'});
const result=await r.json();if(!r.ok)throw Error(result.error||r.status);
settingsDirty=false;byId('adminMessage').textContent='Settings saved. Device will reboot shortly; reconnect using the updated address or Wi-Fi.';
}catch(e){settingsSubmitting=false;submitButton.disabled=false;submitButton.removeAttribute('aria-busy');
byId('saveSpinner').hidden=true;byId('saveLabel').textContent='Save settings and reboot';
byId('adminMessage').textContent=e.message||'Settings could not be saved.';}
}
async function resetSettings(){
if(!confirm('Restore the firmware defaults and reboot? The currently active configuration will be replaced.'))return;
settingsSubmitting=true;
try{const r=await fetch('/api/settings/reset',{method:'POST',cache:'no-store'});if(!r.ok)throw Error(r.status);settingsDirty=false;byId('adminMessage').textContent='Defaults restored. Device rebooting…';}
catch(e){settingsSubmitting=false;byId('adminMessage').textContent='Could not restore defaults.';}
}
byId('settingsForm').addEventListener('submit',saveSettings);
byId('settingsForm').addEventListener('input',()=>settingsDirty=true);
byId('settingsForm').addEventListener('change',()=>settingsDirty=true);
window.addEventListener('beforeunload',event=>{if(settingsDirty&&!settingsSubmitting){event.preventDefault();event.returnValue='';}});
byId('resetSettings').addEventListener('click',resetSettings);
byId('adminPanel').addEventListener('toggle',event=>{if(event.target.open)loadAdminSettings();});
refresh();setInterval(refresh,1000);
</script>
</body>
</html>
)HTML";

bool authenticateWebClient() {
  if (webServer != nullptr &&
      webServer->authenticate(adminSettings.webUsername, adminSettings.webPassword)) {
    return true;
  }
  if (webServer != nullptr) webServer->requestAuthentication();
  return false;
}

void sendWebError(int status, const char *message) {
  StaticJsonDocument<192> response;
  response["error"] = message;
  char json[224];
  serializeJson(response, json, sizeof(json));
  webServer->send(status, "application/json", json);
}

bool readOptionalBool(JsonObjectConst body, const char *key, uint8_t &destination) {
  if (!body.containsKey(key)) return true;
  const JsonVariantConst value = body[key];
  if (!value.is<bool>()) return false;
  destination = value.as<bool>() ? 1 : 0;
  return true;
}

bool readOptionalNumber(JsonObjectConst body, const char *key, uint32_t minimum,
                        uint32_t maximum, uint32_t &destination) {
  if (!body.containsKey(key)) return true;
  const JsonVariantConst value = body[key];
  if (!value.is<uint32_t>()) return false;
  const uint32_t parsed = value.as<uint32_t>();
  if (parsed < minimum || parsed > maximum) return false;
  destination = parsed;
  return true;
}

bool readOptionalText(JsonObjectConst body, const char *key, char *destination,
                      size_t capacity, bool blankKeepsValue = true) {
  if (!body.containsKey(key)) return true;
  const JsonVariantConst value = body[key];
  if (!value.is<const char *>()) return false;
  const char *text = value.as<const char *>();
  if (text[0] == '\0' && blankKeepsValue) return true;
  return copyBounded(destination, capacity, text);
}

bool validHostname(const char *text) {
  if (text[0] == '\0') return false;
  for (const char *cursor = text; *cursor != '\0'; ++cursor) {
    const unsigned char character = static_cast<unsigned char>(*cursor);
    if (!isalnum(character) && character != '-' && character != '.') return false;
  }
  return true;
}

bool validTimezone(const char *text) {
  if (text[0] == '\0') return false;
  for (const char *cursor = text; *cursor != '\0'; ++cursor) {
    const unsigned char character = static_cast<unsigned char>(*cursor);
    if (!isalnum(character) && character != '+' && character != '-' &&
        character != ',' && character != '.' && character != ':' &&
        character != '/') {
      return false;
    }
  }
  return true;
}

void requestDeviceRestart() {
  restartRequestedAt = millis();
  restartRequested.store(true);
}

void handleWebStatus() {
  if (!authenticateWebClient()) return;
  StaticJsonDocument<1024> response;
  const bool active = getPauseActiveSnapshot();
  const bool wifiOnline = WiFi.status() == WL_CONNECTED;
  const time_t epoch = time(nullptr);
  char clockText[40];
  char actionText[72];
  uint32_t actionAge = 0;
  getLocalClock(clockText, sizeof(clockText));
  getLastAction(actionText, sizeof(actionText), &actionAge);
  const String ip = wifiOnline ? WiFi.localIP().toString() : String("unavailable");

  response["relay"] = active ? "OFF" : "ON";
  response["pauseActive"] = active;
  response["remainingSeconds"] = getRemainingSeconds();
  response["durationSeconds"] = configuredPauseDurationSeconds.load();
  response["retriggerPolicy"] =
      adminSettings.retriggerPolicy == RETRIGGER_RESTART ? "restart" : "ignore";
  response["wifiConnected"] = wifiOnline;
  response["ip"] = ip;
  response["rainmakerEnabled"] = adminSettings.enableRainmaker != 0;
  response["rainmakerConnected"] = rainmakerConnected.load();
  response["telegramEnabled"] = adminSettings.enableTelegram != 0;
  response["telegramOnline"] = telegramIsOnline();
  response["timeSynced"] = validEpoch(epoch);
  response["rtcDetected"] = rtcDeviceDetected.load();
  response["rtcTimeValid"] = rtcClockValid.load();
  response["localTime"] = clockText;
  response["lastAction"] = actionText;
  response["lastActionAgeSeconds"] = actionAge;
  response["uptimeSeconds"] = millis() / 1000U;
  response["relayPin"] = adminSettings.relayPin;
  response["triggerPin"] = adminSettings.triggerPin;
  response["statusLedPin"] = adminSettings.statusLedPin;
  response["persistPause"] = adminSettings.persistPause != 0;

  char json[1024];
  const size_t length = serializeJson(response, json, sizeof(json));
  if (length == 0 || length >= sizeof(json)) {
    sendWebError(500, "status unavailable");
    return;
  }
  webServer->sendHeader("Cache-Control", "no-store");
  webServer->send(200, "application/json", json);
}

void handleAdminSettingsGet() {
  if (!authenticateWebClient()) return;
  StaticJsonDocument<1024> response;
  response["pauseDurationSeconds"] = configuredPauseDurationSeconds.load();
  response["retriggerPolicy"] =
      adminSettings.retriggerPolicy == RETRIGGER_RESTART ? "restart" : "ignore";
  response["relayPin"] = adminSettings.relayPin;
  response["triggerPin"] = adminSettings.triggerPin;
  response["statusLedPin"] = adminSettings.statusLedPin;
  response["relayActiveLow"] = adminSettings.relayActiveLow != 0;
  response["statusLedActiveLow"] = adminSettings.statusLedActiveLow != 0;
  response["buttonDebounceMs"] = adminSettings.buttonDebounceMs;
  response["statusLedBlinkMs"] = adminSettings.statusLedBlinkMs;
  response["webPort"] = adminSettings.webPort;
  response["persistPause"] = adminSettings.persistPause != 0;
  response["persistIntervalSeconds"] = adminSettings.persistIntervalMs / 1000U;
  response["timezone"] = adminSettings.timezone;
  response["ntp1"] = adminSettings.ntpServers[0];
  response["ntp2"] = adminSettings.ntpServers[1];
  response["ntp3"] = adminSettings.ntpServers[2];
  response["enableRainmaker"] = adminSettings.enableRainmaker != 0;
  response["enableTelegram"] = adminSettings.enableTelegram != 0;
  response["wifiOverride"] = adminSettings.wifiOverride != 0;
  response["customWifiConfigured"] = adminSettings.wifiOverride != 0;
  response["webAuthConfigured"] =
      adminSettings.webUsername[0] != '\0' && adminSettings.webPassword[0] != '\0';
  response["telegramConfigured"] =
      validTelegramToken(adminSettings.telegramToken) &&
      validTelegramChatIds(adminSettings.telegramChatIds);
  response["rainmakerAvailable"] = ENABLE_RAINMAKER != 0;
  response["telegramAvailable"] = ENABLE_TELEGRAM != 0;

  char json[1024];
  const size_t length = serializeJson(response, json, sizeof(json));
  if (length == 0 || length >= sizeof(json)) {
    sendWebError(500, "settings unavailable");
    return;
  }
  webServer->sendHeader("Cache-Control", "no-store");
  webServer->send(200, "application/json", json);
}

void handleAdminSettingsPost() {
  if (!authenticateWebClient()) return;
  AdminSettingsUpdateGuard updateGuard;
  if (!updateGuard.acquired()) {
    sendWebError(409, "another settings change is already applying");
    return;
  }
  if (getPauseActiveSnapshot()) {
    sendWebError(409, "cancel the active pause before changing settings");
    return;
  }
  if (webServer->arg("plain").length() > 2048) {
    sendWebError(413, "settings payload too large");
    return;
  }

  StaticJsonDocument<2048> request;
  const DeserializationError parseError =
      deserializeJson(request, webServer->arg("plain"));
  if (parseError || !request.is<JsonObject>()) {
    sendWebError(400, "invalid settings JSON");
    return;
  }
  const JsonObjectConst body = request.as<JsonObjectConst>();
  AdminSettings next = adminSettings;
  uint32_t value = (configuredPauseDurationSeconds.load() + 59U) / 60U;
  if (!readOptionalNumber(body, "pauseDurationMinutes", 1, 71582, value)) {
    sendWebError(400, "pause duration must be from 1 to 71582 minutes");
    return;
  }
  next.pauseDurationSeconds = value * 60U;
  if (body.containsKey("retriggerPolicy")) {
    const JsonVariantConst policy = body["retriggerPolicy"];
    if (!policy.is<const char *>()) {
      sendWebError(400, "invalid re-trigger policy");
      return;
    }
    const char *policyText = policy.as<const char *>();
    if (strcmp(policyText, "restart") == 0) {
      next.retriggerPolicy = RETRIGGER_RESTART;
    } else if (strcmp(policyText, "ignore") == 0) {
      next.retriggerPolicy = RETRIGGER_IGNORE;
    } else {
      sendWebError(400, "re-trigger policy must be restart or ignore");
      return;
    }
  }

  uint32_t numeric = next.relayPin;
  if (!readOptionalNumber(body, "relayPin", 0, 255, numeric)) {
    sendWebError(400, "invalid relay GPIO");
    return;
  }
  next.relayPin = static_cast<uint8_t>(numeric);
  numeric = next.triggerPin;
  if (!readOptionalNumber(body, "triggerPin", 0, 255, numeric)) {
    sendWebError(400, "invalid trigger GPIO");
    return;
  }
  next.triggerPin = static_cast<uint8_t>(numeric);
  numeric = next.statusLedPin;
  if (!readOptionalNumber(body, "statusLedPin", 0, 255, numeric)) {
    sendWebError(400, "invalid status LED GPIO");
    return;
  }
  next.statusLedPin = static_cast<uint8_t>(numeric);
  if (!isSafeGpioPin(next.relayPin) || !isSafeGpioPin(next.triggerPin) ||
      !isSafeGpioPin(next.statusLedPin) || next.relayPin == next.triggerPin ||
      next.relayPin == next.statusLedPin || next.triggerPin == next.statusLedPin) {
    sendWebError(400, "choose three distinct safe GPIOs from the available list");
    return;
  }

  if (!readOptionalBool(body, "relayActiveLow", next.relayActiveLow) ||
      !readOptionalBool(body, "statusLedActiveLow", next.statusLedActiveLow) ||
      !readOptionalBool(body, "persistPause", next.persistPause) ||
      !readOptionalBool(body, "enableRainmaker", next.enableRainmaker) ||
      !readOptionalBool(body, "enableTelegram", next.enableTelegram) ||
      !readOptionalBool(body, "wifiOverride", next.wifiOverride)) {
    sendWebError(400, "invalid boolean setting");
    return;
  }
  if ((!ENABLE_RAINMAKER && next.enableRainmaker) ||
      (!ENABLE_TELEGRAM && next.enableTelegram)) {
    sendWebError(400, "this interface is not included in the installed firmware");
    return;
  }

  numeric = next.buttonDebounceMs;
  if (!readOptionalNumber(body, "buttonDebounceMs", 10, 500, numeric)) {
    sendWebError(400, "button debounce must be from 10 to 500 ms");
    return;
  }
  next.buttonDebounceMs = static_cast<uint16_t>(numeric);
  numeric = next.statusLedBlinkMs;
  if (!readOptionalNumber(body, "statusLedBlinkMs", 100, 5000, numeric)) {
    sendWebError(400, "LED blink interval must be from 100 to 5000 ms");
    return;
  }
  next.statusLedBlinkMs = static_cast<uint16_t>(numeric);
  numeric = next.webPort;
  if (!readOptionalNumber(body, "webPort", 1, 65535, numeric)) {
    sendWebError(400, "web port must be from 1 to 65535");
    return;
  }
  next.webPort = static_cast<uint16_t>(numeric);
  numeric = next.persistIntervalMs / 1000U;
  if (!readOptionalNumber(body, "persistIntervalSeconds", 10, 600, numeric)) {
    sendWebError(400, "NVS interval must be from 10 to 600 seconds");
    return;
  }
  next.persistIntervalMs = numeric * 1000U;

  if (!readOptionalText(body, "timezone", next.timezone, sizeof(next.timezone), false) ||
      !validTimezone(next.timezone) ||
      !readOptionalText(body, "ntp1", next.ntpServers[0], sizeof(next.ntpServers[0]), false) ||
      !validHostname(next.ntpServers[0]) ||
      !readOptionalText(body, "ntp2", next.ntpServers[1], sizeof(next.ntpServers[1]), false) ||
      !validHostname(next.ntpServers[1]) ||
      !readOptionalText(body, "ntp3", next.ntpServers[2], sizeof(next.ntpServers[2]), false) ||
      !validHostname(next.ntpServers[2])) {
    sendWebError(400, "invalid timezone or NTP server");
    return;
  }

  bool wifiSsidProvided = body.containsKey("wifiSsid") &&
                          body["wifiSsid"].is<const char *>() &&
                          body["wifiSsid"].as<const char *>()[0] != '\0';
  bool wifiPasswordProvided = body.containsKey("wifiPassword") &&
                              body["wifiPassword"].is<const char *>() &&
                              body["wifiPassword"].as<const char *>()[0] != '\0';
  if (next.wifiOverride) {
    if ((wifiSsidProvided || wifiPasswordProvided) &&
        (!wifiSsidProvided || !wifiPasswordProvided)) {
      sendWebError(400, "enter both the new Wi-Fi SSID and password");
      return;
    }
    if (!adminSettings.wifiOverride && !wifiSsidProvided) {
      sendWebError(400, "enter an SSID and password to enable custom Wi-Fi");
      return;
    }
    if (wifiSsidProvided &&
        (!readOptionalText(body, "wifiSsid", next.wifiSsid,
                           sizeof(next.wifiSsid), false) ||
         !readOptionalText(body, "wifiPassword", next.wifiPassword,
                           sizeof(next.wifiPassword), false) ||
         next.wifiSsid[0] == '\0' || next.wifiPassword[0] == '\0')) {
      sendWebError(400, "invalid Wi-Fi credentials");
      return;
    }
  } else {
    next.wifiSsid[0] = '\0';
    next.wifiPassword[0] = '\0';
  }

  if (!readOptionalText(body, "webUsername", next.webUsername,
                        sizeof(next.webUsername)) ||
      !readOptionalText(body, "webPassword", next.webPassword,
                        sizeof(next.webPassword))) {
    sendWebError(400, "web credentials are too long");
    return;
  }
  if (body.containsKey("webUsername") &&
      body["webUsername"].is<const char *>() &&
      body["webUsername"].as<const char *>()[0] != '\0' &&
      strchr(next.webUsername, ':') != nullptr) {
    sendWebError(400, "web username cannot contain a colon");
    return;
  }
  if (body.containsKey("webPassword") &&
      body["webPassword"].is<const char *>() &&
      body["webPassword"].as<const char *>()[0] != '\0' &&
      strlen(next.webPassword) < 12) {
    sendWebError(400, "new web password must contain at least 12 characters");
    return;
  }

  uint8_t clearSecret = 0;
  if (!readOptionalBool(body, "clearTelegramToken", clearSecret)) {
    sendWebError(400, "invalid token-clear option");
    return;
  }
  if (clearSecret) next.telegramToken[0] = '\0';
  else if (!readOptionalText(body, "telegramToken", next.telegramToken,
                             sizeof(next.telegramToken))) {
    sendWebError(400, "Telegram token is too long");
    return;
  }
  const bool telegramTokenChanged =
      body.containsKey("telegramToken") &&
      body["telegramToken"].is<const char *>() &&
      body["telegramToken"].as<const char *>()[0] != '\0';
  clearSecret = 0;
  if (!readOptionalBool(body, "clearTelegramChatIds", clearSecret)) {
    sendWebError(400, "invalid allowlist-clear option");
    return;
  }
  if (clearSecret) next.telegramChatIds[0] = '\0';
  else if (!readOptionalText(body, "telegramChatIds", next.telegramChatIds,
                             sizeof(next.telegramChatIds))) {
    sendWebError(400, "Telegram allowlist is too long");
    return;
  }
  const bool telegramChatIdsChanged =
      body.containsKey("telegramChatIds") &&
      body["telegramChatIds"].is<const char *>() &&
      body["telegramChatIds"].as<const char *>()[0] != '\0';
  const bool telegramConfigurationChanged =
      telegramTokenChanged || telegramChatIdsChanged ||
      (body.containsKey("clearTelegramToken") &&
       body["clearTelegramToken"].is<bool>() &&
       body["clearTelegramToken"].as<bool>()) ||
      (body.containsKey("clearTelegramChatIds") &&
       body["clearTelegramChatIds"].is<bool>() &&
       body["clearTelegramChatIds"].as<bool>());
  if (next.enableTelegram &&
      (adminSettings.enableTelegram == 0 || telegramConfigurationChanged) &&
      (!validTelegramToken(next.telegramToken) ||
       !validTelegramChatIds(next.telegramChatIds))) {
    sendWebError(400, "Telegram needs a valid bot token and numeric chat allowlist");
    return;
  }

  if (!saveAdminSettings(next)) {
    logMessage(LOG_ERROR, "Failed to write admin settings to NVS");
    sendWebError(500, "settings could not be stored");
    return;
  }
  webServer->sendHeader("Cache-Control", "no-store");
  webServer->send(202, "application/json",
                  "{\"saved\":true,\"restartRequired\":true}");
  logMessage(LOG_INFO, "Admin settings updated; scheduling reboot");
  updateGuard.commit();
  requestDeviceRestart();
}

void handleAdminSettingsReset() {
  if (!authenticateWebClient()) return;
  AdminSettingsUpdateGuard updateGuard;
  if (!updateGuard.acquired()) {
    sendWebError(409, "another settings change is already applying");
    return;
  }
  if (getPauseActiveSnapshot()) {
    sendWebError(409, "cancel the active pause before resetting settings");
    return;
  }
  if (!preferencesReady) {
    sendWebError(500, "compiled defaults could not be restored");
    return;
  }
  if (persistenceMutex == nullptr ||
      xSemaphoreTake(persistenceMutex, portMAX_DELAY) != pdTRUE) {
    sendWebError(500, "settings storage is busy");
    return;
  }
  preferences.remove("admin");
  const bool removed = preferences.getBytesLength("admin") == 0;
  xSemaphoreGive(persistenceMutex);
  if (!removed) {
    sendWebError(500, "compiled defaults could not be restored");
    return;
  }
  webServer->send(202, "application/json", "{\"reset\":true,\"restartRequired\":true}");
  updateGuard.commit();
  requestDeviceRestart();
}

void handleWebPause() {
  if (!authenticateWebClient()) return;
  startPause(TriggerSource::WEB);
  handleWebStatus();
}

void handleWebCancel() {
  if (!authenticateWebClient()) return;
  cancelPause(TriggerSource::WEB);
  handleWebStatus();
}

void beginWebServer() {
  if (webServer == nullptr) webServer = new WebServer(adminSettings.webPort);
  if (webServer == nullptr) {
    logMessage(LOG_ERROR, "Could not allocate web server");
    return;
  }
  webServer->on("/", HTTP_GET, []() {
    if (!authenticateWebClient()) return;
    webServer->send_P(200, "text/html; charset=utf-8", WEB_PAGE);
  });
  webServer->on("/api/status", HTTP_GET, handleWebStatus);
  webServer->on("/api/settings", HTTP_GET, handleAdminSettingsGet);
  webServer->on("/api/settings", HTTP_POST, handleAdminSettingsPost);
  webServer->on("/api/settings/reset", HTTP_POST, handleAdminSettingsReset);
  webServer->on("/api/pause", HTTP_POST, handleWebPause);
  webServer->on("/api/cancel", HTTP_POST, handleWebCancel);
  webServer->onNotFound([]() {
    if (!authenticateWebClient()) return;
    webServer->send(404, "application/json", "{\"error\":\"not found\"}");
  });
  webServer->begin();
  logMessage(LOG_INFO, "Web server listening on port %u", adminSettings.webPort);
}
#endif

// RainMaker exposes pause-active as the Switch Power parameter.
#if ENABLE_RAINMAKER
Switch *rainmakerSwitch = nullptr;
uint32_t lastRainmakerReportAt = 0;
uint32_t lastRainmakerDetailsAt = 0;
bool rainmakerReportedActive = false;
int rainmakerReportedMinutes = -1;
bool rainmakerHasReported = false;
SemaphoreHandle_t rainmakerParamMutex = nullptr;

void rainmakerConnectionEvent(void *, esp_event_base_t eventBase,
                              int32_t eventId, void *) {
  if (eventBase != RMAKER_COMMON_EVENT) return;
  if (eventId == RMAKER_MQTT_EVENT_CONNECTED) {
    rainmakerConnected.store(true);
  } else if (eventId == RMAKER_MQTT_EVENT_DISCONNECTED) {
    rainmakerConnected.store(false);
  }
}

void rainmakerWriteCallback(Device *, Param *param, const param_val_t value,
                            void *, write_ctx_t *) {
  const char *paramName = param->getParamName();
  if (strcmp(paramName, "Configured Duration (min)") == 0) {
    const DurationUpdateResult durationResult =
        value.val.i > 0
            ? updateConfiguredDurationMinutes(static_cast<uint32_t>(value.val.i))
            : DurationUpdateResult::INVALID;
    if (durationResult != DurationUpdateResult::UPDATED) {
      logMessage(LOG_WARN, "RainMaker duration update rejected (%u)",
                 static_cast<unsigned>(durationResult));
    }
    if (xSemaphoreTake(rainmakerParamMutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
      logMessage(LOG_WARN, "RainMaker duration report mutex timed out");
      return;
    }
    const int currentMinutes = static_cast<int>(
        (configuredPauseDurationSeconds.load() + 59U) / 60U);
    const esp_err_t result = param->updateAndReport(::value(currentMinutes));
    xSemaphoreGive(rainmakerParamMutex);
    if (result != ESP_OK) {
      logMessage(LOG_WARN, "RainMaker duration report failed: %s",
                 esp_err_to_name(result));
    }
    return;
  }
  if (strcmp(paramName, ESP_RMAKER_DEF_POWER_NAME) != 0) return;
  if (value.val.b) startPause(TriggerSource::RAINMAKER);
  else cancelPause(TriggerSource::RAINMAKER);

  if (xSemaphoreTake(rainmakerParamMutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
    logMessage(LOG_WARN, "RainMaker parameter update mutex timed out");
    return;
  }
  const bool active = getPauseActiveSnapshot();
  const esp_err_t result = param->updateAndReport(::value(active));
  xSemaphoreGive(rainmakerParamMutex);
  if (result != ESP_OK) {
    logMessage(LOG_WARN, "RainMaker switch callback report failed: %s",
               esp_err_to_name(result));
  }
}

bool setRainmakerFactoryValue(const char *key, const char *value) {
  if (value == nullptr || value[0] == '\0') {
    logMessage(LOG_ERROR, "RainMaker factory credential '%s' is empty", key);
    return false;
  }

  const size_t valueLength = strlen(value);
  if (esp_rmaker_factory_get_size(key) == valueLength) {
    void *storedValue = esp_rmaker_factory_get(key);
    if (storedValue != nullptr) {
      const bool unchanged = memcmp(storedValue, value, valueLength) == 0;
      free(storedValue);
      if (unchanged) return true;
    }
  }

  const esp_err_t result = esp_rmaker_factory_set(
      key, const_cast<char *>(value), valueLength);
  if (result != ESP_OK) {
    logMessage(LOG_ERROR, "Could not write RainMaker factory value '%s': %s",
               key, esp_err_to_name(result));
    return false;
  }
  return true;
}

bool initializeRainmakerFactoryCredentials() {
  const esp_err_t initResult = esp_rmaker_factory_init();
  if (initResult != ESP_OK) {
    logMessage(LOG_ERROR, "Could not initialize RainMaker factory NVS: %s",
               esp_err_to_name(initResult));
    return false;
  }

  // These keys are read by the bundled RainMaker Classic agent.
  struct FactoryValue {
    const char *key;
    const char *value;
  };
  const FactoryValue values[] = {
      {"node_id", node_id},
      {"client_cert", certificate},
      {"client_key", private_key},
      {"mqtt_host", mqtt_host},
  };
  for (const FactoryValue &item : values) {
    if (!setRainmakerFactoryValue(item.key, item.value)) return false;
  }
  return true;
}

void beginRainmaker() {
  rainmakerParamMutex = xSemaphoreCreateMutex();
  if (rainmakerParamMutex == nullptr) {
    logMessage(LOG_ERROR, "Could not create RainMaker parameter mutex");
    return;
  }
  if (!initializeRainmakerFactoryCredentials()) {
    logMessage(LOG_ERROR, "RainMaker agent not started; identity setup failed");
    return;
  }
  RMaker.setTimeSync(true);
  Node node = RMaker.initNode("Relay Pause");
  rainmakerSwitch = new Switch("Relay Pause", nullptr, false);
  if (rainmakerSwitch == nullptr) {
    logMessage(LOG_ERROR, "Could not allocate RainMaker switch device");
    return;
  }
  rainmakerSwitch->addCb(rainmakerWriteCallback);
  Param minutesParam("Minutes Remaining", "esp.param.value", ::value(0), PROP_FLAG_READ);
  if (rainmakerSwitch->addParam(minutesParam) != ESP_OK) {
    logMessage(LOG_ERROR, "Could not add RainMaker remaining-minutes parameter");
  }
  Param durationParam("Configured Duration (min)", "esp.param.value",
                      ::value(static_cast<int>(
                          (configuredPauseDurationSeconds.load() + 59U) / 60U)),
                      PROP_FLAG_READ | PROP_FLAG_WRITE);
  if (durationParam.addBounds(::value(1), ::value(71582), ::value(1)) != ESP_OK) {
    logMessage(LOG_ERROR, "Could not set RainMaker duration bounds");
  }
  Param wifiParam("Wi-Fi Connected", "esp.param.value", ::value(false),
                  PROP_FLAG_READ);
  Param cloudParam("RainMaker Cloud", "esp.param.value", ::value(false),
                   PROP_FLAG_READ);
  Param ipParam("Wi-Fi IP", "esp.param.value", ::value("unavailable"),
                PROP_FLAG_READ);
  Param telegramParam("Telegram Online", "esp.param.value", ::value(false),
                      PROP_FLAG_READ);
  Param persistenceParam("Pause Persistence", "esp.param.value", ::value(false),
                         PROP_FLAG_READ);
  Param clockParam("Clock Synchronized", "esp.param.value", ::value(false),
                   PROP_FLAG_READ);
  Param localTimeParam("Local Time", "esp.param.value", ::value("not synchronized"),
                       PROP_FLAG_READ);
  Param lastActionParam("Last Action", "esp.param.value", ::value("boot"),
                        PROP_FLAG_READ);
  Param configParam("Configuration", "esp.param.value", ::value(""),
                    PROP_FLAG_READ);
  Param uptimeParam("Uptime (seconds)", "esp.param.value", ::value(0),
                    PROP_FLAG_READ);
  Param rtcParam("Battery RTC Detected", "esp.param.value", ::value(false),
                 PROP_FLAG_READ);
  Param rtcTimeParam("Battery RTC Valid", "esp.param.value", ::value(false),
                     PROP_FLAG_READ);
  Param retriggerParam("Re-trigger", "esp.param.value", ::value("restart"),
                       PROP_FLAG_READ);
  Param *extraParams[] = {&durationParam, &wifiParam, &cloudParam, &ipParam,
                          &telegramParam, &persistenceParam, &clockParam,
                          &localTimeParam, &lastActionParam, &configParam,
                          &uptimeParam, &rtcParam, &rtcTimeParam, &retriggerParam};
  for (Param *param : extraParams) {
    if (rainmakerSwitch->addParam(*param) != ESP_OK) {
      logMessage(LOG_ERROR, "Could not add RainMaker status parameter");
    }
  }
  if (node.addDevice(*rainmakerSwitch) != ESP_OK) {
    logMessage(LOG_ERROR, "Could not add switch device to RainMaker node");
  }
  const esp_err_t eventResult =
      esp_event_handler_register(RMAKER_COMMON_EVENT, ESP_EVENT_ANY_ID,
                                 rainmakerConnectionEvent, nullptr);
  if (eventResult != ESP_OK) {
    logMessage(LOG_ERROR, "RainMaker connection status handler failed: %s",
               esp_err_to_name(eventResult));
  }
  const esp_err_t startResult = RMaker.start();
  if (startResult != ESP_OK) {
    logMessage(LOG_ERROR, "RainMaker start failed: %s", esp_err_to_name(startResult));
  } else {
    WiFiProv.beginProvision(WIFI_PROV_SCHEME_BLE,
                            WIFI_PROV_SCHEME_HANDLER_NONE,
                            WIFI_PROV_SECURITY_1,
                            adminSettings.rainmakerPop,
                            adminSettings.rainmakerService,
                            nullptr, nullptr, false);
    logMessage(LOG_INFO,
               "RainMaker agent task started with configured factory identity");
  }
}

void serviceRainmakerStartup() {
  static bool startupAttempted = false;
  static bool waitingForTimeLogged = false;
  if (startupAttempted || !adminSettings.enableRainmaker ||
      WiFi.status() != WL_CONNECTED) {
    return;
  }
  if (!validEpoch(time(nullptr))) {
    if (!waitingForTimeLogged) {
      logMessage(LOG_INFO, "RainMaker startup waiting for network time");
      waitingForTimeLogged = true;
    }
    return;
  }

  startupAttempted = true;
  beginRainmaker();
}

void serviceRainmakerReports() {
  if (rainmakerSwitch == nullptr) return;
  const uint32_t now = millis();
  if (static_cast<uint32_t>(now - lastRainmakerReportAt) < 1000U) return;
  lastRainmakerReportAt = now;

  if (xSemaphoreTake(rainmakerParamMutex, pdMS_TO_TICKS(1000)) != pdTRUE) return;
  const bool active = getPauseActiveSnapshot();
  const uint32_t seconds = getRemainingSeconds();
  const int minutes = static_cast<int>((seconds + 59U) / 60U);
  const bool stateChanged = !rainmakerHasReported || active != rainmakerReportedActive;
  const bool minutesChanged = !rainmakerHasReported || minutes != rainmakerReportedMinutes;
  const bool detailsDue =
      !rainmakerHasReported ||
      static_cast<uint32_t>(now - lastRainmakerDetailsAt) >= 15000U;
  if (!stateChanged && !minutesChanged && !detailsDue) {
    xSemaphoreGive(rainmakerParamMutex);
    return;
  }

  if (stateChanged) {
    const esp_err_t result = rainmakerSwitch->updateAndReportParam(
        ESP_RMAKER_DEF_POWER_NAME, active);
    if (result != ESP_OK) {
      logMessage(LOG_WARN, "RainMaker switch report failed: %s", esp_err_to_name(result));
      xSemaphoreGive(rainmakerParamMutex);
      return;
    }
    rainmakerReportedActive = active;
  }
  if (minutesChanged) {
    const esp_err_t result =
        rainmakerSwitch->updateAndReportParam("Minutes Remaining", minutes);
    if (result != ESP_OK) {
      logMessage(LOG_WARN, "RainMaker minutes report failed: %s", esp_err_to_name(result));
      xSemaphoreGive(rainmakerParamMutex);
      return;
    }
    rainmakerReportedMinutes = minutes;
  }
  if (detailsDue) {
    const time_t epoch = time(nullptr);
    char clockText[40];
    char actionText[72];
    uint32_t actionAge = 0;
    char configText[96];
    getLocalClock(clockText, sizeof(clockText));
    getLastAction(actionText, sizeof(actionText), &actionAge);
    snprintf(configText, sizeof(configText), "GPIO %u/%u/%u; %s; %s",
             static_cast<unsigned>(adminSettings.relayPin),
             static_cast<unsigned>(adminSettings.triggerPin),
             static_cast<unsigned>(adminSettings.statusLedPin),
             adminSettings.relayActiveLow ? "relay active-low" : "relay active-high",
             adminSettings.retriggerPolicy == RETRIGGER_RESTART ? "restart" : "ignore");
    char actionWithAge[96];
    snprintf(actionWithAge, sizeof(actionWithAge), "%s (%lu sec ago)", actionText,
             static_cast<unsigned long>(actionAge));
    const bool wifiOnline = WiFi.status() == WL_CONNECTED;
    const String ip = wifiOnline ? WiFi.localIP().toString() : String("unavailable");
    const esp_err_t detailResults[] = {
        rainmakerSwitch->updateAndReportParam("Configured Duration (min)",
                                               static_cast<int>(
                                                   (configuredPauseDurationSeconds.load() + 59U) / 60U)),
        rainmakerSwitch->updateAndReportParam("Wi-Fi Connected", wifiOnline),
        rainmakerSwitch->updateAndReportParam("RainMaker Cloud",
                                               rainmakerConnected.load()),
        rainmakerSwitch->updateAndReportParam("Wi-Fi IP", ip.c_str()),
        rainmakerSwitch->updateAndReportParam("Telegram Online",
                                               telegramIsOnline()),
        rainmakerSwitch->updateAndReportParam("Pause Persistence",
                                               adminSettings.persistPause != 0),
        rainmakerSwitch->updateAndReportParam("Clock Synchronized",
                                               validEpoch(epoch)),
        rainmakerSwitch->updateAndReportParam("Local Time", clockText),
        rainmakerSwitch->updateAndReportParam("Last Action", actionWithAge),
        rainmakerSwitch->updateAndReportParam("Configuration", configText),
        rainmakerSwitch->updateAndReportParam("Uptime (seconds)",
                                               static_cast<int>(millis() / 1000U)),
        rainmakerSwitch->updateAndReportParam("Battery RTC Detected",
                                               rtcDeviceDetected.load()),
        rainmakerSwitch->updateAndReportParam("Battery RTC Valid",
                                               rtcClockValid.load()),
        rainmakerSwitch->updateAndReportParam(
            "Re-trigger", adminSettings.retriggerPolicy == RETRIGGER_RESTART
                             ? "restart" : "ignore")};
    bool detailsReported = true;
    for (esp_err_t result : detailResults) {
      if (result != ESP_OK) detailsReported = false;
    }
    lastRainmakerDetailsAt = now;
    if (!detailsReported) {
      logMessage(LOG_WARN, "RainMaker status detail report failed");
    }
  }
  rainmakerHasReported = true;
  xSemaphoreGive(rainmakerParamMutex);
}
#endif

// Telegram HTTPS requests run on their own task; the relay timer remains independent.
#if ENABLE_TELEGRAM
WiFiClientSecure telegramClient;
UniversalTelegramBot *telegramBot = nullptr;
TaskHandle_t telegramTaskHandle = nullptr;
bool telegramStartupAttempted = false;
long telegramLastUpdateId = 0;

bool telegramChatAllowed(const String &chatId) {
  const char *cursor = adminSettings.telegramChatIds;
  while (*cursor != '\0') {
    const char *separator = strchr(cursor, ',');
    const size_t length = separator == nullptr
                              ? strlen(cursor)
                              : static_cast<size_t>(separator - cursor);
    if (length == chatId.length() &&
        strncmp(cursor, chatId.c_str(), length) == 0) {
      return true;
    }
    if (separator == nullptr) break;
    cursor = separator + 1;
  }
  return false;
}

bool telegramConfigurationReady() {
  return validTelegramToken(adminSettings.telegramToken) &&
         validTelegramChatIds(adminSettings.telegramChatIds);
}

template <typename Callback>
void forEachAllowedChat(Callback callback) {
  const char *cursor = adminSettings.telegramChatIds;
  while (*cursor != '\0') {
    const char *separator = strchr(cursor, ',');
    const size_t length = separator == nullptr
                              ? strlen(cursor)
                              : static_cast<size_t>(separator - cursor);
    char chatId[24];
    if (length > 0 && length < sizeof(chatId)) {
      memcpy(chatId, cursor, length);
      chatId[length] = '\0';
      callback(chatId);
    }
    if (separator == nullptr) break;
    cursor = separator + 1;
  }
}

void telegramSendKeyboard(const String &chatId, const char *text) {
  static const char keyboard[] =
      "[[\"Pause\",\"Cancel\"],[\"Status\"]]";
  if (telegramBot == nullptr ||
      !telegramBot->sendMessageWithReplyKeyboard(
          chatId, text, "", keyboard, true, false, false)) {
    telegramConnected.store(false);
    logMessage(LOG_WARN, "Telegram reply failed");
  } else {
    telegramConnected.store(true);
    telegramLastSuccessAt.store(millis());
  }
}

void telegramSendStatus(const String &chatId) {
  char response[896];
  formatStatusText(response, sizeof(response));
  telegramSendKeyboard(chatId, response);
}

void telegramHandleMessage(const telegramMessage &message) {
  if (!telegramChatAllowed(message.chat_id)) {
    logMessage(LOG_WARN, "Ignored Telegram message from a non-whitelisted chat");
    return;
  }

  const String &text = message.text;
  if (text == "/start") {
    telegramSendKeyboard(message.chat_id,
                         "Relay Pause is ready. Use /pause, /cancel, /status, or /duration <minutes>.");
    telegramSendStatus(message.chat_id);
  } else {
    const int separator = text.indexOf(' ');
    const String command =
        separator < 0 ? text : text.substring(0, separator);
    if (command == "/duration" || command.startsWith("/duration@")) {
      String argument =
          separator < 0 ? String() : text.substring(separator + 1);
      argument.trim();
      char *end = nullptr;
      const unsigned long minutes =
          strtoul(argument.c_str(), &end, 10);
      if (argument.length() == 0 || end == argument.c_str() || *end != '\0' ||
          minutes < 1 || minutes > 71582) {
        telegramSendKeyboard(message.chat_id,
                             "Use /duration <minutes> with a value from 1 to 71582.");
        return;
      }
      const DurationUpdateResult result =
          updateConfiguredDurationMinutes(static_cast<uint32_t>(minutes));
      if (result == DurationUpdateResult::UPDATED) {
        telegramSendKeyboard(
            message.chat_id,
            "Pause duration updated. This applies to the next pause.");
        telegramSendStatus(message.chat_id);
      } else if (result == DurationUpdateResult::ACTIVE_PAUSE) {
        telegramSendKeyboard(message.chat_id,
                             "Cancel the active pause first; this changes the next pause.");
      } else if (result == DurationUpdateResult::BUSY) {
        telegramSendKeyboard(message.chat_id,
                             "Settings are applying. Please try again shortly.");
      } else if (result == DurationUpdateResult::STORAGE_ERROR) {
        telegramSendKeyboard(message.chat_id,
                             "Could not save the duration to device storage.");
      } else {
        telegramSendKeyboard(message.chat_id,
                             "Duration must be between 1 and 71582 minutes.");
      }
    } else if (text == "/pause" || text == "Pause" ||
               command == "/pause" || command.startsWith("/pause@")) {
      startPause(TriggerSource::TELEGRAM);
      telegramSendStatus(message.chat_id);
    } else if (text == "/cancel" || text == "Cancel" ||
               command == "/cancel" || command.startsWith("/cancel@")) {
      cancelPause(TriggerSource::TELEGRAM);
      telegramSendStatus(message.chat_id);
    } else if (text == "/status" || text == "Status" ||
               command == "/status" || command.startsWith("/status@")) {
      telegramSendStatus(message.chat_id);
    }
  }
}

void telegramTask(void *) {
  for (;;) {
    if (WiFi.status() != WL_CONNECTED || telegramBot == nullptr) {
      telegramConnected.store(false);
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }

    bool active;
    while (xQueueReceive(telegramEvents, &active, 0) == pdTRUE) {
      if (active) {
        char notification[96];
        const uint32_t minutes =
            (configuredPauseDurationSeconds.load() + 59U) / 60U;
        snprintf(notification, sizeof(notification), "Relay paused for %lu min",
                 static_cast<unsigned long>(minutes));
        forEachAllowedChat([&](const char *chatId) {
          telegramSendKeyboard(String(chatId), notification);
        });
      } else {
        forEachAllowedChat([&](const char *chatId) {
          telegramSendKeyboard(String(chatId), "Relay is back ON");
        });
      }
    }

    const int messageCount = telegramBot->getUpdates(telegramLastUpdateId + 1);
    if (messageCount < 0) {
      telegramConnected.store(false);
      logMessage(LOG_WARN, "Telegram getUpdates failed; retrying after backoff");
      vTaskDelay(pdMS_TO_TICKS(TELEGRAM_POLL_INTERVAL_MS));
      continue;
    }
    telegramConnected.store(true);
    telegramLastSuccessAt.store(millis());
    for (int i = 0; i < messageCount; ++i) {
      telegramHandleMessage(telegramBot->messages[i]);
      if (telegramBot->messages[i].update_id >= telegramLastUpdateId) {
        telegramLastUpdateId = telegramBot->messages[i].update_id;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(TELEGRAM_POLL_INTERVAL_MS));
  }
}

void beginTelegram() {
  if (!adminSettings.enableTelegram) {
    logMessage(LOG_INFO, "Telegram disabled in admin settings");
    return;
  }
  if (!telegramConfigurationReady()) {
    logMessage(LOG_WARN, "Telegram enabled but bot token/chat whitelist is not configured");
    return;
  }
  telegramEvents = xQueueCreate(8, sizeof(bool));
  if (telegramEvents == nullptr) {
    logMessage(LOG_ERROR, "Could not create Telegram event queue");
    return;
  }
  telegramClient.setCACert(TELEGRAM_ROOT_CA);
  telegramClient.setTimeout(TELEGRAM_SOCKET_TIMEOUT_MS);
  telegramBot = new UniversalTelegramBot(String(adminSettings.telegramToken),
                                         telegramClient);
  if (telegramBot == nullptr) {
    logMessage(LOG_ERROR, "Could not allocate Telegram bot");
    return;
  }
  const BaseType_t result = xTaskCreatePinnedToCore(
      telegramTask, "telegram", TELEGRAM_TASK_STACK_BYTES, nullptr,
      TELEGRAM_TASK_PRIORITY, &telegramTaskHandle, TELEGRAM_TASK_CORE);
  if (result != pdPASS) {
    telegramBot = nullptr;
    logMessage(LOG_ERROR, "Could not create Telegram task");
    return;
  }
  logMessage(LOG_INFO, "Telegram polling task started");
}

void serviceTelegramStartup() {
  // Wait for Wi-Fi before allocating TLS and Telegram client resources.
  if (telegramStartupAttempted || WiFi.status() != WL_CONNECTED) return;
  telegramStartupAttempted = true;
  beginTelegram();
}
#endif

bool timeConfigured = false;
uint32_t reconnectDelayMs = WIFI_RETRY_INITIAL_MS;
uint32_t reconnectAttemptAt = 0;

void configureNetworkTimeIfReady() {
  if (!timeConfigured && WiFi.status() == WL_CONNECTED) {
    sntp_set_time_sync_notification_cb(
        [](struct timeval *) { networkTimeSyncPending.store(true); });
    configTzTime(adminSettings.timezone, adminSettings.ntpServers[0],
                adminSettings.ntpServers[1], adminSettings.ntpServers[2]);
    timeConfigured = true;
    logMessage(LOG_INFO,
               "NTP synchronization requested (UTC epoch; local timezone %s)",
               adminSettings.timezone);
  }
}

void serviceWifiReconnect() {
  if (WiFi.status() == WL_CONNECTED) {
    reconnectDelayMs = WIFI_RETRY_INITIAL_MS;
    configureNetworkTimeIfReady();
    return;
  }
  if (!wifiCredentialsAvailable.load()) return;

  const uint32_t now = millis();
  if (static_cast<uint32_t>(now - reconnectAttemptAt) < reconnectDelayMs) return;
  reconnectAttemptAt = now;
  logMessage(LOG_WARN, "Wi-Fi reconnect attempt");
#if ENABLE_RAINMAKER
  if (adminSettings.enableRainmaker && !adminSettings.wifiOverride) {
    WiFi.reconnect();
  } else
#endif
  if (adminSettings.wifiOverride) {
    WiFi.begin(adminSettings.wifiSsid, adminSettings.wifiPassword);
  } else {
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  }
  const uint32_t doubledDelay = reconnectDelayMs * 2U;
  reconnectDelayMs = doubledDelay < static_cast<uint32_t>(WIFI_RETRY_MAX_MS)
                         ? doubledDelay
                         : static_cast<uint32_t>(WIFI_RETRY_MAX_MS);
}

void reportStartupBanner() {
  logMessage(LOG_INFO, "----------------------------------------");
  logMessage(LOG_INFO, "ESP32 Relay Pause firmware");
  logMessage(LOG_INFO, "Pause duration: %lu seconds; retrigger: %s",
             static_cast<unsigned long>(configuredPauseDurationSeconds.load()),
             adminSettings.retriggerPolicy == RETRIGGER_RESTART ? "RESTART" : "IGNORE");
  logMessage(LOG_INFO, "Web: %s | RainMaker: %s | Telegram: %s",
             ENABLE_WEB ? "enabled" : "disabled",
             adminSettings.enableRainmaker ? "enabled" : "disabled",
             adminSettings.enableTelegram ? "enabled" : "disabled");
  logMessage(LOG_INFO, "Wi-Fi IP: pending (joining configured network)");
  logMessage(LOG_INFO, "----------------------------------------");
}

void networkEvent(arduino_event_t *event) {
  switch (event->event_id) {
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      {
        const String ip = WiFi.localIP().toString();
        logMessage(LOG_INFO, "Connected; IP: %s", ip.c_str());
#if ENABLE_WEB
        if (adminSettings.webPort == 80) {
          logMessage(LOG_INFO, "Web UI: http://%s/", ip.c_str());
        } else {
          logMessage(LOG_INFO, "Web UI: http://%s:%u/", ip.c_str(),
                     adminSettings.webPort);
        }
#endif
      }
      break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      logMessage(LOG_WARN, "Wi-Fi disconnected; local timer continues");
      break;
    default:
      break;
  }
}

}  // namespace

void setup() {
  Serial.begin(115200);
  Serial.printf("\r\n[BOOT] setup entered; reset reason=%d\r\n",
                static_cast<int>(esp_reset_reason()));
  Serial.flush();

  initializeAdminDefaults();
  Serial.println("[BOOT] compiled defaults initialized");
  const uint32_t serialStart = millis();
  while (!Serial && static_cast<uint32_t>(millis() - serialStart) < 1500U) {
    yield();
  }

  persistenceMutex = xSemaphoreCreateMutex();
  if (persistenceMutex != nullptr) {
    preferencesReady = preferences.begin("relay-pause", false);
  } else {
    logMessage(LOG_ERROR, "Could not create NVS persistence mutex");
  }
  Serial.printf("[BOOT] NVS initialization complete (ready=%d)\r\n",
                preferencesReady ? 1 : 0);
  if (preferencesReady) {
    loadAdminSettings();
  } else {
    logMessage(LOG_ERROR, "Could not open NVS preferences; admin settings disabled");
  }
  Serial.println("[BOOT] admin settings load complete");
  setenv("TZ", adminSettings.timezone, 1);
  tzset();
  beginDs3231();
  Serial.println("[BOOT] RTC initialization complete");
  if (preferencesReady) restorePauseState();
  Serial.println("[BOOT] pause state restore complete");
  reportStartupBanner();

  pinMode(adminSettings.triggerPin, INPUT_PULLUP);
  rawButtonHigh = stableButtonHigh = digitalRead(adminSettings.triggerPin) != LOW;
  buttonChangedAt = millis();

  const bool relayOn = !getPauseActiveSnapshot();
  const bool relayOutputHigh = relayOn != (adminSettings.relayActiveLow != 0);
  digitalWrite(adminSettings.relayPin, relayOutputHigh ? HIGH : LOW);
  pinMode(adminSettings.relayPin, OUTPUT);
  writeRelay(!getPauseActiveSnapshot());

  digitalWrite(adminSettings.statusLedPin,
               adminSettings.statusLedActiveLow ? HIGH : LOW);
  pinMode(adminSettings.statusLedPin, OUTPUT);
  statusLedChangedAt = millis();
  writeStatusLed(false);

  const BaseType_t timerTaskResult = xTaskCreatePinnedToCore(
      pauseTimerTask, "pause_timer", 2048, nullptr, 3,
#if ENABLE_TELEGRAM
      &pauseTimerTaskHandle,
#else
      nullptr,
#endif
      1);
  if (timerTaskResult != pdPASS) {
    logMessage(LOG_ERROR, "Could not create independent pause timer task");
  }

  WiFi.setAutoReconnect(true);
  // Keep modem sleep enabled; ESP32 BLE/Wi-Fi coexistence requires it.
  WiFi.onEvent(networkEvent);
  WiFi.mode(WIFI_STA);
  wifiCredentialsAvailable.store(true);
  if (adminSettings.wifiOverride) {
    WiFi.begin(adminSettings.wifiSsid, adminSettings.wifiPassword);
    logMessage(LOG_INFO, "Joining Wi-Fi configured in administrator settings");
  } else {
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    logMessage(LOG_INFO, "Joining Wi-Fi configured in secrets.h");
  }

#if ENABLE_WEB
  beginWebServer();
#endif
}

void loop() {
  serviceTriggerButton();
  servicePauseTimer();
  serviceDs3231Time();
  serviceRestoreTimeCorrection();
  serviceWifiReconnect();
  servicePersistence();

#if ENABLE_WEB
  if (webServer != nullptr) webServer->handleClient();
#endif
#if ENABLE_RAINMAKER
  serviceRainmakerStartup();
  serviceRainmakerReports();
#endif
#if ENABLE_TELEGRAM
  serviceTelegramStartup();
#endif
  serviceStatusLed();
  if (restartRequested.load() &&
      static_cast<uint32_t>(millis() - restartRequestedAt) >= 2000U) {
    ESP.restart();
  }
  yield();
}
