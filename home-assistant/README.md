# Home Assistant MQTT bridge

## Topic namespaces and auto-discovery

The panel now uses two separate MQTT namespaces, matching Home Assistant's
MQTT model:

- **Runtime base topic:** `home/7c-panel` by default. Panel commands, state,
  availability, and state requests live below
  `home/7c-panel/<panel-id>/...`.
- **Home Assistant discovery prefix:** `homeassistant` by default. Discovery
  configuration is published as retained messages below
  `homeassistant/<component>/.../config`.

Do not change the panel runtime base topic to `homeassistant`. They serve
different purposes.

On MQTT connection the panel publishes retained discovery for:

- a connectivity binary sensor,
- a **Refresh Home Assistant State** button,
- Tapo control events,
- overhead-light control events,
- fan control events,
- Echo control events.

The panel also subscribes to `homeassistant/status`. When Home Assistant
publishes its `online` birth message after an MQTT integration restart, the
panel republishes discovery and immediately requests current target states.

The web configuration page exposes **Home Assistant discovery prefix**. Leave
it set to `homeassistant` unless you explicitly changed the Discovery Prefix
in Home Assistant's MQTT integration options.

The auto-discovered device makes the panel visible in Home Assistant and
exposes its MQTT interactions. The bridge package below is still required for
panel touches to perform actions against pre-existing Home Assistant entities
such as `light.office` or `fan.bedroom`; MQTT discovery by itself does not
map one entity to another.

The ESP Home Panel uses Mosquitto as an MQTT transport, while Home Assistant
performs the actual actions against existing Home Assistant entities.

Mosquitto does not expose Home Assistant's entity registry to MQTT clients and
does not interpret an entity ID such as `light.office` as a command by itself.
The panel therefore publishes a JSON command containing the configured
`entity_id`, and the included Home Assistant automation turns that MQTT message
into a Home Assistant action.

## Multiple panels

Multiple panels are supported by design.

All panels can use the same:

- Mosquitto broker
- MQTT credentials
- MQTT base topic prefix
- Home Assistant bridge package

Each physical panel has its own **Panel ID**. On a fresh device the firmware
creates a stable default from the final three bytes of its Wi-Fi MAC address,
for example:

```text
panel-a1b2c3
panel-d4e5f6
```

You can rename these in the panel's web configuration to readable IDs such as:

```text
kitchen-panel
office-panel
bedroom-panel
```

Panel IDs must be unique under a given MQTT base topic. Allowed characters are
lowercase letters, digits, `-`, and `_`.

With the default MQTT base topic `home/7c-panel`, two panels use separate topic
trees:

```text
home/7c-panel/kitchen-panel/...
home/7c-panel/office-panel/...
```

For example:

```text
home/7c-panel/kitchen-panel/cmd/tapo
home/7c-panel/kitchen-panel/state/tapo

home/7c-panel/office-panel/cmd/tapo
home/7c-panel/office-panel/state/tapo
```

Commands, state, availability, and state-refresh traffic are therefore isolated
per panel. Two panels may control different Home Assistant entities, or they may
both intentionally target the same entity.

ESP-MQTT also generates a unique default MQTT client ID from each ESP32's MAC
address, so panels do not disconnect one another at the broker simply because
they use the same firmware image.

## 1. Prerequisites

- Home Assistant MQTT integration configured and connected to the same
  Mosquitto broker as the panels.
- An MQTT login for the panels if your broker requires authentication.
- A common MQTT base topic. The firmware default is `home/7c-panel`.
  If you change it on the panels, set `panel_base_topic` under the bridge
  automation's `trigger_variables` in `esp_home_panel.yaml` to the same value;
  otherwise Home Assistant never sees panel commands.

## 2. Install the bridge

### Home Assistant OS: one-command installation

For a standard HAOS configuration using the default `home/7c-panel` MQTT topic, open the **Terminal & SSH** app on the Home Assistant server. Run this command once for all panels sharing that topic:

```sh
curl -fsSL https://raw.githubusercontent.com/StealthCat/esp-home-panel/main/ha.sh | sh
```

The [installer](../ha.sh) enables the standard `packages` directory if needed, installs the bridge and its updater, then runs `ha core check`. A successful check restarts Home Assistant Core once. If the check fails, the installer restores the configuration it changed and exits before restarting.

The updater tracks `home-assistant/esp_home_panel.yaml` from the latest published firmware release, so the bridge matches released firmware rather than unreleased work on `main`. It checks at startup and every day at **03:07** in Home Assistant’s time zone. When the file changes, the updater backs up the previous copy to `/config/esp_panel_updater/previous-bridge.yaml`, installs the update, and reloads scripts, automations and template entities (updaters installed before 1.8.0 reload only scripts and automations; re-run the installer to update the updater). An unchanged file skips the reload.

