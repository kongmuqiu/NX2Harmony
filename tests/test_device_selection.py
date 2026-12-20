"""No hdc process, phone, local configuration, or SDK is needed."""
from __future__ import annotations

import sys
import threading
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from nx2h import device  # noqa: E402


class FakeHdc(device.Hdc):
    def __init__(self, target="", connected=()):
        self.exe = "mock-hdc"
        self.target = target
        self.server = ""
        self.servers = {"": list(connected)}
        self.commands = []
        self.woken = threading.Event()
        self.dump = "OverrideTimeout=N/A"

    def available(self):
        return True

    def targets(self, timeout=20):
        return self.servers.get(self.server, [])

    def shell(self, cmd, timeout=60):
        self.commands.append((self.target, self.server, cmd))
        if cmd.startswith("hidumper "):
            return self.dump
        if cmd.startswith("power-shell wakeup"):
            self.woken.set()
        return ""

    def run(self, *args, **kwargs):
        raise AssertionError("Unexpected process launch")


class TargetSelection(unittest.TestCase):
    def setUp(self):
        patches = [
            mock.patch.object(device, "_discovered", [0.0]),
            mock.patch.object(device, "hdc_servers", return_value=[]),
            mock.patch.object(device.config, "local", return_value={}),
            mock.patch.object(device.config, "save_local"),
        ]
        for patch in patches:
            patch.start()
            self.addCleanup(patch.stop)

    def test_configured_absent_never_substitutes(self):
        h = FakeHdc("phoneA", ["phoneB"])
        self.assertEqual(h.pick(), "")
        self.assertEqual(h.target, "phoneA")
        self.assertEqual(h._base()[-2:], ["-t", "phoneA"])
        device.config.save_local.assert_not_called()

    def test_picked_phone_stays_pinned_until_reconnect(self):
        h = FakeHdc(connected=["phoneA"])
        self.assertEqual(h.pick(), "phoneA")
        h.servers[""] = ["phoneB"]
        self.assertEqual(h.pick(), "")
        h.servers[""] = ["phoneA", "phoneB"]
        self.assertEqual(h.pick(), "phoneA")

    def test_no_selection_with_multiple_phones(self):
        h = FakeHdc(connected=["phoneA", "phoneB"])
        self.assertEqual(h.pick(), "")
        self.assertEqual(h.target, "")
        device.hdc_servers.assert_not_called()

    def test_discovery_skips_unrelated_server(self):
        device.hdc_servers.return_value = [31001, 31002]
        h = FakeHdc("phoneA")
        h.servers["127.0.0.1:31001"] = ["phoneB"]
        h.servers["127.0.0.1:31002"] = ["phoneB", "phoneA"]
        self.assertEqual(h.pick(), "phoneA")
        self.assertEqual(h.server, "127.0.0.1:31002")
        device.config.save_local.assert_called_once_with(hdc={"server": h.server})

    def test_requested_phone_moved_to_another_server(self):
        device.hdc_servers.return_value = [31002]
        h = FakeHdc("phoneA", ["phoneB"])
        h.servers["127.0.0.1:31002"] = ["phoneA"]
        self.assertEqual(h.pick(), "phoneA")
        self.assertEqual(h.server, "127.0.0.1:31002")

    def test_discovery_does_not_persist_an_unrelated_server(self):
        device.hdc_servers.return_value = [31001]
        h = FakeHdc("phoneA")
        h.servers["127.0.0.1:31001"] = ["phoneB"]
        self.assertEqual(h.pick(), "")
        self.assertEqual((h.server, h.target), ("", "phoneA"))
        device.config.save_local.assert_not_called()

    def test_discovery_recheck_cannot_switch_phones(self):
        device.hdc_servers.return_value = [31001]
        h = FakeHdc()
        with mock.patch.object(h, "targets", side_effect=[[], ["phoneA"], ["phoneB"]]):
            self.assertEqual(h.pick(), "")
        self.assertEqual(h.target, "phoneA")


class TimeoutRestoration(unittest.TestCase):
    def test_unknown_timeout_only_wakes(self):
        for reply in ("", "[Fail] disconnected", "OverrideTimeout=?",
                      "OverrideTimeout=30sec", "PreviousOverrideTimeout=700ms"):
            with self.subTest(reply=reply):
                h = FakeHdc("phoneA")
                h.dump = reply
                report = mock.Mock()
                with h.keep_awake(every=60, report=report):
                    self.assertTrue(h.woken.wait(2))
                self.assertEqual([c for _, _, c in h.commands[1:]], ["power-shell wakeup"])
                report.assert_not_called()

    def test_restore_after_exception_uses_original_server_and_target(self):
        h = FakeHdc("phoneA")
        h.server = "mock-server"
        h.dump = "state\nOverrideTimeout = 72000 ms\n"
        report = mock.Mock()
        with self.assertRaisesRegex(RuntimeError, "test stop"):
            with h.keep_awake(every=60, report=report):
                self.assertTrue(h.woken.wait(2))
                h.server, h.target = "different-server", "phoneB"
                raise RuntimeError("test stop")
        restore = "power-shell timeout -o 72000"
        self.assertEqual(h.commands[-1], ("phoneA", "mock-server", restore))
        self.assertEqual(report.call_args_list, [mock.call(True, restore), mock.call(False, restore)])

    def test_absent_or_own_override_is_reset(self):
        for old in ("N/A", str(device.AWAKE_MS) + "ms", str(device.NEVER_MS) + "ms"):
            with self.subTest(old=old):
                h = FakeHdc("phoneA")
                h.dump = "OverrideTimeout=" + old
                with h.keep_awake(every=60):
                    self.assertTrue(h.woken.wait(2))
                self.assertIn("timeout -o " + str(device.AWAKE_MS), h.commands[1][2])
                self.assertEqual(h.commands[-1][2], "power-shell timeout -r")

    def test_reporting_error_cannot_leave_a_wake_thread(self):
        h = FakeHdc("phoneA")
        report = mock.Mock(side_effect=BrokenPipeError())
        with mock.patch.object(device.threading, "Thread") as thread:
            with self.assertRaises(BrokenPipeError):
                with h.keep_awake(report=report):
                    self.fail("report failed before entering the context")
            thread.return_value.start.assert_not_called()

    def test_no_target_does_nothing(self):
        h = FakeHdc()
        with h.keep_awake():
            pass
        self.assertEqual(h.commands, [])
