# Community sign-in for Rainbow Six 3

The two games share **F10 > Xbox Live**, one account server, and credentials saved for the selected server and gamertag. Restart the updated Python backend before using the original Rainbow Six 3. Existing Black Arrow accounts work without registration or a server change.

On first launch both games default to community Live, guest play, direct UDP and UPnP when hosting. A name like `GuestA8D012F3` is generated once and saved in the shared `settings.toml`. Edit it in **F10 > Xbox Live**. Each installation needs a different gamertag for simultaneous play. When copying a configured folder to another PC, change the name or clear the guest gamertag before launch.

The client automatically tries the configured server in the background at startup. The default address is `http://127.0.0.1:30741`. Set the community HTTPS address in F10 and choose Apply to connect elsewhere. Existing registered users keep their saved account settings and use Windows Credential Manager. The game's original Start and profile screens still apply. If the server is unavailable, local play remains available.

## Original Rainbow Six 3

1. In the development package run **6 - Play Rainbow Six 3.bat**. For a source build, use `games/RainbowSix3/run_network.bat`. A first launch may ask you to create a local Xbox game profile. That profile is separate from your community account.
2. With Live enabled, press Start to sign in. Use **X** on the main menu to sign out or reconnect. With Live disabled, X keeps its offline Quit action.
3. Choose **Xbox Live > Create Match** on the host. Choose **Quick Match** or **OptiMatch** on the second PC with a different gamertag. Confirm the network warning if displayed. Press **X** to ready up in the lobby.
4. For LAN games choose **System Link** on the main menu. See [System Link instructions](SYSTEM_LINK.md). No Python service is required for LAN games.

The original title uses `/v1/matches/rs3/` on the same server. Black Arrow keeps its existing matchmaking URLs. The games have separate listings and route admission. Both use the direct UDP and relay settings described below. A shared account does not enable cross-title play.

### Friends and statistics

Use a registered account to save progress. From **Xbox Live**, select a recent player and send a friend request. The other player can accept it in **Friends**. Requests, accepted friends, removals and presence use the same account in both games. In Black Arrow, look under **Community > Friends**.

Open **Xbox Live > Statistics** to browse overall co-op, Mission, Terrorist Hunt, overall adversarial, Survival, Sharpshooter, Team Survival and dedicated server statistics. Select a player for details. The server ranks players by the game's rating within each category and period. Adversarial modes share one rating and use total adversarial kills to break ties. **F10 > Xbox Live > Stats** shows your lifetime adversarial rank, Elo, kills, deaths and rounds won above the session counts. Wins come from the replicated scoreboard. The original leaderboards display the rating and combat statistics.

Restart the updated Python service once with the existing database. It adds a separate Rainbow Six 3 statistics table automatically. Black Arrow scores stay intact. Earlier rounds without uploaded statistics cannot be recovered. Both titles use the same server address.

Two local clients verified Sharpshooter uploads, leaderboard details and friend requests. In three Survival rounds a test helper positioned the players, and the game handled firing, damage and scoring. The winner recorded two kills, one death and two round wins. The other player recorded one kill, two deaths and one round win. Both the Survival and overall adversarial boards ranked the winner first.

Two local clients in player-hosted games also verified Team Survival and Sharpshooter on the same accounts. Green won round one and Red won rounds two and three. Each team victory credited only the winning player. The five-minute Sharpshooter round ended 4–1 after respawns. Periodic uploads preserved Team Survival counters and the winner received one additional round win at the time limit. The in-game mode screens show separate kill and death counts with a shared adversarial rank. These tests used one player per team. Both games accept statistics from two registered players in a shared Live match. A third player allows testing credit for a teammate who did not score the kill. Guests do not save progress.

### Rainbow Six 3 dedicated hosting

In Xbox Live > Create Match enable Dedicated, select a map and accept the list. Leave the account and server settings unchanged during the restart. The restarted host signs in using the saved credentials. Two local clients completed three Team Survival rounds on a separate dedicated process after recovery. Green won 2–1. Both clients and the backend agreed on the results. Test controls positioned the players and supplied firing input. The game handled damage and scoring. The host earned uptime only. Replaying a recorded start preserves previous uptime and counts increases from the new lobby. For automatic recovery use a registered host account and the following steps.

