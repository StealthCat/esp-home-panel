"""Exercise publication using the real firmware image built by CI and a local API fixture."""
import hashlib
import io
import os
from pathlib import Path
import sys
import tempfile
from unittest.mock import patch
from zipfile import ZipFile, ZIP_DEFLATED
import json

import publish_firmware as publisher


def main():
    image = Path(sys.argv[1]).read_bytes()
    release = publisher.image_version(image[:112])
    archive = io.BytesIO()
    with ZipFile(archive, "w", ZIP_DEFLATED) as package:
        package.writestr("firmware.bin", image)
    data = archive.getvalue()
    artifact = {"id": 7, "name": "esp-home-panel-ota-build", "expired": False,
                "digest": "sha256:" + hashlib.sha256(data).hexdigest()}
    run = {"id": 5, "head_sha": "build", "event": "push", "head_repository": {"full_name": publisher.REPO}}
    downloads = 0

    def fetch(endpoint, accept=None, limit=None):
        nonlocal downloads
        if endpoint.startswith("/actions/workflows/build-firmware.yml/runs?"):
            return json.dumps({"workflow_runs": [dict(run, event="pull_request"), run]}).encode()
        if endpoint == "/contents/version.txt?ref=build":
            return release.encode()
        if endpoint.startswith("/actions/runs/5/artifacts?"):
            return json.dumps({"artifacts": [artifact]}).encode()
        assert endpoint == "/actions/artifacts/7/zip"
        downloads += 1
        return data

    with tempfile.TemporaryDirectory() as tmp, patch.object(publisher, "fetch", fetch):
        path = Path(tmp) / "web" / "firmware.bin"
        def publish():
            publisher.publish(path, os.getuid(), os.getgid())

        publish()
        assert path.read_bytes() == image and path.stat().st_mode & 0o777 == 0o644
        original = path.stat()
        publish()
        assert downloads == 1 and path.stat().st_ino == original.st_ino
        # A local build ahead of GitHub must never be replaced.
        local = bytearray(image)
        local[48:80] = b"65535.65535.65535".ljust(32, b"\0")
        path.write_bytes(local)
        publish()
        assert downloads == 1 and path.read_bytes() == local
        # A failed upgrade must preserve the prior bytes, including on a chown error.
        local[48:80] = b"0.0.0".ljust(32, b"\0")
        path.write_bytes(local)
        with patch.object(os, "fchown", side_effect=PermissionError("fixture")):
            try:
                publish()
            except PermissionError:
                pass
            else:
                raise AssertionError("Expected ownership failure")
        artifact["digest"] = "sha256:" + "0" * 64
        try:
            publish()
        except ValueError as exc:
            assert "SHA-256" in str(exc)
        else:
            raise AssertionError("Expected digest failure")
        assert list(path.parent.iterdir()) == [path] and path.read_bytes() == local


if __name__ == "__main__":
    main()
