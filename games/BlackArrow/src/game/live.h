#pragma once

#include <cstdlib>

namespace blackarrow {
// Preview the original sign-in UI. No account information is sent anywhere.
inline bool LivePreview() {
    static const bool enabled = [] {
        const char* value = std::getenv("RS3_LIVE_PREVIEW");
        return value && value[0] == '1' && !value[1];
    }();
    return enabled;
}
}
