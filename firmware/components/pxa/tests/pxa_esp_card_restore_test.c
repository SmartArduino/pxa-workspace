#define _GNU_SOURCE
#include "pxa_test_platform.h"
#include <assert.h>

enum { eSetValueWithOverwrite };
int xTaskNotify(TaskHandle_t,uint32_t,int);
int xTaskNotifyWait(uint32_t,uint32_t,uint32_t *,TickType_t);
#include "../src/package/pxa_esp_card_apps.c"

static unsigned published,notified,progress_count;
static const char *expected[]={"first","broken","third","third","readonly"};
static const unsigned notifications_before[]={0,1,1,1,2};

void test_log(const char *tag,const char *message,...) {(void)tag;(void)message;}
void vTaskDelay(TickType_t ticks) {(void)ticks;}
bool pxa_esp_host_locale_is_chinese(void) {return false;}
pxa_status_t pxa_esp_volumes_retain(uint64_t epoch) {assert(epoch==9);return PXA_STATUS_OK;}
pxa_status_t pxa_esp_volumes_release(uint64_t epoch) {assert(epoch==9);return PXA_STATUS_OK;}
void pxa_host_notify_catalog_changed(void) {++notified;}

pxa_status_t pxa_esp_card_publish(const pxa_esp_card_candidate_t *item,bool consent,bool *record_failure) {
    assert(consent && published<sizeof(expected)/sizeof(expected[0]));
    assert(notified==notifications_before[published]);
    assert(!strcmp(item->name,expected[published]));
    ++published;
    if(published==2)return PXA_STATUS_DENIED;
    if(published==3)return PXA_STATUS_IO_ERROR;
    if(published==5) {*record_failure=true;return PXA_STATUS_IO_ERROR;}
    return PXA_STATUS_OK;
}

void pxa_esp_ui_card_progress_update(pxa_esp_card_progress_t *view,const char *stage,
                                     const char *name,unsigned done,unsigned total) {
    (void)view;
    assert(stage && done==progress_count && total==4);
    assert((name!=NULL)==(done<total));
    ++progress_count;
}

int main(void) {
    card_item_t apps[]={
        {.app={.name="first"},.action=NEEDS_CONSENT},
        {.app={.name="broken"},.action=NEEDS_CONSENT},
        {.app={.name="already approved"},.action=APPROVED},
        {.app={.name="third"},.action=NEEDS_CONSENT},
        {.app={.name="readonly"},.action=NEEDS_CONSENT},
    };
    for(unsigned i=1;i<sizeof(apps)/sizeof(apps[0]);++i)apps[i-1].next=&apps[i];
    card_scan_t scan={.items=apps,.epoch=9};
    apply(&scan,NEEDS_CONSENT,4);
    assert(scan.restored==2 && scan.failed==2 && progress_count==5 && notified==2 && published==5);
    assert(strstr(scan.failures,"broken") && strstr(scan.failures,"readonly"));
    free(scan.failures);
    puts("Card restore: independent results, immediate catalog updates, transient retry and both failure reasons passed");
}
