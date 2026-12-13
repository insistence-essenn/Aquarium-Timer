# ESP32 Aquarium Relay Pause Timer

[![Platform](https://img.shields.io/badge/platform-ESP32-00979D?logo=espressif&logoColor=white)](https://www.espressif.com/en/products/socs/esp32)
[![Framework](https://img.shields.io/badge/framework-Arduino-00979D?logo=arduino&logoColor=white)](https://www.arduino.cc/)
[![Build system](https://img.shields.io/badge/build-PlatformIO-F5822A?logo=platformio&logoColor=white)](https://platformio.org/)
[![License](https://img.shields.io/badge/license-Apache--2.0-3DA639)](LICENSE)

**Repository:** [github.com/insistence-essenn/Aquarium-Timer](https://github.com/insistence-essenn/Aquarium-Timer) · **Hardware:** classic ESP32 DevKit / ESP-WROOM-32 · **Status:** documented reference implementation

> Looking for an **ESP32 aquarium timer**, **fish-tank relay controller**,
> **timed feed-pump pause**, **ESP RainMaker aquarium automation**, or a
> **Wi-Fi relay timer with DS3231 backup RTC**? You are in the right project.
> Share or bookmark the canonical repository link above so builders find the
> current wiring, firmware, and security guidance.

An aquarium automation project for an ESP32 timed relay pause, built with
PlatformIO. A local `millis()` state machine turns the relay OFF for a
configurable interval and then returns it ON, independent of Wi-Fi or cloud
availability. Control and monitoring are available from an accessible
mobile/laptop web dashboard, the ESP RainMaker app, and a physical button.
Optional Telegram support is disabled in the default build.

## Why this project

Aquarium equipment should keep behaving predictably when cloud services or an
internet connection do not. This controller runs the pause countdown locally,
uses a physical button as a reliable fallback, and treats remote interfaces as
additional controls rather than timer dependencies. A battery-backed DS3231
can preserve wall-clock time through an outage, allowing a saved pause to be
recovered accurately after power returns.

| Need | What this project provides |
| --- | --- |
| Feed/maintenance pause | Turns the configured relay OFF, then restores it automatically. |
| Local-first operation | `millis()` timing continues without Wi-Fi, cloud, or Telegram. |
| Recovery after power loss | NVS persistence; optional DS3231 improves offline recovery accuracy. |
| Multiple controls | Momentary dry-contact switch, authenticated LAN dashboard, RainMaker, and optional Telegram. |
| Safe configuration | Validated runtime settings, GPIO conflict checks, and explicit mains-separation guidance. |

## Quick start

1. Use a **classic ESP32 DevKit/WROOM-32**, not an ESP8266 or ESP32-C3/S3 board.
2. Copy `include/secrets.h.example` to the ignored `include/secrets.h` and set
   Wi-Fi plus a strong dashboard password. Do not commit that file.
3. Wire the relay, button, LED, and optional DS3231 exactly as shown in the
   [wiring diagram](./wiring-diagram-rtc.svg). Leave mains disconnected for the
   first test.
4. Build and flash with PlatformIO:

   ```powershell
   pio run -e esp32dev -t upload
   pio device monitor -e esp32dev
   ```

5. Confirm the relay state using a safe low-voltage test load before connecting
   aquarium equipment. Open the printed local URL only from a trusted LAN.

The default pause is 30 minutes. A pause de-energizes an active-low relay;
canceling or expiry re-energizes it. Verify this behavior with your own relay,
because relay modules do not all use the same input polarity.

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
- Shared status and control state across the web server and RainMaker,
  including connection health and the last trigger source.
- RainMaker Classic starts after Wi-Fi and a valid system clock are available;
  its identity is loaded from the local secrets file.
- Optional Telegram commands are allowlisted but disabled by default to
  preserve ESP32 memory and CPU time.
- Runtime configuration is validated and persisted in NVS; most operational
  changes apply after a reboot without reflashing.
- Optional battery-backed DS3231 RTC preserves wall-clock time through Wi-Fi
  loss and power outages, allowing accurate pause recovery after reboot.
- Pause duration can be changed through web administration or the writable
  RainMaker parameter; Telegram `/duration <minutes>` is available only when
  Telegram is explicitly compiled in.

## Contents

- [Why this project](#why-this-project)
- [Quick start](#quick-start)
- [Project assumptions and behavior](#assumptions)
- [PlatformIO build and upload](#platformio-target-and-dependencies)
- [Wiring and safety](#wiring)
- [Architecture and production readiness](#architecture-and-production-readiness)
- [Web dashboard and administrator settings](#web-interface)
- [ESP RainMaker Classic](#esp-rainmaker-classic)
- [Telegram setup](#telegram-bot)
- [Timekeeping and recovery](#timekeeping-and-reboot-fallback)
- [Testing and troubleshooting](#test-checklist)
- [Security, deployment, and support](#security-deployment-and-support)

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
- RainMaker Classic is enabled by default and starts after Wi-Fi connects and
  the system clock becomes valid. The local identity is copied from
  `secrets.h` into the `fctry` partition before the agent starts.
- Telegram is disabled by default in `include/config.h`; the web settings page
  cannot enable it in this build.
- `secrets.h.example` files contain placeholders. Local `secrets.h` files are
  ignored by Git; preserve an already populated secrets file and create one
  from the example only if it does not exist.

## Behavior and concurrency

The shared `startPause()`, `cancelPause()`, and `getRemainingSeconds()` routines
are used by the physical button, web handlers, RainMaker callback, and Telegram
task (when compiled in). A FreeRTOS critical section protects pause state. A dedicated high-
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
status updates or notifications, but do not stop the timer. If enabled,
Telegram HTTPS work runs in its own task; web and cloud still share Wi-Fi and
the ESP32's network resources.

The web server is the Arduino core's built-in synchronous `WebServer`: it avoids
an additional async-server dependency and handles these short local endpoints
in the normal loop task. Basic Auth uses unencrypted HTTP, so expose it only to
a trusted LAN/VPN; never forward port 80 to the public internet.

## Architecture and production readiness

```text
Physical button ─┐
Web dashboard ──┼─> shared pause state ─> dedicated timer task ─> relay output
RainMaker ──────┤             │                      │
Telegram* ──────┘             │                      └─> NVS pause record
                               ├─> status LED / API / cloud reports
DS3231* ─> system clock ──────┴─> reboot-time recovery and NTP correction
```

`*` Optional. The running relay timer never requires a network connection,
RainMaker, Telegram, NTP, or an RTC.

| Area | Implemented behavior | Operator responsibility |
| --- | --- | --- |
| Timing | Rollover-safe local timer task; no blocking `delay()` in countdown control. | Test the configured duration and retrigger policy with the real relay. |
| Persistence | Saves pause state to NVS on change and periodically while paused. | Do not flash/erase during an active pause unless you accept state loss. |
| Power recovery | Uses RTC/NTP UTC time when valid; otherwise restores the latest estimate. | Install and test a compatible DS3231 and backup cell if outage accuracy matters. |
| Input safety | GPIO settings are range-checked and DS3231 pin conflicts are rejected. | Keep all button wiring dry-contact only; do not connect external voltage. |
| Network | Local dashboard uses authentication; remote integrations are optional. | Isolate the controller on a trusted network and keep credentials secret. |
| Electrical safety | Control and relay-contact wiring are separated in the diagram. | Use a correctly rated enclosure, fuse, relay, cable, and qualified mains installer. |

This is a capable controller firmware, not a certified safety system. Do not
use it as the sole protection against flooding, overheating, electric shock,
or loss of life/property. Add independent, appropriately rated protection for
any critical aquarium or mains-powered equipment.

### Repository layout

```text
src/main.cpp                 Production PlatformIO firmware
include/config.h             Compile-time defaults and GPIO assignments
include/secrets.h.example    Safe-to-commit secret template
aquarium_arduino/            Arduino IDE-compatible sketch copy
scripts/                     Build-time compatibility and dashboard compression hooks
partitions/                  Dual-OTA RainMaker partition table
wiring-diagram.svg           Editable wiring and electrical-safety diagram
```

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
`0x10000`, second OTA app at `0x200000`, OTA metadata at `0xE000`). There is no
filesystem or core-dump partition because the firmware does not use one and
both OTA slots must remain large enough for the complete application. Use this
same partition table when building with Arduino IDE. A firmware upload that changes
the partition table can erase previously stored settings; the firmware will
then start with the relay ON unless a valid pause record remains.
The ESP-IDF boot log may report that no core-dump partition was found; this is
expected and does not prevent normal operation.

The PlatformIO pre-build hooks patch the bundled RainMaker header's deprecated
`sntp.h` include to `esp_sntp.h`, correct the missing spaces around `PRIu32` in
the diagnostics format string, and update the Arduino BT-use fallback. The BT
patch makes the core link its strong `btInUse()` implementation. These
idempotent compatibility patches fail clearly if the expected framework source
changes.

The `scripts/compress_web_page.py` pre-build hook gzip-compresses the embedded
dashboard and generates a header under `.pio/build`; the server marks the page
as gzip encoded, which current browsers decode automatically. This keeps the
all-interfaces firmware within both OTA slots without disabling the optional
DS3231 support. The current firmware image is about 2,017,344 bytes, leaving
about 14 KB in each 0x1F0000-byte slot. RAM use is about 63 KB (19%). Recheck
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
3V3     -> DS3231 VCC (optional RTC; use 3.3 V I2C levels)
GPIO21  -> DS3231 SDA
GPIO22  -> DS3231 SCL
```

![ESP32 DevKit relay, button, status LED, optional DS3231 RTC, and isolated relay-contact wiring](./wiring-diagram-rtc.svg)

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
4. Configure `WIFI_SSID` and `WIFI_PASSWORD` in `include/secrets.h`. Wi-Fi
   connection starts before the RainMaker agent. Install the matching RainMaker
   host-driven identity in the `fctry` partition separately; do not put the
   private key in source code or `secrets.h`.

Never commit `secrets.h` or share the Telegram token. `include/config.h` and
`include/secrets.h` provide compiled defaults; editable operational settings
are saved as runtime overrides in NVS.

## Web interface

After Wi-Fi connects, connect your phone or computer to the same trusted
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
LED, and NVS intervals; web port; NTP servers and timezone; Wi-Fi override
credentials; web login; Telegram token and
allowlist; and whether RainMaker and Telegram start. Settings are validated,
stored together in NVS, and applied after an automatic reboot; changing them
does not require a firmware upload. Cancel an active pause before saving or
resetting settings. The web server stays enabled when compiled in, so the
administrator page remains available; build-time feature availability still
depends on the `ENABLE_*` flags.
Telegram is not compiled into the default firmware (`ENABLE_TELEGRAM=0`), so
its settings remain unavailable until that flag is explicitly enabled.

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

The firmware starts `WiFi.begin()` with the configured credentials before
starting the Classic agent. Before RainMaker node initialization, it copies the
identity in the local, Git-ignored `include/secrets.h` into factory NVS using
the keys `node_id`, `client_cert`, `client_key`, and `mqtt_host`. These values
must belong to the same RainMaker deployment. The factory partition is
initialized and updated only when a value changes; an NVS error prevents the
RainMaker agent from starting. Do not commit `secrets.h` or distribute firmware
images containing a private key. The administrator Wi-Fi override, when
enabled, is used before the RainMaker agent as well.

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

## ESP RainMaker Classic

This firmware uses the **ESP RainMaker Classic Agent** provided by the ESP32
Arduino core (`RMaker.h`), based on Espressif's open-source
[`esp-rainmaker` repository](https://github.com/espressif/esp-rainmaker). It is
not RainMaker Neo and does not run a self-hosted RainMaker cloud server.

1. Use the **ESP RainMaker** app/service that corresponds to the deployment
   where the device certificate was issued.
2. Before flashing, ensure the `fctry` partition contains the matching
   host-driven RainMaker identity. The certificate, private key, node ID, and
   MQTT endpoint must belong together. Use Espressif's admin CLI to create the
   factory NVS image; never commit or paste the private key into this project.
3. Configure the 2.4 GHz network in `include/secrets.h` (or enable the web
   administrator's Wi-Fi override). On startup the ESP32 joins that network
   first, then starts the Classic agent using its factory identity. Serial
   output reports Wi-Fi and RainMaker cloud state; no BLE QR is expected.
4. Once the device is online, the app exposes **Relay Pause**: Switch ON starts
   the pause and Switch OFF cancels it. **Configured Duration (min)** is
   writable while idle; remaining minutes, RTC/network health, Wi-Fi/IP,
   Telegram availability, clock/time, last action, uptime, GPIO configuration,
   and retrigger/persistence settings are read-only.

The partition table reserves 24 KB at `0x3F0000` for RainMaker factory NVS.
The firmware seeds that partition from `secrets.h` at startup, so a separate
factory-NVS image is not required. If the supplied identity is invalid or
belongs to another deployment, Wi-Fi still connects, but the RainMaker agent
cannot authenticate. RainMaker/cloud offline does not disable local controls.

## Telegram bot

Telegram is optional and disabled in the default firmware to avoid the CPU and
heap pressure observed when its HTTPS polling ran alongside RainMaker. The
following setup applies only to builds with `ENABLE_TELEGRAM=1`.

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
- [ ] Trigger pause from web and RainMaker; check both reflect the same state.
- [ ] If Telegram is compiled in, trigger pause there and check other
      interfaces reflect the same state.
- [ ] Retrigger while paused and verify the configured administrator policy.
- [ ] Cancel from each available interface and confirm relay ON immediately.
- [ ] Let the timer expire; verify relay turns ON without Wi-Fi or internet.
- [ ] Drop Wi-Fi/cloud during pause; verify local timing continues.
- [ ] Reboot during pause; verify NVS recovery and NTP correction.
- [ ] With a DS3231 battery installed, disconnect Wi-Fi and reboot mid-pause;
      verify the saved UTC end time restores the correct remaining interval.
- [ ] Without a DS3231, confirm Wi-Fi loss alone does not interrupt the
      `millis()` countdown; note that time spent fully unpowered is unknowable.
- [ ] Change duration through the web panel and RainMaker **Configured
      Duration (min)**; confirm it applies to the next pause.
- [ ] If Telegram is compiled in, change duration with `/duration`.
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

- **RainMaker is offline:** confirm Wi-Fi connects and NTP sets a valid clock.
  The firmware copies the matching node ID, certificate, private key, and MQTT
  endpoint from local `secrets.h` into factory NVS before starting the agent.
  Check for NVS setup errors and TLS verification errors in the serial log.
- **`-Wliteral-suffix` from `esp_diagnostics.h`:** the PlatformIO pre-build
  hook fixes the bundled `PRIu32` string concatenation. Confirm the pre-build
  script ran and that the expected framework version is installed.
- **Telegram is unavailable:** it is disabled in the default build. If enabled,
  check the saved bot token and allowlist, internet access, NTP time, and TLS
  logs. Do not use an insecure TLS mode.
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

## Security, deployment, and support

### Before placing the controller into service

- [ ] Keep `include/secrets.h` private; use unique Wi-Fi, web, RainMaker, and
      Telegram credentials.
- [ ] Change the default dashboard password before the first network connection.
- [ ] Place the ESP32 on a trusted LAN/VLAN. Do not expose its HTTP port to the
      public internet and do not use an untrusted guest Wi-Fi network.
- [ ] Validate relay polarity, GPIO assignment, and COM/NO behavior with a
      meter and a low-voltage load.
- [ ] Confirm the relay, enclosure, wire gauge, fuse, connectors, and power
      supply are rated for the actual load and local electrical code.
- [ ] Confirm that a power failure leaves the connected equipment in an
      acceptable state; the ESP32 cannot energize a relay while unpowered.
- [ ] Test the physical button, web cancel action, Wi-Fi loss, reboot recovery,
      and (if installed) DS3231 recovery before unattended use.

### Responsible disclosure and contributions

Please do not publish credentials, certificates, Wi-Fi details, Telegram bot
tokens, or exploit details in public issues. For a suspected security problem,
open a private report with the repository maintainer first. For defects and
feature requests, include the board type, relay type/polarity, firmware commit,
sanitized serial logs, and clear reproduction steps.

Contributions should keep the controller local-first, avoid blocking the timer
path, preserve the hardware safety boundary, and update the wiring diagram and
test checklist whenever pin assignments or electrical behavior change. Review
the [Apache-2.0 license](LICENSE) before redistribution.

### Project discovery

The canonical source is [insistence-essenn/Aquarium-Timer](https://github.com/insistence-essenn/Aquarium-Timer).
When linking from guides, forums, or videos, use that URL and terms such as
`ESP32 aquarium timer`, `aquarium relay pause controller`, `fish tank pump
timer`, `DS3231 ESP32 relay`, and `ESP RainMaker aquarium controller` so users
reach the maintained instructions rather than copied firmware with unknown
credentials or wiring changes.
