#include "profile_store.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
int main(void){
 profile_store_set_path("/nonexistent/mechanism.tsv");assert(profile_store_init()==ESP_OK);
 assert(profile_set("a.topic_old","rareword older fact")==ESP_OK);
 assert(profile_set("a.topic_new","related second fact")==ESP_OK);
 assert(profile_set("b.other","newest independent fact")==ESP_OK);
 char x[512],y[512],before[1024],after[1024];profile_each(before,sizeof(before));
 for(int mode=0;mode<4;mode++)for(size_t b=32;b<200;b++){
  size_t n=profile_mechanism_render(x,sizeof(x),b,"rareword",mode);
  assert(n<=b && strlen(x)==n && (!n||x[n-1]=='\n'));
  assert(profile_mechanism_render(y,sizeof(y),b,"rareword",mode)==n && !strcmp(x,y));
  if(mode==3)assert((strstr(x,"a.topic_old")!=NULL)==(strstr(x,"a.topic_new")!=NULL));
 }
 profile_mechanism_render(x,sizeof(x),45,"rareword",2);assert(strstr(x,"rareword"));
 profile_mechanism_render(x,sizeof(x),45,"rareword",0);assert(strstr(x,"newest"));
 profile_each(after,sizeof(after));assert(!strcmp(before,after));
 puts("selector bounded, deterministic, whole-group atomic, query sensitive, recent-tail and store unchanged: PASS");
 profile_store_deinit();
}
