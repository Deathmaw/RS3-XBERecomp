#pragma once
#include <cstdint>

namespace xnet {
uint32_t LiveListing(uint64_t id, unsigned index);
void HostLive(uint64_t id);
uint64_t LiveRoom();
void StopLive();
}
