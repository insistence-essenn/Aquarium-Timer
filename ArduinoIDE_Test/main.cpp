#include <Arduino.h>
#include <atomic>
#include <stdarg.h>
#include <string.h>
#include <time.h>
#include <Preferences.h>
#include <WiFi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "config.h"
#include "secrets.h"

#if ENABLE_WEB
#include <FS.h>
#include <WebServer.h>
#endif

#if ENABLE_RAINMAKER
#include <RMaker.h>
#include <WiFiProv.h>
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
std::atomic<bool> wifiConnectedOnce{false};

Preferences preferences;
bool preferencesReady = false;
uint32_t lastPeriodicSaveAt = 0;
SemaphoreHandle_t persistenceMutex = nullptr;
uint32_t statusLedChangedAt = 0;
bool statusLedOn = false;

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

bool getPauseActiveSnapshot() {
  portENTER_CRITICAL(&stateMux);
  const bool active = pauseActive;
  portEXIT_CRITICAL(&stateMux);
  return active;
}

void writeRelay(bool on) {
#if RELAY_ACTIVE_LOW
  digitalWrite(RELAY_PIN, on ? LOW : HIGH);
#else
  digitalWrite(RELAY_PIN, on ? HIGH : LOW);
#endif
}

void writeStatusLed(bool on) {
#if STATUS_LED_ACTIVE_LOW
  digitalWrite(STATUS_LED_PIN, on ? LOW : HIGH);
#else
  digitalWrite(STATUS_LED_PIN, on ? HIGH : LOW);
#endif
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
      STATUS_LED_BLINK_INTERVAL_MS) {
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

void startPause() {
  const uint32_t now = millis();
  portENTER_CRITICAL(&stateMux);
  if (pauseActive && RETRIGGER_POLICY == RETRIGGER_IGNORE) {
    portEXIT_CRITICAL(&stateMux);
    logMessage(LOG_INFO, "Pause already active; retrigger ignored");
    return;
  }
  pauseActive = true;
  pauseStartedAt = now;
  pauseDurationMs = PAUSE_DURATION_SECONDS * 1000UL;
  persistencePending = true;
  restoreNeedsTimeCorrection = false;
  writeRelay(false);
  portEXIT_CRITICAL(&stateMux);

  enqueueTelegramState(true);
  persistCurrentState();
  logMessage(LOG_INFO, "Pause started/restarted; relay is OFF");
}

void cancelPause() {
  bool changed = false;
  portENTER_CRITICAL(&stateMux);
  if (pauseActive) {
    pauseActive = false;
    pauseStartedAt = millis();
    pauseDurationMs = 0;
    persistencePending = true;
    restoreNeedsTimeCorrection = false;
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
  active = pauseActive;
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
      (getPauseActiveSnapshot() &&
       static_cast<uint32_t>(millis() - lastPeriodicSaveAt) >= PERSIST_INTERVAL_MS)) {
    persistCurrentState();
  }
}

void restorePauseState() {
#if PERSIST_PAUSE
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
    remaining = remainingFromClock > PAUSE_DURATION_SECONDS
                    ? PAUSE_DURATION_SECONDS
                    : static_cast<uint32_t>(remainingFromClock);
  } else if (hasValidEndEpoch) {
    restoreNeedsTimeCorrection = true;
  }

  if (remaining > PAUSE_DURATION_SECONDS) remaining = PAUSE_DURATION_SECONDS;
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
  portEXIT_CRITICAL(&stateMux);
  logMessage(LOG_INFO, "Restored pause with %lu seconds remaining",
             static_cast<unsigned long>(remaining));
#endif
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
  const uint32_t remaining =
      remainingFromClock > PAUSE_DURATION_SECONDS
          ? PAUSE_DURATION_SECONDS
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
  const bool rawHigh = digitalRead(TRIGGER_PIN) != LOW;
  if (rawHigh != rawButtonHigh) {
    rawButtonHigh = rawHigh;
    buttonChangedAt = now;
  }
  if (rawHigh != stableButtonHigh &&
      static_cast<uint32_t>(now - buttonChangedAt) >= BUTTON_DEBOUNCE_MS) {
    stableButtonHigh = rawHigh;
    if (!stableButtonHigh) startPause();
  }
}

