"""Line-preserving INI reading and editing.

configparser rejects repeated keys and drops comments, and the Windows profile API that games and SKSE plugins
use accepts both, so a small line-based model is used instead: edits change only the line that holds the key.
"""
from __future__ import annotations

import re
from pathlib import Path

_SECTION = re.compile(r"^\s*\[([^\]]*)\]")
_KEY = re.compile(r"^\s*([^=;#\[\s][^=]*?)\s*=\s*(.*?)\s*$")

TRUTHY = {"1", "true", "yes", "on"}


def read_text(path: Path) -> str:
    data = path.read_bytes()
    for encoding in ("utf-8-sig", "utf-16", "cp1252"):
        try:
            text = data.decode(encoding)
        except UnicodeDecodeError:
            continue
        if encoding == "utf-16" and not data[:2] in (b"\xff\xfe", b"\xfe\xff"):
            continue
        return text
    return data.decode("latin-1")


def parse(text: str) -> dict[str, dict[str, str]]:
    """Section -> key -> value, lower-cased names. The first occurrence wins, as with GetPrivateProfileString."""
    out: dict[str, dict[str, str]] = {}
    section = ""
    for line in text.splitlines():
        if m := _SECTION.match(line):
            section = m.group(1).strip().lower()
            out.setdefault(section, {})
            continue
        if line.lstrip().startswith((";", "#")):
            continue
        if m := _KEY.match(line):
            value = m.group(2)
            if len(value) >= 2 and value[0] == value[-1] == '"':
                value = value[1:-1]
            out.setdefault(section, {}).setdefault(m.group(1).strip().lower(), value)
    return out


def read(path: Path) -> dict[str, dict[str, str]]:
    return parse(read_text(path))


def get(data: dict[str, dict[str, str]], section: str, key: str, default: str | None = None) -> str | None:
    return data.get(section.lower(), {}).get(key.lower(), default)


def is_true(value: str | None) -> bool:
    if value is None:
        return False
    return value.strip().strip('"').lower() in TRUTHY


def set_value(text: str, section: str, key: str, value: str) -> str:
    """Set section.key = value, keeping every other line. A missing key is appended to its section and a missing
    section to the end of the file. Spacing around '=' follows the existing line."""
    lines = text.splitlines()
    newline = "\r\n" if "\r\n" in text else "\n"
    current = None
    section_end = None
    want = section.lower()
    for i, line in enumerate(lines):
        if m := _SECTION.match(line):
            if current == want and section_end is None:
                section_end = i
            current = m.group(1).strip().lower()
            continue
        if current == want and not line.lstrip().startswith((";", "#")):
            if (m := _KEY.match(line)) and m.group(1).strip().lower() == key.lower():
                eq = line.index("=")
                spaced = line[eq - 1 : eq] == " "
                lines[i] = line[:eq].rstrip() + (" = " if spaced else "=") + value
                return newline.join(lines) + newline
    if current == want and section_end is None:
        section_end = len(lines)
    if section_end is None:
        if lines and lines[-1].strip():
            lines.append("")
        lines += [f"[{section}]", f"{key}={value}"]
    else:
        insert = section_end
        while insert > 0 and not lines[insert - 1].strip():
            insert -= 1
        lines.insert(insert, f"{key}={value}")
    return newline.join(lines) + newline
