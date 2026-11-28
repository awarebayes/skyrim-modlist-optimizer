"""Pre-publication scrub check for a contribution: what would be published, and whether any of it looks private
(machine details, game files, raw addresses, byte dumps). It only reads and reports; the agent shows the result to
the user, who decides."""
from __future__ import annotations

import getpass
import re
import socket
import subprocess
from pathlib import Path

GAME_SUFFIXES = (".esp", ".esm", ".esl", ".bsa", ".ba2", ".ess", ".skse", ".dll", ".exe", ".pdb", ".dmp", ".nif", ".dds")

PATTERNS = (
    ("user folder path", re.compile(r"(?i)([a-z]:[\\/]+users[\\/]+[^\\/\s<>]+|/(?:Users|home)/[^/\s<>]+)")),
    ("private or tailnet IP", re.compile(
        r"\b(10\.\d{1,3}|192\.168|172\.(1[6-9]|2\d|3[01])|100\.(6[4-9]|[7-9]\d|1[01]\d|12[0-7]))\.\d{1,3}\.\d{1,3}\b")),
    ("e-mail address", re.compile(r"\b[\w.+-]+@[\w-]+\.[\w.-]+\b")),
    ("raw executable address", re.compile(r"(?i)\b0x14[0-9a-f]{7}\b")),
    ("byte dump", re.compile(r"(?i)\b([0-9a-f]{2} ){8,}[0-9a-f]{2}\b")),
    ("key or VPN detail", re.compile(r"(?i)(s[s]h-(rsa|ed25519)|BEGIN [A-Z ]*PRIVATE KEY|tail[s]cale|\.ts\.net)")),
)


def local_identity() -> list[str]:
    """This machine's user and host names, which must not appear in a contribution."""
    names = []
    for get in (getpass.getuser, socket.gethostname):
        try:
            value = get().split(".")[0]
        except Exception:  # noqa: BLE001 - identity lookup is best effort
            continue
        if len(value) >= 3:
            names.append(value)
    return names


def changed_files(repo: Path) -> list[Path]:
    """Files git sees as changed or new in the checkout (tracked changes plus untracked, ignored left out)."""
    out = subprocess.run(["git", "status", "--porcelain", "--untracked-files=all"], cwd=repo, capture_output=True,
                         text=True, check=True).stdout
    files = []
    for line in out.splitlines():
        path = line[3:].split(" -> ")[-1].strip().strip('"')
        if line[:2].strip() != "D":
            files.append(repo / path)
    return files


def check(files: list[Path], identity: list[str] | None = None) -> list[dict]:
    identity = local_identity() if identity is None else identity
    word = [re.compile(rf"(?i)\b{re.escape(n)}\b") for n in identity]
    findings = []
    for path in files:
        if path.suffix.lower() in GAME_SUFFIXES:
            findings.append({"file": str(path), "line": 0, "rule": "game or binary file", "text": path.name})
            continue
        try:
            text = path.read_text(encoding="utf-8")
        except (OSError, UnicodeDecodeError):
            findings.append({"file": str(path), "line": 0, "rule": "unreadable or binary", "text": path.name})
            continue
        for number, line in enumerate(text.splitlines(), 1):
            for rule, pattern in PATTERNS:
                if m := pattern.search(line):
                    findings.append({"file": str(path), "line": number, "rule": rule, "text": m.group(0)})
            for pattern in word:
                if m := pattern.search(line):
                    findings.append({"file": str(path), "line": number, "rule": "this machine's user or host name",
                                     "text": m.group(0)})
    return findings
