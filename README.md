# ESP32 relay pause controller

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
| Upload speed / serial monitor | 115200 baud |
| Serial port default | COM7; change if Windows assigns another port |
| External libraries | ArduinoJson 6.21.5, UniversalTelegramBot 1.3.0 |
| Core-provided libraries | WiFi, WebServer, Preferences, ESP RainMaker, WiFiProv |

The custom partition table reserves 24 KB for NVS, OTA metadata, and two
approximately 1.9 MB OTA app slots. There is no filesystem partition because
the firmware does not use one. Use this same partition table when building with
Arduino IDE. A firmware upload that changes the partition table can erase
previously stored settings; the firmware will then start with the relay ON
unless a valid pause record remains.

Build and upload from VS Code / PlatformIO:

```powershell
pio run -e esp32dev
pio run -e esp32dev -t upload
pio device monitor -e esp32dev
```

Set `upload_port` and `monitor_port` in `platformio.ini` to the COM port shown
for your board. Close other serial monitors before uploading.

## Wiring

Move the existing button and relay signal wires to the ESP32 GPIO numbers
below. Board labels vary; use the printed GPIO labels, not NodeMCU D-labels.

```text
GPIO26  -> Relay IN
GPIO27  -> Dry-contact button -> GND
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

The button is a dry contact only. Disconnect it from any bell transformer,
mains, or other voltage source. It must not be connected to 5 V or 3.3 V.
GPIO27 uses the internal pull-up; a button press pulls the input LOW.
The status LED's long leg (anode) connects through its resistor to GPIO25; its
short leg/flat side (cathode) connects to GND. This is a 3.3 V GPIO LED circuit,
not a 5 V connection. `STATUS_LED_ACTIVE_LOW` can be set to 1 only if the LED is
wired active-low instead.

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

Never commit `secrets.h` or share the Telegram token. All interface switches,
pin numbers, pause duration, persistence, and retrigger policy are in
`include/config.h`.

## Web interface

After Wi-Fi provisioning, connect your phone or computer to the same trusted
Wi-Fi network/subnet as the ESP32. The Serial Monitor prints the device IP and
the direct URL (`http://<device-ip>/`) after it connects. If you missed the
message, find the ESP32 in your router's DHCP/client list. Open that URL in a
browser and enter the Basic Auth credentials from `include/secrets.h`. The
aquarium-themed page polls `/api/status` without a full reload. Guest Wi-Fi,
client/AP isolation, or different VLANs can prevent devices from reaching each
other; use a network that permits local device-to-device traffic.

This is plain HTTP on the local network, not HTTPS. Do not forward its port to
the internet. The UI and timer continue to run on the ESP32 if internet access
is unavailable, as long as the local Wi-Fi connection remains available.

- `GET /api/status`: relay state, pause state, remaining seconds, configured
  duration, and Wi-Fi connection state.
- `POST /api/pause`: start/restart the pause.
- `POST /api/cancel`: end the pause and turn the relay ON.

All routes, including unknown routes, require Basic Auth.

## Timekeeping and reboot fallback

The 30-minute interval is always measured with the ESP32's monotonic `millis()`
clock. NTP supplies wall-clock time only for reboot recovery. The device tries
three public NTP sources and uses `IST-5:30` for local-time conversions; Unix
timestamps remain UTC, so the India offset is never added to or subtracted from
the 30-minute duration. If time is unavailable at boot, NVS supplies the last
saved remaining seconds. A later NTP synchronization corrects that estimate
when a valid UTC end time was persisted. Without NTP or an external RTC, elapsed
time while the board is fully unpowered cannot be known exactly.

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
   Switch ON starts the pause, Switch OFF cancels it, and **Minutes Remaining**
   is read-only.

Provisioning uses SoftAP, not BLE. The service name and proof-of-possession are
compile-time defaults in `include/config.h`; change the POP if desired and
protect the device during initial provisioning. SoftAP and normal station
Wi-Fi use the same radio and are not simultaneous network interfaces in normal
operation. The custom partition table provides NVS and dual OTA slots for
RainMaker operation. RainMaker/cloud offline does not disable local controls.

If provisioning must be reset, erase the device flash/NVS and provision it
again. This also clears saved pause state and credentials. Do not erase flash
while relying on a persisted pause.

## Telegram bot

1. In Telegram, message **@BotFather**, run `/newbot`, and copy the token into
   `TELEGRAM_BOT_TOKEN`.
2. Start a private chat with the bot using `/start`. Obtain your numeric chat ID
   through a trusted method and put it in `TELEGRAM_ALLOWED_CHAT_IDS` as a
   quoted string, for example:

   ```cpp
   static const char *const TELEGRAM_ALLOWED_CHAT_IDS[] = {"123456789"};
   ```

3. Build and upload. Only allowlisted IDs can issue commands; other chats are
   ignored. Supported commands: `/start`, `/pause`, `/cancel`, `/status`.
   `/start` also shows Pause, Cancel, and Status keyboard buttons.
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
- [ ] Retrigger while paused and verify `RETRIGGER_POLICY`.
- [ ] Cancel from each available interface and confirm relay ON immediately.
- [ ] Let the timer expire; verify relay turns ON without Wi-Fi or internet.
- [ ] Drop Wi-Fi/cloud during pause; verify local timing continues.
- [ ] Reboot during pause; verify NVS recovery and NTP correction.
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
- **Telegram is silent:** check bot token, quoted chat ID, `/start`, internet,
  NTP time, and TLS logs. Do not use an insecure TLS mode.
- **Web login fails:** verify exact secrets; browsers may cache Basic Auth, so
  retry in a private window after changing credentials.
- **Relay state is inverted:** disconnect the load and change
  `RELAY_ACTIVE_LOW` after verifying module input polarity.
- **Button does not trigger:** check GPIO27-to-GND dry-contact wiring and that
  no external voltage is connected.
- **Upload cannot open COM port:** close Serial Monitor and other serial tools,
  verify the CP2102/CH340 device and driver in Device Manager, and choose the
  current COM port in PlatformIO.
