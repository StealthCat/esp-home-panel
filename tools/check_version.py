"""Require a canonical release version greater than the target branch version."""
import re
import subprocess
import sys
from pathlib import Path


def parse(raw):
    value = raw.strip()
    if not re.fullmatch(r"(0|[1-9][0-9]{0,4})(\.(0|[1-9][0-9]{0,4})){2}", value):
        raise ValueError(f"Invalid firmware version {value!r}")
    parts = tuple(map(int, value.split(".")))
    if max(parts) > 65535:
        raise ValueError(f"Firmware version component exceeds 65535 in {value}")
    return parts


base = sys.argv[1]
files = subprocess.check_output(["git", "ls-tree", "--name-only", base, "version.txt"], text=True)
previous = subprocess.check_output(["git", "show", f"{base}:version.txt"], text=True) if files else "0.0.0"
if parse(Path("version.txt").read_text()) <= parse(previous):
    sys.exit(f"Increase version.txt above target branch version {previous.strip()}")
