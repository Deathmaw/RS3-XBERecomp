"""Community data belongs to accounts. Presence belongs to one login."""
import league
import title_stats
import struct
import re
import sqlite3

SCHEMA = league.SCHEMA + title_stats.SCHEMA + """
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
CREATE TABLE IF NOT EXISTS squad_logos (
    squad INTEGER PRIMARY KEY, choices BLOB NOT NULL);
CREATE TABLE IF NOT EXISTS squad_profiles (
    squad INTEGER PRIMARY KEY, tag TEXT, motto TEXT, description TEXT, url TEXT, language INTEGER);
CREATE TABLE IF NOT EXISTS members (player INTEGER PRIMARY KEY, squad INTEGER);
CREATE TABLE IF NOT EXISTS invitations (player INTEGER, squad INTEGER, PRIMARY KEY(player,squad));
CREATE TABLE IF NOT EXISTS participation (
    match BLOB, player INTEGER, hosted INTEGER, mode INTEGER, seen INTEGER,
    PRIMARY KEY(match,player));
CREATE INDEX IF NOT EXISTS played ON participation(player,seen);
"""

RS3_ACTIONS = {"rs3/" + name for name in ("stat-read", "stat-write", "board", "stats", "record", "round-wins", "team-win")}
ACTIONS = RS3_ACTIONS | league.ACTIONS | title_stats.ACTIONS | {"create-profile", "edit-profile", "team-profile", "teams", "recent", "create-team", "mail", "roster", "request-id", "accept-id", "remove-id", "presence", "friends", "request", "accept", "remove", "message", "inbox",
           "squad", "create", "invite", "join", "leave", "players", "stats"}


