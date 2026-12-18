# Black Arrow online development

The Xbox Live experience and LAN play have separate entry points. The public System Link release is unchanged.

## Local sign-in preview

Build Black Arrow and run `games/BlackArrow/run_live_preview.bat`. It enables the Ethernet link for the console and selects the Live UI with `RS3_LIVE_PREVIEW=1`. The ordinary System Link launcher does not opt into the preview.

- Press X at the main menu or choose Multiplayer > Xbox Live. Both open the original P_SignIn page and LST_AccountList.
- LocalPlayer is a synthetic offline entry for testing enumeration. No password, Microsoft account, console key or remote server is involved.
- Selecting it currently returns XONLINE_E_NOT_INITIALIZED (0x80150005). No signed-in state is fabricated.
- Multiplayer > System Link keeps the LAN browser. The Black Arrow transport accepts private, loopback and link-local IPv4 addresses. Public Join IP and public peer fallback are disabled. The removed directory prototype and RS3_LIVE_SERVER are unused.

## Native integration points

- The boot preference check returns to 0x3C7C43. The existing skip is retained outside the preview. The main menu X action and MainOffline_X text are also preserved in the preview.
- The account list calls 0x402756 at 0x1984AC. Its two arguments are the record array and count pointer. The array spans 0x700 bytes with a 0x70 stride. The displayed name starts at offset 0x0C.
- The five-argument logon entry at 0x402761 is called at 0x1987AD, both at boot and on selection. The current startup stub leaves the online object uninitialized. The preview logs the result without recording account data.

## Next service boundary

Implement an asynchronous logon task, cancellation, service availability and sign-out before enabling online lobbies. A separate Python service should own community accounts and Internet sessions. Map the title's native Live create, search and join requests to those sessions. Keep authenticated service traffic and any Internet relay out of the System Link broadcast and guest LAN socket paths. Do not request Microsoft credentials.
