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

    def test_multiple_connections_do_not_become_an_offline_badge(self):
        from nx2h import core
        h = FakeHdc(connected=["cable", "127.0.0.1:31002"])
        with mock.patch.object(core, "Hdc", return_value=h):
            self.assertEqual(core.phone_status(), (False, device.MULTIPLE_TARGETS))
            self.assertEqual(h.target, "")
            self.assertFalse(h.commands)
            h.servers[""] = []
            self.assertEqual(core.phone_status(), (False, ""))
        h.servers[""] = ["cable"]
        self.assertEqual(h.pick(), "cable")
        self.assertEqual(h.selection_issue, "")

    def test_discovery_reports_ambiguity_without_selecting_a_server(self):
        h = FakeHdc()
        device.hdc_servers.return_value = [31002]
        h.servers["127.0.0.1:31002"] = ["cable", "second"]
        self.assertEqual(h.pick(), "")
        self.assertEqual(h.selection_issue, device.MULTIPLE_TARGETS)
        self.assertEqual((h.server, h.target), ("", ""))
        device.config.save_local.assert_not_called()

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


class WifiSession(unittest.TestCase):
    """Every endpoint is synthetic. No hdc server, network or phone is used."""
    host = "127.0.0.1:31001"
    other = "127.0.0.1:31002"

    def setUp(self):
        from nx2h import core
        self.core = core
        for patch in (mock.patch.dict(device._wifi_deadlines, {}, clear=True),
                      mock.patch.dict(core._phone_names, {}, clear=True),
                      mock.patch.dict(device.os.environ, {device.WIFI_ENV: "", device.USB_ENV: ""}),
                      mock.patch.object(device.config, "local", return_value={}),
                      mock.patch.object(device.config, "save_local"),
                      mock.patch.object(device, "_backend_env", return_value={})):
            patch.start()
            self.addCleanup(patch.stop)

    def session(self):
        h = FakeHdc(self.host)
        h.wifi = self.host
        h.handshake = "NX2H_CONNECTED"
        shell = h.shell

        def answer(command, timeout=60):
            response = shell(command, timeout)
            if command == "echo NX2H_CONNECTED":
                return h.handshake
            return response

        h.shell = answer
        h.run = mock.Mock(return_value="[Info] connect OK")
        return h

    def test_accept_one_endpoint(self):
        self.assertEqual(device.wifi_endpoint("  " + self.host.replace(":", "：") + "  "), self.host)
        for v in (None, "", "phoneA", "::1:123", "-t", self.host + " -r", self.host + "\nhelp",
                  self.host + ":1", self.host + "0", self.host.rsplit(":", 1)[0] + ":0"):
            with self.subTest(v=v):
                self.assertFalse(device.wifi_endpoint(v))
                self.assertRaises(ValueError, self.core.connect_wifi, v)

    def test_ack_without_visible_target_fails_and_backs_off(self):
        h = self.session()
        h.servers[""] = ["cable", self.other]
        with mock.patch.object(device, "hdc_servers", side_effect=AssertionError("discovery")):
            self.assertFalse(h.pick())
            self.assertFalse(h.pick())
        h.run.assert_called_once_with("tconn", self.host, timeout=5, with_target=False)
        self.assertFalse(h.commands)
        self.assertEqual(h.target, self.host)
        device.config.save_local.assert_not_called()

    def test_recheck_selected_server_and_ping(self):
        h = self.session()
        h.server = "local-test"
        h.servers[h.server] = [self.other]

        def show(*args, **kwargs):
            h.servers[h.server].append(self.host)
            return "already connected"

        h.run.side_effect = show
        self.assertEqual(h.pick(), self.host)
        self.assertEqual(h.pick(), self.host)
        self.assertEqual(h.run.call_count, 1)
        self.assertEqual(h.commands[-1], (self.host, "local-test", "echo NX2H_CONNECTED"))
        h.handshake = "[Fail] device offline"
        self.assertFalse(h.pick())
        self.assertEqual(h.target, self.host)

    def test_authentication_failure_suppresses_automatic_retries(self):
        h = self.session()
        h.run.return_value = "[Fail] Unauthorized"
        self.assertFalse(h.pick())
        with mock.patch.object(device.time, "monotonic", return_value=1e10):
            self.assertFalse(h.pick())
            self.assertEqual(h.run.call_count, 1)
            self.assertFalse(h.connect_wifi(manual=True))
            self.assertEqual(h.run.call_count, 2)

    def test_missing_tool_and_invalid_endpoint_do_not_launch_a_process(self):
        h = self.session()
        with mock.patch.object(h, "available", return_value=False):
            self.assertFalse(h.pick())
        h.wifi = h.target = "--flag"
        self.assertFalse(h.pick())
        h.run.assert_not_called()

    def test_reconnect_does_not_replay_an_install(self):
        h = self.session()
        h.run.return_value = "[Fail] lost"
        self.assertIn("lost", h.install(Path("test.hap")))
        h.run.assert_called_once_with("install", "-r", "test.hap", timeout=600)

    def test_wake_skips_wrong_target_and_restores_only_the_selected_one(self):
        h = self.session()
        h.servers[""] = [self.other]
        tried = threading.Event()

        def offline(*args, **kwargs):
            tried.set()
            return "[Fail] offline"

        h.run.side_effect = offline
        with h.keep_awake(every=60):
            self.assertTrue(tried.wait(2))
        self.assertFalse(h.woken.is_set())
        self.assertTrue(all(c[0] == self.host for c in h.commands))
        self.assertEqual(h.commands[-1][2], "power-shell timeout -r")

    def test_wake_resumes_after_reconnect(self):
        h = self.session()
        h.servers[""] = [self.other]

        def success(*args, **kwargs):
            h.servers[""].append(self.host)
            return "OK"

        h.run.side_effect = success
        with h.keep_awake(every=60):
            self.assertTrue(h.woken.wait(2))
        self.assertEqual(h.run.call_count, 1)
        self.assertTrue(all(t == self.host for t, _, _ in h.commands))

    def test_selection_is_process_only_and_does_not_replace_prior_config(self):
        device.config.local.return_value = {"hdc": {"exe": "mock", "target": "cable"}}
        self.core.choose_wifi(self.host)
        self.assertEqual(device.Hdc().target, self.host)
        self.core.choose_wifi("")
        self.assertEqual(device.Hdc().target, "cable")
        self.assertFalse(self.core.wifi_choice())
        device.config.save_local.assert_not_called()

    def test_failed_manual_attempt_preserves_active_choice(self):
        self.core.choose_wifi(self.other)
        h = self.session()
        with mock.patch.object(self.core, "Hdc", return_value=h):
            self.assertRaises(RuntimeError, self.core.connect_wifi, self.host)
        self.assertEqual(self.core.wifi_choice(), self.other)
        device.config.save_local.assert_not_called()

    def test_manual_usb_ignores_tcp_and_stale_rows_and_checks_shell(self):
        device.config.local.return_value = {"hdc": {"exe": "mock-hdc"}}
        h = self.session()
        h.run.return_value = (self.host + " TCP Connected host hdc\n"
                              "old USB Offline host hdc\nusb1 USB Connected host hdc\n"
                              "usb2 USB Unauthorized host hdc\n")
        self.core.choose_wifi(self.host)
        with mock.patch.object(self.core, "Hdc", return_value=h):
            candidate = self.core.connect_usb()
        self.assertEqual(candidate, "usb1")
        self.assertEqual(self.core.wifi_choice(), self.host)
        h.run.assert_called_once_with("list", "targets", "-v", timeout=6, with_target=False)
        self.assertEqual(h.commands, [("usb1", "", "echo NX2H_CONNECTED")])
        self.core.choose_usb(candidate)
        self.assertTrue(self.core.manual_connection())
        self.assertEqual(self.core.wifi_choice(), "")
        self.assertEqual(device.Hdc().target, "usb1")
        self.core.choose_wifi(self.other)
        self.assertEqual(device.Hdc().target, self.other)
        self.assertNotIn(device.USB_ENV, device.os.environ)
        device.config.save_local.assert_not_called()

    def test_failed_usb_selection_keeps_wireless_choice(self):
        self.core.choose_wifi(self.host)
        for output in ("", "usb1 USB Ready", "usb2 USB Unauthorized", "usb2 USB Offline",
                       "key USB Connected\nnext USB Connected", "a TCP Connected",
                       "-flag USB Connected", "127.0.0.1:31002 USB Connected"):
            h = self.session()
            h.run.return_value = output
            with self.subTest(rows=output), mock.patch.object(self.core, "Hdc", return_value=h):
                self.assertRaises(RuntimeError, self.core.connect_usb)
                self.assertFalse(h.commands)
        h = self.session()
        h.run.return_value = "usb2 USB Connected"
        h.handshake = "unauthorized"
        with mock.patch.object(self.core, "Hdc", return_value=h):
            self.assertRaises(RuntimeError, self.core.connect_usb)
        self.assertEqual(self.core.wifi_choice(), self.host)
        self.assertRaises(ValueError, self.core.choose_usb, self.host)
        self.assertEqual(self.core.wifi_choice(), self.host)

    def test_usb_is_session_only_and_pinned_after_disconnect(self):
        device.config.local.return_value = {"hdc": {"target": "prior", "exe": "mock-hdc"}}
        self.core.choose_usb("cable")
        h = device.Hdc()
        with mock.patch.object(h, "targets", return_value=["other"]), mock.patch.object(h, "discover", return_value=""):
            self.assertEqual(h.pick(), "")
            self.assertEqual(h.target, "cable")
        self.core.choose_wifi("")
        self.assertFalse(self.core.manual_connection())
        self.assertEqual(device.Hdc().target, "prior")
        device.config.save_local.assert_not_called()

    def test_transport_label_and_disconnect_clear_cached_name(self):
        h = self.session()
        h.servers[""] = [self.host]
        h.model = mock.Mock(return_value="model")
        with mock.patch.object(self.core, "Hdc", return_value=h):
            self.assertEqual(self.core.phone_status(), (True, "网络 · model"))
            self.assertEqual(self.core.phone_status(), (True, "网络 · model"))
            h.model.assert_called_once()
            h.servers[""] = []
            self.assertEqual(self.core.phone_status(), (False, ""))
            h.model.return_value = "new"
            h.servers[""] = [self.host]
            self.assertEqual(self.core.phone_status(), (True, "网络 · new"))
        self.assertEqual(device.phone_detail("cable", "model"), "USB · model")
        self.assertNotIn(self.host, device.phone_detail(self.host, ""))
