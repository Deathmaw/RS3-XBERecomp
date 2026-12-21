"""Record a local Rainbow Six 3 or Black Arrow dedicated reboot, then launch it without menu input."""

import argparse
import http.client
import mmap
import struct
import tomllib
import os
from pathlib import Path
import re
import subprocess
import sys
import time


# Title ID and XOnline logon snapshot size from each dedicated reboot.
TITLES = {"BlackArrow": (0x55530037, 0x204), "RainbowSix3": (0x55530013, 0x1F4)}


def account(page, title="BlackArrow"):
    game, size = TITLES[title]
    if (len(page) != 4096 or page[:8] != struct.pack("<II", 0, game)
            or page[8:35] != b"\\Device\\CdRom0;default.xbe\0"
            or page[1024:1033] != struct.pack("<IBHH", 1, 1, 0x14C, size)):
        raise ValueError(f"Expected a {title} Live dedicated restart.")
    name = page[1045:1061].split(b"\0", 1)[0]
    if not re.fullmatch(rb"[A-Za-z][A-Za-z0-9_]{2,14}", name):
        raise ValueError("No saved host gamertag found.")
    return name.decode("ascii")


def record(launch, saved, title="BlackArrow"):
    if launch.exists():
        raise FileExistsError("A restart is already pending. Wait for it to finish.")
    print(f"Waiting for Create Match > Dedicated in {title}. Ctrl+C cancels.", flush=True)
    while True:
        try:
            page = launch.read_bytes()
        except (FileNotFoundError, PermissionError):
            page = b""
        if len(page) >= 4096:
            break
        time.sleep(0.05)
    tag = account(page, title)
    temp = saved.with_suffix(".tmp")
    temp.write_bytes(page)
    temp.replace(saved)
    print(f"Saved the local restart for {tag} in {saved}")


def spawn(exe, instance, launch, page, supervised):
    tag = account(page, exe.stem)
    # Never replace a pending quick reboot. The title consumes this file once.
    with launch.open("xb") as out:
        out.write(page)
    env = dict(os.environ, RS3_DEDICATED_WATCH="1") if supervised else None
    try:
        process = subprocess.Popen([str(exe), "--instance", str(instance), "--relaunched"],
                                   cwd=exe.parent, env=env)
    except OSError:
        if launch.exists() and launch.read_bytes() == page:
            launch.unlink()
        raise
    print(f"Started {exe.stem} for {tag} (PID {process.pid}). Check Create game in the Live log.", flush=True)
    return process


def start(exe, instance, launch, saved):
    return spawn(exe, instance, launch, saved.read_bytes(), False)


def origin(exe, tag):
    folder = exe.parent
    if (folder.parent / "RS3Launcher.exe").is_file():
        folder = folder.parent
    with (folder / "settings.toml").open("rb") as config:
        live = tomllib.load(config).get("xbox_live", {})
    if not live.get("enabled") or live.get("guest") or live.get("gamertag") != tag:
        raise ValueError(f"Enable Live and select the saved account {tag} before starting recovery.")
    server = live.get("server", "http://127.0.0.1:30741")
    if not re.fullmatch(r"https://[A-Za-z0-9.-]+(?::\d+)?|http://127\.0\.0\.1:\d+", server):
        raise ValueError("Expected an HTTPS origin or the local Live service.")
    return server


def health(server):
    scheme, host = server.split("://")
    protocol = http.client.HTTPSConnection if scheme == "https" else http.client.HTTPConnection
    connection = protocol(host, timeout=3)
    try:
        connection.request("GET", "/v1/health")
        response = connection.getresponse()
        if response.status == 200:
            value = response.read(33)
            if re.fullmatch(rb"[a-f0-9]{32}", value):
                return value
    except (OSError, http.client.HTTPException):
        pass
    finally:
        connection.close()
    return None


def wait_ready(server):
    run = health(server)
    if not run:
        print("Waiting for Live HTTP and UDP relay readiness. Check /v1/health.", flush=True)
        while not run:
            time.sleep(5)
            run = health(server)
    return run


class Progress:
    def __init__(self, now):
        self.started = self.tick = self.confirmed = now
        self.last = (0, 0)

    def check(self, counters, now):
        if counters[0] != self.last[0]:
            self.tick = now
        if counters[1] != self.last[1]:
            self.confirmed = now
            if not self.last[1]:
                print("Live lobby publication confirmed.", flush=True)
        self.last = counters
        if not counters[1]:
            if now - self.started >= 120:
                return "Lobby was not published within 120 seconds"
        elif now - self.tick >= 45:
            return "Dedicated game loop stalled for 45 seconds"
        elif now - self.confirmed >= 85:
            return "Live listing has not been confirmed for 85 seconds"
        return None


