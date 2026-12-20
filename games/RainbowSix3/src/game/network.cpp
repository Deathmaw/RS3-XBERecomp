#include "app/app.h"
#include "core/log.h"
#include "xdk/hle.h"

// XNetQosListen has no native Xbox connection object under Winsock.
// The host tests the result at 0x1D19D1 and aborts on WSANOTINITIALISED.
// Allow the game to advertise using its own UDP discovery packets.
X86_EXTERN_FUNC(__imp__sub_003A1C66);
X86_FUNC(sub_003A1C66) {
    auto caller = X86_MEM32(ctx.esp);
    if ((app::kGame.network_link || app::Get().live_account.enabled) &&
        (caller == 0x1D19D1 || caller == 0x1D00B2)) {
        LOGR("System Link: skipping Xbox QoS listener");
        ctx.eax = 0;
        ctx.esp += 24;
        return;
    }
    __imp__sub_003A1C66(ctx, base);
}

// Search results can arrive without the optional QoS buffer. Use the
// routine's normal "not ready" result instead of reading null+8 at 0x17A404.
X86_EXTERN_FUNC(__imp__sub_0017A3B0);
X86_FUNC(sub_0017A3B0) {
    if ((app::kGame.network_link || app::Get().live_account.enabled) &&
        X86_MEM32(ctx.esp) == 0x17A4E2 && !X86_MEM32(ctx.edi + 0x70) &&
        int32_t(X86_MEM32(ctx.edi + 0xAC)) > 0) {
        LOG_FIRST(1, "System Link: no QoS buffer for match list");
        ctx.eax = 0x80004005;
        ctx.esp += 4;
        return;
    }
    __imp__sub_0017A3B0(ctx, base);
}

// The pending connection checks for XNET_CONNECT_STATUS_LOST before
// reading the first host reply. Winsock has no XNet connection object.
// Let Unreal process replies and enforce its normal network timeouts.
X86_EXTERN_FUNC(__imp__sub_003A1E67);
X86_FUNC(sub_003A1E67) {
    if ((app::kGame.network_link || app::Get().live_account.enabled) &&
        X86_MEM32(ctx.esp) == 0x1D114C && X86_MEM32(ctx.esp + 4)) {
        ctx.eax = 2;
        ctx.esp += 8;
        return;
    }
    __imp__sub_003A1E67(ctx, base);
}
