// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <sdmmc_cmd.h>

// Keep the shared controller assigned to the TF card until programming ends.
esp_err_t m5stack_tab5_sd_transaction(int slot, sdmmc_command_t* command);
