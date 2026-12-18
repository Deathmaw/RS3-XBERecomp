# Black Arrow private directory prototype

The first step towards a community online service is a temporary guest and session directory. It uses the existing System Link browser as a client. This build does not sign into Xbox Live or implement the Xbox Live menus, friends, stats, voice, NAT traversal or a gameplay relay.

## Test on two PCs

Use a trusted private network with direct IPv4 connectivity between players. This prototype does not authenticate or encrypt connections. Do not forward ports to the public internet.

1. On both PCs, extract the experimental patch over a separate copy of the original RS3Recomp 0.9 release. Keep the shared compiler and your own Black Arrow game in assets. The patch replaces BlackArrow/BlackArrow.exe and compiler/BlackArrow.lib. Keep the public System Link beta in a separate folder.
2. On one PC with Python 3.11 or newer, open PowerShell in the folder beside RS3Launcher.exe. Run `py -3 directory.py --bind 192.168.1.10`, substituting that computer's private IPv4 address. The server may run on either player's PC. Allow TCP 30740 on the private network only.
3. On both PCs start `Play Private Directory.bat` and enter the same directory address. Allow the game to rebuild its local DLL. Leave join_ip empty. Use different game profiles.
4. Choose Multiplayer > System Link. Host a Mission with Y. Wait two seconds and refresh with X on the second PC, then join with A. Ready up with X on both PCs.
5. Leave the match and check the directory returns both guests to browsing. Stop the server with Ctrl+C. The usual offline launcher and the existing System Link launcher do not select the directory.

Look for BA01 in BlackArrow/logs/rs3ba.log. With the directory selected, discovery on UDP 1002 uses only the addresses supplied by the service. If the server stops, clients clear the list of targets and retry. Playing a match still requires direct UDP connectivity. The directory does not forward gameplay.

## Development

From the repository root run `python -B server/blackarrow/test_directory.py` for real TCP tests or `python -B server/blackarrow/directory.py` to listen on loopback only. Set RS3_LIVE_SERVER to 127.0.0.1 and start two Black Arrow processes with --instance 1 and --instance 2. The game binds the directory connections to the two test addresses. One guest is permitted per IPv4 address, up to 32 guests. No external packages or game files are needed by the server.

Each TCP client sends ASCII BA01 followed by one byte (0 browsing, 1 hosting) every second. The response contains BA01, a temporary nonzero guest number (uint32 big endian), a one-byte count and that many packed IPv4 addresses. Browsers receive hosts and hosts receive browsers because both search and reply normally use broadcast. Addresses come from TCP connections. A disconnect or six seconds without a complete update removes the guest. Guests are connection slots, not verified identities.

## Native Live work remaining

Black Arrow's title ID is 0x55530037. The boot check at 0x3C7C3E calls 0x17E215, which reads a console setting. The existing hook skips the prompt. The main menu replaces sign-in with Quit and disables B_Live. The runtime still stubs XOnlineStartup and XOnlineCleanup. Keep those gates in place until the account enumeration, logon task and service status calls have been traced and implemented. Then connect session creation and matchmaking to the directory. No Microsoft credentials or console keys are required for the current prototype.
