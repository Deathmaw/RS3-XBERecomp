import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

import dedicated


class DedicatedTests(unittest.TestCase):
    def setUp(self):
        root = tempfile.TemporaryDirectory()
        self.addCleanup(root.cleanup)
        self.launch = Path(root.name) / "launch.bin"
        self.saved = Path(root.name) / "dedicated.bin"
        self.exe = Path(root.name) / "BlackArrow.exe"
        page = bytearray(4096)
        page[:8] = bytes.fromhex("0000000037005355")
        page[8:35] = b"\\Device\\CdRom0;default.xbe\0"
        page[1024:1033] = bytes.fromhex("01000000014c010402")
        page[1045:1050] = b"Alpha"
        self.page = bytes(page)
        (self.exe.parent / "settings.toml").write_text('[xbox_live]\nenabled=true\ngamertag="Alpha"\n')

    def test_capture_and_start(self):
        with patch("dedicated.time.sleep", lambda _: self.launch.write_bytes(self.page)):
            dedicated.record(self.launch, self.saved)
        self.assertEqual(self.saved.read_bytes(), self.page)
        with self.assertRaises(FileExistsError):
            dedicated.start(self.exe, 2, self.launch, self.saved)
        self.launch.unlink()
        with patch("dedicated.subprocess.Popen") as run:
            dedicated.start(self.exe, 2, self.launch, self.saved)
            run.assert_called_once_with([str(self.exe), "--instance", "2", "--relaunched"],
                                        cwd=self.exe.parent, env=None)
        self.assertEqual(self.launch.read_bytes(), self.page)

    def supervise(self):
        with patch("dedicated.wait_ready", return_value=b"run"), patch(
                "dedicated.monitor", side_effect=lambda proc, *_: (proc.wait(), False)):
            dedicated.supervise(self.exe, 2, self.launch, self.saved)

    def test_rs3_host_restart(self):
        exe = self.exe.with_name("RainbowSix3.exe")
        page = bytearray(self.page)
        page[4] = 0x13
        page[1031:1033] = bytes.fromhex("f401")
        self.saved.write_bytes(page)
        with self.assertRaises(ValueError):
            dedicated.start(self.exe, 1, self.launch, self.saved)
        with self.assertRaises(ValueError):
            dedicated.account(self.page, exe.stem)
        with patch("dedicated.wait_ready", return_value=b"ready"), patch(
                "dedicated.monitor", side_effect=[(1, True), (0, False)]) as monitor, patch(
                "dedicated.subprocess.Popen") as run:
            dedicated.supervise(exe, 0, self.launch, self.saved)
            self.assertEqual(monitor.call_count, 2)
            self.assertEqual(run.call_args.args[0], [str(exe), "--instance", "0", "--relaunched"])
            self.assertEqual(run.call_args.kwargs["env"]["RS3_DEDICATED_WATCH"], "1")
        self.assertEqual(self.launch.read_bytes(), page)

    def test_loop_and_listing(self):
        p = dedicated.Progress(0)
        self.assertIsNone(p.check((0, 0), 119))
        self.assertIn("not published", p.check((0, 0), 120))
        self.assertIsNone(p.check((3, 1), 121))
        self.assertIsNone(p.check((3, 1), 165))
        self.assertIn("stalled", p.check((3, 1), 166))
        self.assertIsNone(p.check((4, 1), 205))
        self.assertIn("listing", p.check((5, 1), 206))
        self.assertIsNone(p.check((6, 2), 207))

    def test_service_restart(self):
        process = Mock(pid=7)
        process.poll.return_value = None
        timeout = subprocess.TimeoutExpired("game", 5)
        process.wait.side_effect = [timeout, timeout, 1]
        with patch("dedicated.mmap.mmap") as memory, patch("dedicated.health", side_effect=[None, b"new"]):
            memory.return_value.__enter__.return_value = bytes(8)
            self.assertEqual(dedicated.monitor(process, "url", b"old"), (1, True))
        process.terminate.assert_called_once()

    def test_short_outage_does_not_restart_active_lobby(self):
        process = Mock(pid=7)
        timeout = subprocess.TimeoutExpired("game", 5)
        process.wait.side_effect = [timeout, timeout, 0]
        with patch("dedicated.mmap.mmap") as memory, patch("dedicated.health", side_effect=[None, b"same"]):
            memory.return_value.__enter__.return_value = bytes(8)
            self.assertEqual(dedicated.monitor(process, "url", b"same"), (0, False))
        process.terminate.assert_not_called()

    def test_wait_for_backend(self):
        with patch("dedicated.health", side_effect=[None, None, b"ready"]), patch("dedicated.time.sleep") as sleep:
            self.assertEqual(dedicated.wait_ready("url"), b"ready")
            self.assertEqual(sleep.call_count, 2)

    def test_backend_freeze(self):
        stalled, replacement = Mock(), Mock()
        stalled.wait.side_effect = [subprocess.TimeoutExpired("backend", 5), 1]
        replacement.wait.return_value = 0
        with patch("dedicated.subprocess.Popen", side_effect=[stalled, replacement]), \
                patch("dedicated.health", return_value=None), patch("dedicated.time.sleep") as sleep, \
                patch("dedicated.time.monotonic", side_effect=[0, 46, 47, 52]):
            dedicated.watch_backend("accounts.py", [], 30741)
        stalled.terminate.assert_called_once()
        replacement.terminate.assert_not_called()
        sleep.assert_called_once_with(5)

    def test_recovery(self):
        self.saved.write_bytes(self.page)
        with patch("dedicated.subprocess.Popen") as run, patch("dedicated.time.sleep") as sleep:
            run.return_value.wait.side_effect = [0xE0000227, 0]
            self.supervise()
            self.assertEqual(run.call_count, 2)
            self.assertEqual(run.call_args.kwargs["env"]["RS3_DEDICATED_WATCH"], "1")
            sleep.assert_called_once_with(5)

    def test_crash_loop(self):
        self.saved.write_bytes(self.page)
        with patch("dedicated.subprocess.Popen") as run, patch("dedicated.time.sleep") as sleep:
            run.return_value.wait.return_value = 1
            with self.assertRaisesRegex(OSError, "four crashes"):
                self.supervise()
            self.assertEqual([c.args[0] for c in sleep.call_args_list], [5, 10, 20])
            self.assertEqual(run.call_count, 4)
            self.assertFalse(self.launch.exists())

    def test_invalid_or_failed_start(self):
        for data in (bytes(4096), self.page[:-1], self.page.replace(b"Alpha", b" 123 ")):
            with self.assertRaises(ValueError):
                dedicated.account(data)
        self.saved.write_bytes(self.page)
        with self.assertRaises(FileNotFoundError):
            dedicated.start(self.exe, 1, self.launch, self.saved)
        self.assertFalse(self.launch.exists())
