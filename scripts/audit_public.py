#!/usr/bin/env python3
"""Audit the public tree for anything that should not be published.

Walks every file git would track and checks for build artifacts, private
config, local filesystem paths, MAC addresses, credential-like tokens, and
LAN IP addresses. Prints PASS (with the tracked-file count) or lists what it
found and exits non-zero. Run before every push:

    python3 scripts/audit_public.py
"""
import os
import re
import subprocess
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# Path / dir components that must never be tracked.
BAD_DIR_PARTS = {".pio", ".venv", "__pycache__", "node_modules", ".git", "build"}
# File suffixes that are build artifacts or secrets.
BAD_SUFFIXES = {".bin", ".elf", ".map", ".pem", ".key", ".pyc", ".o", ".a", ".so"}
# Filenames that are private config or secrets.
BAD_FILENAMES = {"config_private.h", ".env", "speech_config.h", "id_rsa", "id_ed25519", ".netrc"}

# Content patterns.
MAC_RE = re.compile(r"\b([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}\b")
TOKEN_RE = re.compile(
    r"\b(ghp_[A-Za-z0-9]{36}|github_pat_[A-Za-z0-9_]{20,}|sk-[A-Za-z0-9]{20,}"
    r"|AKIA[0-9A-Z]{16}|xox[baprs]-[A-Za-z0-9-]{10,})\b")
# Private-range IPs. 192.0.2.x (RFC 5737 docs), loopback, and broadcast are fine.
LAN_IP_RE = re.compile(
    r"\b(192\.168\.\d{1,3}\.\d{1,3}|10\.\d{1,3}\.\d{1,3}\.\d{1,3}"
    r"|172\.(?:1[6-9]|2\d|3[01])\.\d{1,3}\.\d{1,3})\b")
LOCAL_PATH_RE = re.compile(r"(/Users/|/home/|[A-Za-z]:\\Users\\)")

# Extensions whose contents we scan as text.
TEXT_EXT = {".cpp", ".h", ".hpp", ".c", ".ino", ".py", ".sh", ".ps1", ".md",
            ".ini", ".csv", ".txt", ".yml", ".yaml", ".json", ".toml", ".cfg"}


def tracked_files():
    out = subprocess.run(["git", "ls-files"], cwd=REPO, capture_output=True, text=True)
    return [line for line in out.stdout.splitlines() if line.strip()]


def is_text(rel):
    base = os.path.basename(rel)
    if base.endswith(".example"):
        return True
    return os.path.splitext(base)[1].lower() in TEXT_EXT


def main():
    problems = []
    files = tracked_files()

    for rel in files:
        path = os.path.join(REPO, rel)

        for part in rel.split(os.sep):
            if part in BAD_DIR_PARTS:
                problems.append(f"{rel}: private/build dir component '{part}'")
        base = os.path.basename(rel)
        ext = os.path.splitext(base)[1].lower()
        if ext in BAD_SUFFIXES:
            problems.append(f"{rel}: artifact/secret suffix '{ext}'")
        if base in BAD_FILENAMES:
            problems.append(f"{rel}: private filename '{base}'")
        if LOCAL_PATH_RE.search(rel):
            problems.append(f"{rel}: local filesystem path in filename")

        # The audit tool embeds the very path patterns it hunts for, so
        # scanning it would flag itself. It is still checked for bad
        # names/suffixes above; its content is trusted (it is the tool).
        if base == "audit_public.py":
            continue

        if not is_text(rel):
            continue
        try:
            text = open(path, encoding="utf-8", errors="ignore").read()
        except OSError:
            continue
        for m in MAC_RE.finditer(text):
            problems.append(f"{rel}: MAC address {m.group(0)}")
        for m in TOKEN_RE.finditer(text):
            problems.append(f"{rel}: credential-like token {m.group(0)[:12]}...")
        for m in LAN_IP_RE.finditer(text):
            problems.append(f"{rel}: LAN IP {m.group(0)}")
        for m in LOCAL_PATH_RE.finditer(text):
            problems.append(f"{rel}: local path '{m.group(0)}'")

    if problems:
        print("FAIL: private or build content found:")
        for p in problems:
            print(f"  - {p}")
        sys.exit(1)
    print(f"PASS: {len(files)} tracked files, public boundaries and identity patterns")


if __name__ == "__main__":
    main()