def request(db, action, owner, body, now):
    if action not in ACTIONS:
        return 404, ""
    rs3 = action in RS3_ACTIONS
    action = action.removeprefix("rs3/")
    reads = {"roster", "friends", "players", "inbox", "squad", "stats", "teams", "recent", "mail",
             "record", "board", "stat-read", "team-profile", "directory", "recruiters", "members", "calendar", "event", "competitions"}
    db.execute("BEGIN" if action in reads else "BEGIN IMMEDIATE")
    row = db.execute("""SELECT account,length(verifier)=0 FROM sessions JOIN accounts ON id=account
                        WHERE digest=? AND expires>?""", (owner, now)).fetchone()
    if not row:
        return 401, "Sign in again."
    me, guest = row
    if guest:
        # The title starts these services on sign-in and submits a snapshot
        # after every game. Acknowledge without creating a player history.
        if action in {"stat-write", "team-win", "round-wins", "teams", "team-profile", "roster", "mail", "recent", "calendar"}:
            return 200, b""
        if action not in {"stat-read", "board", "presence", "directory", "competitions", "recruiters"}:
            return 403, "Sign in with a saved account to use this feature."
    if action in title_stats.ACTIONS:
        return title_stats.request(db, action, me, body, now, owner, rs3)
    try:
        text = body.decode("ascii")
    except UnicodeError:
        return 400, "Use plain English characters."
    if action == "presence":
        if text not in ("offline", "online", "playing"):
            return 400, ""
        db.execute("INSERT OR REPLACE INTO presence VALUES(?,?,?)", (owner, text, now + 75))
        return 200, ""
    if action in ("friends", "roster"):
        rows = db.execute("""
            SELECT a.id,a.tag,f.sender,f.accepted,
                (SELECT MAX(CASE p.state WHEN 'playing' THEN 2 WHEN 'online' THEN 1 ELSE 0 END)
                 FROM sessions s JOIN presence p ON p.session=s.digest
                 WHERE s.account=a.id AND s.expires>? AND p.until>?)
            FROM friendships f JOIN accounts a ON a.id=CASE WHEN f.first=? THEN f.second ELSE f.first END
            WHERE ? IN (f.first,f.second) ORDER BY f.accepted,a.tag LIMIT 100
        """, (now, now, me, me))
        lines = []
        if action == "roster":
            # XUID, ASCII gamertag, presence or invitation state.
            return 200, b"".join(struct.pack("<Q16sI", uid, tag.encode("ascii"),
                (0, 1, 3)[status or 0] if accepted else (0x40000000 if sender == me else 0x80000000))
                for uid, tag, sender, accepted, status in rows)
        for _, tag, sender, accepted, status in rows:
            state = ("Offline", "Online", "Playing")[status or 0] if accepted else (
                "Request sent" if sender == me else "Wants to be friends")
            lines.append(f"{tag}   {state}")
        return 200, "\n".join(lines) or "No friends or pending requests."
    if action == "mail":
        rows = db.execute("""SELECT sender,tag,m.id,sent,body FROM messages m
            JOIN accounts ON sender=accounts.id WHERE recipient=? ORDER BY m.id DESC LIMIT 25""", (me,))
        return 200, b"".join(struct.pack("<Q16sII161s", uid, tag.encode(), mid, sent, msg.encode())
                              for uid, tag, mid, sent, msg in rows)
    if action == "inbox":
        rows = db.execute("""SELECT tag,datetime(sent,'unixepoch'),body FROM messages
            JOIN accounts ON sender=accounts.id WHERE recipient=? ORDER BY messages.id DESC LIMIT 25""", (me,))
        return 200, "\n\n".join(f"{tag}   {date} UTC\n{msg}" for tag, date, msg in rows) or "Inbox empty."
    if action in ("recent", "players"):
        rows = db.execute("""SELECT a.id,a.tag FROM participation x JOIN participation y ON x.match=y.match
            JOIN accounts a ON a.id=y.player WHERE x.player=? AND y.player!=?
            GROUP BY y.player ORDER BY MAX(y.seen) DESC LIMIT 30""", (me, me))
        if action == "recent":
            return 200, b"".join(struct.pack("<Q16s", uid, tag.encode()) for uid, tag in rows)
        return 200, "\n".join(r[1] for r in rows) or "No recent players."
    if action == "stats":
        game = b"\x81" if rs3 else b"\x80"
        rows = db.execute("""SELECT tag,COUNT(*),SUM(hosted) FROM participation
            JOIN accounts ON player=accounts.id WHERE substr(match,1,1)=?
            GROUP BY player ORDER BY COUNT(*) DESC,tag LIMIT 50""", (game,))
        lines = [f"{rank}.  {tag}    {total} sessions    {hosts} hosted"
                 for rank, (tag, total, hosts) in enumerate(rows, 1)]
        total, hosts = db.execute("SELECT COUNT(*),COALESCE(SUM(hosted),0) FROM participation WHERE player=? AND substr(match,1,1)=?",
                                  (me, game)).fetchone()
        summary = ""
        if rs3:
            summary = title_stats.adversarial_record(db, me, rs3) + "\n\n"
        return 200, summary + f"You    {total} sessions    {hosts} hosted\n\n" + ("\n".join(lines) or "No shared sessions yet.")

    squad = db.execute("""SELECT id,name,captain FROM squads JOIN members ON squad=id
                          WHERE player=?""", (me,)).fetchone()
    if action in league.ACTIONS:
        return league.request(db, action, me, squad, text, now)
    if action in ("teams", "team-profile"):
        if not squad:
            return 200, b""
        size = db.execute("SELECT COUNT(*) FROM members WHERE squad=?", (squad[0],)).fetchone()[0]
        data = struct.pack("<Q24sII", 0xFE00000000000000 | squad[0], squad[1].encode(),
                           1 if me == squad[2] else 0, size)
        if action == "team-profile":
            profile = db.execute("SELECT tag,motto,description,url,language FROM squad_profiles WHERE squad=?",
                                 (squad[0],)).fetchone()
            if profile:
                data += struct.pack("<9s256s256s256sB", *(s.encode() for s in profile[:4]), profile[4])
                if text == "logo":
                    logo = db.execute("SELECT choices FROM squad_logos WHERE squad=?", (squad[0],)).fetchone()
                    if logo:
                        data += logo[0]
        return 200, data
    if action == "squad":
        if squad:
            rows = db.execute("SELECT player,tag FROM members JOIN accounts ON player=id WHERE squad=? ORDER BY tag",
                              (squad[0],))
            return 200, squad[1] + "\n" + "\n".join(tag + (" (captain)" if uid == squad[2] else "")
                                                     for uid, tag in rows)
        rows = db.execute("SELECT name FROM invitations JOIN squads ON squad=id WHERE player=? LIMIT 50", (me,))
        return 200, "Invitations\n" + ("\n".join(r[0] for r in rows) or "None")
    profile = logo = None
    if action in ("create-profile", "edit-profile"):
        fields = text.split("\n")
        if (len(fields) not in (6, 7) or fields[5] not in ("0", "1", "2", "3", "4")
                or len(fields[0]) > 15 or len(fields[1]) > 8
                or any(len(x) > 255 or (x and not x.isprintable()) for x in fields)):
            return 400, "Invalid squad details."
        if len(fields) == 7:
            if len(fields[1]) > 4 or not re.fullmatch("[0-9a-fA-F]{12}", fields[6]):
                return 400, "Invalid logo or tag."
            logo = bytes.fromhex(fields[6])
            if any(index > limit for index, limit in zip(logo, (11, 20, 21, 20, 60, 20))):
                return 400, "Invalid logo choice."
        text = fields[0]
        profile = (*fields[1:5], int(fields[5]))
        if action == "edit-profile":
            if not squad or squad[2] != me:
                return 403, "Only the captain can edit the squad."
            if text != squad[1][:15]:
                return 409, "Squad name cannot be changed."
            db.execute("INSERT OR REPLACE INTO squad_profiles VALUES(?,?,?,?,?,?)", (squad[0], *profile))
            if logo is not None:
                db.execute("INSERT OR REPLACE INTO squad_logos VALUES(?,?)", (squad[0], logo))
            return 200, "Squad details saved."
        action = "create"
    if action in ("create", "create-team", "join"):
        if squad:
            return 409, "Leave your current squad first."
        if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9 _-]{2,23}", text) or text.endswith(" "):
            return 400, "Enter a squad name of 3-24 characters."
        if action in ("create", "create-team"):
            try:
                group = db.execute("""INSERT INTO squads(id,name,captain)
                    SELECT COALESCE(MAX(id),0)+1,?,? FROM (
                        SELECT id FROM squads UNION ALL SELECT home FROM challenges UNION ALL SELECT away FROM challenges
                    )""", (text, me)).lastrowid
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
        if profile:
            db.execute("INSERT INTO squad_profiles VALUES(?,?,?,?,?,?)", (group, *profile))
        if logo is not None:
            db.execute("INSERT INTO squad_logos VALUES(?,?)", (group, logo))
        if action == "create-team":
            return 200, struct.pack("<Q24sII", 0xFE00000000000000 | group, text.encode(), 1, 1)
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
                db.execute("DELETE FROM recruiting WHERE squad=?", (squad[0],))
                db.execute("""UPDATE challenges SET state='cancelled' WHERE ? IN (home,away)
                              AND state NOT IN ('final','cancelled')""", (squad[0],))
                db.execute("DELETE FROM squad_logos WHERE squad=?", (squad[0],))
                db.execute("DELETE FROM squad_profiles WHERE squad=?", (squad[0],))
                db.execute("DELETE FROM squads WHERE id=?", (squad[0],))
        return 200, "Left squad."

    tag, _, message = text.partition("\n")
    if action.endswith("-id"):
        if not re.fullmatch("[0-9]{1,19}", text) or int(text) >= 2**63:
            return 400, ""
        action = action[:-3]
        target = db.execute("SELECT id FROM accounts WHERE length(verifier)>0 AND id=?", (int(text),)).fetchone()
    else:
        target = db.execute("SELECT id FROM accounts WHERE length(verifier)>0 AND tag=?", (tag,)).fetchone()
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