To check immediately, open **Settings → Automations & scenes**, select **ESP Home Panel: update MQTT bridge from the latest release**, and choose **Run actions**. Use the manual installation below for a custom package layout or local bridge edits (including a different `panel_base_topic`), since automatic updates replace the bridge YAML with the upstream copy.

### Manual installation

The file [`esp_home_panel.yaml`](esp_home_panel.yaml) is a Home Assistant
package. Keep this underscore-only filename when copying it into your packages
directory: `!include_dir_named` uses the filename as the package name. If an older
copy is named `esp-home-panel-mqtt-bridge.yaml`, rename or replace it; do not keep
both copies.

Only **one copy** of the package is needed for all panels sharing a base topic.

If packages are already enabled, copy it to a package directory such as:

```text
/config/packages/esp_home_panel.yaml
```

A common package configuration is:

```yaml
homeassistant:
  packages: !include_dir_named packages
```

If you do not use packages, merge the `script:` and `automation:` sections
from the bridge file into the corresponding Home Assistant configuration.

Check the Home Assistant configuration, then restart Home Assistant or reload the affected YAML configuration.

### MQTT topics

The included bridge listens to:

```text
home/7c-panel/+/cmd/+
home/7c-panel/+/request_state
```

and publishes `home/7c-panel/changed` to all panels when a media player, light,
fan or switch changes, including attributes such as the track title. A panel
then asks for fresh state at once (at most every two seconds) instead of
waiting for its ten-second poll. The signal comes from the package's
`sensor.esp_home_panel_entity_activity` template sensor, which first appears
after a Home Assistant restart; until then panels rely on the poll.

The `+` is the panel ID.

The supported runtime layout is therefore:

```text
home/7c-panel/<panel-id>/...
```

The bridge derives each individual panel's response topic from the incoming
topic, so no per-panel Home Assistant configuration is required.

## 3. Configure each panel

Open each panel's web configuration page.

Under **MQTT**:

1. Use the same broker and base topic on all panels.
2. Give every panel a unique Panel ID.
3. Verify the displayed effective topic root.

Under **Home Assistant targets**, choose an entity from each dropdown and select **Save & restart**. The panel asks this bridge for compatible entities over MQTT when you open the Home Assistant tab. Select **Refresh entity list** to pick up changes. During initial setup or if the bridge is offline, choose **Enter entity ID…** to type the ID.

| Panel control | Home Assistant target |
| --- | --- |
| Tapo LED strips | `light.*` |
| Overhead light | `light.*` |
| Ceiling fan | `fan.*` or `switch.*` |
| Echo | `media_player.*` |

Examples for an office panel:

```text
light.office_led_strips
light.office_overhead
fan.office_ceiling_fan
media_player.office_echo
```

A kitchen panel can use an entirely different set of entity IDs while sharing
the same broker, credentials, base topic, and Home Assistant bridge.

The Alexa card shows the current title and artist/author on two lines. Metadata
comes from `media_title` and `media_artist`, falling back to `media_album_artist`
or `media_author` for the second line. Direct MQTT state publishers may also use
`author` when `artist` is empty. Missing titles display “Nothing playing.”

The display provides Mute, Previous, Play, Pause and Next buttons. Play and Pause
send explicit commands; Previous and Next call the media player track services.
Track navigation depends on support from the selected media player and source.
After updating firmware, replace/reload this Home Assistant package to enable
the new track commands.

Alexa mute is implemented as volume 0 / restore-volume instead of
`media_player.volume_mute`, because Alexa media-player entities do not
consistently expose a working mute service. Play/pause is sent as explicit
`media_player.media_play` or `media_player.media_pause` actions. An Echo from
the Alexa Media Player integration can stay silent after `media_play` once a
paused session has gone idle, while its entity still reports `playing`, so for
those entities the bridge also sends Alexa the custom command `resume`.

After any Echo command the bridge asks an Alexa Media Player entity to refresh
two seconds later and publishes its state again, so the title and artist follow
the command. The panel shows new track text even while it is still waiting for
a touched control to be confirmed.

Every state message carries `available`, false when the entity does not exist
or is `unavailable`; the panel then shows that control as Offline.

The panel updates controls optimistically when touched. State messages that
disagree with the change just made are ignored until Home Assistant reports
the new value (brightness and volume within 2 %), or for at most six seconds;
while it waits the panel asks for a fresh state snapshot every 1.2 seconds.
This prevents a slow device's old state from snapping a control back after it
is pressed. If the change never takes effect, the control shows the real
entity state after those six seconds.