1. Run **7 - Record Rainbow Six 3 dedicated host.bat** before accepting the dedicated map list. From a checkout use `py -3 server/blackarrow/dedicated.py record build/BlackArrow-Live-Accounts/RainbowSix3`.
2. Accept the list. Once the recorder confirms the save, close the running host normally. Keep the private recording in the local game HDD.
3. Use **8 - Start Rainbow Six 3 dedicated host.bat** or `py -3 server/blackarrow/dedicated.py watch build/BlackArrow-Live-Accounts/RainbowSix3`. Leave the supervisor running. Use the same saved gamertag and server. Start the Python service with `--watch` for local backend recovery.

Both titles use the same recovery timers and retry limits described below. Recovery publishes a fresh lobby. Players must rejoin and an interrupted round cannot resume. Closing the game normally ends supervision. Use the default network adapter for ordinary hosting. Positive `--instance` numbers select loopback for local tests only.

The Black Arrow feature notes below apply to Black Arrow unless stated otherwise.

This is an independent development service. Use a new password unique to this service. Never enter Microsoft or Xbox credentials.

## Test locally

1. Start the service with `python -B server/blackarrow/accounts.py --watch` from the checkout. Use Python 3.11 or later with SQLite and hashlib.scrypt. Leave the console open.
2. Start Black Arrow and open **F10 > Xbox Live**. Keep the default local server. Choose a gamertag of 3 to 15 ASCII letters, numbers or underscores beginning with a letter.
3. Guest sign-in is automatic. To save your progress, sign out, turn guest mode off and choose **Create account** with a password of 10 to 128 characters. For an existing account use **Sign in**. A blank password reuses a saved login. Wait for the signed-in status.
4. Restart Black Arrow after first enabling Live so it reloads its menu text. Press Start. If prompted, select the account. Alternatively use X on the main menu. A successful login changes X to Sign Out and opens the Xbox Live menu under Multiplayer.
5. To sign out, use X and confirm on the main menu. **Forget password** in F10 signs out and removes the Windows credential for the applied server and tag. Disable Live and click Apply to skip sign-in on future launches.

Registered sessions refresh every ten minutes and expire after thirty minutes without a successful refresh. A new login can start immediately. Guest sessions refresh every thirty seconds. Stale online presence expires after 75 seconds and unrefreshed lobbies after 90 seconds.

Guest mode saves the preference as `guest` under `[xbox_live]`. Guests can host, join and browse rankings. A guest cannot use a registered or currently occupied name. Signing out releases the name. After a disconnect allow two minutes from the last refresh. Guest sessions leave no player stats, friends or squad membership on the server. Server activity logs can include the guest name. Local game saves are separate. To keep the name, sign out, turn guest mode off and register it. Earlier guest matches do not transfer.

The service counts Unicode code points. Most accented letters and single emoji count as one character. Combined sequences can count as several. Existing passwords accepted under the earlier byte limit still work.

The launcher layout keeps one `settings.toml` beside `RS3Launcher.exe`, one level above each game. Standalone executables use their own directory. Close the other game before editing settings. A running game reads the file at startup.

```toml
[xbox_live]
enabled = false
appear_offline = false
direct = true
upnp = false
gamertag = ""
server = "http://127.0.0.1:30741"
```

The password stays in Windows Credential Manager under the current Windows user, scoped to the server and tag. On another PC, connect to the same server and enter the password once. Each PC's loopback address points to its own machine. The development server listens only on loopback. Remote clients require an HTTPS origin with a trusted certificate and no path. Public hosting still needs a TLS reverse proxy, request limits and abuse controls.

## Backend and game behavior

The default database is `server/blackarrow/accounts.sqlite3`. Keep it across upgrades. Use `--db` and `--port` to isolate test instances. Registration reserves a case-insensitive tag and a stable 64-bit ID. SQLite stores a salted scrypt verifier and hashes of opaque sessions. Registered sessions expire 30 minutes after the last successful refresh. The client refreshes them every ten minutes. Explicit sign-out requests revocation. Exiting the game can leave a session until expiry.

POST `/v1/guest` takes only the gamertag. POST `/v1/register` and `/v1/login` take the gamertag, a newline and the password. Successful responses contain the hexadecimal ID, session token and original gamertag separated by spaces. POST `/v1/refresh` and `/v1/logout` take the session token alone. Keep request and response bodies out of logs.

Black Arrow enumerates the configured tag locally. The native logon task reports a connection only after server authentication. System Link keeps its separate LAN browser and transport.

