#pragma once

#include "pxa/package.h"
#include "pxa/wamr/pxa_wamr_engine.h"

/* Open the declared companion for an AOT in the active, verified package.
 * The reader is forward-only and must reach the signed AOT digest before
 * WAMR links or instantiates the module. */
pxa_status_t pxa_esp_open_aot_companion(
    const pxa_package_manifest_t *manifest, const char *root, pxa_bytes_t path,
    pxa_wamr_artifact_reader_t *output);