// Built-in authenticated WebServer; requests only mutate the shared state machine.
#if ENABLE_WEB
WebServer webServer(WEB_PORT);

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
.topbar{display:flex;align-items:center;justify-content:space-between;margin-bottom:58px}
.brand{display:flex;align-items:center;gap:12px;font-size:17px;font-weight:750;letter-spacing:.02em}
.brand-mark{display:grid;place-items:center;width:38px;height:38px;border:1px solid rgba(99,241,208,.28);border-radius:13px;background:linear-gradient(145deg,rgba(99,241,208,.2),rgba(72,185,232,.08));color:var(--aqua)}
.brand-mark svg{width:22px;height:22px}
.local-tag{padding:7px 11px;border:1px solid var(--line);border-radius:999px;color:#a6c8d3;font-size:10px;font-weight:700;letter-spacing:.13em}
.intro{margin-bottom:26px}
.eyebrow{display:flex;align-items:center;gap:9px;color:var(--aqua);font-size:11px;font-weight:750;letter-spacing:.18em;text-transform:uppercase}
.eyebrow:before{content:"";width:20px;height:1px;background:var(--aqua)}
h1{max-width:560px;margin:12px 0 10px;font-size:clamp(34px,7vw,54px);line-height:1.04;letter-spacing:-.045em}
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
button{min-height:52px;padding:12px 16px;border:1px solid transparent;border-radius:14px;font:inherit;font-weight:750;cursor:pointer;transition:transform .15s,filter .15s,border-color .15s}
button:hover:not(:disabled){transform:translateY(-1px);filter:brightness(1.08)}
button:focus-visible{outline:3px solid rgba(99,241,208,.6);outline-offset:3px}
.pause-button{color:#06212b;background:linear-gradient(110deg,#71f1d0,#64d9e8);box-shadow:0 8px 24px rgba(68,211,198,.16)}
.cancel-button{color:#d8edf2;border-color:rgba(178,219,229,.2);background:rgba(255,255,255,.035)}
button:disabled{opacity:.42;cursor:not-allowed}
.message{min-height:23px;margin:14px 0 0;color:#a8cad3;text-align:center;font-size:12px}
.note{display:flex;justify-content:center;gap:8px;margin:19px 0 0;color:#8fb1be;font-size:12px;text-align:center}
.note svg{flex:none;width:15px;height:15px;color:var(--aqua)}
footer{margin-top:24px;color:#799ba8;font-size:11px;text-align:center}
@media(max-width:480px){body{padding:22px 14px}.topbar{margin-bottom:42px}.local-tag{font-size:9px;padding:6px 8px}.actions{grid-template-columns:1fr}.timer{padding:29px 0 24px}}
@media(prefers-reduced-motion:reduce){*,*:before,*:after{scroll-behavior:auto!important;transition:none!important}}
</style>
</head>
<body>
<div class="shell">
<header class="topbar">
<div class="brand"><span class="brand-mark" aria-hidden="true"><svg viewBox="0 0 24 24" fill="none"><path d="M3 13c3.2-5.3 6.7-5.3 10 0s6.8 5.3 8 0M3 18c3.2-5.3 6.7-5.3 10 0s6.8 5.3 8 0" stroke="currentColor" stroke-width="1.8" stroke-linecap="round"/></svg></span>AquaPause</div>
<span class="local-tag">ESP32 · LOCAL CONTROL</span>
</header>
<main>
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
<div class="actions">
<button id="pauseButton" class="pause-button" type="button" onclick="act('/api/pause')">Start pause</button>
<button id="cancelButton" class="cancel-button" type="button" onclick="act('/api/cancel')" disabled>Cancel pause</button>
</div>
<p id="message" class="message" aria-live="polite"></p>
</section>
<div class="note"><svg viewBox="0 0 24 24" fill="none" aria-hidden="true"><path d="M12 3 5 6v5c0 4.7 2.8 8.2 7 10 4.2-1.8 7-5.3 7-10V6l-7-3Z" stroke="currentColor" stroke-width="1.6"/><path d="m9 12 2 2 4-4" stroke="currentColor" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round"/></svg><span>Timer runs on the ESP32—even if Wi-Fi or internet drops.</span></div>
</main>
<footer>Private local network · Authenticated access</footer>
</div>
<script>
const byId=id=>document.getElementById(id);
function formatTime(seconds){const m=Math.floor(seconds/60),s=seconds%60;return String(m).padStart(2,'0')+':'+String(s).padStart(2,'0');}
async function refresh(){
try{
const r=await fetch('/api/status',{cache:'no-store'});if(!r.ok)throw Error(r.status);
const s=await r.json(),active=s.pauseActive,minutes=Math.ceil(s.durationSeconds/60);
byId('relayState').textContent=active?'RELAY PAUSED':'RELAY ON';
byId('relayCaption').textContent=active?'Relay output is OFF':'Normal operation';
byId('relayLight').classList.toggle('paused',active);
byId('remaining').textContent=formatTime(s.remainingSeconds);
byId('timerCaption').textContent=active?'Relay returns ON when the timer ends':'Ready for a new pause';
byId('pauseButton').textContent=active?'Restart pause · '+minutes+' min':'Pause for '+minutes+' min';
byId('cancelButton').disabled=!active;
byId('wifiStatus').textContent=s.wifiConnected?'Wi-Fi connected':'Wi-Fi offline';
byId('wifiBadge').classList.toggle('offline',!s.wifiConnected);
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
refresh();setInterval(refresh,1000);
</script>
</body>
</html>
)HTML";

bool authenticateWebClient() {
  if (webServer.authenticate(WEB_USERNAME, WEB_PASSWORD)) return true;
  webServer.requestAuthentication();
  return false;
}

void handleWebStatus() {
  if (!authenticateWebClient()) return;
  char json[160];
  const bool active = getPauseActiveSnapshot();
  const int count = snprintf(json, sizeof(json),
                             "{\"relay\":\"%s\",\"pauseActive\":%s,"
                             "\"remainingSeconds\":%lu,\"durationSeconds\":%lu,"
                             "\"wifiConnected\":%s}",
                             active ? "OFF" : "ON", active ? "true" : "false",
                             static_cast<unsigned long>(getRemainingSeconds()),
                             static_cast<unsigned long>(PAUSE_DURATION_SECONDS),
                             WiFi.status() == WL_CONNECTED ? "true" : "false");
  if (count < 0 || static_cast<size_t>(count) >= sizeof(json)) {
    webServer.send(500, "application/json", "{\"error\":\"status unavailable\"}");
    return;
  }
  webServer.sendHeader("Cache-Control", "no-store");
  webServer.send(200, "application/json", json);
}

void handleWebPause() {
  if (!authenticateWebClient()) return;
  startPause();
  handleWebStatus();
}

void handleWebCancel() {
  if (!authenticateWebClient()) return;
  cancelPause();
  handleWebStatus();
}

void beginWebServer() {
  webServer.on("/", HTTP_GET, []() {
    if (!authenticateWebClient()) return;
    webServer.send_P(200, "text/html; charset=utf-8", WEB_PAGE);
  });
  webServer.on("/api/status", HTTP_GET, handleWebStatus);
  webServer.on("/api/pause", HTTP_POST, handleWebPause);
  webServer.on("/api/cancel", HTTP_POST, handleWebCancel);
  webServer.onNotFound([]() {
    if (!authenticateWebClient()) return;
    webServer.send(404, "application/json", "{\"error\":\"not found\"}");
  });
  webServer.begin();
  logMessage(LOG_INFO, "Web server listening on port %u", WEB_PORT);
}
#endif

// RainMaker exposes pause-active as the Switch Power parameter.
#if ENABLE_RAINMAKER
Switch *rainmakerSwitch = nullptr;
uint32_t lastRainmakerReportAt = 0;
bool rainmakerReportedActive = false;
int rainmakerReportedMinutes = -1;
bool rainmakerHasReported = false;
std::atomic<bool> provisioningActive{true};
SemaphoreHandle_t rainmakerParamMutex = nullptr;

void rainmakerWriteCallback(Device *, Param *param, const param_val_t value,
                            void *, write_ctx_t *) {
  if (strcmp(param->getParamName(), ESP_RMAKER_DEF_POWER_NAME) != 0) return;
  if (value.val.b) startPause();
  else cancelPause();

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

void rainmakerProvisioningEvent(arduino_event_t *event) {
  switch (event->event_id) {
    case ARDUINO_EVENT_PROV_START:
      logMessage(LOG_INFO, "RainMaker SoftAP provisioning started; SSID: %s",
                 RAINMAKER_SERVICE_NAME);
      printQR(RAINMAKER_SERVICE_NAME, RAINMAKER_POP, "softap");
      break;
    case ARDUINO_EVENT_PROV_CRED_SUCCESS:
      provisioningActive.store(false);
      logMessage(LOG_INFO, "Wi-Fi credentials received from provisioning app");
      break;
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      provisioningActive.store(false);
      wifiConnectedOnce.store(true);
      {
        const String ip = WiFi.localIP().toString();
        logMessage(LOG_INFO, "Wi-Fi connected: %s", ip.c_str());
#if ENABLE_WEB
        logMessage(LOG_INFO, "Web UI: http://%s/", ip.c_str());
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

void beginRainmaker() {
  rainmakerParamMutex = xSemaphoreCreateMutex();
  if (rainmakerParamMutex == nullptr) {
    logMessage(LOG_ERROR, "Could not create RainMaker parameter mutex");
    return;
  }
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
  if (node.addDevice(*rainmakerSwitch) != ESP_OK) {
    logMessage(LOG_ERROR, "Could not add switch device to RainMaker node");
  }
  const esp_err_t timezoneResult = RMaker.enableTZService();
  if (timezoneResult != ESP_OK) {
    logMessage(LOG_WARN, "RainMaker time-zone service setup failed: %s",
               esp_err_to_name(timezoneResult));
  }
  const esp_err_t startResult = RMaker.start();
  if (startResult != ESP_OK) {
    logMessage(LOG_ERROR, "RainMaker start failed: %s", esp_err_to_name(startResult));
  }

  WiFi.onEvent(rainmakerProvisioningEvent);
  WiFiProv.beginProvision(WIFI_PROV_SCHEME_SOFTAP,
                          WIFI_PROV_SCHEME_HANDLER_NONE,
                          WIFI_PROV_SECURITY_1,
                          RAINMAKER_POP,
                          RAINMAKER_SERVICE_NAME);
  logMessage(LOG_INFO, "RainMaker initialized with SoftAP provisioning");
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
  if (!stateChanged && !minutesChanged) {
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
  rainmakerHasReported = true;
  xSemaphoreGive(rainmakerParamMutex);
}
#endif

// Telegram HTTPS requests run on their own task; the relay timer remains independent.
#if ENABLE_TELEGRAM
WiFiClientSecure telegramClient;
UniversalTelegramBot *telegramBot = nullptr;
TaskHandle_t telegramTaskHandle = nullptr;
long telegramLastUpdateId = 0;

bool telegramChatAllowed(const String &chatId) {
  for (size_t i = 0; i < TELEGRAM_ALLOWED_CHAT_ID_COUNT; ++i) {
    const char *allowedId = TELEGRAM_ALLOWED_CHAT_IDS[i];
    if (allowedId[0] != '\0' && strstr(allowedId, "replace-with-") == nullptr &&
        chatId == allowedId) {
      return true;
    }
  }
  return false;
}

bool telegramConfigurationReady() {
  if (TELEGRAM_BOT_TOKEN[0] == '\0' ||
      strstr(TELEGRAM_BOT_TOKEN, "replace-with-") != nullptr) {
    return false;
  }
  for (size_t i = 0; i < TELEGRAM_ALLOWED_CHAT_ID_COUNT; ++i) {
    const char *chatId = TELEGRAM_ALLOWED_CHAT_IDS[i];
    if (chatId[0] != '\0' && strstr(chatId, "replace-with-") == nullptr) return true;
  }
  return false;
}

void telegramSendKeyboard(const String &chatId, const char *text) {
  static const char keyboard[] =
      "[[\"Pause\",\"Cancel\"],[\"Status\"]]";
  if (!telegramBot->sendMessageWithReplyKeyboard(
          chatId, text, "", keyboard, true, false, false)) {
    logMessage(LOG_WARN, "Telegram reply failed");
  }
}

void telegramSendStatus(const String &chatId) {
  char response[96];
  const bool active = getPauseActiveSnapshot();
  const uint32_t remaining = getRemainingSeconds();
  snprintf(response, sizeof(response), "Relay %s. Pause remaining: %lu min %02lu sec.",
           active ? "OFF" : "ON",
           static_cast<unsigned long>(remaining / 60U),
           static_cast<unsigned long>(remaining % 60U));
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
                         "Relay Pause is ready. Use /pause, /cancel, or /status.");
  } else if (text == "/pause" || text == "Pause" ||
             text.startsWith("/pause@")) {
    startPause();
    telegramSendKeyboard(message.chat_id, "Pause request processed.");
  } else if (text == "/cancel" || text == "Cancel" ||
             text.startsWith("/cancel@")) {
    cancelPause();
    telegramSendKeyboard(message.chat_id, "Pause cancelled; relay is ON.");
  } else if (text == "/status" || text == "Status" ||
             text.startsWith("/status@")) {
    telegramSendStatus(message.chat_id);
  }
}

void telegramTask(void *) {
  for (;;) {
    if (WiFi.status() != WL_CONNECTED || telegramBot == nullptr) {
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }

    bool active;
    while (xQueueReceive(telegramEvents, &active, 0) == pdTRUE) {
      if (active) {
        char notification[64];
        const uint32_t minutes = (PAUSE_DURATION_SECONDS + 59U) / 60U;
        snprintf(notification, sizeof(notification), "Relay paused for %lu min",
                 static_cast<unsigned long>(minutes));
        for (size_t i = 0; i < TELEGRAM_ALLOWED_CHAT_ID_COUNT; ++i) {
          const char *chatId = TELEGRAM_ALLOWED_CHAT_IDS[i];
          if (chatId[0] != '\0' && strstr(chatId, "replace-with-") == nullptr) {
            telegramSendKeyboard(String(chatId), notification);
          }
        }
      } else {
        for (size_t i = 0; i < TELEGRAM_ALLOWED_CHAT_ID_COUNT; ++i) {
          const char *chatId = TELEGRAM_ALLOWED_CHAT_IDS[i];
          if (chatId[0] != '\0' && strstr(chatId, "replace-with-") == nullptr) {
            telegramSendKeyboard(String(chatId), "Relay is back ON");
          }
        }
      }
    }

    const int messageCount = telegramBot->getUpdates(telegramLastUpdateId + 1);
    if (messageCount < 0) {
      logMessage(LOG_WARN, "Telegram getUpdates failed; retrying after backoff");
      vTaskDelay(pdMS_TO_TICKS(TELEGRAM_POLL_INTERVAL_MS));
      continue;
    }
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
  telegramBot = new UniversalTelegramBot(TELEGRAM_BOT_TOKEN, telegramClient);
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
#endif

bool timeConfigured = false;
uint32_t reconnectDelayMs = WIFI_RETRY_INITIAL_MS;
uint32_t reconnectAttemptAt = 0;

void configureNetworkTimeIfReady() {
  if (!timeConfigured && WiFi.status() == WL_CONNECTED) {
    configTzTime(LOCAL_TIMEZONE, NTP_SERVER_1, NTP_SERVER_2, NTP_SERVER_3);
    timeConfigured = true;
    logMessage(LOG_INFO,
               "NTP synchronization requested (UTC epoch; local timezone %s)",
               LOCAL_TIMEZONE);
  }
}

void serviceWifiReconnect() {
  if (WiFi.status() == WL_CONNECTED) {
    reconnectDelayMs = WIFI_RETRY_INITIAL_MS;
    configureNetworkTimeIfReady();
    return;
  }
#if ENABLE_RAINMAKER
  if (provisioningActive.load() || !wifiConnectedOnce.load()) return;
#else
  if (!wifiConnectedOnce.load()) return;
#endif

  const uint32_t now = millis();
  if (static_cast<uint32_t>(now - reconnectAttemptAt) < reconnectDelayMs) return;
  reconnectAttemptAt = now;
  logMessage(LOG_WARN, "Wi-Fi reconnect attempt");
#if ENABLE_RAINMAKER
  WiFi.reconnect();
#else
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
#endif
  const uint32_t doubledDelay = reconnectDelayMs * 2U;
  reconnectDelayMs = doubledDelay < static_cast<uint32_t>(WIFI_RETRY_MAX_MS)
                         ? doubledDelay
                         : static_cast<uint32_t>(WIFI_RETRY_MAX_MS);
}

void reportStartupBanner() {
  logMessage(LOG_INFO, "----------------------------------------");
  logMessage(LOG_INFO, "ESP32 Relay Pause firmware");
  logMessage(LOG_INFO, "Pause duration: %lu seconds; retrigger: %s",
             static_cast<unsigned long>(PAUSE_DURATION_SECONDS),
             RETRIGGER_POLICY == RETRIGGER_RESTART ? "RESTART" : "IGNORE");
  logMessage(LOG_INFO, "Web: %s | RainMaker: %s | Telegram: %s",
             ENABLE_WEB ? "enabled" : "disabled",
             ENABLE_RAINMAKER ? "enabled" : "disabled",
             ENABLE_TELEGRAM ? "enabled" : "disabled");
  logMessage(LOG_INFO, "Wi-Fi IP: pending (joining network or provisioning)");
  logMessage(LOG_INFO, "----------------------------------------");
}

#if !ENABLE_RAINMAKER
void networkEvent(arduino_event_t *event) {
  switch (event->event_id) {
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      wifiConnectedOnce.store(true);
      {
        const String ip = WiFi.localIP().toString();
        logMessage(LOG_INFO, "Connected; IP: %s", ip.c_str());
#if ENABLE_WEB
        logMessage(LOG_INFO, "Web UI: http://%s/", ip.c_str());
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
#endif

}  // namespace

void setup() {
  Serial.begin(115200);
  const uint32_t serialStart = millis();
  while (!Serial && static_cast<uint32_t>(millis() - serialStart) < 1500U) {
    yield();
  }
  reportStartupBanner();

  pinMode(TRIGGER_PIN, INPUT_PULLUP);
  rawButtonHigh = stableButtonHigh = digitalRead(TRIGGER_PIN) != LOW;
  buttonChangedAt = millis();

#if PERSIST_PAUSE
  persistenceMutex = xSemaphoreCreateMutex();
  if (persistenceMutex != nullptr) {
    preferencesReady = preferences.begin("relay-pause", false);
  } else {
    logMessage(LOG_ERROR, "Could not create NVS persistence mutex");
  }
  if (preferencesReady) {
    restorePauseState();
  } else {
    logMessage(LOG_ERROR, "Could not open NVS preferences; reboot persistence disabled");
  }
#endif

  digitalWrite(RELAY_PIN, RELAY_ACTIVE_LOW ? HIGH : LOW);
  pinMode(RELAY_PIN, OUTPUT);
  writeRelay(!getPauseActiveSnapshot());

  digitalWrite(STATUS_LED_PIN, STATUS_LED_ACTIVE_LOW ? HIGH : LOW);
  pinMode(STATUS_LED_PIN, OUTPUT);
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
  WiFi.setSleep(false);
#if ENABLE_TELEGRAM
  beginTelegram();
#endif
#if ENABLE_RAINMAKER
  beginRainmaker();
#else
  WiFi.onEvent(networkEvent);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
#endif

#if ENABLE_WEB
  beginWebServer();
#endif
}

void loop() {
  serviceTriggerButton();
  servicePauseTimer();
  serviceRestoreTimeCorrection();
  serviceWifiReconnect();
  servicePersistence();

#if ENABLE_WEB
  webServer.handleClient();
#endif
#if ENABLE_RAINMAKER
  serviceRainmakerReports();
#endif
  serviceStatusLed();
  yield();
}
