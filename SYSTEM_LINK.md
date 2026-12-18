## Experimental System Link

This branch enables the existing XNet/Winsock path in both games on request. It requires a build from this branch. The stock v0.9 binaries ignore the new setting. Xbox Live remains disabled.

### Two PCs on a trusted LAN

Use the same title and version on both PCs. From PowerShell in each patched installation, run

```powershell
$env:RS3_SYSTEM_LINK = '1'
.\RS3Launcher.exe
```

Allow the game on private networks if Windows prompts. Leave `join_ip` empty for LAN discovery. One player should create a System Link game and the other should search, join and ready up. Check that both enter the same map and see each other move. Repeat with host and client reversed. Close the launcher and games and run `Remove-Item Env:RS3_SYSTEM_LINK` to return to offline mode in that shell.

Use a trusted network only. The runtime substitutes ordinary host sockets for Xbox networking and does not provide Xbox packet security. Interoperability with original Xbox consoles, other emulators and the other Rainbow Six title is unverified.

### Two instances on one PC

Complete first-run compilation once, then close the game. From the patched launcher's directory run these commands in PowerShell. Use `RainbowSix3` for both names in place of `BlackArrow` to test the original game.

```powershell
$game = 'BlackArrow'
1,2 | ForEach-Object {
    Start-Process ".\$game\$game.exe" -WorkingDirectory ".\$game" -ArgumentList "--instance $_"
}
```

The launcher does not forward instance arguments. Numbered instances enable System Link automatically, use separate HDD folders and logs, and share settings. Check the logs for `xnet: loopback instance address` with distinct addresses (127.0.0.1 and 127.0.0.2), successful binds and any socket errors. Discovery broadcasts stay on loopback. The runtime derives each virtual Ethernet address from its IP.

### Transport smoke test

From an x64 Visual Studio Developer Command Prompt at the repository root, run

```bat
if not exist build mkdir build
cl /nologo /std:c++20 /EHsc /D_CRT_SECURE_NO_WARNINGS /Itests/system-link /Iruntime tests/system-link/smoke.cpp /Fobuild\smoke.obj /Febuild\smoke.exe ws2_32.lib
build\smoke.exe
```

The test compiles the runtime's XNet code with stand-ins for guest memory and kernel calls. It exchanges a synthetic discovery packet and reply with a second Winsock endpoint. It does not exercise guest code or menu navigation.

### Black Arrow in-game check

From a completed source build run `games\BlackArrow\run_system_link.bat`. Give each player a different profile. On both copies choose Multiplayer, then System Link.

1. On the host press Y to create a match, accept the settings and select a map.
2. Wait for the host lobby. On the client use X to refresh the list and A to join.
3. Confirm both names appear in the lobby. Press X on both controllers to ready up.

Two local instances reached the same lobby and entered first-person play on Agora in Athens. The test used temporary controller input and diagnostics, removed before the final rebuild. Both rebuilt instances booted. Separate PCs, extended sessions, reconnects, co-op and the original Rainbow Six 3 remain unverified.

Black Arrow uses two title-specific workarounds. The host acknowledges the optional Xbox QoS listener without serving probes. During the client handshake a nonzero destination is treated as ready for UDP, leaving session acceptance and timeouts to the game. Xbox Live remains disabled.

Keep disc images in the ignored `isos/` directory and derived files under the ignored assets, generated or output directories. To enable the additional commit guard on another checkout, run `git config --local core.hooksPath .githooks` if you do not already have a hooks directory configured.

### LAN discovery diagnostics

For an automatic discovery test leave `join_ip` empty. Launch the standalone build outside any folder containing `RS3Launcher.exe`. When the launcher exists one level above the game, the runtime shares the parent folder's settings and compiler. Turn off Pause On Focus Loss if you switch away from a running lobby.

Compare `logs/rs3ba.log` from the same attempt on both PCs. Check the selected LAN address, the calculated subnet broadcast and the bind on UDP 1002. The first eight discovery sends and receives and every sixtieth thereafter are logged without packet contents. TX with error 0 means Windows accepted a datagram. RX from the other PC confirms it reached the game. The same-PC instance test uses a separate loopback path.

### Rehosting regression check

Host and join, then have both players leave the lobby. Verify the listener release and closure of UDP 1000 in each log. Host and join again in the same processes. Check that each process has exactly one gameplay socket. The original failure left five UDP 1000 sockets after five hosted sessions. The patched test pair returned to the second lobby with one gameplay socket each, using temporary input automation and remapped loopback ports to avoid the live LAN session. Recheck across physical PCs after playing a round and changing modes.
