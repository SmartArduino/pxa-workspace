#ifndef PXA_ESP_INSTALLATIONS_H
#define PXA_ESP_INSTALLATIONS_H
#include "pxa/posix/pxa_posix_app_store.h"
#include "pxa/install_plan.h"
#include "pxa_esp_app_storage.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct pxa_esp_installations pxa_esp_installations_t;
/* Initial private image footprint for admission on nonnative filesystems. */
uint64_t pxa_esp_installations_private_capacity(void);
uint64_t pxa_esp_installations_private_initial_bytes(void);
/* One owner per operation, allocated in PSRAM. No primary filesystem or
 * per-app NVS registry. Pins this precise mount until close. Owner serializes
 * calls and keeps result buffers/source immutable through approval/commit.
 * The Host also serializes code mutation/activation per home across owners. */
pxa_status_t pxa_esp_installations_open(uint64_t epoch,pxa_esp_installations_t **);
/* A failed private unmount keeps the owner intact for retry. */
pxa_status_t pxa_esp_installations_close(pxa_esp_installations_t **);
pxa_status_t pxa_esp_installations_visit(pxa_esp_installations_t *,
    pxa_posix_app_home_visitor_fn,void *,size_t *invalid);
/* Signed identity inspection only; payload is verified again during install. */
pxa_status_t pxa_esp_installations_inspect(pxa_esp_installations_t *,const char *,
    pxa_posix_installer_result_t *);
/* Immutable, signed Manifest 0.8 resource generations on record.media_volume.
 * Install checks the reservation before writing and binds the exact digest,
 * publisher and App ID during every verification/recovery phase. No app home,
 * private image, central registry or executable component is created here. */
pxa_status_t pxa_esp_installations_install_resources(pxa_esp_installations_t *,
    const pxa_install_record_t *,const char *source,const pxa_install_plan_t *,
    pxa_posix_installer_result_t *);
pxa_status_t pxa_esp_installations_verify_resources(pxa_esp_installations_t *,
    const pxa_install_record_t *,pxa_posix_installer_result_t *);
pxa_status_t pxa_esp_installations_media_path(const pxa_install_record_t *,char *,size_t);
/* HAS_MEDIA without MANAGED_MEDIA binds mutable, user-imported media to the
 * canonical publisher/App directory on one precise volume. Its digest must
 * be zero. Activation retains that mount and requires the directory to exist;
 * this does not turn manual assets into signed resources. */
/* Stable logical locator derived from the full signed publisher root, never
 * a Guest path. A volume-local authenticated publisher directory maps it to
 * the physical name without changing record authentication or app identity. */
pxa_status_t pxa_esp_installations_locator(const uint8_t root[32],const char *app_id,char *,size_t);
/* Budget the selected volume's allocation geometry, decoded files, directories,
 * durable control records, private image and caller's actual transfer peak.
 * This evaluates only; the Host confirms placement before reserve_plan(). */
pxa_status_t pxa_esp_installations_plan(pxa_esp_installations_t *,
    const pxa_package_manifest_t *,uint64_t transfer_bytes,uint8_t new_private,
    pxa_install_plan_t *);
/* Files already occupy a verified, caller-owned directory on this volume.
 * Reserve only the remaining transaction/private-storage allocations. */
pxa_status_t pxa_esp_installations_plan_prepared(pxa_esp_installations_t *,
    const pxa_package_manifest_t *,uint8_t new_private,pxa_install_plan_t *);
/* approved binds the intended identity, install ID, previous generation and
 * optional already-prepared media generation. The exact approved signed
 * manifest digest prevents changing permissions between preview and install.
 * Required media must have a Host verifier; this API never accepts presence
 * of a volume as proof that its resource pack is authentic/complete. */
pxa_status_t pxa_esp_installations_install(pxa_esp_installations_t *,const char *,
    const char *locator,const pxa_install_record_t *approved,uint64_t expected_generation,
    const uint8_t approved_manifest_sha256[32],const pxa_install_plan_t *,
    pxa_posix_media_ready_fn,void *,pxa_posix_installer_result_t *,pxa_posix_app_home_t *);
/* Normal activation checks local record authentication, identity and mounts. */
pxa_status_t pxa_esp_installations_load(pxa_esp_installations_t *,const char *locator,
    pxa_posix_media_ready_fn,void *,pxa_posix_installer_result_t *,pxa_posix_app_home_t *);
/* Reuse a parsed manifest when it matches the committed record. */
pxa_status_t pxa_esp_installations_load_prepared(pxa_esp_installations_t *,const char *locator,
    pxa_posix_installer_result_t *,pxa_posix_app_home_t *);
/* Open an owner for load_activation, with installer scratch deferred until
 * the full loader or recovery is needed. */
/* Open for discovery, prepared activation or manual media verification.
 * Activation allocates the installer workspace on demand during recovery. */
pxa_status_t pxa_esp_installations_open_read(uint64_t epoch,pxa_esp_installations_t **);
/* Under the package transaction lock, load and pin one authenticated home.
 * A disabled or archived record is returned without an activation session. */
pxa_status_t pxa_esp_installations_load_activation(pxa_esp_installations_t *,const char *locator,
    pxa_posix_installer_result_t *,pxa_posix_app_home_t *,pxa_esp_app_storage_t **);
pxa_status_t pxa_esp_installations_lookup(pxa_esp_installations_t *,const char *locator,pxa_posix_app_home_t *);
/* Maintenance provider borrows this operation's private session. Only use a
 * home returned by lookup/load on this owner. Close the owner after use. */
/* Receipt-authenticated per-board private home on a shared program card. */
pxa_status_t pxa_esp_installations_card_permissions(pxa_esp_installations_t *,const pxa_posix_app_home_t *,pxa_permission_store_t *);
pxa_status_t pxa_esp_installations_permissions(pxa_esp_installations_t *,const pxa_posix_app_home_t *,pxa_permission_store_t *);
pxa_status_t pxa_esp_installations_set_enabled(pxa_esp_installations_t *,const char *locator,
    uint64_t expected_generation,uint8_t enabled,pxa_posix_app_home_t *);
/* Remove every private generation older than the committed home record. */
pxa_status_t pxa_esp_installations_retire_old_data(const pxa_posix_app_home_t *home);
/* Idle home only. Prepares a fresh private generation, commits both local
 * record slots, then retires the previous data root. Output remains populated
 * if only post-commit garbage collection failed. */
pxa_status_t pxa_esp_installations_reset_data(pxa_esp_installations_t *,const char *locator,
    uint64_t expected_generation,uint64_t expected_data_generation,pxa_posix_app_home_t *);
/* Requires the Host's idle-home lease. Full removal detaches the home for
 * background reclamation. Output records any completed detach, even if the
 * final filesystem barrier fails. */
pxa_status_t pxa_esp_installations_remove(pxa_esp_installations_t *,const char *locator,
    uint64_t expected_generation,uint8_t keep_data,pxa_posix_app_home_t *);
pxa_status_t pxa_esp_installations_reclaim_removed(uint64_t epoch);
/* Caller owns the returned activation session and closes it after all services.
 * Home must be the authenticated local record from load/install, not a
 * discovery snapshot. This does not reverify installed package contents. */
pxa_status_t pxa_esp_installations_storage(pxa_esp_installations_t *,
    const pxa_posix_app_home_t *,pxa_esp_app_storage_t **);
#ifdef __cplusplus
}
#endif
#endif
