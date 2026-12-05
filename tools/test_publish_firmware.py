"""Exercise publication using the real firmware image built by CI and a local API fixture."""
import hashlib
import os
from pathlib import Path
import sys
import tempfile
from unittest.mock import patch
import json

import publish_firmware as publisher


def main():
    image = Path(sys.argv[1]).read_bytes()
    release = publisher.image_version(image[:112])
    asset = {"name": "firmware.bin", "state": "uploaded", "size": len(image),
             "digest": "sha256:" + hashlib.sha256(image).hexdigest()}
    metadata = {"tag_name": "v" + release, "draft": False, "prerelease": False, "assets": [asset]}
    downloads = 0

    def fetch(url, accept=None, limit=None):
        nonlocal downloads
        if url == publisher.API + "/releases/latest":
            return json.dumps(metadata).encode()
        assert url == f"https://github.com/{publisher.REPO}/releases/download/v{release}/firmware.bin"
        downloads += 1
        return image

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
        asset["digest"] = "sha256:" + "0" * 64
        try:
            publish()
        except ValueError as exc:
            assert "SHA-256" in str(exc)
        else:
            raise AssertionError("Expected digest failure")
        assert list(path.parent.iterdir()) == [path] and path.read_bytes() == local


if __name__ == "__main__":
    main()