## Presence, Community and Statistics

In Black Arrow, select **Multiplayer > Xbox Live > Options > Xbox Live > Appear Offline** with A. The game stores this in the profile. **F10 > Xbox Live > Account > Appear offline** and **Apply** set a shared override in settings.toml. Either setting hides this session from friends. To show online, clear both and sign in through Black Arrow. Presence stays private until the game reports its preference. It expires after 75 seconds without updates. Another login to the same account may still show online. Public matches, recent players and participation counts remain visible.

Restart the updated Python service to add the tables to the existing database. Sign in with two different gamertags. In Black Arrow, use **Multiplayer > Xbox Live > Community** and **Statistics** directly. Reopen a list to refresh it.

- **Friends** shows accepted friends, their presence and incoming or outgoing requests. Accept, decline and remove use the community account. Only accepted friends see presence.
- **Inbox** shows the newest 25 messages. Select a sender to read the message. The server stores messages as plain text.
- **Players** uses the current game's recent players. When empty, the list loads up to 30 players from shared Live sessions at sign-in.
- **My Squad** shows the squad and member list. Each saved account can belong to one squad. Open **My Squad** without a membership, use the on-screen keyboard to enter a 3 to 15 character name and select **Accept** on the creation form. Sign out and back in to refresh membership. The service saves the captain, name, tag (up to four characters), motto, description, website and language. Use printable ASCII for text. Only the captain can change the profile. The squad name is fixed. Select **Logo** to choose the base shape, pattern, symbol and their colours, return to the creation form and select **Accept**. The service stores six menu choices. The game renders the emblem with its own graphics. Older profiles without a saved emblem use the default star.
- **Statistics** uses the title's own stat views and player breakdowns. The service accepts the game's numeric snapshots for co-op (views 1-3), adversarial (4-6), dedicated (7-9) and single player (10-49, four categories per map). Lifetime, ISO week and calendar month use UTC. Single-player boards sort by score. Other player boards sort by rating, then adversarial kills where applicable, then gamertag. Only accounts with data appear. Saved accounts can submit single-player results while signed in. Multiplayer submissions require a current match with shared relay traffic, except that a Mission or Terrorist Hunt host can play alone and a dedicated host can record uptime without players. Repeating a snapshot replaces it. The game submits client-reported results. The service does not independently simulate or verify combat.
- Highlight **Statistics** on the Xbox Live main menu and press **X** for your lifetime adversarial rank, Elo, kills, deaths and rounds won. Press **A** on Statistics for the original leaderboards. The original Survival board displays whole-number Elo. Ranking uses the full rating.
- Survival wins come from the player's replicated scoreboard. The service keeps the highest reported win count per account and lobby and sums those counts across lobbies. Repeated reads of the same count cannot add wins. A counter reset within the same listing can undercount later wins. Team Survival, Total Conquest and Retrieval use the replicated winning side and both teams' scores. Each winning player receives one credit per listing and scored round, including after a respawn. The server ignores duplicate reports. If the game resets the team scores without creating a new listing, round numbers can repeat and later wins can be missed.

A signed-in Subway Station Terrorist Hunt win submitted a score of 58,317 to both single-player boards. The failed attempt sent no score. On Athens, Mission and Terrorist Hunt results populated separate co-op counters and a combined total. Stay connected through the debriefing to submit results. Two signed-in local clients won both Athens modes. Each received one Terrorist Hunt win, one Mission win and two combined wins on the lifetime, weekly and monthly boards. On Mission, enter the market and ruins in order, wait for the bomb objective, then hold **A** on the bomb until the disarm finishes. An early disarm in a test that skipped the checkpoints left the objective stuck. Tests used temporary positioning, damage protection and gamepad inputs. The game calculated and submitted the results.

**Dedicated hosting** uses the game itself. Start the Python service, sign in with a saved account and open **Create Match**. Choose an adversarial mode such as Survival, set **Server Type** to **Dedicated**, select the maps and accept. The game restarts and publishes a lobby automatically. Use other accounts to join through **Quick Match**. The host has server controls and takes no player slot. Press **B** and confirm to shut down. Allow the old listing to expire if it remains visible after shutdown.

