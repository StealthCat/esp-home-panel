#!/usr/bin/env python3
"""A touched control must not snap back to Home Assistant's stale state."""
from pathlib import Path
import subprocess
import tempfile
ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / 'main/mqtt_bridge.c').read_text()
start = source.index('#define STATE_HOLD_MIN_US')
block = source[start:source.index('static uint8_t clamp_pct(int value)', start)]
# Every command that sets a comparable value says what to expect back.
for name, expectation in {
        'tapo_power': 'expect_state(CONTROL_TAPO, on, -1);',
        'tapo_brightness': 'expect_state(CONTROL_TAPO, percent > 0, clamp_pct(percent));',
        'overhead_power': 'expect_state(CONTROL_OVERHEAD, on, -1);',
        'overhead_brightness': 'expect_state(CONTROL_OVERHEAD, percent > 0, clamp_pct(percent));',
        'fan_power': 'expect_state(CONTROL_FAN, on, -1);',
        'echo_volume': 'expect_state(CONTROL_ALEXA, -1, clamp_pct(percent));',
        'echo_mute': 'expect_state(CONTROL_ALEXA, -1, muted ? 0 : clamp_pct(target_volume));',
        'echo_play_pause': 'expect_state(CONTROL_ALEXA, playing, -1);'}.items():
    begin = source.index('void mqtt_bridge_' + name + '(')
    body = source[begin:source.index('\n}', begin)]
    assert 'note_local_command(' in body and expectation in body, name
    assert body.index('note_local_command(') < body.index(expectation), name
assert 'state_hold_active() ? now + STATE_REFRESH_DELAY_US : 0' in source
TEST = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
typedef enum {CONTROL_TAPO,CONTROL_OVERHEAD,CONTROL_FAN,CONTROL_ALEXA,CONTROL_COUNT} control_id_t;
static bool s_connected=true;static int64_t now;
static int64_t esp_timer_get_time(void){return now;}
static void ESP_LOGI(const char *tag,const char *format,...){(void)tag;(void)format;}
static const char *TAG="t";
%s
#define MS 1000
static bool held(control_id_t c,bool on,int level){return state_update_is_held(c,"t",on,level);}
int main(void){
 (void)TAG;
 /* Nothing touched: state is applied. */
 assert(!held(CONTROL_TAPO,true,40) && !state_hold_active());
 /* Slider to 80 %%: the old 40 %% is ignored for as long as Home Assistant keeps reporting it... */
 note_local_command(CONTROL_TAPO);expect_state(CONTROL_TAPO,1,80);
 assert(s_state_refresh_due_us==now+1200*MS && state_hold_active());
 now+=150*MS;assert(held(CONTROL_TAPO,true,40));
 now+=1100*MS;assert(held(CONTROL_TAPO,true,40));   /* the reply to the first refresh */
 now+=2000*MS;assert(held(CONTROL_TAPO,true,40));
 assert(!held(CONTROL_OVERHEAD,false,0));            /* other controls are unaffected */
 /* ...and the confirming state ends the hold (78 %% is 80 %% after 0-255 rounding). */
 assert(!held(CONTROL_TAPO,true,78));
 assert(!held(CONTROL_TAPO,true,40) && !state_hold_active()); /* later outside changes apply at once */
 /* Even a matching message is ignored in the first 900 ms: it may predate the command. */
 note_local_command(CONTROL_TAPO);expect_state(CONTROL_TAPO,1,80);
 now+=500*MS;assert(held(CONTROL_TAPO,true,80));now+=500*MS;assert(!held(CONTROL_TAPO,true,80));
 /* A command that never takes effect: the truth is shown after six seconds. */
 note_local_command(CONTROL_FAN);expect_state(CONTROL_FAN,1,-1);
 now+=5900*MS;assert(held(CONTROL_FAN,false,-1));now+=200*MS;assert(!held(CONTROL_FAN,false,-1));
 /* Off: the reported brightness does not matter. */
 note_local_command(CONTROL_OVERHEAD);expect_state(CONTROL_OVERHEAD,0,0);
 now+=1000*MS;assert(held(CONTROL_OVERHEAD,true,60) && !held(CONTROL_OVERHEAD,false,60));
 /* Play: "paused" is ignored until the speaker reports playing; volume is not compared. */
 note_local_command(CONTROL_ALEXA);expect_state(CONTROL_ALEXA,1,-1);
 now+=3000*MS;assert(held(CONTROL_ALEXA,false,38) && !held(CONTROL_ALEXA,true,38));
 /* Volume: play state is not compared. */
 note_local_command(CONTROL_ALEXA);expect_state(CONTROL_ALEXA,-1,50);
 now+=1000*MS;assert(held(CONTROL_ALEXA,true,38) && !held(CONTROL_ALEXA,false,51));
 /* Nothing to compare (colour, next track): the short fixed hold only. */
 note_local_command(CONTROL_TAPO);
 now+=800*MS;assert(held(CONTROL_TAPO,true,40));now+=200*MS;assert(!held(CONTROL_TAPO,true,40));
 /* Offline: no hold, so state after reconnecting is never ignored. */
 s_connected=false;note_local_command(CONTROL_FAN);expect_state(CONTROL_FAN,1,-1);assert(!held(CONTROL_FAN,false,-1));
 return 0;
}
'''
with tempfile.TemporaryDirectory() as directory:
    d = Path(directory)
    (d / 'test.c').write_text(TEST % block)
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', str(d / 'test.c'), '-o', str(d / 'test')], check=True)
    subprocess.run([str(d / 'test')], check=True)
print('Optimistic hold: stale state ignored until confirmed, timeout, per-field matching and offline checks passed')
