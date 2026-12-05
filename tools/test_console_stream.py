#!/usr/bin/env python3
"""Run the production console-stream connection handler over a real socket pair."""
from pathlib import Path
import subprocess
import tempfile
ROOT = Path(__file__).resolve().parents[1]
STUB = r'''
#pragma once
#include <stdint.h>
#include <stddef.h>
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define pdMS_TO_TICKS(ms) (ms)
void vTaskDelay(unsigned ms);
'''
TEST = r'''
#include <assert.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>
#define CONSOLE_STREAM_HOST_TEST
#include "console_stream.c"
static panel_settings_t cfg;
const panel_settings_t *settings_get(void){return &cfg;}
static const char *pending;          /* log text not yet handed to the stream */
static uint64_t first_cursor=99;
size_t log_buffer_follow(uint64_t *cursor,char *out,size_t size){
 if(first_cursor==99)first_cursor=*cursor;
 size_t n=pending?strlen(pending):0;if(n>size)n=size;
 if(n){memcpy(out,pending,n);pending+=n;*cursor+=n;}
 return n;
}
static int peer,delays,waited_ms;
static char seen[4096];static size_t seen_size;
static void drain(void){
 ssize_t n;while((n=recv(peer,seen+seen_size,sizeof(seen)-1-seen_size,MSG_DONTWAIT))>0)seen_size+=n;seen[seen_size]=0;
}
/* The stream idles between polls: add a live line once, then hang up. */
void vTaskDelay(unsigned ms){
 waited_ms+=ms;drain();
 if(ms!=200)return;                   /* the delay before "Access denied" */
 if(++delays==1){pending="I (9) app: live line\n";return;}
 shutdown(peer,SHUT_RDWR);
}
static void run(const char *typed){
 int pair[2];assert(socketpair(AF_UNIX,SOCK_STREAM,0,pair)==0);peer=pair[0];
 seen_size=0;seen[0]=0;delays=0;waited_ms=0;first_cursor=99;
 if(typed)assert(send(peer,typed,strlen(typed),0)==(ssize_t)strlen(typed));
 else shutdown(peer,SHUT_WR);          /* client leaves without answering */
 console_stream_serve(pair[1]);close(pair[1]);drain();close(peer);
}
int main(void){
 /* No administrator password: nothing is ever streamed. */
 pending="secret boot log\n";run("anything\n");
 assert(strstr(seen,"Set an administrator password") && !strstr(seen,"boot log"));
 strcpy(cfg.admin_password,"good-password");
 const char *wrong[]={"bad-password\n","good-passwor\n","good-password1\n","\n",
  "0123456789012345678901234567890123456789012345678901234567890123456789\n",NULL};
 for(int i=0;i<6;i++){
  pending="secret boot log\n";run(wrong[i]);
  assert(strstr(seen,"Password: ") && !strstr(seen,"boot log") && !strstr(seen,"Connected"));
  assert(waited_ms>=2000);            /* guessing is slowed */
 }
 /* Right password (telnet-style CRLF): history from the start, then live output, CRLF line ends. */
 pending="I (1) app: boot\nW (2) c4001: Radar 0x2A: no answer\n";run("good-password\r\nignored typing\n");
 assert(first_cursor==0 && strstr(seen,"Connected (read only)"));
 assert(strstr(seen,"\r\n\r\nI (1) app: boot\r\nW (2) c4001: Radar 0x2A: no answer\r\nI (9) app: live line\r\n"));
 assert(!strstr(seen,"good-password") && delays==2);
 return 0;
}
'''
with tempfile.TemporaryDirectory() as directory:
    d = Path(directory)
    (d / 'stub.h').write_text(STUB)
    for header in ['esp_log.h', 'freertos/FreeRTOS.h', 'freertos/task.h', 'lwip/sockets.h', 'esp_err.h', 'sdkconfig.h']:
        path = d / header
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('#include "stub.h"\n#include <sys/socket.h>\n#include <sys/time.h>\n'
                        if header.startswith('lwip') else '#include "stub.h"\ntypedef int esp_err_t;\n'
                        if header == 'esp_err.h' else '#include "stub.h"\n')
    (d / 'test.c').write_text(TEST)
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-I' + str(d), '-I' + str(ROOT / 'main'),
                    str(d / 'test.c'), '-o', str(d / 'test')], check=True)
    subprocess.run([str(d / 'test')], check=True, timeout=60)
print('Console stream password gate, history, live output, line endings and disconnect checks passed')
