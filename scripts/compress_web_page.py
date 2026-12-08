import gzip
import re
from pathlib import Path

Import("env")

project_dir = Path(env.subst("$PROJECT_DIR"))
build_dir = Path(env.subst("$BUILD_DIR"))
source = project_dir / "src" / "main.cpp"
source_text = source.read_text(encoding="utf-8")
match = re.search(
    r'const char WEB_PAGE\[\] PROGMEM = R"HTML\((.*?)\)HTML";',
    source_text,
    re.DOTALL,
)

if match is None:
    raise RuntimeError(f"Could not find embedded web page in {source}")

compressed = gzip.compress(match.group(1).encode("utf-8"), compresslevel=9, mtime=0)
header_dir = build_dir / "generated"
header = header_dir / "web_page_gzip.h"
header_dir.mkdir(parents=True, exist_ok=True)

byte_lines = []
for offset in range(0, len(compressed), 16):
    line = ", ".join(f"0x{value:02x}" for value in compressed[offset : offset + 16])
    byte_lines.append(f"    {line},")

header.write_text(
    "#pragma once\n"
    "#include <stddef.h>\n"
    "#include <stdint.h>\n"
    "static const uint8_t WEB_PAGE_GZIP[] PROGMEM = {\n"
    + "\n".join(byte_lines)
    + "\n};\n"
    "static constexpr size_t WEB_PAGE_GZIP_LENGTH = sizeof(WEB_PAGE_GZIP);\n",
    encoding="ascii",
)

env.Append(CPPPATH=[str(header_dir)])
