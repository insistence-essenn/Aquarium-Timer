# ESP32 Aquarium Relay Pause Timer

An aquarium automation project for an ESP32 timed relay pause, built with
PlatformIO. A local `millis()` state machine turns the relay OFF for a
configurable interval and then returns it ON, independent of Wi-Fi or cloud
availability. Control and monitoring are available from an accessible
mobile/laptop web dashboard, the ESP RainMaker app, Telegram, and a physical
button.

This repository is useful for searches such as **ESP32 aquarium timer**,
**ESP32 timed relay**, **relay pause controller**, **ESP RainMaker switch**,
**ESP32 Telegram bot**, and **PlatformIO aquarium automation**.

Suggested GitHub topics: `esp32`, `aquarium`, `relay`, `esp-rainmaker`,
`telegram-bot`, `platformio`, `iot`, `home-automation`.

## Features

- Rollover-safe on-device timer and NVS recovery; NTP is used only for reboot
  recovery, never for the running countdown.
- Responsive aquarium-themed web dashboard and authenticated administrator
  settings panel.
- Shared status and control state across the web server, RainMaker, and
  Telegram, including connection health and the last trigger source.
- RainMaker SoftAP provisioning, allowlisted Telegram commands, and a
  debounced physical input.
- Runtime configuration is validated and persisted in NVS; most operational
  changes apply after a reboot without reflashing.
- Optional battery-backed DS3231 RTC preserves wall-clock time through Wi-Fi
  loss and power outages, allowing accurate pause recovery after reboot.
- Pause duration can be changed through web administration, Telegram
  `/duration <minutes>`, or the writable RainMaker duration parameter.

## Contents

