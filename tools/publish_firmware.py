#!/usr/bin/env python3
"""Publish the latest public ESP Home Panel firmware release on a Linux web host."""
import argparse
import fcntl
import grp
import hashlib
import json
import os
from pathlib import Path
import pwd
import re
import sys
import tempfile
from urllib.error import HTTPError, URLError
from urllib.request import HTTPRedirectHandler, Request, build_opener

REPO = "StealthCat/esp-home-panel"
API = f"https://api.github.com/repos/{REPO}"
DESTINATION = Path("/var/www/html/firmware/esp-panel/firmware.bin")
MAX_IMAGE = 7 * 1024 * 1024  # Size of one OTA slot in partitions.csv.


class HTTPSRedirect(HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        if not newurl.startswith("https://"):
            raise ValueError("GitHub returned a non-HTTPS redirect")
        redirected = super().redirect_request(req, fp, code, msg, headers, newurl)
        if redirected is not None and not newurl.startswith("https://api.github.com/"):
            redirected.remove_header("Authorization")
        return redirected


def fetch(url, accept="application/vnd.github+json", limit=2 * 1024 * 1024):
    headers = {"Accept": accept, "User-Agent": "esp-panel-publisher"}
    # Optional: anonymous API calls share a small per-address rate limit (CI
    # runners exhaust it). The token is sent only with release metadata
    # requests; the firmware itself is always downloaded without credentials.
    token = os.environ.get("ESP_PANEL_GITHUB_TOKEN", "")
    if token and url.startswith("https://api.github.com/"):
        headers["Authorization"] = f"Bearer {token}"
    request = Request(url, headers=headers)
    with build_opener(HTTPSRedirect()).open(request, timeout=60) as response:
        data = response.read(limit + 1)
    if len(data) > limit:
        raise ValueError("GitHub response exceeded the expected size")
    return data


def version(value):
    if not re.fullmatch(r"(?:0|[1-9][0-9]{0,4})(?:\.(?:0|[1-9][0-9]{0,4})){2}", value):
        raise ValueError(f"Invalid firmware version {value!r}")
    parts = tuple(map(int, value.split(".")))
    if max(parts) > 65535:
        raise ValueError(f"Firmware version component out of range in {value!r}")
    return parts


def image_version(header):
    # ESP32 image header, first segment header, then esp_app_desc_t.
    if (len(header) < 112 or header[0] != 0xE9 or header[12:14] != b"\x09\x00"
            or header[32:36] != bytes.fromhex("3254cdab")
            or header[80:112].split(b"\0", 1)[0] != b"esp_home_panel_7c"):
        raise ValueError("Expected an ESP Home Panel ESP32-S3 application image")
    value = header[48:80].split(b"\0", 1)[0].decode("ascii")
    version(value)
    return value


def download_image(metadata, release):
    assets = [a for a in metadata["assets"] if a["name"] == "firmware.bin" and a["state"] == "uploaded"]
    if len(assets) != 1:
        raise ValueError(f"Expected one published firmware.bin for v{release}")
    asset = assets[0]
    image = fetch(f"https://github.com/{REPO}/releases/download/v{release}/firmware.bin",
                  "application/octet-stream", limit=MAX_IMAGE)
    if len(image) != asset["size"] or asset.get("digest") != "sha256:" + hashlib.sha256(image).hexdigest():
        raise ValueError("Downloaded firmware differs from the release asset size or SHA-256 digest")
    if image_version(image[:112]) != release:
        raise ValueError("Embedded firmware version differs from the release tag")
    return image


def publish(destination, uid, gid):
    destination.parent.mkdir(mode=0o755, parents=True, exist_ok=True)
    directory = os.open(destination.parent, os.O_RDONLY | os.O_DIRECTORY)
    try:
        # A directory lock serializes cron jobs without placing state files in the web root.
        fcntl.flock(directory, fcntl.LOCK_EX)
        metadata = json.loads(fetch(f"{API}/releases/latest"))
        tag = metadata["tag_name"]
        if metadata["draft"] or metadata["prerelease"] or not tag.startswith("v"):
            raise ValueError("Expected a public stable vMAJOR.MINOR.PATCH firmware release")
        release = tag[1:]
        available = version(release)
        try:
            with destination.open("rb") as installed:
                current = image_version(installed.read(112))
        except FileNotFoundError:
            current = None
        if current is not None and version(current) >= available:
            print(f"Keeping {destination} ({current}); latest release is {release}.")
            return
        image = download_image(metadata, release)
        staging = None
        try:
            with tempfile.NamedTemporaryFile(dir=destination.parent, prefix=".esp-panel-", delete=False) as out:
                staging = Path(out.name)
                out.write(image)
                out.flush()
                os.fchown(out.fileno(), uid, gid)
                os.fchmod(out.fileno(), 0o644)
                os.fsync(out.fileno())
            os.replace(staging, destination)
            os.fsync(directory)
        finally:
            if staging is not None:
                staging.unlink(missing_ok=True)
        print(f"Published {release} to {destination} (www-data:www-data, 0644).")
    finally:
        os.close(directory)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--destination", type=Path, default=DESTINATION, help="output file (default: %(default)s)")
    args = parser.parse_args()
    try:
        publish(args.destination, pwd.getpwnam("www-data").pw_uid, grp.getgrnam("www-data").gr_gid)
    except HTTPError as exc:
        sys.exit(f"GitHub returned HTTP {exc.code} while checking the public firmware release.")
    except (OSError, URLError, ValueError, KeyError) as exc:
        sys.exit(f"Firmware publication failed: {exc}")


if __name__ == "__main__":
    main()
