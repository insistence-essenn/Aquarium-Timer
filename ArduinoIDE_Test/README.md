# Arduino IDE test sketch - ESP32

This folder contains a standalone copy of the active ESP32 firmware. Open
`ArduinoIDE_Test.ino`; `main.cpp` contains the firmware. Assumption: a classic
ESP32 DevKit/WROOM-32 with 4 MB flash, connected through a CP2102 or CH340
USB-to-serial bridge.
This firmware is not compatible with the earlier ESP8266 NodeMCU board; verify
that your replacement board is an ESP32 before wiring or uploading.

## Install

1. In Arduino IDE Boards Manager, install **esp32 by Espressif Systems 2.0.17**.
   The ESP RainMaker and WiFiProv headers are included with this ESP32 core.
2. Select **Tools > Board > ESP32 Arduino > ESP32 Dev Module**.
3. In **Sketch > Include Library > Manage Libraries**, install:
   - **ArduinoJson 6.21.5** by Benoit Blanchon.
   - **UniversalTelegramBot 1.3.0** by Brian Lough.
4. This folder includes `partitions.csv`, matching the PlatformIO table. Keep
   the sketch and CSV together so Arduino IDE uses the same 4 MB NVS/dual-OTA
   layout (two approximately 1.9 MB app slots; no filesystem).
5. Edit `secrets.h`: set Basic Auth credentials, bot token, and allowed chat ID.
   RainMaker provisioning supplies Wi-Fi credentials by default; if you disable
   RainMaker in `config.h`, also set `WIFI_SSID` and `WIFI_PASSWORD`.

## Build and upload

1. Wire relay IN to **GPIO26**, a dry-contact button between **GPIO27** and
   GND, and an external status LED from **GPIO25** through a **220-330 ohm
   resistor** to the LED anode; connect its cathode to GND. Connect relay GND
   to ESP32 GND. A 5 V relay module may use VIN/5V for VCC, but verify its input
   works with 3.3 V GPIO.
2. Keep the switched load disconnected during first tests. The button must not
   connect to mains, a bell transformer, or any voltage source.
3. Select **Tools > Port > COM7** (or the current CP2102/CH340 port), set upload
   speed to **115200**, then click **Verify** followed by **Upload**.
4. Open Serial Monitor at **115200 baud**. Follow the RainMaker SoftAP
   provisioning instructions in the project README.

The normal relay state is ON; pause turns it OFF for the configured duration.
The status LED is solid ON when Wi-Fi is connected, blinks when disconnected,
and is OFF during a pause.
Check the full project README for wiring safety, RainMaker/Telegram setup, and
testing. This standalone copy includes the same firmware and partition settings
as the PlatformIO project.
