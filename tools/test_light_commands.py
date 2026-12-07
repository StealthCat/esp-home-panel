#!/usr/bin/env python3
"""Exercise production brightness payloads through the HA package's choose branches."""
import json
from pathlib import Path
import subprocess
import tempfile
import yaml
from jinja2 import Environment
ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / 'main/mqtt_bridge.c').read_text()
functions = []
for name in ('tapo', 'overhead'):
    start = source.index('void mqtt_bridge_' + name + '_brightness(')
    functions.append(source[start:source.index('\n}', start) + 2])
stub = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "settings.h"
#define CONTROL_TAPO 0
#define CONTROL_OVERHEAD 1
static const char *s_topic_cmd_tapo="tapo", *s_topic_cmd_overhead="overhead";
static panel_settings_t cfg;
const panel_settings_t *settings_get(void){return &cfg;}
static void note_local_command(int control){(void)control;}
static void expect_state(int control,int on,int level){(void)control;(void)on;(void)level;}
static unsigned clamp_pct(unsigned value){return value>100?100:value;}
static void publish_targeted_json(const char *topic,const char *entity,const char *payload){
    (void)entity;printf("%s %s\n",topic,payload);
}
'''
test = '''
int main(void){
    unsigned values[]={0,1,25,50,75,100,255};
    for(unsigned i=0;i<7;i++){
        mqtt_bridge_tapo_brightness(values[i]);
        mqtt_bridge_overhead_brightness(values[i]);
    }
}
'''
with tempfile.TemporaryDirectory() as directory:
    tmp = Path(directory)
    (tmp / 'esp_err.h').write_text('typedef int esp_err_t;\n')
    (tmp / 'test.c').write_text(stub + '\n'.join(functions) + test)
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-I'+str(tmp),
                    '-I'+str(ROOT/'main'), str(tmp/'test.c'), '-o', str(tmp/'test')], check=True)
    output = subprocess.check_output([str(tmp/'test')], text=True)
package = yaml.safe_load((ROOT/'home-assistant/esp_home_panel.yaml').read_text())
automation = next(a for a in package['automation'] if 'actions' in a)
branches = automation['actions'][0]['choose']
env = Environment()
def render(template, payload):
    return env.from_string(template).render(trigger={'payload_json':payload}, entity='light.test').strip()
def selected(control, payload):
    branch = next(b for b in branches if "control == '"+control+"'" in b['conditions'])
    return next(b for b in branch['sequence'][0]['choose']
                if render(b['conditions'], payload) == 'True')['sequence'][0]
for line in output.splitlines():
    control, body = line.split(' ', 1)
    payload = json.loads(body)
    assert payload['on'] == (payload['brightness'] > 0)
    assert 0 <= payload['brightness'] <= 100
    action = selected(control, payload)
    assert action['action'] == 'light.turn_on'
    assert int(render(action['data']['brightness_pct'], payload)) == payload['brightness']
for control in ('tapo', 'overhead'):
    # Legacy firmware and ordinary power buttons must still work.
    assert selected(control, {'brightness':60})['action'] == 'light.turn_on'
    for on in (False, True):
        action = selected(control, {'on':on})
        assert render(action['action'], {'on':on}) == ('light.turn_on' if on else 'light.turn_off')
# Auto mode is handled by HA, independently for each light; it must not
# accidentally fall through to brightness/power on the original command.
assert 'esp_home_panel_lux_hold' in package['script']
for control in ('tapo', 'overhead'):
    branch = next(b for b in branches if "control == '"+control+"'" in b['conditions'])
    auto = branch['sequence'][0]['choose'][0]
    for state in (False, True):
        payload = {'event_type':'auto','auto':state,'target_lux':125.0}
        assert render(auto['conditions'], payload) == 'True'
        assert auto['sequence'][0]['if'][0]['value_template']  # Guard target validity
    assert "target_lux" in str(auto)
assert 'sensor/illuminance/state' in str(package['script']['esp_home_panel_lux_hold'])
assert "light.turn_on" in str(package['script']['esp_home_panel_lux_hold'])
# Lux holds listen only to their own panel; the base topic is configurable once.
hold = package['script']['esp_home_panel_lux_hold']['sequence'][0]['repeat']['sequence'][0]['wait_for_trigger']
assert [t['topic'] for t in hold] == ['{{ base_topic }}/sensor/illuminance/state', '{{ base_topic }}/cmd/{{ control }}']
assert all('+' not in t['topic'] for t in hold)
assert automation['trigger_variables']['panel_base_topic'] == 'home/7c-panel'
assert all(t['topic'].startswith('{{ panel_base_topic }}/') for t in automation['triggers'])
# The panel re-sends its Auto state on every broker connection and Home
# Assistant birth: this cancels holds left from before a reboot and restores
# holds that a Home Assistant restart ended.
assert source.count('resync_light_auto();') == 2 and '\\"auto\\":%s' in source
# A command only reaches entities of its control's own domain: the payload
# comes from MQTT, so it must not be able to switch arbitrary entities.
def accepts(conditions, control, entity, kind=None):
    return env.from_string(conditions).render(trigger={'id': 'command'}, control=control,
                                              entity=entity, kind=kind).strip() == 'True'
allowed = {'tapo': ['light.a'], 'overhead': ['light.a'], 'fan': ['fan.a', 'switch.a'], 'echo': ['media_player.a']}
publishers = package['script']['esp_home_panel_publish_state']['sequence'][0]['choose']
for control, good in allowed.items():
    branch = next(b for b in branches if "control == '"+control+"'" in b['conditions'])
    publisher = next(b for b in publishers if "kind == '"+control+"'" in b['conditions'])
    for entity in ('light.a', 'fan.a', 'switch.a', 'media_player.a', 'automation.a', 'lock.a', 'light', ''):
        assert accepts(branch['conditions'], control, entity) == (entity in good), (control, entity)
        assert accepts(publisher['conditions'], control, entity, kind=control) == (entity in good), (control, entity)
print('Combined light power/brightness, auto lux-hold wiring and legacy HA commands passed')

# Render the actual MQTT catalog response over a page boundary.
catalog = next(b for b in branches if b['conditions'] == "{{ trigger.id == 'request_entities' }}")
template = catalog['sequence'][0]['data']['payload']
env.filters['to_json'] = json.dumps
states = {domain: [] for domain in ('light', 'fan', 'switch', 'media_player')}
for i in range(18):
    states['light'].append({'entity_id': f'light.room_{i:02}', 'name': f'Room "{i}"'})
for offset, expected, more in [(0, 16, True), (16, 2, False), (32, 0, False)]:
    body = env.from_string(template).render(states=states, trigger={'payload_json': {'request': 9, 'offset': offset}})
    result = json.loads(body)
    assert result['request'] == 9 and result['more'] is more
    assert len(result['entities']) == expected
    if expected:
        assert result['entities'][0] == [f'light.room_{offset:02}', f'Room "{offset}"']
