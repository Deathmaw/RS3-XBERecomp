"""Black Arrow stat views. Store numeric title snapshots, never Xbox pointers."""
import datetime
import math
import struct

SCHEMA = """
CREATE TABLE IF NOT EXISTS team_wins (
    player INTEGER, match BLOB, round INTEGER, PRIMARY KEY(player, match, round));
CREATE TABLE IF NOT EXISTS round_wins (
    player INTEGER, match BLOB, wins INTEGER NOT NULL, PRIMARY KEY(player, match));
CREATE TABLE IF NOT EXISTS title_stats (
    player INTEGER, view INTEGER, period TEXT, field INTEGER, kind INTEGER, value NUMERIC,
    PRIMARY KEY(view, period, player, field));
"""
ACTIONS = {"team-win", "round-wins", "record", "board", "stat-read", "stat-write"}
# Match directory game type IDs, distinct from the title's statistic keys.
TEAM_MODES = {7, 9, 10}  # Team Survival, Total Conquest, Retrieval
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


def ranking(db, view, bucket):
    return db.execute("""SELECT player, tag,
        MAX(CASE WHEN field=60 THEN value END) AS rating,
        MAX(CASE WHEN field=25 AND view IN (4,5,6) THEN value END) AS kills
        FROM title_stats JOIN accounts ON accounts.id=player
        WHERE view=? AND period=? GROUP BY player ORDER BY rating DESC,kills DESC,tag""",
                      (view, bucket)).fetchall()


def fields(db, view, bucket, uid, keys, rank, total):
    values = {key: (kind, val) for key, kind, val in db.execute(
        "SELECT field,kind,value FROM title_stats WHERE player=? AND view=? AND period=?",
        (uid, view, bucket))}
    values[65535] = (1, rank)
    values.setdefault(65534, (2, int(values.get(60, (3, 0))[1])))
    values[65532] = (1, total)
    return b"".join(encode(k, values.get(k, (3 if k in (12, 17, 22, 27, 32, 37, 60) else 1, 0))) for k in keys)


def request(db, action, me, body, now):
    try:
        if action in ("round-wins", "team-win"):
            sid, count = struct.unpack("<8sI", body)
            if not 1 <= count <= 10000:
                return 400, ""
            member = db.execute("""SELECT p.mode FROM participation p JOIN matches m ON m.id=p.match
                                   WHERE p.player=? AND p.match=? AND m.expires>?""", (me, sid, now)).fetchone()
            if not member or (member[0] in TEAM_MODES) != (action == "team-win"):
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
            values = dict(db.execute("""SELECT field,value FROM title_stats
                                     WHERE player=? AND view=4 AND period='all'""", (me,)))
            wins = db.execute("SELECT COALESCE(SUM(wins),0) FROM round_wins WHERE player=?", (me,)).fetchone()[0]
            wins += db.execute("SELECT COUNT(*) FROM team_wins WHERE player=?", (me,)).fetchone()[0]
            rank = next((i for i, row in enumerate(ranking(db, 4, "all"), 1) if row[0] == me), None)
            return 200, (f"Adversarial   Rank {rank or '-'}   ELO {int(values.get(60, 0))}\n"
                         f"Kills {values.get(25, 0)}   Deaths {values.get(26, 0)}   Rounds won {wins}")
        if action == "board":
            anchor, start, count, view, n = BOARD.unpack_from(body)
            if not (1 <= count <= 20 and 1 <= n <= 20 and view in range(1, 103)):
                return 400, ""
            keys = struct.unpack("<" + "H" * n, body[BOARD.size:])
            bucket = period(view, now)
            board = ranking(db, view, bucket)
            offset = max(0, start - 1)
            if anchor:
                index = next((i for i, row in enumerate(board) if row[0] == anchor), None)
                if index is None:
                    return 404, ""
                offset = max(0, index - count // 2)
            data = bytearray(struct.pack("<I", len(board)))
            for i, (uid, tag, _, _) in enumerate(board[offset:offset + count], offset + 1):
                data += struct.pack("<Q16s", uid, tag.encode("ascii"))
                data += fields(db, view, bucket, uid, keys, i, len(board))
            return 200, bytes(data)

        changes = []
        result = bytearray()
        offset = 0
        while offset < len(body):
            uid, view, n = HEADER.unpack_from(body, offset)
            offset += HEADER.size
            if not 0 < uid < 2**63 or not 1 <= n <= 64 or view not in (*range(1, 19), 100, 101, 102):
                return 400, ""
            bucket = period(view, now)
            if action == "stat-read":
                keys = struct.unpack_from("<" + "H" * n, body, offset)
                offset += n * 2
                board = ranking(db, view, bucket)
                rank = next((i for i, row in enumerate(board, 1) if row[0] == uid), 0)
                result += fields(db, view, bucket, uid, keys, rank, len(board))
                if len(result) > 8192:
                    return 400, ""
                continue
            if uid != me or view > 6:
                return 403, ""
            for _ in range(n):
                key, kind, raw = FIELD.unpack_from(body, offset)
                offset += FIELD.size
                if key in (65535, 65532):
                    continue  # assigned by the server
                if kind not in (1, 2, 3) or not (1 <= key <= 60 or (key == 65534 and kind == 2)):
                    return 400, ""
                value = struct.unpack_from({1: "<i", 2: "<q", 3: "<d"}[kind], raw)[0]
                if not math.isfinite(value) or not 0 <= value <= 2**31 - 1:
                    return 400, ""
                changes.append((me, view, bucket, key, kind, value))
        if not offset:
            return 400, ""
        if action == "stat-write":
            # A session by itself never awards kills or a win. Require shared
            # relay traffic and the game's explicit end-of-round snapshot.
            if not changes or not db.execute("""SELECT 1 FROM participation p
                JOIN matches m ON m.id=p.match WHERE player=? AND m.expires>?""", (me, now)).fetchone():
                return 403, ""
            db.executemany("INSERT OR REPLACE INTO title_stats VALUES(?,?,?,?,?,?)", changes)
        return 200, bytes(result)
    except struct.error:
        return 400, ""
