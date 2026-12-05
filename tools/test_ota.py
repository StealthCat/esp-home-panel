#!/usr/bin/env python3
"""Host fault-injection tests for production OTA, boot checks and web authorization."""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
STUBS = r'''
#pragma once
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_LOGE(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
#define ESP_ERROR_CHECK(x) assert((x)==0)
static const char *esp_err_to_name(int n){(void)n;return "error";}
#define strlcpy test_strlcpy
static size_t strlcpy(char *d,const char *s,size_t n){size_t l=strlen(s);if(n){size_t k=l<n-1?l:n-1;memcpy(d,s,k);d[k]=0;}return l;}
typedef void *httpd_handle_t;
typedef struct {size_t content_len;const unsigned char *body;size_t position;void *handle;const char *auth,*token,*type;} httpd_req_t;
typedef struct {const char *uri;int method;esp_err_t (*handler)(httpd_req_t*);} httpd_uri_t;
#define HTTP_GET 0
#define HTTP_POST 1
#define HTTPD_SOCK_ERR_TIMEOUT -2
static int status,closed,reboots,registered;
static char response[1024];
static int read_chunk,read_failure,read_calls;
static int httpd_resp_set_status(httpd_req_t *r,const char *s){(void)r;status=atoi(s);return 0;}
static int httpd_resp_set_hdr(httpd_req_t *r,const char *a,const char *b){(void)r;(void)a;(void)b;return 0;}
static int httpd_resp_set_type(httpd_req_t *r,const char *s){(void)r;(void)s;return 0;}
static int httpd_resp_sendstr(httpd_req_t *r,const char *s){(void)r;strlcpy(response,s,sizeof(response));return 0;}
static int httpd_resp_send(httpd_req_t *r,const char *s,size_t n){(void)r;(void)s;(void)n;return 0;}
static int httpd_req_to_sockfd(httpd_req_t *r){(void)r;return 1;}
static int httpd_sess_trigger_close(void *h,int s){(void)h;(void)s;closed++;return 0;}
static int httpd_register_uri_handler(void *h,const httpd_uri_t *u){(void)h;(void)u;registered++;return 0;}
static int httpd_req_get_hdr_value_str(httpd_req_t *r,const char *key,char *dst,size_t n){
 const char *s=!strcmp(key,"Authorization")?r->auth:!strcmp(key,"X-OTA-Token")?r->token:r->type;
 if(!s||strlen(s)>=n)return -1;
 strlcpy(dst,s,n);return 0;
}
static int httpd_req_recv(httpd_req_t *r,char *dst,size_t wanted){
 read_calls++;if(read_failure && read_calls>2)return read_failure;
 size_t n=wanted;if(read_chunk>0 && n>(size_t)read_chunk)n=read_chunk;
 memcpy(dst,r->body+r->position,n);r->position+=n;return n;
}
static void esp_fill_random(void *d,size_t n){memset(d,0x5a,n);}
static int mbedtls_base64_encode(unsigned char *dst,size_t cap,size_t *olen,const unsigned char *src,size_t n){
 const char *a="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";size_t j=0;
 if(cap<4*((n+2)/3))return -1;
 for(size_t i=0;i<n;i+=3){unsigned v=(unsigned)src[i]<<16;if(i+1<n)v|=(unsigned)src[i+1]<<8;if(i+2<n)v|=src[i+2];dst[j++]=a[v>>18];dst[j++]=a[(v>>12)&63];dst[j++]=i+1<n?a[(v>>6)&63]:'=';dst[j++]=i+2<n?a[v&63]:'=';}*olen=j;return 0;
}
typedef struct {unsigned address,size;char label[16];} esp_partition_t;
typedef int esp_ota_img_states_t;
#define ESP_OTA_IMG_PENDING_VERIFY 1
#define ESP_OTA_IMG_VALID 2
#define ESP_IMAGE_HEADER_MAGIC 0xe9
#define ESP_APP_DESC_MAGIC_WORD 0xabcd5432
#define ESP_CHIP_ID_ESP32S3 9
typedef struct {uint8_t magic,segment_count;uint16_t chip_id;uint8_t pad[20];} esp_image_header_t;
typedef struct {uint32_t load_addr,data_len;} esp_image_segment_header_t;
typedef struct {uint32_t magic_word;char version[32],project_name[32];uint8_t app_elf_sha256[32];} esp_app_desc_t;
typedef int esp_ota_handle_t;
static esp_partition_t running={0x20000,0x700000,"ota_0"},target={0x720000,0x700000,"ota_1"};
static esp_app_desc_t current={.magic_word=ESP_APP_DESC_MAGIC_WORD,.version="test",.project_name="esp_home_panel_7c"};
static int ota_state=ESP_OTA_IMG_VALID,begin_count,write_count,abort_count,end_count,boot_count,confirm_count;
static int fail_begin,fail_write,fail_end,fail_boot,fail_confirm;
static size_t written;
static const esp_app_desc_t *esp_app_get_description(void){return &current;}
static void esp_app_get_elf_sha256(char *s,size_t n){strlcpy(s,"1234",n);}
static const esp_partition_t *esp_ota_get_running_partition(void){return &running;}
static const esp_partition_t *esp_ota_get_next_update_partition(void *p){(void)p;return &target;}
static int esp_ota_get_state_partition(const esp_partition_t *p,int *s){(void)p;*s=ota_state;return 0;}
static int esp_ota_begin(const esp_partition_t *p,size_t n,int *h){assert(p==&target);assert(n<=p->size);begin_count++;*h=1;return fail_begin;}
static int esp_ota_write(int h,const void *data,size_t n){(void)data;assert(h==1);write_count++;written+=n;return fail_write;}
static int esp_ota_abort(int h){assert(h==1);abort_count++;return 0;}
static int esp_ota_end(int h){assert(h==1);end_count++;return fail_end;}
static int esp_ota_set_boot_partition(const esp_partition_t *p){assert(p==&target);boot_count++;return fail_boot;}
static int esp_ota_mark_app_valid_cancel_rollback(void){confirm_count++;if(!fail_confirm)ota_state=ESP_OTA_IMG_VALID;return fail_confirm;}
static void esp_restart(void){reboots++;}
#define pdMS_TO_TICKS(x) (x)
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(x) ((void)(x))
#define portEXIT_CRITICAL(x) ((void)(x))
static void vTaskDelay(int n){(void)n;}
typedef void *esp_timer_handle_t;
typedef struct {void (*callback)(void*);const char *name;} esp_timer_create_args_t;
static int64_t now;static int timer_started,timer_stopped;
static int64_t esp_timer_get_time(void){return now;}
static int esp_timer_create(const esp_timer_create_args_t *a,void **h){assert(a->callback);*h=(void*)1;return 0;}
static int esp_timer_start_once(void *h,int64_t t){(void)h;assert(t==90000000);timer_started++;return 0;}
static int esp_timer_stop(void *h){(void)h;timer_stopped++;return 0;}
static int esp_timer_delete(void *h){(void)h;return 0;}
typedef struct {int dummy;} cJSON;
static cJSON *cJSON_CreateObject(void){return calloc(1,sizeof(cJSON));}
static void cJSON_AddStringToObject(cJSON *j,const char *k,const char *v){(void)j;(void)k;(void)v;}
static void cJSON_AddNumberToObject(cJSON *j,const char *k,double v){(void)j;(void)k;(void)v;}
static void cJSON_AddBoolToObject(cJSON *j,const char *k,bool v){(void)j;(void)k;(void)v;}
static char *cJSON_PrintUnformatted(cJSON *j){(void)j;char *b=malloc(3);memcpy(b,"{}",3);return b;}
static void cJSON_Delete(cJSON *j){free(j);}
'''
HARNESS = r'''
#include "settings.h"
static panel_settings_t settings;
const panel_settings_t *settings_get(void){return &settings;}
#include "web_security.c"
#include "version_compare.h"
#include "auto_update.h"

#include "ota_update.c"
const unsigned char firmware_html_start[] asm("_binary_firmware_html_start")="page";
const unsigned char firmware_html_end[] asm("_binary_firmware_html_end")="";
static unsigned char image[9000];
/* Drive the production pull updater with a fragmented HTTP response. */
typedef struct {const char *url,*cert_pem; size_t cert_len; void *crt_bundle_attach; int timeout_ms; bool disable_auto_redirect; int buffer_size,buffer_size_tx; const char *user_agent;} esp_http_client_config_t;
#define ESP_ERR_INVALID_CRC 0x109
typedef httpd_req_t *esp_http_client_handle_t;
static int http_status=200;
static int64_t http_length=sizeof(image);
static bool invalid_build;
#define esp_crt_bundle_attach NULL
#define ESP_ERR_NO_MEM -2
#define ESP_LOGW(...) ((void)0)
#define pdPASS 1
#define xTaskCreate(...) pdPASS
static int64_t esp_http_client_fetch_headers(esp_http_client_handle_t c){return http_length;}
static int esp_http_client_get_status_code(esp_http_client_handle_t c){return http_status;}
static int esp_http_client_read(esp_http_client_handle_t c,char *buf,int n){return httpd_req_recv(c,buf,n);}
static esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *c){return NULL;}
static int esp_http_client_open(esp_http_client_handle_t c,int n){return ESP_OK;}
static void esp_http_client_cleanup(esp_http_client_handle_t c){}
static const esp_partition_t *esp_ota_get_last_invalid_partition(void){return invalid_build ? &target : NULL;}
static int esp_ota_get_partition_description(const esp_partition_t *p,esp_app_desc_t *desc){*desc=current;return ESP_OK;}
bool network_is_connected(void){return true;}
typedef int nvs_handle_t;
#define NVS_READONLY 0
#define NVS_READWRITE 1
static char stored_url[UPDATE_URL_CAP],stored_repo[RELEASE_REPO_CAP];
static int stored_mode=-1; /* -1: key absent, as on panels saved before modes */
static int nvs_open(const char *ns,int mode,nvs_handle_t *h){assert(!strcmp(ns,"panelcfg"));*h=1;return ESP_OK;}
static int nvs_get_str(nvs_handle_t h,const char *key,char *s,size_t *n){
 const char *v=!strcmp(key,"ota_url")?stored_url:!strcmp(key,"ota_repo")?stored_repo:NULL;assert(v);
 if(!v[0])return 0x1102;strlcpy(s,v,*n);return ESP_OK;}
static int nvs_set_str(nvs_handle_t h,const char *key,const char *s){
 char *v=!strcmp(key,"ota_url")?stored_url:!strcmp(key,"ota_repo")?stored_repo:NULL;assert(v);
 strlcpy(v,s,UPDATE_URL_CAP);return ESP_OK;}
static int nvs_get_u8(nvs_handle_t h,const char *key,uint8_t *v){assert(!strcmp(key,"ota_mode"));if(stored_mode<0)return 0x1102;*v=(uint8_t)stored_mode;return ESP_OK;}
static int nvs_set_u8(nvs_handle_t h,const char *key,uint8_t v){assert(!strcmp(key,"ota_mode"));stored_mode=v;return ESP_OK;}
static int nvs_commit(nvs_handle_t h){return ESP_OK;}
static void nvs_close(nvs_handle_t h){}
#define ESP_ERR_NVS_NOT_FOUND 201
#define ESP_ERR_INVALID_SIZE 202
static unsigned char ca_blob[4098];
static size_t ca_size;
static int nvs_get_blob(nvs_handle_t h,const char *k,void *p,size_t *n){
 if(!ca_size)return ESP_ERR_NVS_NOT_FOUND;
 if(p){assert(*n>=ca_size);memcpy(p,ca_blob,ca_size);}*n=ca_size;return ESP_OK;
}
static int nvs_set_blob(nvs_handle_t h,const char *k,const void *p,size_t n){
 assert(n<=sizeof(ca_blob));memcpy(ca_blob,p,n);ca_size=n;return ESP_OK;
}
static int nvs_erase_key(nvs_handle_t h,const char *k){ca_size=0;return ESP_OK;}
/* Release metadata parsing is tested on its own (test_release_info.py). */
bool release_repo_valid(const char *r){return r && strchr(r,'/') && !strchr(r,' ');}
bool release_redirect_allowed(const char *u){return !strncmp(u,"https://",8);}
const char *release_parse_latest(const char *j,size_t n,const char *r,release_info_t *o){(void)j;(void)n;(void)r;(void)o;return "unused";}
static int esp_http_client_set_header(esp_http_client_handle_t c,const char *k,const char *v){(void)c;(void)k;(void)v;return 0;}
static int esp_http_client_set_redirection(esp_http_client_handle_t c){(void)c;return 0;}
static int esp_http_client_get_url(esp_http_client_handle_t c,char *u,int n){(void)c;strlcpy(u,"https://x",n);return 0;}
static int esp_http_client_flush_response(esp_http_client_handle_t c,int *n){(void)c;(void)n;return 0;}
static bool esp_http_client_is_complete_data_received(esp_http_client_handle_t c){(void)c;return true;}
/* A stand-in digest: deterministic and sensitive to every byte. */
typedef struct {unsigned char h[32];size_t n;} mbedtls_sha256_context;
static void mbedtls_sha256_init(mbedtls_sha256_context *c){memset(c,0,sizeof(*c));}
static int mbedtls_sha256_starts(mbedtls_sha256_context *c,int is224){(void)is224;memset(c,0,sizeof(*c));return 0;}
static int mbedtls_sha256_update(mbedtls_sha256_context *c,const unsigned char *d,size_t n){for(size_t i=0;i<n;i++,c->n++)c->h[c->n%32]=(unsigned char)(c->h[c->n%32]*31+d[i]+1);return 0;}
static int mbedtls_sha256_finish(mbedtls_sha256_context *c,unsigned char out[32]){memcpy(out,c->h,32);return 0;}
static void mbedtls_sha256_free(mbedtls_sha256_context *c){(void)c;}
static void digest_of(const unsigned char *d,size_t n,unsigned char out[32]){mbedtls_sha256_context c;mbedtls_sha256_starts(&c,0);mbedtls_sha256_update(&c,d,n);mbedtls_sha256_finish(&c,out);}
typedef struct {int unused;} mbedtls_x509_crt;
static void mbedtls_x509_crt_init(mbedtls_x509_crt *c){}
static int mbedtls_x509_crt_parse(mbedtls_x509_crt *c,const unsigned char *p,size_t n){return strstr((const char*)p,"fixture")?0:-1;}
static int mbedtls_x509_crt_get_ca_istrue(mbedtls_x509_crt *c){return 1;}
static void mbedtls_x509_crt_free(mbedtls_x509_crt *c){}
#define TAG auto_update_tag
#include "auto_update.c"
#undef TAG
static httpd_req_t request;
static void reset(void){
 memset(image,0,sizeof(image));esp_image_header_t h={.magic=ESP_IMAGE_HEADER_MAGIC,.segment_count=4,.chip_id=ESP_CHIP_ID_ESP32S3};
 memcpy(image,&h,sizeof(h));memcpy(image+sizeof(h)+sizeof(esp_image_segment_header_t),&current,sizeof(current));
 request=(httpd_req_t){.content_len=sizeof(image),.body=image,.auth="Basic YWRtaW46cGFzc3dvcmQx",.token=web_security_token(),.type="application/octet-stream"};
 strlcpy(settings.admin_password,"password1",sizeof(settings.admin_password));
 status=200;closed=reboots=read_calls=begin_count=write_count=abort_count=end_count=boot_count=0;
 fail_begin=fail_write=fail_end=fail_boot=read_failure=0;written=0;read_chunk=7;ota_state=ESP_OTA_IMG_VALID;now=0;
 target.address=0x720000;
}
static void candidate(const char *version){
 reset();
 esp_app_desc_t app=current;
 strlcpy(app.version,version,sizeof(app.version));
 memcpy(image+HEADER_BYTES-sizeof(app),&app,sizeof(app));
}
static void test_pull_update(void){
 strlcpy(current.version,"1.9.9",sizeof(current.version));
 auto_update_remote_t info;
#define DL() (info=(auto_update_remote_t){.size=-1},download(&request,&target,&info))
 candidate("1.10.0");assert(DL()==ESP_OK && written==sizeof(image) && reboots==1 && info.state==REMOTE_INSTALLING && !strcmp(info.version,"1.10.0"));
 candidate("1.9.9");assert(DL()==ESP_OK && !begin_count && request.position==HEADER_BYTES && info.state==REMOTE_CURRENT && info.has_image && info.http_status==200 && info.size==(long long)sizeof(image));
 candidate("legacy");assert(DL()!=ESP_OK && !begin_count && info.state==REMOTE_ERROR);
 candidate("1.8.0");assert(DL()==ESP_OK && !begin_count && info.state==REMOTE_OLDER && !strcmp(info.version,"1.8.0"));
 candidate("2.0.0");invalid_build=true;assert(DL()==ESP_OK && !begin_count && info.state==REMOTE_ROLLED_BACK);invalid_build=false;
 candidate("2.0.0");http_status=302;assert(DL()!=ESP_OK && !begin_count && info.state==REMOTE_ERROR && info.http_status==302 && strstr(info.detail,"302"));http_status=200;
 candidate("2.0.0");http_length=target.size+1;assert(DL()!=ESP_OK && !begin_count && info.state==REMOTE_ERROR && strstr(info.detail,"larger"));http_length=sizeof(image);
 candidate("2.0.0");read_chunk=4096;read_failure=-1;assert(DL()!=ESP_OK && abort_count && !boot_count && info.state==REMOTE_ERROR && strstr(info.detail,"2.0.0"));
 candidate("2.0.0");fail_end=-1;assert(DL()!=ESP_OK && !boot_count && info.state==REMOTE_ERROR);
 /* A foreign image is described but never installed. */
 candidate("3.0.0");{esp_app_desc_t other;memcpy(&other,image+HEADER_BYTES-sizeof(other),sizeof(other));strcpy(other.project_name,"someone_else");memcpy(image+HEADER_BYTES-sizeof(other),&other,sizeof(other));}
 assert(DL()!=ESP_OK && !begin_count && info.state==REMOTE_INCOMPATIBLE && !strcmp(info.project,"someone_else") && !strcmp(info.version,"3.0.0"));
 assert(!strcmp(auto_update_remote_state_name(REMOTE_OLDER),"older") && !strcmp(auto_update_remote_state_name(REMOTE_NOT_CHECKED),"not_checked"));
 /* GitHub release install: tag version, size and SHA-256 must all match. */
 {
  release_info_t rel={.version="2.1.0",.size=sizeof(image)};
  strlcpy(rel.asset_url,"https://github.com/o/r/releases/download/v2.1.0/firmware.bin",sizeof(rel.asset_url));
  candidate("2.1.0");digest_of(image,sizeof(image),rel.sha256);request.position=0;
  info=(auto_update_remote_t){.size=-1};
  assert(install_image(&request,&target,&info,sizeof(image),&rel)==ESP_OK && boot_count==1 && reboots==1);
  candidate("2.1.0");rel.sha256[5]^=1;info=(auto_update_remote_t){.size=-1};read_chunk=4096;
  assert(install_image(&request,&target,&info,sizeof(image),&rel)!=ESP_OK && !boot_count && !end_count && abort_count==1);
  assert(info.state==REMOTE_ERROR && strstr(info.detail,"SHA-256"));rel.sha256[5]^=1;
  candidate("2.1.0");info=(auto_update_remote_t){.size=-1};
  assert(install_image(&request,&target,&info,sizeof(image)-1,&rel)!=ESP_OK && !begin_count && strstr(info.detail,"size"));
  candidate("2.2.0");info=(auto_update_remote_t){.size=-1};
  assert(install_image(&request,&target,&info,sizeof(image),&rel)!=ESP_OK && !begin_count && strstr(info.detail,"v2.1.0"));
  candidate("1.0.0");strlcpy(rel.version,"1.0.0",sizeof(rel.version));info=(auto_update_remote_t){.size=-1};
  assert(install_image(&request,&target,&info,sizeof(image),&rel)==ESP_OK && !begin_count && info.state==REMOTE_OLDER);
 }
 /* Update source: legacy URL-only panels, URL, GitHub (default or fork) and off. */
 auto_update_source_t src;
 reset();stored_url[0]=stored_repo[0]=0;stored_mode=-1;
 auto_update_read_source(&src);assert(src.mode==UPDATE_SOURCE_OFF && !strcmp(src.repo,PANEL_RELEASE_REPO_DEFAULT));
 strlcpy(stored_url,"https://legacy.example/fw.bin",sizeof(stored_url));
 auto_update_read_source(&src);assert(src.mode==UPDATE_SOURCE_URL && !strcmp(src.url,stored_url));
 const char *url="https://updates.example/panel.bin";request.body=(const unsigned char*)url;request.content_len=strlen(url);
 assert(auto_update_save(&request)==ESP_OK && !strcmp(stored_url,url) && stored_mode==UPDATE_SOURCE_URL);
 const char *gh="github";reset();request.body=(const unsigned char*)gh;request.content_len=strlen(gh);
 assert(auto_update_save(&request)==ESP_OK && stored_mode==UPDATE_SOURCE_GITHUB && !strcmp(stored_repo,PANEL_RELEASE_REPO_DEFAULT));
 assert(!strcmp(stored_url,url)); /* switching sources keeps the saved URL */
 auto_update_read_source(&src);assert(src.mode==UPDATE_SOURCE_GITHUB && !strcmp(auto_update_source_name(src.mode),"github"));
 const char *fork="github:someone/esp-home-panel";reset();request.body=(const unsigned char*)fork;request.content_len=strlen(fork);
 assert(auto_update_save(&request)==ESP_OK && !strcmp(stored_repo,"someone/esp-home-panel"));
 const char *badrepo="github:not a repo";reset();request.body=(const unsigned char*)badrepo;request.content_len=strlen(badrepo);
 assert(auto_update_save(&request)==ESP_FAIL && status==400 && !strcmp(stored_repo,"someone/esp-home-panel"));
 reset();request.content_len=0;assert(auto_update_save(&request)==ESP_OK && stored_mode==UPDATE_SOURCE_OFF);
 auto_update_read_source(&src);assert(src.mode==UPDATE_SOURCE_OFF && !strcmp(src.url,url) && !strcmp(src.repo,"someone/esp-home-panel"));
 assert(!valid_url("http://updates.example/panel.bin"));
 const char *pem="-----BEGIN CERTIFICATE-----\nfixture\n-----END CERTIFICATE-----\n";
 request.body=(const unsigned char*)pem;request.position=0;request.content_len=strlen(pem);
 assert(auto_update_save_ca(&request)==ESP_OK && auto_update_has_ca());
 char *saved=NULL;size_t size=0;assert(read_ca(&saved,&size)==ESP_OK && size==strlen(pem)+1 && !strcmp(saved,pem));free(saved);
 request.position=0;request.content_len=12;assert(auto_update_save_ca(&request)==ESP_FAIL && auto_update_has_ca());
 request.content_len=0;assert(auto_update_save_ca(&request)==ESP_OK && !auto_update_has_ca());
 /* Leading text (BOM, openssl preamble) is dropped; only the block is stored. */
 const char *noisy="\xef\xbb\xbfsubject=CN = Home CA\nissuer=CN = Home CA\n-----BEGIN CERTIFICATE-----\nfixture\n-----END CERTIFICATE-----\n\n";
 request.body=(const unsigned char*)noisy;request.position=0;request.content_len=strlen(noisy);
 assert(auto_update_save_ca(&request)==ESP_OK);
 assert(read_ca(&saved,&size)==ESP_OK && !strcmp(saved,pem) && size==strlen(pem)+1);free(saved);
 /* A full-size PEM with no trailing newline still fits after normalization. */
 char full[4097];const char *footer="-----END CERTIFICATE-----";
 size_t prefix_len=strlen("-----BEGIN CERTIFICATE-----\nfixture\n");
 memcpy(full,pem,prefix_len);memset(full+prefix_len,'A',4096-prefix_len);
 memcpy(full+4096-strlen(footer),footer,strlen(footer));full[4096]=0;
 request.body=(const unsigned char*)full;request.position=0;request.content_len=4096;
 assert(auto_update_save_ca(&request)==ESP_OK);
 assert(read_ca(&saved,&size)==ESP_OK && size==4098 && saved[4096]=='\n');free(saved);
 /* A chain or bundle is refused with a specific message. */
 char chain[256];snprintf(chain,sizeof(chain),"%s%s",pem,pem);
 request.body=(const unsigned char*)chain;request.position=0;request.content_len=strlen(chain);
 assert(auto_update_save_ca(&request)==ESP_FAIL && status==400 && strstr(response,"chain"));
 const char *none="hello";request.body=(const unsigned char*)none;request.position=0;request.content_len=5;
 assert(auto_update_save_ca(&request)==ESP_FAIL && strstr(response,"No PEM"));
 request.content_len=0;assert(auto_update_save_ca(&request)==ESP_OK && !auto_update_has_ca());
 char hex[65];current.app_elf_sha256[0]=0x12;current.app_elf_sha256[31]=0xfe;
 firmware_build_id(&current,hex);assert(strlen(hex)==64 && !strncmp(hex,"12",2) && !strcmp(hex+62,"fe"));
}
static void upload(void){assert(firmware_upload(&request)==ESP_OK);}
int main(void){
 int order;
 assert(panel_version_compare("1.10.0","1.9.9",&order) && order>0);
 assert(panel_version_compare("1.0.0","1.0.0",&order) && order==0);
 assert(panel_version_compare("1.0.0","2.0.0",&order) && order<0);
 assert(!panel_version_compare("1.0.65536","1.0.0",&order));
 assert(!panel_version_compare("1.00.1","1.0.0",&order));
 assert(!panel_version_compare("1.2.3-rc1","1.0.0",&order));
 web_security_init();assert(strlen(web_security_token())==32);assert(!web_security_check_token("wrong"));
 test_pull_update();
 reset();upload();assert(status==200 && begin_count==1 && end_count==1 && boot_count==1 && reboots==1 && abort_count==0 && written==sizeof(image));
 reset();settings.admin_password[0]=0;assert(web_security_authorize(&request,false));
 reset();request.auth="Basic wrong";upload();assert(status==401 && !begin_count && !read_calls);
 reset();assert(ota_update_acquire());request.auth="Basic wrong";upload();assert(status==401);ota_update_release();
 reset();assert(ota_update_acquire());upload();assert(status==409 && !begin_count);ota_update_release();
 reset();settings.admin_password[0]=0;upload();assert(status==403 && !begin_count);
 reset();request.token="stale";upload();assert(status==403 && !begin_count);
 reset();request.type="multipart/form-data";upload();assert(status==415 && !begin_count);
 reset();request.content_len=target.size+1;upload();assert(status==400 && !begin_count);
 reset();request.content_len=1;upload();assert(status==400 && !begin_count);
 reset();image[0]=0;upload();assert(status==400 && !begin_count);
 reset();esp_image_header_t h;memcpy(&h,image,sizeof(h));h.chip_id=0;memcpy(image,&h,sizeof(h));upload();assert(status==400 && !begin_count);
 reset();image[sizeof(h)+sizeof(esp_image_segment_header_t)]=0;upload();assert(status==400 && !begin_count);
 reset();esp_app_desc_t other=current;strcpy(other.project_name,"wrong_project");memcpy(image+sizeof(h)+sizeof(esp_image_segment_header_t),&other,sizeof(other));upload();assert(status==400 && !begin_count);
 reset();target.address=running.address;upload();assert(status==409 && !begin_count);
 reset();ota_state=ESP_OTA_IMG_PENDING_VERIFY;upload();assert(status==409 && !begin_count);
 reset();fail_begin=-1;upload();assert(status==500 && !abort_count && !boot_count);
 reset();fail_write=-1;upload();assert(status==500 && abort_count==1 && !end_count && !boot_count);
 reset();fail_end=-1;upload();assert(status==400 && !abort_count && !boot_count);
 reset();fail_boot=-1;upload();assert(status==500 && !reboots && !abort_count);
 reset();read_chunk=4096;read_failure=-1;upload();assert(status==400 && abort_count==1 && !boot_count);
 reset();read_failure=HTTPD_SOCK_ERR_TIMEOUT;upload();assert(status==400 && !begin_count && read_calls==5);
 reset();read_chunk=4096;read_failure=HTTPD_SOCK_ERR_TIMEOUT;upload();assert(status==400 && abort_count==1 && !boot_count);
 reset();assert(ota_update_register(NULL)==0 && registered==6);
 assert(!ota_update_boot_pending());
 ota_state=ESP_OTA_IMG_PENDING_VERIFY;ota_update_boot_begin();assert(timer_started==1 && ota_update_boot_pending());
 now=29000000;ota_update_boot_poll(true);assert(confirm_count==0);
 now=31000000;ota_update_boot_poll(false);assert(confirm_count==0);
 fail_confirm=-1;ota_update_boot_poll(true);assert(s_pending_verify && !timer_stopped);
 fail_confirm=0;ota_update_boot_poll(true);assert(!s_pending_verify && timer_stopped==1 && ota_state==ESP_OTA_IMG_VALID);
 assert(!ota_update_boot_pending());
 int confirms=confirm_count;ota_update_boot_poll(true);assert(confirm_count==confirms);
 boot_timeout(NULL);assert(reboots==1);
 puts("OTA authentication, CSRF, header/size checks, fragmented reads, failure cleanup, boot selection and rollback checks passed");
}
'''

