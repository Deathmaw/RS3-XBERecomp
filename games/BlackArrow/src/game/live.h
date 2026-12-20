#pragma once
#include "app/live.h"

namespace blackarrow {
void WatchRoundResult();
inline bool LiveEnabled() { return live::Current().config.enabled; }
}
