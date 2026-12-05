#!/usr/bin/env python3
"""Exercise the real display policy without Wi-Fi, hardware or wall-clock time."""
import os
from pathlib import Path
import subprocess
import tempfile
ROOT = Path(__file__).resolve().parents[1]
TEST = r'''
#include <assert.h>
#include <math.h>
#include "display_policy.h"
int main(void) {
 panel_settings_t cfg={.sleep_enabled=1,.presence_enabled=1,.sleep_delay_seconds=60,
   .touch_wake_minutes=2,.backlight_percent=70,.brightness_min=10,.brightness_max=80,
   .auto_brightness=1,.ambient_light_enabled=1};
 display_policy_t s={.brightness=70};
 assert(display_policy_step(&s,&cfg,1000000,true,false,false,0,false,-1)==100);
 assert(display_policy_step(&s,&cfg,60999999,true,false,false,0,false,-1)==100);
 assert(display_policy_step(&s,&cfg,61000000,true,false,false,0,false,-1)==0);
 assert(s.asleep);
 display_policy_touch(&s,&cfg,62000000);
 assert(display_policy_step(&s,&cfg,181999999,true,false,false,0,false,-1)==100);
 assert(display_policy_step(&s,&cfg,182000000,true,false,false,0,false,-1)==0);
 // Occupancy and radar failure both restore the display; no MQTT involved.
 assert(display_policy_step(&s,&cfg,183000000,true,true,false,0,false,-1)==100);
 assert(display_policy_step(&s,&cfg,184000000,false,false,false,0,false,-1)==100);
 assert(display_policy_step(&s,&cfg,185000000,true,false,false,0,false,-1)==100);
 cfg.sleep_enabled=0;
 for(int i=0;i<100;i++) display_policy_step(&s,&cfg,200000000,false,false,true,0,true,-1);
 assert(s.brightness==10);
 for(int i=0;i<100;i++) display_policy_step(&s,&cfg,200000000,false,false,true,1000,true,-1);
 assert(s.brightness==80);
 for(int i=0;i<100;i++) display_policy_step(&s,&cfg,200000000,false,false,false,0,true,-1);
 assert(s.brightness==70); // failure fallback
 display_policy_step(&s,&cfg,200000000,false,false,true,NAN,true,-1);assert(!s.have_lux);
 cfg.auto_brightness=0;cfg.backlight_percent=30;
 for(int i=0;i<100;i++) display_policy_step(&s,&cfg,200000000,false,false,true,1000,true,-1);
 assert(s.brightness==30);
 cfg.backlight_percent=0;display_policy_touch(&s,&cfg,300000000);
 assert(display_policy_step(&s,&cfg,300000000,false,false,false,0,false,-1)==100);

 /* Touch-only hours window: inside, crossing midnight, all day, clock unknown. */
 panel_settings_t q={.quiet_hours_enabled=1,.quiet_start_minute=22*60,.quiet_end_minute=7*60,.quiet_idle_seconds=30,
   .sleep_enabled=1,.presence_enabled=1,.sleep_delay_seconds=60,.touch_wake_minutes=2,.backlight_percent=70};
 assert(display_policy_in_quiet_hours(&q,22*60) && display_policy_in_quiet_hours(&q,23*60+59));
 assert(display_policy_in_quiet_hours(&q,0) && display_policy_in_quiet_hours(&q,7*60-1));
 assert(!display_policy_in_quiet_hours(&q,7*60) && !display_policy_in_quiet_hours(&q,12*60) && !display_policy_in_quiet_hours(&q,22*60-1));
 assert(!display_policy_in_quiet_hours(&q,-1));
 q.quiet_start_minute=9*60;q.quiet_end_minute=17*60;
 assert(display_policy_in_quiet_hours(&q,9*60) && !display_policy_in_quiet_hours(&q,17*60) && !display_policy_in_quiet_hours(&q,8*60));
 q.quiet_end_minute=q.quiet_start_minute;assert(display_policy_in_quiet_hours(&q,3) && display_policy_in_quiet_hours(&q,1439));
 q.quiet_hours_enabled=0;assert(!display_policy_in_quiet_hours(&q,3));
 q.quiet_hours_enabled=1;q.quiet_start_minute=22*60;q.quiet_end_minute=7*60;

 /* Inside the window: off after 30 s without a touch, even while occupied. */
 const int night=23*60, day=12*60;
 display_policy_t n={.brightness=70};
 assert(display_policy_step(&n,&q,10000000,true,true,false,0,false,night)==100); /* start-up counts as a touch */
 assert(display_policy_step(&n,&q,39999999,true,true,false,0,false,night)==100);
 assert(display_policy_step(&n,&q,40000000,true,true,false,0,false,night)==0 && n.asleep);
 /* Presence (or a lost radar) does not wake it; only a touch does. */
 assert(display_policy_step(&n,&q,50000000,true,true,false,0,false,night)==0);
 assert(display_policy_step(&n,&q,51000000,false,false,false,0,false,night)==0);
 display_policy_touch(&n,&q,60000000);
 assert(display_policy_step(&n,&q,60000000,true,false,false,0,false,night)==100);
 assert(display_policy_step(&n,&q,89999999,true,false,false,0,false,night)==100);
 assert(display_policy_step(&n,&q,90000000,true,false,false,0,false,night)==0);
 /* Ongoing touches keep it on. */
 display_policy_touch(&n,&q,100000000);display_policy_touch(&n,&q,125000000);
 assert(display_policy_step(&n,&q,150000000,true,false,false,0,false,night)==100);
 /* Outside the window the normal rules apply: occupied wakes it again. */
 assert(display_policy_step(&n,&q,200000000,true,true,false,0,false,night)==0);
 assert(display_policy_step(&n,&q,200250000,true,true,false,0,false,day)==100);
 /* Clock not set: never treated as touch-only hours. */
 display_policy_t u={.brightness=70};
 assert(display_policy_step(&u,&q,10000000,false,false,false,0,false,-1)==100);
 assert(display_policy_step(&u,&q,900000000,false,false,false,0,false,-1)==100);
 /* PWM: asleep is 0, a touch ramps back up from where it was. */
 display_policy_t w={.brightness=70};
 assert(display_policy_step(&w,&q,1000000,false,false,false,0,true,night)==70);
 assert(display_policy_step(&w,&q,40000000,false,false,false,0,true,night)==0);
 display_policy_touch(&w,&q,41000000);assert(display_policy_step(&w,&q,41000000,false,false,false,0,true,night)==70);
 return 0;
}
'''
with tempfile.TemporaryDirectory() as directory:
    tmp=Path(directory)
    (tmp/'esp_err.h').write_text('typedef int esp_err_t;\n')
    (tmp/'test.c').write_text(TEST)
    subprocess.run([os.environ.get('CC','cc'),'-std=c11','-Wall','-Wextra','-Werror','-I'+str(tmp),'-I'+str(ROOT/'main'),str(tmp/'test.c'),str(ROOT/'main/display_policy.c'),'-lm','-o',str(tmp/'test')],check=True)
    subprocess.run([str(tmp/'test')],check=True)
print('Display sleep, touch leases, touch-only hours, sensor failure, PWM limits and brightness fallback passed')
