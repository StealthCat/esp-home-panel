# Web configuration

Open the panel's network address in a browser. Settings are grouped into six tabs:

- **Network:** Wi-Fi credentials, hostname, and current network names.
- **Display:** title, theme, backlight, timezone, and light-strip color presets.
- **Home Assistant:** MQTT connection, discovery, and entity mappings.
- **Weather:** direct Ambient/WU station, API keys, forecast source, units and polling.
- **Sensors:** VEML7700 ambient light and Gravity C4001 presence settings.
- **System:** administrator password (required before the first save), firmware updater, device log, reboot, and configuration reset.

Edits remain in the form when switching tabs. **Save & restart** saves all tabs together and restarts the panel. The save bar indicates unsaved changes; **Discard changes** restores the values loaded when the page opened. Leaving the page with unsaved edits triggers the browser's warning. Password fields remain blank on load; leaving them blank keeps the existing passwords.

If a field fails browser validation, its tab opens and the field receives focus. A server error appears above the tabs while preserving the entered values. After a successful save, reconnect once the panel restarts. A Wi-Fi or hostname change may require connecting to a different address.

The tabs support arrow keys, Home, and End. On phones, all tabs remain visible in two rows. Styling and scripts are served by the panel with no external fonts or internet dependencies. Without JavaScript, settings remain available as one complete form.

Firmware uploads use the dedicated updater linked from **System**. **Reboot**, beside **Reset configuration**, restarts the panel without changing saved settings and asks for confirmation, warning when unsaved edits will be discarded. Configuration reset has a separate confirmation and restores firmware defaults, including administrator access and network settings.

## Development checks

`python tools/render_web_config.py` prints the production handler's HTML using a host fixture with fake network/settings data. `node tools/test_settings_ui.js` uses Playwright to exercise that HTML at desktop and mobile sizes; CI runs these browser checks and retains screenshots as the `settings-ui-previews` artifact. The fixture never contacts a physical panel.

Weather configuration has its own Weather tab and does not require Home Assistant. Presence sleep and automatic
brightness are under Display. See [weather and display setup](weather-display.md)
for hardware support and provider setup.

## Device log (remote diagnostics)

**System → Diagnostics → Open device log** opens `GET /api/logs`, a plain-text page for troubleshooting a panel without a serial cable. It uses the same administrator sign-in as the settings page and can also be fetched with `curl -u admin:<password> http://<panel>/api/logs`.

The page starts with a summary (firmware version, uptime, last restart reason, free memory, network, hardware problem, sensor state) followed by the most recent console messages, oldest first. Reload the page to refresh it.

- The log holds roughly the last 64 KB of messages; older lines are dropped.
- Routine traffic is left out so the log keeps more history: the ten-second state poll, replies that repeat a control's last state, publish acknowledgements, repeated sensor readings and the entity lists fetched for the settings page. A state is logged when it changes and once after each broker connection.
- It is kept in memory across restarts, crashes and watchdog resets, with a `===== restart: … =====` line marking each boot, so the messages leading up to a restart can still be read. A power cycle or brownout clears it.
- A crash's register dump and backtrace are printed by the boot ROM path and are not captured; the restart reason and the lines before the crash are.
- The log can contain network names, addresses and entity IDs. It never contains passwords or API keys.

### Live console stream

For following the console as it happens, enable **System → Diagnostics → Live console stream**, then save and restart. The panel then listens on **TCP port 2323**. It is off by default.

```bash
nc <panel-address> 2323
```

Enter the administrator password when prompted (most clients show it as you type). The stream first replays the stored device log, then prints each new console line until you close the connection. `telnet <panel-address> 2323` also works.

- The stream is read only: anything typed after the password is ignored.
- One connection is served at a time; a second waits until the first closes.
- An administrator password must be set. A wrong password is refused after a two-second delay.
- The password and the log are sent unencrypted, like the settings page. Use it on a trusted network and switch it off when you have finished troubleshooting.
- Output is the same text as the serial console, without colour codes. A crash backtrace is not included.

### Choosing Home Assistant targets

Open the **Home Assistant** tab to load entity dropdowns over the configured MQTT connection. Light Strips and Main Lights list lights, Ceiling fan lists fans and switches, and Alexa lists media players. Options show the friendly name and entity ID. An ID typed under **Enter entity ID…** must use the same domains, for example `media_player.` for Alexa. Select **Refresh entity list** after adding or renaming devices.

The panel and the Home Assistant bridge must both support entity discovery. On HAOS you can run **ESP Home Panel: update MQTT bridge from main** to update the bridge immediately. Previously saved IDs remain selectable. **Enter entity ID…** also works during initial MQTT setup or when the bridge is offline. Apply changes with **Save & restart**.
