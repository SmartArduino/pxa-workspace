// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "pxa/pxa_embed.h"

void pxa_apps_bind(pxsys_standard_system_t *system);
void pxa_apps_catalog_changed(void);
void pxa_apps_task_changed(pxsys_instance_ref_t instance, bool foreground);
bool pxa_embed_manager_back(void);

/* Preserve the version the user saw until the runtime validates it. */
pxa_status_t pxa_apps_launch_snapshot(const pxa_host_package_info_t *row, pxa_operation_id_t *id);
pxa_status_t pxa_apps_stop_snapshot(const pxa_host_package_info_t *row, pxa_operation_id_t *id);
pxa_status_t pxa_apps_manage_snapshot(const pxa_host_package_info_t *row,
    pxa_host_app_action_t action, const size_t *permission, bool granted, pxa_operation_id_t *id);
