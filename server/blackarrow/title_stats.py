"""Black Arrow and Rainbow Six 3 stat views. Store numeric title snapshots, never Xbox pointers."""
import datetime
import math
import struct

SCHEMA = """
CREATE TABLE IF NOT EXISTS team_wins (
    player INTEGER, match BLOB, round INTEGER, PRIMARY KEY(player, match, round));
CREATE TABLE IF NOT EXISTS round_wins (
    player INTEGER, match BLOB, wins INTEGER NOT NULL, PRIMARY KEY(player, match));
CREATE TABLE IF NOT EXISTS rs3_host_clock (
    room BLOB, view INTEGER, started INTEGER, last REAL, PRIMARY KEY(room, view));
CREATE TABLE IF NOT EXISTS rs3_stats (
    player INTEGER, view INTEGER, period TEXT, field INTEGER, kind INTEGER, value NUMERIC,
    PRIMARY KEY(view, period, player, field));
CREATE TABLE IF NOT EXISTS title_stats (
    player INTEGER, view INTEGER, period TEXT, field INTEGER, kind INTEGER, value NUMERIC,
    PRIMARY KEY(view, period, player, field));
"""
ACTIONS = {"team-win", "round-wins", "record", "board", "stat-read", "stat-write"}
# Match directory game type IDs, distinct from the title's statistic keys.
TEAM_MODES = {7, 9, 10}  # Team Survival, Total Conquest, Retrieval
# Ten maps, four single-player categories per map. These IDs have
# no weekly/monthly variants. The final three views belong to squads.
SOLO = range(10, 50)
SQUAD = (100, 101, 102)
VIEWS = {*range(1, 10), *SOLO, *SQUAD}
TEAM_ID = 0xFE00000000000000
# Original Rainbow Six 3 has three periods for each of co-op,
# adversarial and dedicated play. Mode counters are grouped in thousands.
# The third counter in each group is elapsed time (double). Field 8000
# is the full rating, 65534 is its integer representation.
RS3_FIELDS = {
    1: {group + i: 3 if i == 2 else 1 for group in (1000, 2000, 3000) for i in range(5)},
    4: {group + i: 3 if i == 2 else 1 for group in (4000, 5000, 6000, 7000) for i in range(3)},
    7: {7500: 3},
}


def rs3_kind(view, key):
    if key == 8000:
        return 3
    if key == 65534:
        return 2
    return RS3_FIELDS[view - (view - 1) % 3].get(key)


HEADER = struct.Struct("<QII")
FIELD = struct.Struct("<H2xI8s")
BOARD = struct.Struct("<QIIII")


def period(view, now):
    day = datetime.datetime.fromtimestamp(now, datetime.timezone.utc)
    if view in (2, 5, 8, 101):
        return day.strftime("%G-W%V")
    if view in (3, 6, 9, 102):
        return day.strftime("%Y-%m")
    return "all"


def encode(key, item):
    kind, value = item
    return FIELD.pack(key, kind, struct.pack({1: "<i", 2: "<q", 3: "<d"}[kind], value))


def squad_results(db, view, bucket):
    totals = {}
    # Legacy results lack completion times. Only count them for lifetime.
    for home, away, winner, stamp in db.execute("""
            SELECT home,away,winner,finished FROM challenges
            LEFT JOIN finalized ON challenge=id WHERE state='final'"""):
        if bucket != "all" and (stamp is None or period(view, stamp) != bucket):
            continue
        for team in (home, away):
            record = totals.setdefault(team, [0, 0])
            record[0 if team == winner else 1] += 1
    rows = [(TEAM_ID | uid, name, *totals[uid]) for uid, name in db.execute(
        "SELECT id,name FROM squads") if uid in totals]
    return sorted(rows, key=lambda row: (-row[2], row[3], row[1].lower()))


def ranking(db, view, bucket, rs3=False):
    if view in SQUAD:
        return squad_results(db, view, bucket)
    if rs3:
        return db.execute("""SELECT player, tag,
            MAX(CASE WHEN field=8000 THEN value END) AS rating,
            MAX(CASE WHEN field=7000 THEN value END) AS kills
            FROM rs3_stats JOIN accounts ON accounts.id=player
            WHERE view=? AND period=? GROUP BY player ORDER BY rating DESC,kills DESC,tag""",
                          (view, bucket)).fetchall()
    return db.execute("""SELECT player, tag,
        MAX(CASE WHEN field=CASE WHEN view BETWEEN 10 AND 49 THEN 65534 ELSE 60 END
                 THEN value END) AS rating,
        MAX(CASE WHEN field=25 AND view IN (4,5,6) THEN value END) AS kills
        FROM title_stats JOIN accounts ON accounts.id=player
        WHERE view=? AND period=? GROUP BY player ORDER BY rating DESC,kills DESC,tag""",
                      (view, bucket)).fetchall()


