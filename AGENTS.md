# Firmware versions

The root `version.txt` is the source of the running firmware version for PlatformIO and native ESP-IDF builds. Use three decimal components MAJOR.MINOR.PATCH (0–65535 each, no leading zeros, suffixes or v prefix).

For every PR that changes the shipped firmware, bump once relative to the latest target branch. Use PATCH for fixes, MINOR for backward-compatible features and MAJOR for incompatible settings, protocol or hardware changes. Reset lower components on a major or minor bump. Recheck the version after rebasing. Documentation-only and test-only edits may retain the current version.

Follow [the release checklist](docs/releasing.md). Tag the verified commit as `v<version>`. Never publish different binaries under the same version for the same panel. To supersede a faulty release, publish its fix under a higher version.
