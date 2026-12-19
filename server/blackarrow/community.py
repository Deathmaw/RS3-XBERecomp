"""Community data belongs to accounts. Presence belongs to one login."""
import re
import sqlite3

SCHEMA = """
CREATE TABLE IF NOT EXISTS presence (
    session BLOB PRIMARY KEY, state TEXT NOT NULL, until INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS friendships (
    first INTEGER, second INTEGER, sender INTEGER, accepted INTEGER DEFAULT 0,
    PRIMARY KEY(first, second));
CREATE TABLE IF NOT EXISTS messages (
    id INTEGER PRIMARY KEY, sender INTEGER, recipient INTEGER, body TEXT, sent INTEGER);
CREATE INDEX IF NOT EXISTS inbox ON messages(recipient,id);
CREATE TABLE IF NOT EXISTS squads (
    id INTEGER PRIMARY KEY, name TEXT COLLATE NOCASE UNIQUE, captain INTEGER UNIQUE);
CREATE TABLE IF NOT EXISTS members (player INTEGER PRIMARY KEY, squad INTEGER);
CREATE TABLE IF NOT EXISTS invitations (player INTEGER, squad INTEGER, PRIMARY KEY(player,squad));
CREATE TABLE IF NOT EXISTS participation (
    match BLOB, player INTEGER, hosted INTEGER, mode INTEGER, seen INTEGER,
    PRIMARY KEY(match,player));
CREATE INDEX IF NOT EXISTS played ON participation(player,seen);
"""

ACTIONS = {"presence", "friends", "request", "accept", "remove", "message", "inbox",
           "squad", "create", "invite", "join", "leave", "players", "stats"}