A controlled exception and a forced exit both resulted in fresh Sharpshooter lobbies. After rejoining, two local clients completed a five-minute Plaza match. A test control repositioned the players. The game handled firing, damage, respawn and scoring. Both clients reported the same winner. Lifetime, weekly and monthly rankings showed the winner first (one kill, zero deaths, 1016 rating) and the other player second (zero kills, one death, 984 rating). The winner received one round win. The dedicated account received uptime only. The records survived a service restart.

#### Start a dedicated host without menu input

Use a separate game folder, a saved account and the same Windows user for setup and later starts. Run the Live service first. The examples use the local test build. Replace the folder as needed.

1. Open the game and sign in. Before accepting a dedicated map list, run the following from the repository root. Leave the terminal open.

   ```powershell
   py -3 server/blackarrow/dedicated.py record build/BlackArrow-Live-Accounts/BlackArrow
   ```

2. Accept the map list. Wait for the recorder to report the host gamertag and check the Live log for **Create game**. Keep the local HDD and settings together. The file `hdd/dedicated.bin` is a private copy of the game's restart data. Only use your own local recording. Record again after changing the host configuration or updating the game.
3. With that copy of Black Arrow closed, run the following to start the host. The command can run at Windows sign-in in a logged-in desktop session.

   ```powershell
   py -3 server/blackarrow/dedicated.py watch build/BlackArrow-Live-Accounts/BlackArrow
   ```

Use the same `--instance 2` suffix on both commands if the game was launched with that switch. Use one dedicated host per gamertag. A new dedicated listing replaces the previous dedicated listing for that account. Guest hosting across restarts remains unverified.

#### Automatic recovery

Use the updated backend, supervisor and game together. Leave both supervisor terminals open. A logged-in Windows desktop is required.

- **1 - Start account server.bat** runs `accounts.py --watch`. This starts a local service child and restarts it after an abnormal exit or 45 seconds without a healthy response. The supervisor checks the HTTP endpoint and the UDP relay loop. Ctrl+C stops local supervision. Omit `--watch` when a separate service manager handles the backend.
- **5 - Start dedicated host.bat** uses `dedicated.py watch`. The supervisor checks the selected Live origin every five seconds. It waits for the backend before launching, including at first startup. The game reuses the saved Windows credential. A new backend run ID means the previous rooms have gone, so the supervisor starts Black Arrow again and waits for confirmation that the lobby was published. A brief interruption with the same backend and a healthy lobby does not require a restart.
- The game reports title-thread progress separately from successful listing requests. Allow two minutes for initial publication. After publication, recovery starts after 45 seconds without game progress or 85 seconds without a listing acknowledgement while the backend is reachable. Supervised games keep running in the background regardless of the focus-pause preference.
- Each supervisor retries failures after 5, 10 and 20 seconds. A fourth failure in ten minutes stops that supervisor. Backend replacements do not count as host crashes. Check the terminals, game logs and CrashDumps. Supervised games skip the interactive crash-report prompt.
- To shut down, press **B** and confirm in the server controls. A normal game exit stops host recovery. Ctrl+C in the host supervisor cancels monitoring. Use `start` instead of `watch` for a one-time launch. Players must rejoin a replacement lobby through Quick Match. An interrupted round cannot resume.

For a remote backend, expose uncached `GET /v1/health` through the same HTTPS origin as the Live API. This returns a random ID for the running service when its relay loop is responsive. It carries no account information. Check the database and external UDP connectivity separately. Run backend supervision on the backend machine.

Two local clients verified Team Survival by elimination and Total Conquest and Retrieval by sudden-death tiebreaks. In separate objective tests on Plaza, Green won each game 1-0 with zero kills. The tests used temporary positioning controls and the game's normal interactions. Larger teams still need testing.

- **Retrieval** requires the carrier to aim at their own delivery crate and hold the action button (A) for about two seconds. Entering the smoke alone did not score.
- **Total Conquest** requires holding the action button at a transmitter until it changes sides. Holding one more transmitter than the opponent at time expiry won the test round.

### Recruitment and competition

These controls use Xbox button names. The original prompts do not show all the new shortcuts. Close each information dialog with A before pressing the next button. Keep the same row selected.

