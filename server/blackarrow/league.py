"""Public recruitment and two-captain squad challenges."""
import struct

SCHEMA = """
CREATE TABLE IF NOT EXISTS finalized (challenge INTEGER PRIMARY KEY, finished INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS recruiting (squad INTEGER PRIMARY KEY);
CREATE TABLE IF NOT EXISTS challenges (
    id INTEGER PRIMARY KEY, home INTEGER, away INTEGER, state TEXT,
    home_vote INTEGER, away_vote INTEGER, winner INTEGER, created INTEGER,
    home_name TEXT, away_name TEXT);
"""
ACTIONS = {"event", "directory", "calendar", "recruit", "close-recruiting", "recruiters", "enlist", "challenge",
           "confirm", "withdraw", "claim-win", "concede", "competitions", "members"}


def standing(db, group):
    row = db.execute("""
        WITH results AS (
            SELECT home AS team, winner=home AS won FROM challenges WHERE state='final'
            UNION ALL
            SELECT away, winner=away FROM challenges WHERE state='final'
        ), standings AS (
            SELECT team, SUM(won) AS wins, COUNT(*)-SUM(won) AS losses,
                   RANK() OVER (ORDER BY SUM(won) DESC, COUNT(*)-SUM(won)) AS position
            FROM results JOIN squads ON id=team GROUP BY team
        )
        SELECT position,wins,losses FROM standings WHERE team=?""", (group,)).fetchone()
    return "Your squad #%d   Wins %d   Losses %d" % row if row else "Unranked"


def request(db, action, me, squad, text, now):
    if action == "calendar":
        if not squad:
            return 200, b""
        rows = db.execute("""SELECT id,home_name,away_name,state FROM challenges
                          WHERE ? IN (home,away) AND state != 'cancelled'
                          ORDER BY id DESC LIMIT 25""", (squad[0],))
        return 200, b"".join(struct.pack("<QB39s", code, 2 if state == "final" else 0,
                            f"{home[:15]} vs {away[:15]}".encode()) for code, home, away, state in rows)
    if action in ("directory", "recruiters"):
        rows = db.execute("""SELECT name FROM recruiting JOIN squads ON id=squad
                          ORDER BY name LIMIT 100""")
        return 200, "\n".join(name for name, in rows) or ("" if action == "directory" else "No squads recruiting.")
    if action == "enlist":
        if squad:
            return 409, "Already in a squad."
        row = db.execute("""SELECT squad FROM recruiting JOIN squads ON id=squad WHERE name=?""",
                         (text,)).fetchone()
        if not row:
            return 404, "Squad is not recruiting."
        if db.execute("SELECT COUNT(*) FROM members WHERE squad=?", row).fetchone()[0] >= 100:
            return 409, "Squad full."
        db.execute("INSERT INTO members VALUES(?,?)", (me, row[0]))
        db.execute("DELETE FROM invitations WHERE player=?", (me,))
        return 200, "Joined squad."
    if action == "competitions":
        rows = db.execute("""SELECT id,home_name,away_name,state,
                            CASE winner WHEN home THEN home_name WHEN away THEN away_name END
                            FROM challenges ORDER BY id DESC LIMIT 50""")
        return 200, "\n".join(f"#{i} {a} vs {b}  {state} {winner or ''}" for i, a, b, state, winner in rows) or "No challenges."
    if not squad:
        return 403, "Join a squad first."
    group, name, captain = squad
    if action == "members":
        rows = db.execute("""SELECT player,tag FROM members JOIN accounts ON id=player
                          WHERE squad=? ORDER BY player=? DESC,tag LIMIT 100""", (group, captain))
        return 200, b"".join(struct.pack("<Q16sI", uid, tag.encode(), int(uid == captain)) for uid, tag in rows)
    if captain != me and action != "event":
        return 403, "Captains only."
    if action == "recruit":
        db.execute("INSERT OR IGNORE INTO recruiting VALUES(?)", (group,))
        return 200, "Recruitment open."
    if action == "close-recruiting":
        db.execute("DELETE FROM recruiting WHERE squad=?", (group,))
        return 200, "Recruitment closed."
    if action == "challenge":
        opponent = db.execute("SELECT id,name FROM squads WHERE name=?", (text,)).fetchone()
        if not opponent or group == opponent[0]:
            return 404, "Choose another squad."
        if db.execute("""SELECT 1 FROM challenges WHERE ? IN (home,away) AND ? IN (home,away)
                      AND state IN ('pending','active','disputed')""", (group, opponent[0])).fetchone():
            return 409, "Existing challenge."
        code = db.execute("""INSERT INTO challenges(home,away,state,created,home_name,away_name)
                          VALUES(?,?,'pending',?,?,?)""", (group, opponent[0], now, name, opponent[1])).lastrowid
        return 200, str(code)
    if not text.isdecimal() or len(text) > 18:
        return 400, "Enter challenge number."
    code = int(text)
    row = db.execute("""SELECT home,away,state FROM challenges WHERE id=? AND ? IN (home,away)""",
                     (code, group)).fetchone()
    if not row:
        return 404, "Unknown challenge."
    home, away, state = row
    if action == "event":
        if state == "final":
            winner = db.execute("SELECT CASE winner WHEN home THEN home_name ELSE away_name END "
                                "FROM challenges WHERE id=?", (code,)).fetchone()[0]
            return 200, "Winner " + winner + "\n" + standing(db, group)
        if captain != me:
            return 200, "Challenge " + state + ". Captains manage results."
        return 200, "incoming" if state == "pending" and group == away else state
    if action in ("confirm", "withdraw"):
        if state != "pending" or (action == "confirm" and group != away):
            return 409, "Not an incoming challenge."
        state = "active" if action == "confirm" else "cancelled"
        db.execute("UPDATE challenges SET state=? WHERE id=?", (state, code))
        return 200, state
    if state not in ("active", "disputed"):
        return 409, "Challenge is not active."
    vote = group if action == "claim-win" else (away if group == home else home)
    column = "home_vote" if group == home else "away_vote"
    db.execute(f"UPDATE challenges SET {column}=? WHERE id=?", (vote, code))
    a, b = db.execute("SELECT home_vote,away_vote FROM challenges WHERE id=?", (code,)).fetchone()
    if a and b:
        state = "final" if a == b else "disputed"
        if state == "final":
            db.execute("INSERT INTO finalized VALUES(?,?)", (code, now))
        db.execute("UPDATE challenges SET state=?,winner=? WHERE id=?", (state, a if a == b else None, code))
    return 200, state
