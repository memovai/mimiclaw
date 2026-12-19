#include "tools/tool_rgb_led.h"
#include "channels/telegram/telegram_bot.h"
#include "esp_log.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "led_strip.h"
#include "cJSON.h"
#include <stdio.h>
#include <strings.h>
#include <string.h>
#if HOME_FAN && HOME_INPUTS != 2
#error "Enable sensors before the fan"
#endif
static led_strip_handle_t strip;
static SemaphoreHandle_t lock;
static TaskHandle_t notifier;
static int mode=0,fan=0,r=18,g=18,b=18;
static bool dark,moving,light_on,fan_on;
static const struct { const char *name; int r,g,b; } colors[]={
 {"orange",32,9,0},{"oranye",32,9,0},{"jingga",32,9,0},{"merah",32,0,0},
 {"hijau",0,32,0},{"biru",0,0,32},{"kuning",32,25,0},{"ungu",21,0,32},
 {"pink",32,3,10},{"putih",18,18,18},{"cyan",0,22,22},{"tosca",0,25,18}};
static esp_err_t update(bool force){
 bool on=mode==1||(mode==2&&dark);
 fan_on=fan==1||(fan==2&&moving);
 if(HOME_FAN) gpio_set_level(10,fan_on);
 if(!strip)return ESP_ERR_INVALID_STATE;
 if(force||on!=light_on){
  esp_err_t e=led_strip_set_pixel(strip,0,on?r:0,on?g:0,on?b:0);
  if(e!=ESP_OK)return e;
  e=led_strip_refresh(strip);
  if(e!=ESP_OK)return e;
  light_on=on;
 }
 return ESP_OK;
}
static esp_err_t run(const char *s,char *out,size_t n,bool rgb){
 if(!lock||!xSemaphoreTake(lock,pdMS_TO_TICKS(500)))return ESP_ERR_INVALID_STATE;
 bool ok=false;
 if(rgb){
  if(!strcasecmp(s,"mati")||!strcasecmp(s,"off")){mode=0;ok=true;}
  if(!strcasecmp(s,"auto")&&HOME_INPUTS==2){mode=2;ok=true;}
  for(size_t i=0;i<sizeof colors/sizeof colors[0];i++)
   if(!strcasecmp(s,colors[i].name)){
    mode=1;r=colors[i].r;g=colors[i].g;b=colors[i].b;ok=true;break;
   }
 }else{
  if(!strcmp(s,"status"))ok=true;
  if(!strcmp(s,"fan_off")){fan=0;ok=true;}
  if(!strcmp(s,"fan_on")&&HOME_FAN){fan=1;ok=true;}
  if(!strcmp(s,"fan_auto")&&HOME_INPUTS==2){fan=2;ok=true;}
 }
 esp_err_t err=ok?update(rgb):ESP_ERR_INVALID_ARG;
 if(err==ESP_OK)snprintf(out,n,"inputs=%d dark=%d motion_hold=%d RGB_mode=%d RGB_on=%d fan_enabled=%d fan_mode=%d fan_target=%d",
  HOME_INPUTS,dark,moving,mode,light_on,HOME_FAN,fan,fan_on);
 else snprintf(out,n,"Unsupported, disabled or RGB error: %.32s",s);
 xSemaphoreGive(lock);return err;
}
static esp_err_t parse(const char *in,char *out,size_t n,bool rgb){
 cJSON *obj=cJSON_Parse(in?in:"");
 const cJSON *item=cJSON_GetObjectItemCaseSensitive(obj,rgb?"color":"action");
 const char *s=cJSON_IsString(item)?item->valuestring:"";
 esp_err_t e=run(s,out,n,rgb);cJSON_Delete(obj);return e;
}
esp_err_t tool_rgb_set_color_execute(const char *in,char *out,size_t n){return parse(in,out,n,true);}
esp_err_t home_execute(const char *in,char *out,size_t n){return parse(in,out,n,false);}
static void bell(void *arg){
 for(;;){
  ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
  if(telegram_send_message(HOME_OWNER,"Bel MimiHome ditekan.")!=ESP_OK)
   ESP_LOGW("home","Telegram send failed");
 }
}
static void sensors(void *arg){
 int prev=0,stable=0,count=0,dl=0,hold=0,cool=0,warm=1200;
 for(;;){
  int keys=(!gpio_get_level(12))|((!gpio_get_level(13))<<1);
  if(keys!=prev){count=0;prev=keys;}
  if(cool>0)cool--;
  if(count<2&&++count==2){
   int press=keys&~stable;stable=keys;
   if(press&1){
    ESP_LOGI("home","RED");
    if(!cool&&notifier&&strcmp(HOME_OWNER,"0")){xTaskNotifyGive(notifier);cool=200;}
   }
   if(press&2)ESP_LOGI("home","WHITE");
  }
  if(HOME_INPUTS==2){
   if(warm>0)warm--;
   if(!warm&&gpio_get_level(5))hold=1200;
   else if(hold>0)hold--;
   bool d=gpio_get_level(6)==HOME_DARK;
   if(xSemaphoreTake(lock,pdMS_TO_TICKS(20))){
    if(d==dark)dl=0;
    else if(++dl>=60){dark=d;dl=0;}
    moving=hold>0;
    update(false);xSemaphoreGive(lock);
   }
  }
  vTaskDelay(pdMS_TO_TICKS(50));
 }
}
void tool_rgb_led_init(void){
 if(lock)return;
 lock=xSemaphoreCreateMutex();
 if(!lock)return;
 led_strip_config_t cfg={.strip_gpio_num=HOME_RGB,.max_leds=1,.led_model=LED_MODEL_WS2812};
 led_strip_rmt_config_t rm={.clk_src=RMT_CLK_SRC_DEFAULT,.resolution_hz=10000000};
 if(led_strip_new_rmt_device(&cfg,&rm,&strip)!=ESP_OK){
  ESP_LOGE("home","RGB init failed");return;
 }
 if(HOME_FAN){
  gpio_config_t o={.pin_bit_mask=(1ULL<<10)|(1ULL<<11),.mode=GPIO_MODE_OUTPUT};
  ESP_ERROR_CHECK(gpio_config(&o));gpio_set_level(11,0);gpio_set_level(10,0);fan=2;
 }
 if(HOME_INPUTS==2)mode=2;
 update(true);ESP_LOGI("home","RGB GPIO %d",HOME_RGB);
 if(!HOME_INPUTS)return;
 gpio_config_t k={.pin_bit_mask=(1ULL<<12)|(1ULL<<13),.mode=GPIO_MODE_INPUT,.pull_up_en=GPIO_PULLUP_ENABLE};
 ESP_ERROR_CHECK(gpio_config(&k));
 if(HOME_INPUTS==2){
  gpio_config_t i={.pin_bit_mask=(1ULL<<5)|(1ULL<<6),.mode=GPIO_MODE_INPUT,.pull_down_en=GPIO_PULLDOWN_ENABLE};
  ESP_ERROR_CHECK(gpio_config(&i));fan=2;
 }
 if(xTaskCreate(bell,"bell",10240,NULL,3,&notifier)!=pdPASS)ESP_LOGE("home","bell task failed");
 if(xTaskCreate(sensors,"inputs",4096,NULL,3,NULL)!=pdPASS)ESP_LOGE("home","sensor task failed");
}
