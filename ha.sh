#!/bin/sh
# Install the ESP Home Panel MQTT bridge updater from the HAOS Terminal & SSH app.
set -eu

main() {
    if [ -f /homeassistant/configuration.yaml ]; then
        cd /homeassistant
    elif [ -f /config/configuration.yaml ]; then
        cd /config
    else
        echo "Run this in the Home Assistant OS Terminal & SSH app." >&2
        exit 1
    fi
    command -v ha >/dev/null
    command -v curl >/dev/null
    mkdir -p esp_panel_updater packages
    staging=$(mktemp -d ./esp_panel_updater/install.XXXXXX)
    trap 'rm -rf "$staging"' EXIT

    cat > "$staging/update.sh" <<'SCRIPT'
#!/bin/sh
set -eu
cd /config
target=packages/esp_home_panel.yaml
tmp=$(mktemp packages/.esp-panel-bridge.XXXXXX)
trap 'rm -f "$tmp"' EXIT
# Follow published firmware releases, not the main branch: the bridge must
# speak the protocol of released firmware, and main may be ahead of it.
repo=StealthCat/esp-home-panel
latest=$(curl -fsSLI --connect-timeout 8 --max-time 30 -o /dev/null -w '%{url_effective}' "https://github.com/$repo/releases/latest")
tag=${latest##*/}
case "$tag" in
    v[0-9]*.[0-9]*.[0-9]*) ;;
    *) echo "Could not determine the latest ESP Home Panel release." >&2; exit 1 ;;
esac
case "$tag" in *[!v0-9.]*) echo "Unexpected release tag." >&2; exit 1 ;; esac
curl -fsSL --connect-timeout 8 --max-time 30 -o "$tmp" "https://raw.githubusercontent.com/$repo/$tag/home-assistant/esp_home_panel.yaml"
if cmp -s "$tmp" "$target"; then echo unchanged; exit 0; fi
python3 - "$tmp" <<'PY'
from pathlib import Path
import sys
import yaml
package = yaml.safe_load(Path(sys.argv[1]).read_text())
if not (isinstance(package, dict) and isinstance(package.get("automation"), list)
        and package["automation"] and isinstance(package.get("script"), dict)
        and "esp_home_panel_publish_state" in package["script"]):
    sys.exit("Downloaded file is not the expected ESP Home Panel bridge.")
PY
if [ -f "$target" ]; then cp -p "$target" esp_panel_updater/previous-bridge.yaml; fi
chmod 0644 "$tmp"
mv -f "$tmp" "$target"
echo updated
SCRIPT

    cat > "$staging/updater.yaml" <<'YAML'
shell_command:
  update_esp_panel_bridge: /bin/sh /config/esp_panel_updater/update.sh
automation:
  - id: esp_panel_bridge_update_from_main
    alias: "ESP Home Panel: update MQTT bridge from the latest release"
    mode: single
    triggers:
      - trigger: homeassistant
        event: start
      - trigger: time
        at: "03:07:00"
    actions:
      - action: shell_command.update_esp_panel_bridge
        response_variable: result
      - if: "{{ result.returncode != 0 }}"
        then:
          - action: persistent_notification.create
            data:
              notification_id: esp_panel_bridge_update_failed
              title: ESP Home Panel bridge update failed
              message: "{{ result.stderr or 'See automation trace.' }}"
          - stop: Bridge update failed
      - condition: template
        value_template: "{{ result.stdout | trim == 'updated' }}"
      - action: script.reload
      - action: automation.reload
      # Only actions every Home Assistant has: one that is missing (as
      # template.reload is until a template entity has been loaded) raises a
      # repair notice even with continue_on_error. The bridge's template
      # sensor is picked up by the next Home Assistant restart instead.
YAML
    # Enable the standard package directory on a stock HAOS configuration.
    # Preserve other layouts so existing package includes are never overwritten.
    cp -p configuration.yaml "$staging/config.old"
    if grep -Eq '^[[:space:]]+packages:[[:space:]]+!include_dir_named[[:space:]]+packages/?([[:space:]]*(#.*)?)$' configuration.yaml; then
        :
    elif grep -Eq '^homeassistant[[:space:]]*:' configuration.yaml; then
        if grep -Eq '^[[:space:]]+packages[[:space:]]*:' configuration.yaml ||
           ! grep -Eq '^homeassistant:[[:space:]]*(#.*)?$' configuration.yaml; then
            echo "Custom homeassistant or packages include detected. Enable !include_dir_named packages before running this installer." >&2
            exit 1
        fi
        awk '{print} /^homeassistant:[[:space:]]*(#.*)?$/ {print "  packages: !include_dir_named packages"}' configuration.yaml > "$staging/config.new"
    else
        cp configuration.yaml "$staging/config.new"
        printf '\nhomeassistant:\n  packages: !include_dir_named packages\n' >> "$staging/config.new"
    fi

    if [ -f packages/esp-home-panel-mqtt-bridge.yaml ]; then
        echo "Rename or remove the older esp-home-panel-mqtt-bridge.yaml package first to avoid duplicate automations." >&2
        exit 1
    fi
    if [ ! -f packages/esp_home_panel.yaml ]; then
        # The same published release the updater will follow afterwards.
        repo=StealthCat/esp-home-panel
        latest=$(curl -fsSLI --max-time 30 -o /dev/null -w '%{url_effective}' "https://github.com/$repo/releases/latest")
        tag=${latest##*/}
        case "$tag" in
            v[0-9]*.[0-9]*.[0-9]*) ;;
            *) echo "Could not determine the latest ESP Home Panel release." >&2; exit 1 ;;
        esac
        case "$tag" in *[!v0-9.]*) echo "Unexpected release tag." >&2; exit 1 ;; esac
        curl -fsSL --max-time 30 -o "$staging/bridge.new" "https://raw.githubusercontent.com/$repo/$tag/home-assistant/esp_home_panel.yaml"
    fi
    if [ -f packages/esp_panel_bridge_updater.yaml ]; then
        cp -p packages/esp_panel_bridge_updater.yaml "$staging/updater.old"
    fi
    if [ -f "$staging/config.new" ]; then
        cp -p configuration.yaml esp_panel_updater/configuration.before-install
        cat "$staging/config.new" > configuration.yaml
    fi
    if [ -f "$staging/bridge.new" ]; then
        cp "$staging/bridge.new" packages/esp_home_panel.yaml
    fi
    cp "$staging/updater.yaml" packages/esp_panel_bridge_updater.yaml
    if ! ha core check; then
        if [ -f "$staging/config.new" ]; then cp -p "$staging/config.old" configuration.yaml; fi
        if [ -f "$staging/bridge.new" ]; then rm -f packages/esp_home_panel.yaml; fi
        if [ -f "$staging/updater.old" ]; then
            cp -p "$staging/updater.old" packages/esp_panel_bridge_updater.yaml
        else
            rm -f packages/esp_panel_bridge_updater.yaml
        fi
        echo "Configuration check failed. Restored previous configuration." >&2
        exit 1
    fi
    mv -f "$staging/update.sh" esp_panel_updater/update.sh
    echo "Bridge updater installed. Restarting Home Assistant Core."
    ha core restart
}
main "$@"
