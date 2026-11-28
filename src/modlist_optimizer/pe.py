"""File version of a Windows DLL or EXE, read from its VS_FIXEDFILEINFO block without any Windows API."""
from __future__ import annotations

import struct
from pathlib import Path

_SIGNATURE = struct.pack("<I", 0xFEEF04BD)


def file_version(path: Path) -> tuple[int, int, int, int] | None:
    try:
        data = path.read_bytes()
    except OSError:
        return None
    at = data.find(_SIGNATURE)
    if at < 0 or at + 16 > len(data):
        return None
    ms, ls = struct.unpack_from("<II", data, at + 8)
    return (ms >> 16, ms & 0xFFFF, ls >> 16, ls & 0xFFFF)


def version_text(version: tuple[int, ...] | None) -> str | None:
    return None if version is None else ".".join(str(v) for v in version)
