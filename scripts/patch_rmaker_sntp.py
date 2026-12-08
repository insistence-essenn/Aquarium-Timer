Import("env")

from pathlib import Path


framework = Path(env.PioPlatform().get_package_dir("framework-arduinoespressif32"))
header = (
    framework
    / "tools"
    / "sdk"
    / "esp32"
    / "include"
    / "rmaker_common"
    / "include"
    / "esp_rmaker_utils.h"
)

if not header.is_file():
    raise RuntimeError(f"RainMaker utility header not found: {header}")

content = header.read_bytes()
legacy_include = b"#include <sntp.h>"
supported_include = b"#include <esp_sntp.h>"

if legacy_include in content:
    header.write_bytes(content.replace(legacy_include, supported_include))
elif supported_include not in content:
    raise RuntimeError(f"Unrecognized SNTP include in {header}")
