Import("env")

import re
from pathlib import Path


framework = Path(env.PioPlatform().get_package_dir("framework-arduinoespressif32"))
core_source = framework / "cores" / "esp32" / "esp32-hal-misc.c"

if not core_source.is_file():
    raise RuntimeError(f"Arduino Bluetooth initialization source not found: {core_source}")

content = core_source.read_bytes()
fallback = re.compile(
    rb"(#if CONFIG_IDF_TARGET_ESP32\s+(?:(?://[^\r\n]*)(?:\r?\n)\s*)*)"
    rb"bool btInUse\(\) __attribute__\(\(weak\)\);\s*"
    rb"bool btInUse\(\)\s*\{\s*return false;\s*\}"
)

if fallback.search(content):
    core_source.write_bytes(
        fallback.sub(lambda match: match.group(1) + b"extern bool btInUse();",
                     content, count=1)
    )
elif re.search(
    rb"#if CONFIG_IDF_TARGET_ESP32\s+(?:(?://[^\r\n]*)(?:\r?\n)\s*)*"
    rb"extern bool btInUse\(\);",
    content,
):
    pass
else:
    raise RuntimeError(f"Unrecognized Bluetooth-use fallback in {core_source}")