def main():
    with tempfile.TemporaryDirectory(prefix='panel-ota-') as directory:
        tmp=Path(directory)
        (tmp/'stubs.h').write_text(STUBS)
        for name in ('esp_err.h','esp_http_server.h','esp_random.h','mbedtls/base64.h',
                     'cJSON.h','esp_app_desc.h','esp_app_format.h','esp_log.h','esp_ota_ops.h',
                     'esp_system.h','esp_timer.h','esp_crt_bundle.h','esp_http_client.h','nvs.h','mbedtls/x509_crt.h','mbedtls/sha256.h','freertos/FreeRTOS.h','freertos/task.h'):
            path=tmp/name;path.parent.mkdir(parents=True,exist_ok=True);path.write_text('#include "stubs.h"\n')
        (tmp/'test.c').write_text(HARNESS)
        subprocess.run([os.environ.get('CC','cc'),'-std=gnu11','-Wall','-Wextra',
                        '-Werror=implicit-function-declaration','-Wno-unused-function','-Wno-unused-variable',
                        '-fsanitize=address,undefined','-I',str(tmp),'-I',str(ROOT/'main'),
                        str(tmp/'test.c'),'-o',str(tmp/'test')],check=True)
        subprocess.run([str(tmp/'test')],check=True)

if __name__=='__main__': main()