def monitor(process, server, run):
    progress = Progress(time.monotonic())
    online = True
    with mmap.mmap(-1, 8, tagname=fr"Local\RS3Dedicated-{process.pid}") as counters:
        while True:
            try:
                return process.wait(timeout=5), False
            except subprocess.TimeoutExpired:
                pass
            current = health(server)
            if not current:
                if online:
                    print("Live unavailable. Waiting for the backend to return.", flush=True)
                online = False
                continue
            reason = progress.check(struct.unpack("<II", counters[:]), time.monotonic())
            if current != run:
                reason = "Live backend restarted and cleared its relay rooms"
            if reason:
                if process.poll() is not None:
                    return process.returncode, False
                print(f"{reason}. Relaunching for a fresh sign-in.", flush=True)
                process.terminate()
                return process.wait(timeout=15), current != run or not online
            if not online:
                print("Live is responding again.", flush=True)
            online = True


def supervise(exe, instance, launch, saved):
    page = saved.read_bytes()
    server = origin(exe, account(page, exe.stem))
    failures = []
    while True:
        run = wait_ready(server)
        process = spawn(exe, instance, launch, page, True)
        code, outage = monitor(process, server, run)
        if not code:
            print("Host closed normally. Recovery stopped.", flush=True)
            return
        # An early crash can leave our own unconsumed launch page. Never
        # discard a different reboot request, including a return to menus.
        if launch.exists() and launch.read_bytes() == page:
            launch.unlink()
        if outage:
            continue
        retry(failures, "Host", process.pid, code)


def retry(failures, label, pid, code):
    now = time.monotonic()
    failures[:] = [t for t in failures if now - t < 600]
    print(f"{time.ctime()}  {label} PID {pid} exited with 0x{code & 0xffffffff:08X}.", flush=True)
    if len(failures) >= 3:
        raise OSError("Recovery stopped after four crashes in ten minutes. Check the logs.")
    delay = 5 * 2 ** len(failures)
    failures.append(now)
    print(f"Restarting in {delay} seconds. Ctrl+C cancels recovery.", flush=True)
    time.sleep(delay)


def watch_backend(script, args, port):
    """Supervise only the local service process started by this command."""
    server = f"http://127.0.0.1:{port}"
    failures = []
    while True:
        process = subprocess.Popen([sys.executable, "-B", str(script), *args])
        print(f"Watching Live service PID {process.pid}. Ctrl+C stops the service.", flush=True)
        last = time.monotonic()
        try:
            while True:
                try:
                    code = process.wait(timeout=5)
                    break
                except subprocess.TimeoutExpired:
                    if health(server):
                        last = time.monotonic()
                    elif time.monotonic() - last >= 45:
                        print("Local Live service unresponsive for 45 seconds.", flush=True)
                        process.terminate()
                        code = process.wait(timeout=15)
                        break
        finally:
            if process.poll() is None:
                process.terminate()
                process.wait(timeout=15)
        if code == 0:
            return
        retry(failures, "Live service", process.pid, code)


def watch(exe, instance, launch, saved):
    import msvcrt
    # Windows releases the byte-range lock if this supervisor itself exits.
    with saved.with_suffix(".lock").open("a+b") as lock:
        lock.seek(0)
        try:
            msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
        except OSError as error:
            raise OSError("Another supervisor is already watching this host.") from error
        supervise(exe, instance, launch, saved)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("record", "start", "watch"))
    parser.add_argument("game", type=Path, help="Folder containing RainbowSix3.exe or BlackArrow.exe")
    parser.add_argument("--instance", type=int, default=0, help="Loopback test instance (1-8). Default uses the network adapter.")
    args = parser.parse_args()
    games = [args.game.resolve() / (title + ".exe") for title in TITLES]
    found = [path for path in games if path.is_file()]
    if len(found) != 1 or not 0 <= args.instance <= 8:
        parser.error("Supply one game folder and an instance number from 0 to 8.")
    exe = found[0]
    hdd = exe.parent / ("hdd" if args.instance <= 1 else f"hdd{args.instance}")
    launch, saved = hdd / "launch.bin", hdd / "dedicated.bin"
    try:
        if args.action == "record":
            record(launch, saved, exe.stem)
        elif args.action == "watch":
            watch(exe, args.instance, launch, saved)
        else:
            start(exe, args.instance, launch, saved)
    except KeyboardInterrupt:
        print("Recovery cancelled.")
    except (ValueError, OSError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
