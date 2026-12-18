#pragma once

namespace pxadb {
using ProfileSender = bool (*)(unsigned long, const char*, const char*);
void SendRenderProfile(unsigned long sequence, ProfileSender send);
}
