#!/usr/bin/env python3
"""Publish the latest successful main-branch ESP Home Panel build on a Linux web host."""
import argparse
import fcntl
import grp
import hashlib
import io
import json
import os
from pathlib import Path
import pwd
import re
import sys
import tempfile
from urllib.error import HTTPError, URLError
from urllib.request import HTTPRedirectHandler, Request, build_opener
from zipfile import BadZipFile, ZipFile

REPO = "StealthCat/esp-home-panel"
API = f"https://api.github.com/repos/{REPO}"
DESTINATION = Path("/var/www/html/firmware/esp-panel/firmware.bin")
MAX_IMAGE = 7 * 1024 * 1024  # Size of one OTA slot in partitions.csv.


class HTTPSRedirect(HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        if not newurl.startswith("https://"):
            raise ValueError("GitHub returned a non-HTTPS redirect")
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def fetch(endpoint, accept="application/vnd.github+json", limit=2 * 1024 * 1024):
    request = Request(API + endpoint, headers={"Accept": accept, "User-Agent": "esp-panel-publisher"})
    token = os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN")
    if token:
        # Artifact downloads redirect to a signed storage URL that needs no GitHub token.
        request.add_unredirected_header("Authorization", f"Bearer {token}")
    with build_opener(HTTPSRedirect()).open(request, timeout=60) as response:
        data = response.read(limit + 1)
    if len(data) > limit:
        raise ValueError("GitHub response exceeded the expected size")
    return data


def latest_run():
    page = 1
    while True:
        query = f"branch=main&status=success&per_page=30&page={page}"
        runs = json.loads(fetch(f"/actions/workflows/build-firmware.yml/runs?{query}"))["workflow_runs"]
        for run in runs:
            if (run["event"] in {"push", "workflow_dispatch"}
                    and run["head_repository"]["full_name"].lower() == REPO.lower()):
                return run
        if len(runs) < 30:
            raise ValueError("No successful main-branch firmware build found")
        page += 1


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


def download_image(run, expected_version):
    name = "esp-home-panel-ota-" + run["head_sha"]
    artifacts = json.loads(fetch(f"/actions/runs/{run['id']}/artifacts?name={name}"))["artifacts"]
    matches = [a for a in artifacts if a["name"] == name and not a["expired"]]
    if len(matches) != 1:
        raise ValueError(f"Expected one unexpired {name} artifact in run {run['id']}")
    artifact = matches[0]
    archive = fetch(f"/actions/artifacts/{artifact['id']}/zip", "application/octet-stream",
                    limit=MAX_IMAGE + 1024 * 1024)
    if artifact.get("digest") != "sha256:" + hashlib.sha256(archive).hexdigest():
        raise ValueError("Downloaded ZIP does not match GitHub's SHA-256 digest")
    with ZipFile(io.BytesIO(archive)) as package:
        files = package.infolist()
        if len(files) != 1 or files[0].filename != "firmware.bin" or not 112 <= files[0].file_size <= MAX_IMAGE:
            raise ValueError("Expected a single OTA-slot-sized firmware.bin in the artifact")
        image = package.read(files[0])
    if image_version(image[:112]) != expected_version:
        raise ValueError("Embedded image version differs from version.txt at the build commit")
    return image


def publish(destination, uid, gid):
    destination.parent.mkdir(mode=0o755, parents=True, exist_ok=True)
    directory = os.open(destination.parent, os.O_RDONLY | os.O_DIRECTORY)
    try:
        # A directory lock serializes cron jobs without placing state files in the web root.
        fcntl.flock(directory, fcntl.LOCK_EX)
        run = latest_run()
        release = fetch(f"/contents/version.txt?ref={run['head_sha']}",
                        "application/vnd.github.raw+json", limit=128).decode("ascii").strip()
        available = version(release)
        try:
            with destination.open("rb") as installed:
                current = image_version(installed.read(112))
        except FileNotFoundError:
            current = None
        if current is not None and version(current) >= available:
            print(f"Keeping {destination} ({current}); latest successful build is {release}.")
            return
        image = download_image(run, release)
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
        print(f"Published {release} from Actions run {run['id']} to {destination} (www-data:www-data, 0644).")
    finally:
        os.close(directory)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--destination", type=Path, default=DESTINATION, help="output file (default: %(default)s)")
    args = parser.parse_args()
    try:
        publish(args.destination, pwd.getpwnam("www-data").pw_uid, grp.getgrnam("www-data").gr_gid)
    except HTTPError as exc:
        hint = " Check GH_TOKEN and its repository permissions." if exc.code in (401, 403, 404) else ""
        sys.exit(f"GitHub returned HTTP {exc.code}.{hint}")
    except (OSError, URLError, ValueError, BadZipFile, KeyError) as exc:
        sys.exit(f"Firmware publication failed: {exc}")


if __name__ == "__main__":
    main()
