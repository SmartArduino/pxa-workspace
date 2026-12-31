#ifndef PXA_ESP_CARD_APPS_H
#define PXA_ESP_CARD_APPS_H
#include "pxa_esp_package_store.h"
#include "pxa_esp_installations.h"

/* Host-only snapshot of a signed program on one mount. May be kept across
 * the local confirmation dialog. The commit rechecks every field. */
typedef struct {
    uint64_t epoch;
    char source[PXA_ESP_PACKAGE_ROOT_BYTES];
    char app[65], name[PXA_ESP_PACKAGE_NAME_BYTES];
    uint8_t publisher[32], digest[32];
    uint64_t sequence;
    /* Only a first binding of a program without private state can be silent. */
    bool preload;
} pxa_esp_card_candidate_t;

void pxa_esp_card_apps_start(void);
void pxa_esp_card_apps_mounted(uint64_t epoch);
void pxa_esp_card_apps_unmounted(uint64_t epoch);
pxa_status_t pxa_esp_card_inspect(pxa_esp_card_candidate_t *);
pxa_status_t pxa_esp_card_publish(const pxa_esp_card_candidate_t *,bool approved,bool *record_failure);
pxa_status_t pxa_esp_card_home(uint64_t,const uint8_t publisher[32],const char *app,pxa_posix_app_home_t *);
pxa_status_t pxa_esp_card_code_path(const pxa_posix_app_home_t *,unsigned slot,char *,size_t);
pxa_status_t pxa_esp_card_create_code_slot(const pxa_posix_app_home_t *,unsigned slot);
pxa_status_t pxa_esp_card_approve(const pxa_esp_card_candidate_t *,bool consent,pxa_posix_app_home_t *);
pxa_status_t pxa_esp_card_commit(const pxa_posix_app_home_t *,uint64_t expected);
pxa_status_t pxa_esp_card_catalog_attach(uint64_t);
/* True if an App was installed on two volumes; follow with a recheck. */
bool pxa_esp_card_catalog_detach(uint64_t);
void pxa_esp_card_catalog_recheck(void);
#endif
