#pragma once
#include "app/live.h"

namespace blackarrow {
inline bool LiveEnabled() { return live::Current().config.enabled; }
}
