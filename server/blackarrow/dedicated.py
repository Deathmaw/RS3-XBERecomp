"""Record a local Black Arrow dedicated reboot, then launch it without menu input."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import time


def account(page):
    # Black Arrow title ID, dedicated launch flags and our XOnline logon marker.
    if (len(page) != 4096 or page[:8] != bytes.fromhex("0000000037005355")
            or page[8:35] != b"\\Device\\CdRom0;default.xbe\0"
            or page[1024:1033] != bytes.fromhex("01000000014c010402")):
        raise ValueError("Expected a Black Arrow Live dedicated restart.")
    name = page[1045:1061].split(b"\0", 1)[0]
    if not re.fullmatch(rb"[A-Za-z][A-Za-z0-9_]{2,14}", name):
        raise ValueError("No saved host gamertag found.")
    return name.decode("ascii")


def record(launch, saved):
    if launch.exists():
        raise FileExistsError("A restart is already pending. Wait for it to finish.")
    print("Waiting for Create Match > Dedicated in Black Arrow. Ctrl+C cancels.", flush=True)
    while True:
        try:
            page = launch.read_bytes()
        except (FileNotFoundError, PermissionError):
            page = b""
        if len(page) >= 4096:
            break
        time.sleep(0.05)
    tag = account(page)
    temp = saved.with_suffix(".tmp")
    temp.write_bytes(page)
    temp.replace(saved)
    print(f"Saved the local restart for {tag} in {saved}")


def spawn(exe, instance, launch, page, supervised):
    tag = account(page)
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
    print(f"Started Black Arrow for {tag} (PID {process.pid}). Check Create game in the Live log.", flush=True)
    return process


def start(exe, instance, launch, saved):
    return spawn(exe, instance, launch, saved.read_bytes(), False)


def supervise(exe, instance, launch, saved):
    page = saved.read_bytes()
    failures = []
    while True:
        process = spawn(exe, instance, launch, page, True)
        code = process.wait()
        if not code:
            print("Host closed normally. Recovery stopped.", flush=True)
            return
        # An early crash can leave our own unconsumed launch page. Never
        # discard a different reboot request, including a return to menus.
        if launch.exists() and launch.read_bytes() == page:
            launch.unlink()
        now = time.monotonic()
        failures = [t for t in failures if now - t < 600]
        print(f"{time.ctime()}  Host PID {process.pid} exited with 0x{code & 0xffffffff:08X}.", flush=True)
        if len(failures) >= 3:
            raise OSError("Recovery stopped after four crashes in ten minutes. Check logs and CrashDumps.")
        delay = 5 * 2 ** len(failures)
        failures.append(now)
        print(f"Restarting in {delay} seconds. Ctrl+C cancels recovery.", flush=True)
        time.sleep(delay)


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
    parser.add_argument("game", type=Path, help="Folder containing BlackArrow.exe")
    parser.add_argument("--instance", type=int, default=1)
    args = parser.parse_args()
    exe = args.game.resolve() / "BlackArrow.exe"
    if not exe.is_file() or args.instance < 1:
        parser.error("Supply a Black Arrow game folder and a positive instance number.")
    hdd = exe.parent / ("hdd" if args.instance == 1 else f"hdd{args.instance}")
    launch, saved = hdd / "launch.bin", hdd / "dedicated.bin"
    try:
        if args.action == "record":
            record(launch, saved)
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