def position(board, view, rank):
    # Match the event dialog's shared rank for identical squad records.
    if view in SQUAD:
        while rank > 1 and board[rank - 2][2:] == board[rank - 1][2:]:
            rank -= 1
    return rank


def fields(db, view, bucket, uid, keys, rank, total, record=None, rs3=False):
    if view in SQUAD:
        wins, losses = record or (0, 0)
        values = {20: (1, wins + losses), 21: (1, wins), 60: (3, wins),
                  65534: (2, wins), 65535: (1, rank), 65532: (1, total)}
        return b"".join(encode(k, values.get(k, (1, 0))) for k in keys)
    table = "rs3_stats" if rs3 else "title_stats"
    values = {key: (kind, val) for key, kind, val in db.execute(
        f"SELECT field,kind,value FROM {table} WHERE player=? AND view=? AND period=?",
        (uid, view, bucket))}
    values[65535] = (1, rank)
    values.setdefault(65534, (2, int(values.get(8000 if rs3 else 60, (3, 0))[1])))
    values[65532] = (1, total)
    if rs3:
        return b"".join(encode(k, values.get(k, (rs3_kind(view, k) or 1, 0))) for k in keys)
    if view in SOLO:
        for key in (11, 21, 31, 41):
            values.setdefault(key, (2, 0))
        doubles = {12, 22, 32, 42, 60}
    elif view in (7, 8, 9):
        doubles = {10, 60}
    else:
        doubles = {12, 17, 22, 27, 32, 37, 60}
    return b"".join(encode(k, values.get(k, (3 if k in doubles else 1, 0))) for k in keys)


def adversarial_record(db, me, rs3):
    game = b"\x81" if rs3 else b"\x80"
    table = "rs3_stats" if rs3 else "title_stats"
    values = dict(db.execute(f"""SELECT field,value FROM {table}
                            WHERE player=? AND view=4 AND period='all'""", (me,)))
    wins = db.execute("""SELECT COALESCE(SUM(wins),0) FROM round_wins
                         WHERE player=? AND substr(match,1,1)=?""", (me, game)).fetchone()[0]
    wins += db.execute("""SELECT COUNT(*) FROM team_wins
                          WHERE player=? AND substr(match,1,1)=?""", (me, game)).fetchone()[0]
    rank = next((i for i, row in enumerate(ranking(db, 4, "all", rs3), 1) if row[0] == me), None)
    rating, kills = (8000, 7000) if rs3 else (60, 25)
    return (f"Adversarial   Rank {rank or '-'}   ELO {int(values.get(rating, 0))}\n"
            f"Kills {values.get(kills, 0)}   Deaths {values.get(kills + 1, 0)}   Rounds won {wins}")


def host_uptime(db, room, changes, now):
    # The title sends cumulative seconds once a minute. A recording starts
    # from the value at recording time, so use only increases for this room.
    totals = {}
    for uid, view, bucket, key, _, raw in changes:
        if key != 7500:
            continue
        clock = db.execute("SELECT started,last FROM rs3_host_clock WHERE room=? AND view=?",
                           (room, view)).fetchone()
        if not clock:
            continue
        started, last = clock
        prior = db.execute("""SELECT value FROM rs3_stats WHERE player=? AND view=?
                              AND period=? AND field=7500""", (uid, view, bucket)).fetchone()
        if last is None:
            # Limit any carried-over time to the age of the new listing.
            delta = min(raw, max(0, now - started)) if prior else raw
        else:
            delta = max(0, raw - last)
        totals[view] = (prior[0] if prior else 0) + delta
        db.execute("UPDATE rs3_host_clock SET last=? WHERE room=? AND view=?",
                   (max(raw, last or 0), room, view))
    return [(uid, view, bucket, key, kind,
             int(totals[view]) if key == 65534 and view in totals else totals.get(view, value))
            for uid, view, bucket, key, kind, value in changes]


