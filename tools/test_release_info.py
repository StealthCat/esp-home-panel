#!/usr/bin/env python3
"""Exercise GitHub release parsing, repository validation and redirect rules."""
from pathlib import Path
import hashlib
import json
import os
import subprocess
import tempfile
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
REPO = "StealthCat/esp-home-panel"
DIGEST = hashlib.sha256(b"firmware").hexdigest()


def release(tag="v1.3.0", assets=None, **extra):
    if assets is None:
        assets = [asset()]
    body = {"tag_name": tag, "name": f"ESP Home Panel {tag}", "draft": False, "prerelease": False,
            "body": "Notes " * 2000, "assets": assets}
    body.update(extra)
    return json.dumps(body)


def asset(name="firmware.bin", tag="v1.3.0", state="uploaded", digest="sha256:" + DIGEST,
          size=3670016, url=None):
    data = {"name": name, "state": state, "size": size,
            "browser_download_url": url or f"https://github.com/{REPO}/releases/download/{tag}/{name}"}
    if digest is not None:
        data["digest"] = digest
    return data


CASES = {
    "ok": release(assets=[asset("release-info.tar.gz"), asset()]),
    "ok_case": release(assets=[asset(url=f"https://github.com/stealthcat/ESP-HOME-PANEL/releases/download/v1.3.0/firmware.bin")]),
    "no_v": release(tag="1.3.0", assets=[asset(tag="1.3.0")]),
    "bad_tag": release(tag="v1.3.0-rc1", assets=[asset(tag="v1.3.0-rc1")]),
    "no_asset": release(assets=[asset("release-info.tar.gz")]),
    "two_assets": release(assets=[asset(), asset()]),
    "not_uploaded": release(assets=[asset(state="starter")]),
    "foreign_url": release(assets=[asset(url="https://github.com/evil/esp-home-panel/releases/download/v1.3.0/firmware.bin")]),
    "other_tag_url": release(assets=[asset(tag="v9.9.9")]),
    "no_digest": release(assets=[asset(digest=None)]),
    "md5_digest": release(assets=[asset(digest="md5:" + "0" * 32)]),
    "short_digest": release(assets=[asset(digest="sha256:abcd")]),
    "no_size": release(assets=[asset(size=0)]),
    "not_json": "<html>rate limited</html>",
}

TEST = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "release_info.h"
#include "cases.h"

static const char *parse(const char *json, release_info_t *out)
{
    return release_parse_latest(json, strlen(json), "StealthCat/esp-home-panel", out);
}

int main(void)
{
    release_info_t r;
    assert(parse(CASE_ok, &r) == NULL);
    assert(!strcmp(r.version, "1.3.0") && r.size == 3670016);
    assert(!strcmp(r.asset_url, "https://github.com/StealthCat/esp-home-panel/releases/download/v1.3.0/firmware.bin"));
    assert(!memcmp(r.sha256, DIGEST_BYTES, 32));
    assert(parse(CASE_ok_case, &r) == NULL); /* GitHub names are case-insensitive */
    assert(strstr(parse(CASE_no_v, &r), "vMAJOR"));
    assert(strstr(parse(CASE_bad_tag, &r), "vMAJOR"));
    assert(strstr(parse(CASE_no_asset, &r), "firmware.bin"));
    assert(strstr(parse(CASE_two_assets, &r), "firmware.bin"));
    assert(strstr(parse(CASE_not_uploaded, &r), "firmware.bin"));
    assert(strstr(parse(CASE_foreign_url, &r), "repository"));
    assert(strstr(parse(CASE_other_tag_url, &r), "repository"));
    assert(strstr(parse(CASE_no_digest, &r), "SHA-256"));
    assert(strstr(parse(CASE_md5_digest, &r), "SHA-256"));
    assert(strstr(parse(CASE_short_digest, &r), "SHA-256"));
    assert(strstr(parse(CASE_no_size, &r), "size"));
    assert(strstr(parse(CASE_not_json, &r), "invalid"));

    assert(release_repo_valid("StealthCat/esp-home-panel"));
    assert(release_repo_valid("a/b") && release_repo_valid("my-org/fork.v2_x"));
    const char *bad[] = {"", "nouser", "/repo", "owner/", "a/b/c", "-owner/repo", "own er/repo",
                         "owner/re po", "owner/..", "owner/.", "owner/repo?x", "o_wner/repo",
                         "0123456789012345678901234567890123456789/repo"};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) assert(!release_repo_valid(bad[i]));

    assert(release_redirect_allowed("https://github.com/StealthCat/esp-home-panel/releases/download/v1/firmware.bin"));
    assert(release_redirect_allowed("https://release-assets.githubusercontent.com/github-production-release-asset/1?sig=x"));
    assert(release_redirect_allowed("https://objects.githubusercontent.com/x"));
    const char *refused[] = {"http://objects.githubusercontent.com/x", "https://githubusercontent.com.evil.example/x",
                             "https://evil.example/objects.githubusercontent.com", "https://user@github.com/x",
                             "https://evilgithub.com/x", "https://githubusercontent.com/x", "ftp://github.com/x", ""};
    for (unsigned i = 0; i < sizeof(refused) / sizeof(refused[0]); ++i) assert(!release_redirect_allowed(refused[i]));
    puts("GitHub release parsing, digest/URL/tag validation, repository names and redirect hosts passed");
}
'''


def c_string(text):
    return json.dumps(text)  # JSON string escaping is valid C for this ASCII data


with tempfile.TemporaryDirectory() as directory:
    tmp = Path(directory)
    source_dir = Path(os.environ.get('CJSON_DIR', str(Path.home() / '.platformio/packages/framework-espidf/components/json/cJSON')))
    if not (source_dir / 'cJSON.c').exists():
        source_dir = tmp
        for name in ('cJSON.c', 'cJSON.h'):
            with urllib.request.urlopen('https://raw.githubusercontent.com/DaveGamble/cJSON/v1.7.19/' + name, timeout=30) as response:
                (tmp / name).write_bytes(response.read())
    lines = [f"static const char CASE_{name}[] = {c_string(text)};" for name, text in CASES.items()]
    lines.append("static const unsigned char DIGEST_BYTES[32] = {" +
                 ",".join(str(b) for b in bytes.fromhex(DIGEST)) + "};")
    (tmp / 'cases.h').write_text("\n".join(lines) + "\n")
    (tmp / 'test.c').write_text(TEST)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-I' + str(tmp), '-I' + str(ROOT / 'main'), '-I' + str(source_dir),
                    str(tmp / 'test.c'), str(ROOT / 'main/release_info.c'), str(source_dir / 'cJSON.c'),
                    '-lm', '-o', str(tmp / 'test')], check=True)
    subprocess.run([str(tmp / 'test')], check=True)