def request(db, action, owner, body, now):
    if action not in ACTIONS:
        return 404, ""
    db.execute("BEGIN" if action in ("friends", "players", "inbox", "squad", "stats") else "BEGIN IMMEDIATE")
    row = db.execute("SELECT account FROM sessions WHERE digest=? AND expires>?", (owner, now)).fetchone()
    if not row:
        return 401, "Sign in again."
    me = row[0]
    try:
        text = body.decode("ascii")
    except UnicodeError:
        return 400, "Use plain English characters."
    if action == "presence":
        if text not in ("offline", "online", "playing"):
            return 400, ""
        db.execute("INSERT OR REPLACE INTO presence VALUES(?,?,?)", (owner, text, now + 75))
        return 200, ""
    if action == "friends":
        rows = db.execute("""
            SELECT a.tag,f.sender,f.accepted,
                (SELECT MAX(CASE p.state WHEN 'playing' THEN 2 WHEN 'online' THEN 1 ELSE 0 END)
                 FROM sessions s JOIN presence p ON p.session=s.digest
                 WHERE s.account=a.id AND s.expires>? AND p.until>?)
            FROM friendships f JOIN accounts a ON a.id=CASE WHEN f.first=? THEN f.second ELSE f.first END
            WHERE ? IN (f.first,f.second) ORDER BY f.accepted,a.tag LIMIT 100
        """, (now, now, me, me))
        lines = []
        for tag, sender, accepted, status in rows:
            state = ("Offline", "Online", "Playing")[status or 0] if accepted else (
                "Request sent" if sender == me else "Wants to be friends")
            lines.append(f"{tag}   {state}")
        return 200, "\n".join(lines) or "No friends or pending requests."
    if action == "inbox":
        rows = db.execute("""SELECT tag,datetime(sent,'unixepoch'),body FROM messages
            JOIN accounts ON sender=accounts.id WHERE recipient=? ORDER BY messages.id DESC LIMIT 25""", (me,))
        return 200, "\n\n".join(f"{tag}   {date} UTC\n{msg}" for tag, date, msg in rows) or "Inbox empty."
    if action == "players":
        rows = db.execute("""SELECT a.tag FROM participation x JOIN participation y ON x.match=y.match
            JOIN accounts a ON a.id=y.player WHERE x.player=? AND y.player!=?
            GROUP BY y.player ORDER BY MAX(y.seen) DESC LIMIT 30""", (me, me))
        return 200, "\n".join(r[0] for r in rows) or "No recent players."
    if action == "stats":
        rows = db.execute("""SELECT tag,COUNT(*),SUM(hosted) FROM participation
            JOIN accounts ON player=accounts.id GROUP BY player ORDER BY COUNT(*) DESC,tag LIMIT 50""")
        lines = [f"{rank}.  {tag}    {total} sessions    {hosts} hosted"
                 for rank, (tag, total, hosts) in enumerate(rows, 1)]
        total, hosts = db.execute("SELECT COUNT(*),COALESCE(SUM(hosted),0) FROM participation WHERE player=?",
                                  (me,)).fetchone()
        return 200, f"You    {total} sessions    {hosts} hosted\n\n" + ("\n".join(lines) or "No shared sessions yet.")

    squad = db.execute("""SELECT id,name,captain FROM squads JOIN members ON squad=id
                          WHERE player=?""", (me,)).fetchone()
    if action == "squad":
        if squad:
            rows = db.execute("SELECT player,tag FROM members JOIN accounts ON player=id WHERE squad=? ORDER BY tag",
                              (squad[0],))
            return 200, squad[1] + "\n" + "\n".join(tag + (" (captain)" if uid == squad[2] else "")
                                                     for uid, tag in rows)
        rows = db.execute("SELECT name FROM invitations JOIN squads ON squad=id WHERE player=? LIMIT 50", (me,))
        return 200, "Invitations\n" + ("\n".join(r[0] for r in rows) or "None")
    if action in ("create", "join"):
        if squad:
            return 409, "Leave your current squad first."
        if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9 _-]{2,23}", text) or text.endswith(" "):
            return 400, "Enter a squad name of 3-24 characters."
        if action == "create":
            try:
                group = db.execute("INSERT INTO squads(name,captain) VALUES(?,?)", (text, me)).lastrowid
            except sqlite3.IntegrityError:
                return 409, "Squad name already taken."
        else:
            invitation = db.execute("""SELECT squad FROM invitations JOIN squads ON squad=id
                                      WHERE player=? AND name=?""", (me, text)).fetchone()
            if not invitation:
                return 403, "Invitation required."
            group = invitation[0]
            if db.execute("SELECT COUNT(*) FROM members WHERE squad=?", (group,)).fetchone()[0] >= 100:
                return 409, "Squad full."
        db.execute("INSERT INTO members VALUES(?,?)", (me, group))
        db.execute("DELETE FROM invitations WHERE player=?", (me,))
        return 200, "Joined " + text
    if action == "leave":
        if not squad:
            return 404, "No squad."
        db.execute("DELETE FROM members WHERE player=?", (me,))
        if squad[2] == me:
            other = db.execute("SELECT MIN(player) FROM members WHERE squad=?", (squad[0],)).fetchone()[0]
            if other:
                db.execute("UPDATE squads SET captain=? WHERE id=?", (other, squad[0]))
            else:
                db.execute("DELETE FROM invitations WHERE squad=?", (squad[0],))
                db.execute("DELETE FROM squads WHERE id=?", (squad[0],))
        return 200, "Left squad."

    tag, _, message = text.partition("\n")
    target = db.execute("SELECT id FROM accounts WHERE tag=?", (tag,)).fetchone()
    if not target or target[0] == me:
        return 404, "Enter another player's gamertag."
    other = target[0]
    pair = tuple(sorted((me, other)))
    friend = db.execute("SELECT sender,accepted FROM friendships WHERE first=? AND second=?", pair).fetchone()
    if action == "request":
        if friend:
            return 409, "Already friends or request pending."
        for uid in pair:
            if db.execute("SELECT COUNT(*) FROM friendships WHERE ? IN (first,second)", (uid,)).fetchone()[0] >= 100:
                return 409, "Friend list full (100 including requests)."
        db.execute("INSERT INTO friendships(first,second,sender) VALUES(?,?,?)", (*pair, me))
        return 200, "Request sent."
    if action == "accept":
        if friend != (other, 0):
            return 403, "No incoming request."
        db.execute("UPDATE friendships SET accepted=1 WHERE first=? AND second=?", pair)
        return 200, "Request accepted."
    if action == "remove":
        if not friend:
            return 404, "No friendship or request."
        db.execute("DELETE FROM friendships WHERE first=? AND second=?", pair)
        return 200, "Removed."
    if not friend or not friend[1]:
        return 403, "Only friends can receive messages or invitations."
    if action == "invite":
        if not squad or squad[2] != me:
            return 403, "Only the captain can invite."
        if db.execute("SELECT 1 FROM members WHERE player=?", (other,)).fetchone():
            return 409, "Player already belongs to a squad."
        db.execute("INSERT OR IGNORE INTO invitations VALUES(?,?)", (other, squad[0]))
        return 200, "Invitation sent."
    if not message.strip() or len(message) > 160 or not message.isprintable():
        return 400, "Enter a message of 1-160 printable characters."
    db.execute("INSERT INTO messages(sender,recipient,body,sent) VALUES(?,?,?,?)", (me, other, message, now))
    return 200, "Message sent."
