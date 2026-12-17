// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "pxa/pxa_embed.h"

void pxa_apps_bind(pxsys_standard_system_t *system);
void pxa_apps_catalog_changed(void);
void pxa_apps_task_changed(pxsys_instance_ref_t instance, bool foreground);
bool pxa_embed_manager_back(void);
