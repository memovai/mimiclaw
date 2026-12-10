#include "experiment_probe.h"
#include "tools/tool_registry.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_console.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "mbedtls/sha256.h"
static int mode;
static int coverage;
int coverage_mode(void) { return coverage; }
int dr_mode(void) { return mode; }
void dr_set_mode(int m) { mode=m; tool_registry_rebuild_json(); }
bool dr_tool_allowed(const char *n) {
 if (!mode) return true;
 if (!strcmp(n,"read_file") || !strcmp(n,"write_file") || !strcmp(n,"edit_file") || !strcmp(n,"list_dir")) return true;
 return mode>=3 && (!strncmp(n,"csv_",4) || !strcmp(n,"grep") || !strcmp(n,"grep_count") || !strcmp(n,"wc"));
}
static volatile bool active;
static int depth;
static TaskHandle_t sampler;
static char item[64];
static int64_t t0;
static size_t i0,p0,si,sp,bi,bp,stack0;
static unsigned samples;
static portMUX_TYPE sample_mux=portMUX_INITIALIZER_UNLOCKED;
static unsigned generation;
static void *reservation;
static esp_err_t monitor_status;
static const uint32_t IC=MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT, PC=MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT;
static void sample(bool force) {
 portENTER_CRITICAL(&sample_mux);
 if(!active && !force){portEXIT_CRITICAL(&sample_mux);return;}
 unsigned gen=generation;
 portEXIT_CRITICAL(&sample_mux);
 size_t i=heap_caps_get_free_size(IC),p=heap_caps_get_free_size(PC);
 size_t ib=heap_caps_get_largest_free_block(IC),pb=heap_caps_get_largest_free_block(PC);
 portENTER_CRITICAL(&sample_mux);
 if(gen!=generation){portEXIT_CRITICAL(&sample_mux);return;}
 if(i<si)si=i;
 if(p<sp)sp=p;
 if(ib<bi)bi=ib;
 if(pb<bp)bp=pb;
 samples++;
 portEXIT_CRITICAL(&sample_mux);
}
static void sample_task(void *x) { (void)x; for(;;) { if(active) sample(false); vTaskDelay(pdMS_TO_TICKS(10)); } }
void resource_begin(const char *name) {
 if(depth++) return;
 if(!sampler)xTaskCreate(sample_task,"res_sample",3072,NULL,1,&sampler);
 snprintf(item,sizeof(item),"%s",name);i0=heap_caps_get_free_size(IC);p0=heap_caps_get_free_size(PC);
 portENTER_CRITICAL(&sample_mux);
 generation++;si=sp=bi=bp=SIZE_MAX;samples=0;
 portEXIT_CRITICAL(&sample_mux);
 stack0=uxTaskGetStackHighWaterMark(NULL);
 monitor_status=heap_caps_monitor_local_minimum_free_size_start();t0=esp_timer_get_time();sample(true);active=true;
}
void resource_mark(const char *phase) {
 if(!active)return;
 printf("RESOURCE_PHASE {\"item\":\"%s\",\"phase\":\"%s\",\"us\":%lld,\"internal_free\":%u,\"psram_free\":%u}\n",item,phase,esp_timer_get_time()-t0,(unsigned)heap_caps_get_free_size(IC),(unsigned)heap_caps_get_free_size(PC));
}
void resource_end(int status) {
 if(--depth)return;
 active=false;sample(true);
 portENTER_CRITICAL(&sample_mux);
 generation++;
 size_t end_si=si,end_sp=sp,end_bi=bi,end_bp=bp;unsigned end_samples=samples;
 portEXIT_CRITICAL(&sample_mux);
 size_t il=heap_caps_get_minimum_free_size(IC),pl=heap_caps_get_minimum_free_size(PC);
 if(monitor_status==ESP_OK)heap_caps_monitor_local_minimum_free_size_stop();
 printf("RESOURCE {\"item\":\"%s\",\"status\":%d,\"elapsed_us\":%lld,\"scope_monitor_status\":%d,\"internal_before\":%u,\"psram_before\":%u,\"internal_after\":%u,\"psram_after\":%u,\"internal_region_low\":%u,\"psram_region_low\":%u,\"internal_sample_min\":%u,\"psram_sample_min\":%u,\"internal_block_sample_min\":%u,\"psram_block_sample_min\":%u,\"samples\":%u,\"sample_period_ms\":10,\"stack_boot_highwater_before\":%u,\"stack_boot_highwater_after\":%u}\n",item,status,esp_timer_get_time()-t0,monitor_status,(unsigned)i0,(unsigned)p0,(unsigned)heap_caps_get_free_size(IC),(unsigned)heap_caps_get_free_size(PC),(unsigned)il,(unsigned)pl,(unsigned)end_si,(unsigned)end_sp,(unsigned)end_bi,(unsigned)end_bp,end_samples,(unsigned)stack0,(unsigned)uxTaskGetStackHighWaterMark(NULL));
}
static int mode_cmd(int argc,char **argv) { if(argc>1){int m=atoi(argv[1]);if(m<0||m>4)return 1;dr_set_mode(m);}printf("DR_MODE %d cap=8192\n",mode);return 0; }
static int coverage_cmd(int argc,char **argv) { if(argc>1){int m=atoi(argv[1]);if(m<0||m>1)return 1;coverage=m;}printf("COVERAGE_MODE %d\n",coverage);return 0; }
static int gen_cmd(int argc,char **argv) {
 if(argc!=4)return 1;
 int rows=atoi(argv[1]),groups=atoi(argv[2]),pad=atoi(argv[3]);
 if(rows<1||rows>150000||groups<1||groups>rows||pad<0||pad>128)return 1;
 FILE*f=fopen("/spiffs/resource.csv","w");if(!f)return 1;
 fprintf(f,"group,value,padding\n");char padding[129];memset(padding,'x',pad);padding[pad]=0;
 for(int i=0;i<rows;i++)fprintf(f,"g%06d,%d,%s\n",i%groups,(i*17)%100003,padding);
 long bytes=ftell(f);fclose(f);printf("GEN_OK rows=%d groups=%d bytes=%ld\n",rows,groups,bytes);return 0;
}
static int reserve_cmd(int argc,char **argv) {
 if(argc!=2)return 1;
 size_t bytes=strtoul(argv[1],NULL,10);
 if(bytes>7600000)return 1;
 if(reservation){heap_caps_free(reservation);reservation=NULL;}
 if(bytes)reservation=heap_caps_malloc(bytes,MALLOC_CAP_SPIRAM);
 printf("RESERVE bytes=%u success=%d free=%u\n",(unsigned)bytes,bytes==0||reservation!=NULL,(unsigned)heap_caps_get_free_size(PC));return 0;
}
static int sha_cmd(int argc,char **argv) {
 if(argc!=2 || strncmp(argv[1],"/spiffs/",8))return 1;
 FILE*f=fopen(argv[1],"rb");if(!f){printf("SHA_ERR missing\n");return 1;}
 mbedtls_sha256_context ctx;mbedtls_sha256_init(&ctx);mbedtls_sha256_starts(&ctx,0);
 unsigned char block[1024],digest[32];size_t n,total=0;
 while((n=fread(block,1,sizeof(block),f))>0){mbedtls_sha256_update(&ctx,block,n);total+=n;}
 fclose(f);mbedtls_sha256_finish(&ctx,digest);mbedtls_sha256_free(&ctx);
 printf("SHA256 bytes=%u digest=",(unsigned)total);for(int i=0;i<32;i++)printf("%02x",digest[i]);printf("\n");return 0;
}
static int schema_cmd(int argc,char **argv) {
 (void)argc;(void)argv;printf("SCHEMA_BEGIN\n%s\nSCHEMA_END\n",tool_registry_get_tools_json());return 0;
}
void experiment_register_cli(void) {
 esp_console_cmd_t c={.command="file_sha256",.help="hash file bytes",.func=sha_cmd};esp_console_cmd_register(&c);
 c=(esp_console_cmd_t){.command="dr_schema",.help="actual tool schemas",.func=schema_cmd};esp_console_cmd_register(&c);
 c=(esp_console_cmd_t){.command="resource_reserve",.help="hold external PSRAM bytes",.func=reserve_cmd};esp_console_cmd_register(&c);
 c=(esp_console_cmd_t){.command="dr_mode",.help="experiment data arm 0..4",.func=mode_cmd};esp_console_cmd_register(&c);
 c=(esp_console_cmd_t){.command="coverage_mode",.help="coverage marker 0|1",.func=coverage_cmd};esp_console_cmd_register(&c);
 c=(esp_console_cmd_t){.command="resource_gen",.help="resource_gen rows groups pad",.func=gen_cmd};esp_console_cmd_register(&c);
}