- [Project assumptions and behavior](#assumptions)
- [PlatformIO build and upload](#platformio-target-and-dependencies)
- [Wiring and safety](#wiring)
- [Web dashboard and administrator settings](#web-interface)
- [RainMaker provisioning](#esp-rainmaker-provisioning)
- [Telegram setup](#telegram-bot)
- [Timekeeping and recovery](#timekeeping-and-reboot-fallback)
- [Testing and troubleshooting](#test-checklist)

PlatformIO firmware for a classic ESP32 DevKit/WROOM-32 board. The CP2102 is
the board's USB-to-serial bridge; it is not the microcontroller. The relay is
normally ON. A dry-contact button, authenticated web page, ESP RainMaker switch,
or whitelisted Telegram chat turns it OFF for the configured interval, then it
returns ON. Every interface uses the same pause state machine.

## Assumptions

- Target board: classic dual-core ESP32 DevKit/WROOM-32 with 4 MB flash. The
  PlatformIO board ID is `esp32dev`; choose the matching board variant if yours
  is an ESP32-S2/S3/C3 or another module.
- This firmware is not compatible with the earlier ESP8266 NodeMCU board. Make
  sure the replacement board is actually an ESP32 before wiring or uploading.
- USB serial bridge: CP2102 or CH340. This bridge only affects the COM port and
  upload driver, not the firmware target.
- Relay input is connected to GPIO26 and is active-low by default. The
  dry-contact calling-bell button is moved to GPIO27 and connects to GND.
- An external status LED is connected to GPIO25 through a 220-330 ohm
  resistor. During normal operation it is solid ON when Wi-Fi is connected and
  blinks while disconnected. It is always OFF during the timed relay pause.
- Pause duration is 1,800 seconds, retriggers restart the interval, and NVS
  persistence is enabled. Change these compile-time options in
  `include/config.h`.
- An optional DS3231 is supported on GPIO21 (SDA) and GPIO22 (SCL). Without
  this module, the running `millis()` timer still works offline, but an outage
  during power loss cannot be measured exactly unless network time is available
  at reboot.
- RainMaker SoftAP provisioning is enabled by default. With it enabled, supply
  Wi-Fi credentials through the RainMaker mobile app; `WIFI_SSID` and
  `WIFI_PASSWORD` are only used when RainMaker is disabled.
- `secrets.h.example` files contain placeholders. Local `secrets.h` files are
  ignored by Git; preserve an already populated secrets file and create one
  from the example only if it does not exist.

## Behavior and concurrency

The shared `startPause()`, `cancelPause()`, and `getRemainingSeconds()` routines
are used by the physical button, web handlers, RainMaker callback, and Telegram
task. A FreeRTOS critical section protects pause state. A dedicated high-
priority timer task on the other ESP32 core checks expiration using rollover-
safe `millis()` arithmetic; Wi-Fi, RainMaker, and Telegram do not determine
whether the relay returns ON. The timer never uses `delay()`.

The countdown is based only on rollover-safe `millis()` while the ESP32 is
running; NTP is never needed for the relay to return ON. Pause state is saved
to NVS on changes and every 60 seconds while paused. After reboot, a plausible
saved UTC end time is used when the clock is valid. If NTP is not available,
the last saved remaining-time estimate is used, then corrected when NTP becomes
available if a UTC end time was saved. That estimate is written every 60
seconds, so it may already be up to one interval old when power is lost. More
importantly, without a valid clock or external battery-backed RTC, the device
cannot know how long it remained unpowered; the total recovery error is
unbounded and a saved pause may resume even if its intended end time passed
during the outage. If no valid pause state remains, startup defaults safely to
relay ON.

NTP uses `pool.ntp.org`, `time.windows.com`, and `time.nist.gov`. Unix timestamps
remain UTC for recovery calculations; local time conversion is configured for
India Standard Time (UTC+05:30, `IST-5:30`). Time synchronization failures do
not affect the active local countdown. Network/cloud outages can delay remote
status updates or notifications, but do not stop the timer. Telegram HTTPS
work runs in its own task; web and cloud still share Wi-Fi and the ESP32's
network resources.

The web server is the Arduino core's built-in synchronous `WebServer`: it avoids
an additional async-server dependency and handles these short local endpoints
in the normal loop task. Basic Auth uses unencrypted HTTP, so expose it only to
a trusted LAN/VPN; never forward port 80 to the public internet.

## PlatformIO target and dependencies

| Item | Setting |
| --- | --- |
| PlatformIO environment | `esp32dev` |
| Platform | `espressif32 @ 6.13.0` |
| Bundled Arduino-ESP32 core | `2.0.17` |
| Board | `esp32dev` (classic ESP32 DevKit/WROOM-32) |
| Flash | 4 MB |
| Partition table | `partitions/rainmaker_4mb.csv` |
| Upload speed / serial monitor | 57600 / 115200 baud |
| Serial port default | COM7; change if Windows assigns another port |
| External libraries | ArduinoJson 6.21.5, UniversalTelegramBot 1.3.0 |
| Core-provided libraries | WiFi, WebServer, Preferences, ESP RainMaker, WiFiProv, Wire |
| RTC driver | Built-in DS3231 I2C support; no additional library |

The custom partition table reserves 20 KB for NVS, 8 KB for OTA metadata, two
0x1F0000-byte OTA app slots, and 24 KB for RainMaker factory NVS. The app and
OTA metadata offsets match the Arduino-ESP32 PlatformIO uploader (app at
`0x10000`, OTA metadata at `0xE000`). There is no filesystem or core-dump
partition because the firmware does not use a filesystem and both OTA slots
must remain large enough for the complete application. Use this same
partition table when building with Arduino IDE. A firmware upload that changes
the partition table can erase previously stored settings; the firmware will
then start with the relay ON unless a valid pause record remains.
The ESP-IDF boot log may report that no core-dump partition was found; this is
expected and does not prevent normal operation.

The PlatformIO pre-build hook in `scripts/patch_rmaker_sntp.py` updates the
bundled RainMaker header's deprecated `sntp.h` include to the supported
`esp_sntp.h` include. It makes only this idempotent, one-line change in the
installed framework package and fails clearly if the expected header changes.

The `scripts/compress_web_page.py` pre-build hook gzip-compresses the embedded
dashboard and generates a header under `.pio/build`; the server marks the page
as gzip encoded, which current browsers decode automatically. This keeps the
all-interfaces firmware within both OTA slots without disabling the optional
DS3231 support. The current firmware image is about 2,016,448 bytes, leaving
about 15 KB in each 0x1F0000-byte slot. RAM use is about 63 KB (19%). Recheck
the raw `.bin` size after adding libraries or features; the ELF size report
alone does not include the full image-header overhead.

Build and upload from VS Code / PlatformIO:

```powershell
pio run -e esp32dev
pio run -e esp32dev -t upload
pio device monitor -e esp32dev
```

Set `upload_port` and `monitor_port` in `platformio.ini` to the COM port shown
for your board. The upload speed is intentionally set to 57600 baud for a more
reliable full-flash transfer; close other serial monitors before uploading.

## Wiring

Move the existing button and relay signal wires to the ESP32 GPIO numbers
below. Board labels vary; use the printed GPIO labels, not NodeMCU D-labels.

```text
GPIO26  -> Relay IN
GPIO27  -> Optional momentary modular switch -> GND
GPIO25  -> 220-330 ohm resistor -> LED anode; LED cathode -> GND
VIN/5V  -> Relay VCC (for a 5 V module)
GND     -> Relay GND and shared control-side ground
```

![ESP32 DevKit relay, button, status LED, and isolated relay-contact wiring](./wiring-diagram.svg)

For the relay contacts, connect supply line/live to COM and NO to the load;
connect the other side of the load to neutral/supply return. Leave NC unused.
The diagram assumes a relay module with printed **VCC**, **GND**, and **IN**
terminals. Their physical order varies by module; follow the labels rather than
the terminal position shown schematically.

The optional modular switch must be a momentary, normally-open dry contact.
Connect its two switch terminals between GPIO27 and GND; it needs no external
power because GPIO27 uses the internal pull-up and a press pulls the input
LOW. Disconnect the switch from any bell transformer, mains, or other voltage
source before connecting it to the ESP32. Never connect 5 V or 3.3 V to the
switch/GPIO circuit.
The status LED's long leg (anode) connects through its resistor to GPIO25; its
short leg/flat side (cathode) connects to GND. This is a 3.3 V GPIO LED circuit,
not a 5 V connection. `STATUS_LED_ACTIVE_LOW` can be set to 1 only if the LED is
wired active-low instead.

For the optional DS3231 RTC, connect SDA to GPIO21, SCL to GPIO22, VCC to
ESP32 3V3, and GND to ESP32 GND. Use a 3.3 V-compatible module with 3.3 V
I2C pull-ups; do not pull SDA/SCL up to 5 V. Install the backup cell according
to the module manufacturer's instructions. Some modules charge rechargeable
cells, so do not install a non-rechargeable CR2032 in a board that charges its
backup cell. Set `ENABLE_DS3231_RTC` to 0 in `include/config.h` if no RTC is
installed or GPIO21/22 are needed for other devices.

The relay module's coil may need a separate regulated 5 V supply. Share its
ground with the ESP32 and do not back-feed 5 V into the board while USB is
connected. Verify that the relay input accepts 3.3 V logic and confirm relay
polarity with a meter and a low-voltage test load. Set `RELAY_ACTIVE_LOW` to 0
if the module energizes on HIGH.

With the default behavior, the relay coil is energized in the normal ON state,
so COM/NO can switch the load ON in normal operation and OFF during a pause.
Power loss releases the relay; the load may therefore turn OFF during a board
or supply failure. This firmware is not a safety interlock. Disconnect load
power while wiring; mains work must be enclosed, fused, separated from
low-voltage wiring, and checked by a qualified electrician.

## Configuration and secrets

1. Copy the example:

   ```powershell
   Copy-Item .\include\secrets.h.example .\include\secrets.h
   ```

2. Set `WEB_USERNAME` and a strong `WEB_PASSWORD`.
3. Create a Telegram bot and set its token and allowed chat ID(s) as described
   below. The chat IDs in the example are strings.
4. With `ENABLE_RAINMAKER 1`, provision Wi-Fi in the RainMaker app. If you set
   `ENABLE_RAINMAKER 0`, fill in `WIFI_SSID` and `WIFI_PASSWORD` instead.

Never commit `secrets.h` or share the Telegram token. `include/config.h` and
`include/secrets.h` provide compiled defaults; editable operational settings
are saved as runtime overrides in NVS.

## Web interface

After Wi-Fi provisioning, connect your phone or computer to the same trusted
Wi-Fi network/subnet as the ESP32. The Serial Monitor prints the device IP and
the direct URL (`http://<device-ip>/`) after it connects; a custom web port is
included in the URL. If you missed the
message, find the ESP32 in your router's DHCP/client list. Open that URL in a
browser and enter the current Basic Auth credentials (initially from
`include/secrets.h`; runtime overrides are stored in NVS). The
aquarium-themed page polls `/api/status` without a full reload. Guest Wi-Fi,
client/AP isolation, or different VLANs can prevent devices from reaching each
other; use a network that permits local device-to-device traffic.

This is plain HTTP on the local network, not HTTPS. Do not forward its port to
the internet. The UI and timer continue to run on the ESP32 if internet access
is unavailable, as long as the local Wi-Fi connection remains available.

- `GET /api/status`: relay state, pause state, remaining seconds, configured
  duration and policy, Wi-Fi/IP, RainMaker and Telegram connectivity, local
  clock, last action/source, uptime, GPIO configuration, and persistence state.
- `POST /api/pause`: start/restart the pause.
- `POST /api/cancel`: end the pause and turn the relay ON.

All routes, including unknown routes, require Basic Auth.

### Administrator settings

Open **Administrator settings** on the dashboard to edit the pause duration and
re-trigger policy; safe relay, button, and LED GPIOs and polarities; debounce,
LED, and NVS intervals; web port; NTP servers and timezone; RainMaker
provisioning details; Wi-Fi override credentials; web login; Telegram token and
allowlist; and whether RainMaker and Telegram start. Settings are validated,
stored together in NVS, and applied after an automatic reboot; changing them
does not require a firmware upload. Cancel an active pause before saving or
resetting settings. The web server stays enabled when compiled in, so the
administrator page remains available; build-time feature availability still
depends on the `ENABLE_*` flags.

The web panel changes the configured pause duration and applies it after its
normal settings reboot. Telegram `/duration <minutes>` and the writable
RainMaker **Configured Duration (min)** parameter save the new duration
immediately while idle. All duration changes apply to the next pause; an
active countdown is not lengthened or shortened by editing settings.

Saved passwords, bot tokens, Wi-Fi credentials, and allowlisted chat IDs are
never returned by the settings or status APIs. Leave a secret field blank to
keep its current value; use the explicit clear options for Telegram token or
allowlist. **Restore compiled defaults** removes runtime overrides and restores
values from `config.h` and `secrets.h` after reboot.

The selected web server is Arduino's built-in synchronous `WebServer`. Its
Basic Auth and settings traffic use **plain HTTP**; changing credentials in the
browser sends them unencrypted on the LAN. NVS contents are not encrypted
unless ESP32 flash encryption is enabled separately. Use only a trusted private
network, keep the device physically protected, and never forward the web port
to the public internet. This HTTP admin panel is not suitable for untrusted or
public networks.

When RainMaker is enabled, leave the custom Wi-Fi override unchecked to use
SoftAP provisioning. The override is useful for a known network or for
non-RainMaker operation. Complete a first-time RainMaker claim in the app
before switching an already-provisioned device to custom Wi-Fi credentials.

The dashboard and Telegram `/status` include relay/pause state, countdown,
configured duration and retrigger behavior, Wi-Fi/IP, RainMaker and Telegram
connectivity, local time synchronization, last action/source, uptime, GPIO
configuration, RTC health, and persistence state. RainMaker exposes
corresponding status parameters; its configured-duration parameter is writable.
A cloud-offline device cannot publish updates until its connection returns.

## Timekeeping and reboot fallback

While powered, the relay countdown always uses rollover-safe `millis()` and
does not depend on Wi-Fi, NTP, Telegram, or RainMaker. An optional battery-
backed DS3231 on GPIO21/22 seeds the system clock at boot and is updated when
network time synchronizes. NVS stores the UTC pause end time, so with a valid
DS3231 the remaining interval can be recovered accurately after reboot or a
power outage even when Wi-Fi is unavailable. NTP remains the preferred time
source when the network is reachable.

Without a battery-backed RTC, a running pause still completes offline as long
as the ESP32 remains powered. If power is lost, NVS can only restore its last
saved remaining-time estimate; it cannot measure the outage, so it cannot
guarantee the original end time. If both network time and the RTC are
unavailable at boot, firmware falls back to the saved estimate and corrects
it later if NTP becomes available. A relay cannot be energized while the ESP32
itself has no power; the RTC lets the controller recover the right state after
power returns.

The default NTP sources and India timezone can be changed through the
administrator panel. Unix timestamps remain UTC; timezone conversion affects
display only, never the timer interval.

## ESP RainMaker provisioning

1. Install the **ESP RainMaker** app from the iOS App Store or Google Play and
   sign in/create an account.
2. Build and flash with RainMaker enabled. On first startup, the serial log
   prints a QR code and the SoftAP provisioning service name
   (`RelayPause`) plus proof-of-possession (`relay123`).
3. In the app, add a device and scan the serial QR code (or enter the displayed
   provisioning details), connect to the device's temporary SoftAP when
   prompted, and provide the 2.4 GHz Wi-Fi credentials.
4. Complete claiming/onboarding in the app. The device exposes **Relay Pause**:
   Switch ON starts the pause, Switch OFF cancels it. **Configured Duration
   (min)** is writable while idle; remaining minutes, RTC/network health,
   Wi-Fi/IP, Telegram availability, clock/time, last action, uptime, GPIO
   configuration, and retrigger/persistence settings are read-only.

Provisioning uses SoftAP, not BLE. The service name and proof-of-possession are
compiled defaults and can be changed in the web administrator panel. Protect
the device during initial provisioning. SoftAP and normal station
Wi-Fi use the same radio and are not simultaneous network interfaces in normal
operation. The custom partition table provides NVS and dual OTA slots for
RainMaker operation. RainMaker/cloud offline does not disable local controls.

If provisioning must be reset, erase the device flash/NVS and provision it
again. This also clears saved pause state and credentials. Do not erase flash
while relying on a persisted pause.

## Telegram bot

1. In Telegram, message **@BotFather**, run `/newbot`, and initially set the
   token in `TELEGRAM_BOT_TOKEN` in `secrets.h.example`'s local copy. The token
   and allowlist can later be updated through the authenticated web admin page.
2. Start a private chat with the bot using `/start`. Obtain your numeric chat ID
   through a trusted method and put it in `TELEGRAM_ALLOWED_CHAT_IDS` as a
   quoted string in `secrets.h`, for example:

   ```cpp
   static const char *const TELEGRAM_ALLOWED_CHAT_IDS[] = {"123456789"};
   ```

3. Build and upload. Only allowlisted IDs can issue commands; other chats are
   ignored. Supported commands: `/start`, `/pause`, `/cancel`, `/status`, and
   `/duration <minutes>` (1-71582, while no pause is active).
   `/start` also shows Pause, Cancel, and Status keyboard buttons. `/status`
   returns the current relay, timing, connection, clock, GPIO, and persistence
   details.
4. Whitelisted chats receive pause-start and relay-restored notifications for
   state changes from any interface. Delivery is best-effort while online.

Telegram TLS uses the bundled public GoDaddy Root CA and validates the server
certificate; do not disable certificate validation to work around TLS errors.
If the trust chain changes, update the CA from its official source.

## Test checklist

- [ ] With the load disconnected, confirm the normal relay ON state and pause
      relay OFF state.
- [ ] Confirm the LED is solid ON on Wi-Fi, blinks without Wi-Fi, and turns OFF
      during a pause regardless of Wi-Fi.
- [ ] Press the GPIO27-to-GND button and check debounce (one trigger per press).
- [ ] Trigger pause from web, RainMaker, and Telegram; check other interfaces
      reflect the same state.
- [ ] Retrigger while paused and verify the configured administrator policy.
- [ ] Cancel from each available interface and confirm relay ON immediately.
- [ ] Let the timer expire; verify relay turns ON without Wi-Fi or internet.
- [ ] Drop Wi-Fi/cloud during pause; verify local timing continues.
- [ ] Reboot during pause; verify NVS recovery and NTP correction.
- [ ] With a DS3231 battery installed, disconnect Wi-Fi and reboot mid-pause;
      verify the saved UTC end time restores the correct remaining interval.
- [ ] Without a DS3231, confirm Wi-Fi loss alone does not interrupt the
      `millis()` countdown; note that time spent fully unpowered is unknowable.
- [ ] Change duration through the web panel, Telegram `/duration`, and RainMaker
      **Configured Duration (min)**; confirm it applies to the next pause.
- [ ] Change pause duration/retrigger policy in the web admin; verify it
      persists after reboot without a firmware upload.
- [ ] Try an unsafe or duplicate GPIO in the settings API/form and verify the
      change is rejected.
- [ ] Confirm settings/status APIs never return password, Wi-Fi, or Telegram
      secret values.
- [ ] Update web login and Telegram credentials; verify the new credentials
      take effect after reboot.
- [ ] Send Telegram command from a non-allowlisted chat; confirm it is ignored.
- [ ] Verify bad web credentials are challenged on the page, API routes, and
      unknown paths.
- [ ] Verify relay polarity and COM/NO behavior using a safe low-voltage load.

## Troubleshooting

- **RainMaker provisioning QR is missing:** check Serial Monitor at 115200,
  ensure `ENABLE_RAINMAKER` is 1, and verify SoftAP provisioning begins.
- **Provisioning fails or the app cannot claim the device:** use 2.4 GHz Wi-Fi,
  check the displayed service name/POP, ensure the phone can reach the SoftAP,
  and retry after a flash erase if the device has stale provisioning data.
- **Telegram is silent:** check the saved bot token and allowlist in the web
  admin panel, `/start`, internet, NTP time, and TLS logs. Do not use an
  insecure TLS mode.
- **RTC not detected or time invalid:** check DS3231 power, common ground,
  GPIO21/22 wiring, 3.3 V I2C levels, and the backup cell. Connect to Wi-Fi
  once so NTP can set an RTC whose oscillator-stop flag is set; check that
  GPIO21/22 are not assigned to relay, trigger, or LED outputs.
- **Web login fails:** use the current runtime credentials. Browsers may cache
  Basic Auth; retry in a private window. If runtime credentials are lost, use
  the administrator reset feature if you can still authenticate. If you cannot
  authenticate, erase/reflash the device and provision it again; this clears
  NVS settings and saved pause state, so do not do this during a pause.
- **Relay state is inverted:** disconnect the load, verify module input
  polarity, change relay polarity in Administrator settings, then reboot.
- **Button does not trigger:** check GPIO27-to-GND dry-contact wiring and that
  no external voltage is connected.
- **Upload cannot open COM port:** close Serial Monitor and other serial tools,
  verify the CP2102/CH340 device and driver in Device Manager, and choose the
  current COM port in PlatformIO.