## MQTT protocol

Commands retain the existing panel JSON fields and add the Home Assistant target.

Example from `office-panel`:

```text
Topic: home/7c-panel/office-panel/cmd/tapo
Payload: {"brightness":60,"entity_id":"light.office_led_strips"}
```

The bridge calls the appropriate Home Assistant action and publishes normalized
state back to that same panel's namespace:

```text
home/7c-panel/office-panel/state/tapo
home/7c-panel/office-panel/state/overhead
home/7c-panel/office-panel/state/fan
home/7c-panel/office-panel/state/echo
```

State messages are retained. Every panel independently publishes a state request
every 10 seconds containing its configured entity IDs, so controls stay
synchronized when an entity is changed from a Home Assistant dashboard,
automation, voice assistant, or another device.

Example:

```json
{
  "request": 1,
  "panel_id": "office-panel",
  "tapo": "light.office_led_strips",
  "overhead": "light.office_overhead",
  "fan": "fan.office_ceiling_fan",
  "echo": "media_player.office_echo"
}
```

The Home Assistant automation and state-publish script both run in parallel
mode, allowing simultaneous commands and refreshes from multiple panels.

## Why the web page uses entity-ID fields instead of dropdowns

An MQTT client can subscribe and publish through Mosquitto, but the broker does
not provide Home Assistant's entity registry. Enumerating Home Assistant
entities would require a separate authenticated Home Assistant REST/WebSocket
connection.

Keeping entity selection as entity-ID fields means each panel only needs its
MQTT credentials and never needs a Home Assistant long-lived access token.


## Panel ambient light sensor

An optional VEML7700 connected to the panel publishes lux directly through MQTT discovery. Enable it under **Settings → Sensors**; no changes to the control bridge automation are needed. See [sensor wiring and setup](../docs/sensors.md).

An optional **Gravity C4001 SEN0610** also adds an **Occupancy** binary sensor to the panel device. Enable it under **Settings → Presence sensor** and match its I2C address switch. It works alongside the VEML7700 without modifying the control bridge automation. [C4001 wiring and configuration](../docs/sensors.md#c4001-presence-sensor-gravity-sen0610).

## Optional weather page

Weather now connects directly to Ambient Weather or Weather Underground, with
Open-Meteo or WU forecasts. No weather entities, MQTT topics, or HA weather package
are needed. The control bridge above still handles lights, fan, and media.
See [weather and display setup](../docs/weather-display.md).

Brightness changes and Main Lights percentage presets turn on an off light. The panel sends power and brightness in one command and immediately updates its switch; the bridge applies both in one `light.turn_on` action. Update the installed package when updating firmware so combined commands retain their brightness value. A 0% brightness setting remains off.

## Main Lights and Light Strips: Auto lux hold

Each light card has its own **Auto** button alongside its power switch. This
is separate from the Display tab's automatic *screen backlight* setting.

When Auto is enabled, the panel captures a fresh VEML7700 ambient-light lux
reading and sends an MQTT command to Home Assistant with that target. The
Home Assistant package starts an independent feedback session for the selected
`light.*` entity. Each new panel lux reading causes a bounded adjustment
(up to ten brightness percentage points) toward the captured ambient level,
with an 8% / 2 lux deadband to limit oscillation. Selecting Auto again, or
using the power or brightness control manually, stops that light's session.

The **Auto** buttons appear only while the VEML7700 is enabled in Settings
and returning valid readings (a reading within three reporting intervals plus
five seconds). If the sensor stops reporting, the buttons disappear and any
active Auto session is switched off, so Home Assistant stops adjusting the
lights; they reappear once readings resume. The panel must also be connected
to MQTT for Auto to engage. The feedback session terminates after 90 seconds without
a matching MQTT message, rather than continuing to drive the light with
stale data. Enabled Auto state is not restored after device restart.

**Update the installed `home-assistant/esp_home_panel.yaml` package** together
with firmware, then reload Home Assistant automations and scripts (or restart
Home Assistant). This feature is implemented in the backend package; it is not
the panel's local display brightness policy. The lux-hold script follows each
panel's own topics; for a non-default MQTT base topic, set
`panel_base_topic` as described above.

Since the VEML7700 also sees daylight, stable lux regulation depends on sensor
placement and lighting conditions. Avoid pointing it directly at the panel
screen; tune placement if the regulation oscillates. This is a simple
feedback controller, not precision calibrated illuminance control.
