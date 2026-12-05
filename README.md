# ESP Home Panel

A themed, 7-inch touchscreen controller for Home Assistant, built with ESP-IDF and LVGL for Waveshare ESP32-S3 displays. Control lights, a ceiling fan and an Alexa-compatible media player from the panel. View local weather on screen and manage settings and firmware from a browser.

[Getting started](#getting-started) · [Screenshots](#screenshots) · [Documentation](#documentation) · [License](#license)

## Features

- **Home controls:** light-strip brightness and color presets, main-light brightness, fan controls, and media playback, volume and track navigation. Setting a nonzero light brightness also turns the light on.
- **Four themes:** Classic, Soccer, Kittens and Magic, with a configurable title and clock.
- **Home Assistant over MQTT:** discovery, state synchronization and separate topic namespaces for multiple panels. The included bridge package maps panel commands to your existing entities.
- **Direct weather:** Ambient Weather or Weather Underground observations, optional Open-Meteo or Weather Underground forecasts, and Now, Outlook and Station views.
- **Optional sensors:** VEML7700 illuminance and Gravity C4001 SEN0610 occupancy, with MQTT discovery, presence wake and supported-hardware automatic brightness.
- **Browser administration:** six settings tabs, DHCP hostname/mDNS discovery, restart/reset controls, manual firmware uploads and scheduled HTTPS updates with startup rollback.

This is standalone ESP-IDF firmware, not an ESPHome YAML configuration. Home Assistant performs device actions; the panel does not connect directly to Tapo or Alexa services.

## Screenshots

The panel and browser screenshots show the production interfaces with sample data.

| Classic | Soccer |
| --- | --- |
| ![Classic home controls](docs/screenshots/controls-classic.png) | ![Soccer home controls](docs/screenshots/controls-soccer.png) |
| **Kittens** | **Magic** |
| ![Kittens home controls](docs/screenshots/controls-kittens.png) | ![Magic home controls](docs/screenshots/controls-magic.png) |
| **Weather — Now** | **Weather — Outlook** |
| ![Current weather with sample station data](docs/screenshots/weather-now.png) | ![Hourly and daily forecast with sample data](docs/screenshots/weather-outlook.png) |

<details>
<summary>Browser settings</summary>

![Display settings in a desktop browser](docs/screenshots/settings-display.png)

![System settings in a desktop browser](docs/screenshots/settings-system.png)

</details>

See [screenshot generation](docs/screenshots/README.md) to reproduce these captures.

## Hardware

| Item | Support |
| --- | --- |
| Waveshare ESP32-S3-Touch-LCD-7C-BOX | 800 × 480 RGB display, GT911 touch, PWM backlight dimming |
| Original Waveshare ESP32-S3-Touch-LCD-7 | Detected by the board driver; backlight on/off only |
| VEML7700 | Optional ambient-light sensor, I²C address `0x10` |
| Gravity C4001 SEN0610 | Optional I²C presence sensor |

The supplied build profile targets an ESP32-S3 with 16 MB flash and PSRAM. Both supported display variants use the `waveshare-7c-box` environment; the firmware detects their hardware profile at startup. Other Waveshare revisions are not automatically interchangeable. Check the exact model and [sensor wiring](docs/sensors.md) before connecting accessories.

You will also need USB power and a data-capable cable for initial flashing, a 2.4 GHz Wi-Fi network, and Home Assistant with an MQTT broker for home controls. Weather and local display/sensor behavior work independently of the Home Assistant control bridge.

## Getting started

### 1. Build and flash over USB

With Python and Git installed, build and flash the panel with [PlatformIO Core](https://docs.platformio.org/en/latest/core/installation/index.html).

```sh
git clone https://github.com/StealthCat/esp-home-panel.git
cd esp-home-panel
python -m pip install platformio==6.1.18
pio run -e waveshare-7c-box -t upload
pio device monitor -b 115200
```

If more than one serial device is connected, add `--upload-port /dev/ttyACM0` to the upload command, replacing the port with your device (for example, `COM5` on Windows).

PlatformIO installs the pinned Espressif platform/toolchain and resolves the ESP-IDF components in [`main/idf_component.yml`](main/idf_component.yml). The first build requires internet access. Theme PNGs are packed automatically; normal builds do not require an image generator or font conversion.

Use a **full USB upload for the first installation** so the partition table and rollback-enabled bootloader are installed together. Keep USB available for recovery.

### 2. Connect and configure

1. On an unconfigured panel, join **`ESP-Home-Panel-XXXXXX`** using password **`configureme`**.
2. Open **http://192.168.4.1/** in your browser.
3. Under **Network**, enter Wi-Fi credentials and a unique hostname.
4. Under **Home Assistant**, enter the MQTT broker URI and credentials, choose a unique Panel ID, and enter your target entity IDs.
5. Under **Display**, choose a theme, title and POSIX timezone. Enable weather and sensors only when configured and available.
6. Under **System**, set an administrator password, then save and restart.
7. Reconnect to your normal network and open the panel's IP address or `http://<hostname>.local/`. Sign in as **`admin`** using the password you set.

The setup AP also provides a fallback when Wi-Fi cannot connect within 12 seconds of boot. It switches off as soon as the panel joins the configured network. Because the AP password is published, set an administrator password right after setup. The serial log reports the AP/network address. mDNS availability depends on your network; use the IP address when `.local` does not resolve.

The settings server uses **HTTP**, including Basic authentication. Keep it on a trusted local network and do not expose it directly to the internet. See [administrator access and recovery](docs/firmware-updates.md#administrator-access).

### 3. Install the Home Assistant bridge

MQTT discovery makes the panel visible, but the bridge package is required to control existing Home Assistant entities.

1. Configure Home Assistant's MQTT integration to use the same broker.
2. Copy [`home-assistant/esp_home_panel.yaml`](home-assistant/esp_home_panel.yaml) to `/config/packages/esp_home_panel.yaml`.
3. If packages are not already enabled, add the following to the existing `homeassistant:` section in `configuration.yaml` (do not create a duplicate section):

   ```yaml
   homeassistant:
     packages: !include_dir_named packages
   ```

4. Check the Home Assistant configuration, then restart or reload the affected YAML configuration.
5. Configure the panel's targets: `light.*` for lights, `fan.*` or `switch.*` for the fan, and `media_player.*` for Alexa/media. Available actions depend on the target integration.

Keep the filename **`esp_home_panel.yaml`**: `!include_dir_named` uses it as the package name. Install only one bridge copy for all panels using the same base topic.

| Setting | Default |
| --- | --- |
| MQTT runtime base topic | `home/7c-panel` |
| Per-panel topic root | `home/7c-panel/<panel-id>` |
| Home Assistant discovery prefix | `homeassistant` |

Keep the runtime base topic and discovery prefix separate. If you change the runtime base topic, update the bridge's MQTT triggers to match. See the [complete integration guide](home-assistant/README.md) for commands, state synchronization and multiple panels.

## Firmware updates

After the first full USB installation, sign in as **admin** and open **System → Open firmware updater**. The page shows the installed build alongside the last result from the update server.

| To… | On the firmware page |
| --- | --- |
| Install a local build | Choose the application `firmware.bin` under **Upload an update**, then select **Upload & restart**. |
| Enable automatic updates | If the host uses a private CA, upload its public PEM certificate first (one CA, up to 4 KiB). Save a direct HTTPS URL to the application binary. |
| Check immediately | Select **Check now**. A newer compatible version installs automatically and restarts the panel. |
| Disable automatic updates | Clear the firmware image URL and select **Save update URL**. |

The panel checks after boot, after a source or CA change, and every two hours while online. Host the raw binary at a stable URL that returns HTTP 200 and `Content-Length` and serves the file directly without redirects. An update preserves panel settings. Changes to the bootloader or partition table require USB.

Build locally to get `.pio/build/waveshare-7c-box/firmware.bin`, or extract it from the `esp-home-panel-ota-<commit>` artifact of a successful [firmware build](https://github.com/StealthCat/esp-home-panel/actions/workflows/build-firmware.yml). See the [firmware guide](docs/firmware-updates.md) for certificate setup, verification and rollback.

<details>
<summary>Firmware page on desktop and mobile</summary>

![Firmware updater showing the installed build, server result, update URL and CA controls](docs/screenshots/firmware-desktop.png)

[View the mobile screenshot](docs/screenshots/firmware-mobile.png)

</details>

### Publish Actions builds on your web server

Run [publish_firmware.py](tools/publish_firmware.py) on the Linux HTTPS host with Python 3.8+ and an account that can set file ownership. It checks successful `main` push and manual builds, compares the build commit's `version.txt` with the version embedded in the file already being served, and downloads only a newer release. On the first run it installs the latest successful build.

```sh
sudo install -o root -g root -m 0755 tools/publish_firmware.py /usr/local/sbin/publish-esp-panel
sudo --preserve-env=GH_TOKEN /usr/local/sbin/publish-esp-panel
```

Set `GH_TOKEN` (or `GITHUB_TOKEN`) for private repositories or if GitHub requests authentication. A fine-grained token needs repository **Actions: read** and **Contents: read**. The script checks the archive digest and embedded image identity, sets ownership to `www-data:www-data` and mode `0644`, and atomically replaces `/var/www/html/firmware/esp-panel/firmware.bin`. An expired or invalid artifact leaves the previous image available.

For an hourly check, add `17 * * * * /usr/local/sbin/publish-esp-panel` to root's crontab and supply any required token in that job's environment. If the HTTPS site's document root is `/var/www/html`, configure the panel with `https://<your-host>/firmware/esp-panel/firmware.bin`.

## Documentation

| Guide | Contents |
| --- | --- |
| [Home Assistant](home-assistant/README.md) | MQTT setup, entity mapping, multiple panels and protocol |
| [Web settings](docs/web-settings.md) | Settings tabs, saving, reboot and reset |
| [Weather and display](docs/weather-display.md) | Provider credentials, forecast views, sleep and automatic brightness |
| [Sensors](docs/sensors.md) | Wiring, supported models, configuration and MQTT discovery |
| [Network discovery](docs/network-hostname.md) | Hostnames, DHCP, mDNS and LAN DNS |
| [Firmware updates](docs/firmware-updates.md) | USB/OTA installation, authentication and recovery |
| [Display artwork](docs/display-artwork.md) | Theme assets and rendering |
| [Wokwi](wokwi/README.md) | Simulator setup and limitations |
| [Release checklist](docs/releasing.md) | Source, licensing, build and hardware verification |

## Development

The firmware embeds the numeric version from [version.txt](version.txt). Firmware changes follow the [versioning rules](AGENTS.md) and [release checklist](docs/releasing.md).

Application code lives in `main/`, artwork in `assets/`, and host checks in `tools/` and `tests/host/`. Useful starting checks:

```sh
python tools/check_theme_assets.py
python tools/test_component_cmake.py
python tools/test_light_commands.py
python tools/test_weather.py
python tools/test_display_policy.py
```

Host C checks require a C compiler; LVGL rendering also needs CMake and the dependencies described in [screenshot generation](docs/screenshots/README.md). GitHub Actions runs the broader regression checks, browser checks, firmware build and UI rendering. Host fixtures do not replace testing touch, sensors, networking and OTA recovery on the actual hardware.

For bug reports, include your board model, firmware commit/build, reproduction steps and relevant serial output. Remove Wi-Fi/MQTT passwords, API keys and other private information before posting logs.

## License

Original project code and documentation are licensed under the **GNU General Public License v3.0 only** (`GPL-3.0-only`), unless a file states otherwise. See [LICENSE](LICENSE) for the full terms. Project-owned artwork is provided under the same terms to the extent copyright applies.

Third-party components and font assets retain their own licenses; in particular, Outfit and its generated font data remain under the SIL Open Font License 1.1. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). When distributing firmware, provide its corresponding source and retain the applicable license notices.
