// SPDX-License-Identifier: Apache-2.0

// The balanced P4 archive enables L2 autoload for the entire PSRAM window
// on first decode. On ESPP4-A with PSRAM XIP this stalls the other core
// until the interrupt watchdog fires. Leave the system cache policy alone.
void __wrap_esp_oh264_l2_autoload_apply_internal(void)
{
}
