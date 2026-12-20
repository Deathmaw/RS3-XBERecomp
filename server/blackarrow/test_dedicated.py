import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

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

    def test_recovery(self):
        self.saved.write_bytes(self.page)
        with patch("dedicated.subprocess.Popen") as run, patch("dedicated.time.sleep") as sleep:
            run.return_value.wait.side_effect = [0xE0000227, 0]
            dedicated.supervise(self.exe, 2, self.launch, self.saved)
            self.assertEqual(run.call_count, 2)
            self.assertEqual(run.call_args.kwargs["env"]["RS3_DEDICATED_WATCH"], "1")
            sleep.assert_called_once_with(5)

    def test_crash_loop(self):
        self.saved.write_bytes(self.page)
        with patch("dedicated.subprocess.Popen") as run, patch("dedicated.time.sleep") as sleep:
            run.return_value.wait.return_value = 1
            with self.assertRaisesRegex(OSError, "four crashes"):
                dedicated.supervise(self.exe, 2, self.launch, self.saved)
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
