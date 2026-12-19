# Community sign-in for Rainbow Six 3

The shared Windows runtime has an **Xbox Live** tab in F10. Black Arrow can use the account at startup, from the main menu and from Multiplayer > Xbox Live. Rainbow Six 3 shares the account controls. Its original in-game Live screens are still disabled.

This is an independent development service. Use a new password unique to this service. Never enter Microsoft or Xbox credentials.

## Test locally

1. Start the service with `python -B server/blackarrow/accounts.py` from the checkout. Use Python 3.11 or later with SQLite and hashlib.scrypt. Leave the console open.
2. Start Black Arrow and open **F10 > Xbox Live**. Keep the default local server. Choose a gamertag of 3 to 15 ASCII letters, numbers or underscores beginning with a letter. Enter a password of 10 to 128 UTF-8 bytes.
3. Choose **Create account** once. For an existing account use **Sign in**. Both actions enable Live and save the server and tag. Wait for the signed-in status.
4. Restart Black Arrow after first enabling Live so it reloads its menu text. Press Start. If prompted, select the account. Alternatively use X on the main menu. A successful login changes X to Sign Out and opens the Xbox Live menu under Multiplayer.
5. To sign out, use X and confirm on the main menu. **Forget password** in F10 signs out and removes the Windows credential for the applied server and tag. Disable Live and click Apply to skip sign-in on future launches.

The launcher layout keeps one `settings.toml` beside `RS3Launcher.exe`, one level above each game. Standalone executables use their own directory. Close the other game before editing settings. A running game reads the file at startup.

```toml
[xbox_live]
enabled = false
gamertag = ""
server = "http://127.0.0.1:30741"
```

The password stays in Windows Credential Manager under the current Windows user, scoped to the server and tag. On another PC, connect to the same server and enter the password once. Each PC's loopback address points to its own machine. The development server listens only on loopback. Remote clients require an HTTPS origin with a trusted certificate and no path. Public hosting still needs a TLS reverse proxy, request limits and abuse controls.

## Backend and game behavior

The default database is `server/blackarrow/accounts.sqlite3`. Keep it across upgrades. Use `--db` and `--port` to isolate test instances. Registration reserves a case-insensitive tag and a stable 64-bit ID. SQLite stores a salted scrypt verifier and hashes of opaque sessions. Sessions expire after 30 minutes of inactivity. The client refreshes every ten minutes. Explicit sign-out requests revocation. Exiting the game can leave a session until expiry.

POST `/v1/register` and `/v1/login` take the gamertag, a newline and the password. Successful responses contain the hexadecimal ID, session token and original gamertag separated by spaces. POST `/v1/refresh` and `/v1/logout` take the session token alone. Keep request and response bodies out of logs.

Black Arrow enumerates the configured tag locally. The native logon task reports a connection only after server authentication. The startup service list and presence calls are handled locally. The community service handles lobby publication, search and gameplay relay. Friends, voice and statistics remain unavailable. System Link keeps its separate LAN browser and transport.

## Black Arrow match directory

Start one server and sign in with two different accounts on clients using the same server. The default loopback address works for two processes on the same computer. Each client's game folder needs its own settings file for independent gamertags.

1. On the host, open Multiplayer > Xbox Live > Create Match. Select the rules and map and wait for the lobby.
2. On the other client, open Quick Match or accept the default Optimatch filters. Refresh to pick up changes.
3. Select the match and confirm the join prompts. Once both players appear in the lobby, both press X to ready up. The host runs the game simulation. The Python service forwards packets.
4. Exit the lobby on the host. Its listing should disappear after a refresh. The server expires listings after 90 seconds without a heartbeat.

The endpoints under `/v1/matches/` take a 64-byte ASCII account session token followed by a binary payload. The host uses `create` with a listing, `update` with the eight-byte match ID followed by a listing, and `heartbeat` or `delete` with the ID. A session owns one listing. Rehosting replaces it. The service derives the host gamertag from the authenticated account.

`search` uses the game's nine search parameters and returns up to 30 records. Each record contains the match ID, listing and a 34-byte UTF-16LE host name. See `server/blackarrow/accounts.py` for the field widths. Optional filter mappings are provisional. A listed lobby means the host has an active directory lease. The compatibility layer does not measure peer latency. The directory returns no peer IP addresses.

## Gameplay relay

Local testing uses TCP and UDP on 127.0.0.1 port 30741. Start the updated service before either game. The default configuration only serves clients on this computer. For the two-window development build, start the account service and both Black Arrow launchers, then configure a different account in each F10 menu. The numbered launchers bind each game to a distinct loopback address. For a remote relay, run the regular game executable without an instance argument on each PC. The second local client has a separate settings file under `SecondClient/BlackArrow`.

For a remote test, the clients need a trusted HTTPS account server with an IPv4 address. The relay must be reachable over UDP on the same IPv4 address and external port as the HTTPS endpoint. For example, with an HTTPS reverse proxy on 443 forwarding to the loopback HTTP service on 30741, forward UDP 443 to a UDP listener on 30741 on that same server. Set `--udp-bind` to the relay interface IPv4 address and optionally `--udp-port` to change the internal UDP port. An HTTP-only proxy does not forward game traffic. Keep this experimental service on a trusted test network. Cross-network operation has not been verified.

After publication or the first join packet, `POST /v1/matches/route` takes the session token and eight-byte listing ID. It returns a one-byte slot and a fresh 32-byte relay key. Only the host can use slot 1. Clients register outbound UDP mappings for game ports 1000 and 1010. The relay accepts authenticated traffic between the host and members of the same match. It checks direction and sequence numbers and signs each forwarded datagram with the recipient's key. Game payloads are **not encrypted**. Restarting the service clears live routes. Rehost after a restart.

## Verification

Run `python -B -m unittest discover -s server/blackarrow -v`. For the Windows integration test start a disposable server on port 30742 with a separate database. In a Visual Studio developer shell from the repo root run the following commands with a unique disposable tag.

```bat
if not exist build mkdir build
cl /nologo /std:c++20 /EHsc /Iruntime tests/live/client.cpp runtime/app/live.cpp /Fobuild\ /Febuild\client.exe
build\client create TestTag7182
build\client resume TestTag7182
build\client forget TestTag7182
```

Both authenticated processes should print the same ID. The last command removes the test credential and checks that silent sign-in fails.
