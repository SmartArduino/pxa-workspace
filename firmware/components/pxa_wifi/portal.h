// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "profiles.h"

namespace pxa_wifi {
using PortalSubmit = bool (*)(uint32_t session, const Credentials& credentials);
bool StartPortal(uint32_t session, PortalSubmit submit);
void StopPortal();
} // namespace pxa_wifi
