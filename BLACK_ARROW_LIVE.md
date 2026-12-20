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
appear_offline = false
gamertag = ""
server = "http://127.0.0.1:30741"
```

The password stays in Windows Credential Manager under the current Windows user, scoped to the server and tag. On another PC, connect to the same server and enter the password once. Each PC's loopback address points to its own machine. The development server listens only on loopback. Remote clients require an HTTPS origin with a trusted certificate and no path. Public hosting still needs a TLS reverse proxy, request limits and abuse controls.

## Backend and game behavior

The default database is `server/blackarrow/accounts.sqlite3`. Keep it across upgrades. Use `--db` and `--port` to isolate test instances. Registration reserves a case-insensitive tag and a stable 64-bit ID. SQLite stores a salted scrypt verifier and hashes of opaque sessions. Sessions expire after 30 minutes of inactivity. The client refreshes every ten minutes. Explicit sign-out requests revocation. Exiting the game can leave a session until expiry.

POST `/v1/register` and `/v1/login` take the gamertag, a newline and the password. Successful responses contain the hexadecimal ID, session token and original gamertag separated by spaces. POST `/v1/refresh` and `/v1/logout` take the session token alone. Keep request and response bodies out of logs.

Black Arrow enumerates the configured tag locally. The native logon task reports a connection only after server authentication. System Link keeps its separate LAN browser and transport.

## Presence, Community and Statistics

In Black Arrow, select **Multiplayer > Xbox Live > Options > Xbox Live > Appear Offline** with A. The game stores this in the profile. **F10 > Xbox Live > Account > Appear offline** and **Apply** set a shared override in settings.toml. Either setting hides this session from friends. To show online, clear both and sign in through Black Arrow. Presence stays private until the game reports its preference. It expires after 75 seconds without updates. Another login to the same account may still show online. Public matches, recent players and participation counts remain visible.

Restart the updated Python service to add the tables to the existing database. Sign in with two different gamertags. In Black Arrow, use **Multiplayer > Xbox Live > Community** and **Statistics** directly. Reopen a list to refresh it.

- **Friends** shows accepted friends, their presence and incoming or outgoing requests. Accept, decline and remove use the community account. Only accepted friends see presence.
- **Inbox** shows the newest 25 messages. Select a sender to read the message. The server stores messages as plain text.
- **Players** uses the current game's recent players. When empty, the list loads up to 30 players from shared Live sessions at sign-in.
- **My Squad** shows the squad and member list. Each account can belong to one squad.
- **Statistics** uses the title's own stat views and player breakdowns. The service saves numeric snapshots for co-op and adversarial play including kills and deaths. Lifetime, ISO week and calendar month use UTC. Rankings use submitted rating, then adversarial kills and gamertag. Only accounts with data appear. The service accepts a player's own snapshot during an active listing with shared relay traffic. Repeating a snapshot replaces it. The game submits client-reported results. The service does not independently simulate or verify combat.
- Highlight **Statistics** on the Xbox Live main menu and press **X** for your lifetime adversarial rank, Elo, kills, deaths and rounds won. Press **A** on Statistics for the original leaderboards. The original Survival board displays whole-number Elo. Ranking uses the full rating.
- Survival wins come from the player's replicated scoreboard. The service keeps the highest reported win count per account and lobby and sums those counts across lobbies. Repeated reads of the same count cannot add wins. A counter reset within the same listing can undercount later wins. Team Survival, Total Conquest and Retrieval use the replicated winning side and both teams' scores. Each winning player receives one credit per listing and scored round, including after a respawn. The server ignores duplicate reports. If the game resets the team scores without creating a new listing, round numbers can repeat and later wins can be missed.

Two local clients verified Team Survival by elimination and Total Conquest and Retrieval by sudden-death tiebreaks. The tests used temporary positioning controls. A Retrieval pickup worked, but reaching the smoke marker in that setup did not register a delivery. Objective victories and larger teams still need testing.

### Recruitment and competition

These controls use Xbox button names. The original prompts do not show all the new shortcuts. Close each information dialog with A before pressing the next button. Keep the same row selected.

1. As captain, highlight **My Squad** in Community and press **X**. Close the dialog, then press **X** to let anyone join or **Y** to close recruitment.
2. Open **Recruiting** in Community. Select an open squad with **A**, then close the dialog. **X** joins if you have no squad. Sign out and back in after joining. **Y** sends a challenge if you captain another squad.
3. Open **Competition** and select the challenge with **A**. Close the dialog. The receiving captain presses **X** to accept or **Y** to decline. The sender can withdraw with **Y**.
4. Arrange and play the match through Live. The calendar does not launch a game. Open the active event again, close its dialog and press **X** to claim a win or **Y** to concede. Each captain reports independently. Conflicting results stay disputed until a captain corrects the report.
5. Select the finished event to see the winner and your squad's rank, wins and losses. Only agreed results count. Active squads rank by wins, then fewer losses. This implements head-to-head challenges. Tournament brackets and automatic result verification are unavailable.

**F10 > Xbox Live** remains available for settings, sending text messages, typed friend requests, private squad invitations and leaving a squad. The F10 Stats panel tracks relay participation only. Lobby traffic can qualify for participation before a round starts. Voice and downloads remain unavailable.

The Python service console prints local time, HTTP status, authenticated gamertags, account and presence events, community actions, game listings, searches, relay joins and traffic summaries. Repeated unchanged presence updates are quiet. Treat the console and database as private. Request bodies, credentials, relay keys and message text are excluded from activity logs.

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