def request(db, action, me, body, now, owner, rs3=False):
    views = range(1, 10) if rs3 else VIEWS
    solo = () if rs3 else SOLO
    game = b"\x81" if rs3 else b"\x80"
    table = "rs3_stats" if rs3 else "title_stats"
    try:
        if action in ("round-wins", "team-win"):
            sid, count = struct.unpack("<8sI", body)
            if not 1 <= count <= 10000:
                return 400, ""
            member = db.execute("""SELECT p.mode FROM participation p JOIN matches m ON m.id=p.match AND substr(m.id,1,1)=?
                                   WHERE p.player=? AND p.match=? AND m.expires>?""", (game, me, sid, now)).fetchone()
            if not member or (rs3 and member[0] not in (6, 7, 8)):
                return 403, ""
            if (member[0] in TEAM_MODES) != (action == "team-win"):
                return 403, ""
            if action == "team-win":
                # One credit per round won while on the winning side. Joining
                # late or switching sides never awards earlier team wins.
                db.execute("INSERT OR IGNORE INTO team_wins VALUES(?,?,?)", (me, sid, count))
                return 200, ""
            # The scoreboard is cumulative for the lobby. Replaying a result,
            # reconnecting or receiving an older update cannot add a win.
            db.execute("""INSERT INTO round_wins VALUES(?,?,?)
                          ON CONFLICT(player,match) DO UPDATE SET wins=MAX(wins,excluded.wins)""",
                       (me, sid, count))
            return 200, ""
        if action == "record":
            return 200, adversarial_record(db, me, rs3)
        if action == "board":
            anchor, start, count, view, n = BOARD.unpack_from(body)
            if not (1 <= count <= 20 and 1 <= n <= 20 and view in views):
                return 400, ""
            keys = struct.unpack("<" + "H" * n, body[BOARD.size:])
            bucket = period(view, now)
            board = ranking(db, view, bucket, rs3)
            offset = max(0, start - 1)
            if anchor:
                index = next((i for i, row in enumerate(board) if row[0] == anchor), None)
                if index is None:
                    return 404, ""
                offset = max(0, index - count // 2)
            data = bytearray(struct.pack("<I", len(board)))
            for i, (uid, tag, first, second) in enumerate(board[offset:offset + count], offset + 1):
                data += struct.pack("<Q16s", uid, tag.encode("ascii"))
                place = position(board, view, i)
                data += fields(db, view, bucket, uid, keys, place, len(board), (first, second), rs3)
            return 200, bytes(data)

        changes = []
        result = bytearray()
        offset = 0
        while offset < len(body):
            uid, view, n = HEADER.unpack_from(body, offset)
            offset += HEADER.size
            if view not in views or not 1 <= n <= 64:
                return 400, ""
            valid_id = uid >> 56 == 0xFE if view in SQUAD else 0 < uid < 2**63
            if not valid_id:
                return 400, ""
            bucket = period(view, now)
            if action == "stat-read":
                keys = struct.unpack_from("<" + "H" * n, body, offset)
                offset += n * 2
                board = ranking(db, view, bucket, rs3)
                rank = next((i for i, row in enumerate(board, 1) if row[0] == uid), 0)
                record = board[rank - 1][2:] if rank else None
                rank = position(board, view, rank)
                result += fields(db, view, bucket, uid, keys, rank, len(board), record, rs3)
                if len(result) > 8192:
                    return 400, ""
                continue
            if uid != me or view in SQUAD:
                return 403, ""
            for _ in range(n):
                key, kind, raw = FIELD.unpack_from(body, offset)
                offset += FIELD.size
                if key in (65535, 65532):
                    continue  # assigned by the server
                if rs3:
                    if kind != rs3_kind(view, key):
                        return 400, ""
                elif kind not in (1, 2, 3) or not (1 <= key <= 60 or (key == 65534 and kind == 2)):
                    return 400, ""
                value = struct.unpack_from({1: "<i", 2: "<q", 3: "<d"}[kind], raw)[0]
                # Solo stores the completion date as a 64-bit FILETIME alongside
                # its score. Keep it as an integer for exact native round trips.
                timestamp = view in solo and key in (11, 21, 31, 41)
                if timestamp and kind != 2:
                    return 400, ""
                limit = 2**63 - 1 if timestamp else 2**31 - 1
                if not math.isfinite(value) or not 0 <= value <= limit:
                    return 400, ""
                changes.append((me, view, bucket, key, kind, value))
        if not offset:
            return 400, ""
        if action == "stat-write":
            if not changes:
                return 403, ""
            online = {row[1] for row in changes} - set(solo)
            if online:
                listing = db.execute("SELECT info,id FROM matches WHERE owner=? AND expires>? AND substr(id,1,1)=?",
                                     (owner, now, game)).fetchone()
                mode, dedicated = struct.unpack_from("<II", listing[0], 20) if listing else (None, None)
                # The title reports dedicated uptime even before anyone joins.
                # Only the hosting session can post those snapshots.
                if online.intersection((7, 8, 9)):
                    if dedicated != 1 or not online.issubset((7, 8, 9)):
                        return 403, ""
                    if rs3:
                        changes = host_uptime(db, listing[1], changes, now)
                elif mode in (3, 5) and dedicated == 0 and online.issubset((1, 2, 3)):
                    pass  # Live co-op can start with only the host.
                elif not db.execute("""SELECT 1 FROM participation p JOIN matches m ON m.id=p.match AND substr(m.id,1,1)=?
                                       WHERE player=? AND m.expires>?""", (game, me, now)).fetchone():
                    return 403, ""
            db.executemany(f"INSERT OR REPLACE INTO {table} VALUES(?,?,?,?,?,?)", changes)
        return 200, bytes(result)
    except struct.error:
        return 400, ""