1. As captain, highlight **My Squad** in Community and press **X**. Close the dialog, then press **X** to let anyone join or **Y** to close recruitment.
2. Open **Recruiting** in Community. Select an open squad with **A**, then close the dialog. **X** joins if you have no squad. Sign out and back in after joining. **Y** sends a challenge if you captain another squad.
3. Open **Competition** and select the challenge with **A**. Close the dialog. The receiving captain presses **X** to accept or **Y** to decline. The sender can withdraw with **Y**.
4. Arrange and play the match through Live. The calendar does not launch a game. Open the active event again, close its dialog and press **X** to claim a win or **Y** to concede. Each captain reports independently. Conflicting results stay disputed until a captain corrects the report.
5. Select the finished event to see the winner and your squad's rank, wins and losses. Only agreed results count. Active squads rank by wins, then fewer losses. This implements head-to-head challenges. The squad leaderboard (views 100-102) counts completed challenges as matches and uses wins as its score. Weekly and monthly boards use completion time. Older results without a completion time count toward lifetime only. Challenges have no per-mode or kill data. Tournament brackets and automatic result verification are unavailable.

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

## Direct gameplay and relay fallback

Restart the updated Python service and update both game installations. In **F10 > Xbox Live**, apply the shared settings before joining or hosting. Restart an unattended host to pick up settings changes.

- Direct UDP defaults on. Set `direct = false` in the shared `[xbox_live]` section of `settings.toml` while the games are closed to force relay-only play. With direct UDP, the host and each joining player share their observed IPv4 endpoints. A relay-only host keeps the entire room on the relay. A relay-only player can join alongside direct players.
- **UPnP when hosting** defaults on. You can disable it under **F10 > Xbox Live**. Relay-only connections skip UPnP. Player and dedicated hosts request 120-second leases for bound UDP ports 1000 and 1010 and refresh them every 45 seconds. Leaving or closing requests immediate removal. After a crash, a router honoring the lease expires it within two minutes of the last successful refresh. Existing mappings are left alone, including static rules from older builds. Check the router for old RS3 entries if necessary. Routers that reject timed leases can still use hole punching or relay. Loopback instances skip UPnP.

The backend still needs inbound HTTPS and UDP. Sign-in, listings, participation, statistics and periodic endpoint registrations use the service. Gameplay begins on the relay. After traffic flows both ways on port 1000, the service sends signed introductions for each registered port. Both sides send authenticated probes from their game sockets for UDP hole punching. Each direction switches after a valid acknowledgement. Missing acknowledgements for 1.8 seconds return that path to the relay. Probes continue and a direct path can recover automatically. If the service stops refreshing an introduction, the direct path expires after 14 seconds. System Link stays LAN-only.

Check both game logs for `Live UDP: direct` on port 1000. A temporary fallback while loading or closing the auxiliary port 1010 can be normal. `continuing on relay` indicates probes have yet to succeed. A backend summary with zero packets counts only forwarded gameplay, excluding registration and introduction traffic.

Local testing uses TCP and UDP on 127.0.0.1 port 30741. Start the updated service before either game. The default configuration only serves clients on this computer. For the two-window development build, start the account service and both Black Arrow launchers, then configure a different account in each F10 menu. The numbered launchers bind each game to a distinct loopback address. For a remote relay, run the regular game executable without an instance argument on each PC. The second local client has a separate settings file under `SecondClient/BlackArrow`.

For a remote test, the clients need a trusted HTTPS account server with an IPv4 address. The relay must be reachable over UDP on the same IPv4 address and external port as the HTTPS endpoint. For example, with an HTTPS reverse proxy on 443 forwarding to the loopback HTTP service on 30741, forward UDP 443 to a UDP listener on 30741 on that same server. Set `--udp-bind` to the relay interface IPv4 address and optionally `--udp-port` to change the internal UDP port. An HTTP-only proxy does not forward game traffic. Keep this experimental service on a trusted test network. Cross-network operation has not been verified.

After publication or the first join packet, `POST /v1/matches/route` takes the session token and eight-byte listing ID. Direct-capable clients append the two bytes `D1` and retry the original request on HTTP 400. All grants return a one-byte slot and a fresh 32-byte relay key. Direct grants append 32 bytes containing a host seed or the joining player's individual pair key. The host derives each pair key from the seed, slot and admission nonce. Only the nonce and endpoint information travel in UDP introductions. Only the host can use slot 1. Clients register outbound UDP mappings for game ports 1000 and 1010. The relay accepts authenticated traffic between the host and members of the same match. It checks direction and sequence numbers and signs each forwarded datagram with the recipient's key. Game payloads are **not encrypted**. Restarting the service clears live routes. Supervised dedicated hosts republish automatically. Other hosts must rehost manually.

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
