# Plan: signed firmware updates

Status: **proposal, not implemented.**

## Problem

Today a panel installs any image that arrives over HTTPS at its update URL, or through the browser upload, if it is an ESP32-S3 image for this project with a higher version. `esp_ota_end` checks only the image's own SHA-256, which proves the file is intact, not who built it. Anyone who can replace `firmware.bin` on the update host (a leaked bucket or CDN credential, a compromised server) or obtain a trusted certificate for that host can run their code on every panel within two hours. Nobody has to approve it.

Two TLS details widen this: mbedTLS is not configured to check certificate validity dates (`CONFIG_MBEDTLS_HAVE_TIME_DATE` is unset), and the update task does not wait for SNTP before connecting.

## Goal

A panel installs, over OTA or the browser, only application images signed by the project's release key. A tampered or unsigned image is rejected before it can be selected for boot. Rollback behaviour and USB recovery stay as they are.

## Options considered

| Option | Protects | Cost and risk |
| --- | --- | --- |
| **A. ESP-IDF signed app images without hardware secure boot** (`CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT`, Secure Boot V2 RSA-3072 signature blocks) | All OTA and browser updates. The running app verifies the new image's signature block during `esp_ota_end` and image verification. | No eFuses burned, so it is fully reversible over USB. Does not stop someone with physical USB access, which matches the threat model of a wall panel at home. |
| B. Full Secure Boot V2 (eFuse key digest) | Also the bootloader and USB flashing | Irreversible eFuse burn; a lost key bricks USB recovery; needs flash encryption to be meaningful. Overkill for now. |
| C. Custom detached signature (for example Ed25519 over the image, checked in `auto_update.c`) | Whatever paths we remember to check | Custom crypto and key handling to maintain, easy to bypass via a path that skips the check. ESP-IDF already provides A. |

**Recommendation: option A.** It uses the vendor-supported verification path, covers both update paths with one setting, and keeps USB recovery.

## How option A behaves

- The build (or a separate signing step) appends a Secure Boot V2 signature block to `firmware.bin`.
- On update, the *running* firmware compares the new image's signature block with the public key in its *own* signature block. An image signed with a different key, or unsigned, fails verification, and `esp_ota_end` returns an error, so `esp_ota_set_boot_partition` is never reached.
- The first signed release must therefore be installed by today's unsigned-accepting firmware (OTA or USB). From then on only images signed with the same key are accepted.

## Implementation steps

1. **Create the release key, offline.** `espsecure.py generate_signing_key --version 2 --scheme rsa3072 panel-release.pem`. Keep it out of the repository. Store an encrypted backup in two places. Losing it means every panel needs USB to change keys.
2. **Configuration** (`sdkconfig.defaults`):
   - `CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT=y`
   - `CONFIG_SECURE_SIGNED_APPS_RSA_SCHEME=y` (Secure Boot V2 format)
   - `CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT=y`
   - `CONFIG_SECURE_BOOT_BUILD_SIGNED_BINARIES=n`, so builds stay unsigned and signing is a separate step that holds the key.
   - Confirm both OTA slots in `partitions.csv` still fit the image plus the 4 KiB-aligned signature sector.
3. **Signing in CI.** Keep `firmware` producing the unsigned artifact. Add a `sign-release` job that runs only on version tags, in a GitHub *environment* with required reviewers. It holds the key as an environment secret, runs `espsecure.py sign_data --version 2 --keyfile … --output firmware-signed.bin firmware.bin`, then `espsecure.py verify_signature`, and uploads the signed image as the release asset. Alternatively, sign offline on the maintainer's machine and keep CI keyless; this is safer but manual.
4. **Firmware messages.** Map the verification failure from `esp_ota_end` (`ESP_ERR_IMAGE_INVALID` / `ESP_ERR_OTA_VALIDATE_FAILED`) to "Firmware signature invalid or signed with a different key" in both the browser upload response and the automatic-update status (`REMOTE_ERROR` detail), so the new **Firmware on update server** panel explains the rejection.
5. **TLS hardening, in the same release.** Set `CONFIG_MBEDTLS_HAVE_TIME_DATE=y` and make the update task wait until the clock is set (as the weather task does with `time(NULL) >= 2024-01-01`) before its first check. Check that MQTT over `mqtts://` and the weather client reconnect once SNTP syncs.
6. **Docs.** `docs/releasing.md`: sign, verify, then publish only the signed binary. `docs/firmware-updates.md`: unsigned images are refused, plus key-loss recovery over USB.
7. **Version.** Panels stop accepting unsigned or foreign-key images, which is an incompatible change to the update process. Under `AGENTS.md` that is a **MAJOR** bump (2.0.0).

## Rollout

1. Release 2.0.0 signed. Panels on 1.x accept it, because they do not verify signatures.
2. Every later release must be signed with the same key. Confirm on one panel before publishing to the shared URL.
3. Key rotation: publish an image signed by the old key whose own signature block carries the new key's trust (verify the exact multi-signature behaviour on hardware first), or fall back to USB.

## Tests

- Host: error mapping for verification failures in `tools/test_ota.py`.
- CI: `espsecure.py verify_signature` on the release artifact. A negative check that the unsigned artifact fails verification.
- Hardware, before the first signed release:
  - The signed image installs.
  - The unsigned image is rejected (upload and automatic).
  - An image signed with a different key is rejected.
  - Rollback after a failed startup still works.
  - The bootloader, unchanged, still boots both slots.
