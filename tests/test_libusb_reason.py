# SPDX-License-Identifier: GPL-3.0-or-later
"""Offline coverage for macOS libusb failure diagnostics."""

import ctypes
import ctypes.util
import sys
import types
import unittest
from unittest import mock

from diskos_installer import __main__ as cli
from diskos_installer import bundle, flasher, macos_runtime, platform_probe
from diskos_installer.errors import FlashError


VENDOR = "/installer/vendor/macos-arm64"
LIBUSB_PATH = VENDOR + "/lib/libusb-1.0.0.dylib"
LOADER_ERROR = f"dlopen({LIBUSB_PATH}): incompatible platform"
START_ERROR = "PyUSB could not start with macOS libusb"


class LibusbReasonTests(unittest.TestCase):
    def patch(self, obj, name, **kwargs):
        patcher = mock.patch.object(obj, name, **kwargs)
        self.addCleanup(patcher.stop)
        return patcher.start()

    def setUp(self):
        usb = types.ModuleType("usb")
        usb.__path__ = []
        usb.core = types.ModuleType("usb.core")
        usb.core.find = mock.Mock(return_value=[object()])
        usb.backend = types.ModuleType("usb.backend")
        usb.backend.__path__ = []
        libusb = usb.backend.libusb1 = types.ModuleType("usb.backend.libusb1")
        self.get_backend = libusb.get_backend = mock.Mock(return_value=None)
        modules = mock.patch.dict(sys.modules, {
            "usb": usb,
            "usb.core": usb.core,
            "usb.backend": usb.backend,
            "usb.backend.libusb1": libusb,
            "tkinter": types.SimpleNamespace(TkVersion=8.6),
        })
        modules.start()
        self.addCleanup(modules.stop)
        self.patch(platform_probe, "host", return_value=("macos", "arm64"))
        self.patch(platform_probe, "LIBUSB_LOADED", new=None)
        self.patch(platform_probe, "LIBUSB_ERROR", new=None, create=True)
        self.patch(bundle, "vendor_dir", return_value=VENDOR)
        self.patch(macos_runtime, "prepare_tools")
        self.isfile = self.patch(cli.os.path, "isfile", return_value=True)
        self.load = self.patch(ctypes, "CDLL")
        self.lsusb = self.patch(platform_probe, "_maskrom_count_lsusb", return_value=None)

    def test_loader_error_keeps_os_message(self):
        self.load.side_effect = OSError(LOADER_ERROR)
        with self.assertRaises(RuntimeError) as caught:
            platform_probe._bundled_libusb_backend()
        self.assertIn(LOADER_ERROR, str(caught.exception))
        self.load.assert_called_once_with(LIBUSB_PATH)
        self.get_backend.assert_called_once()

    def test_backend_failure_reports_startup_failure(self):
        with self.assertRaises(RuntimeError) as caught:
            platform_probe._bundled_libusb_backend()
        message = str(caught.exception)
        self.assertIn(START_ERROR, message)
        self.assertIn(LIBUSB_PATH, message)
        self.load.assert_called_once_with(LIBUSB_PATH)
        finder = self.get_backend.call_args.kwargs["find_library"]
        self.assertEqual(finder("usb-1.0"), LIBUSB_PATH)

    def test_enumeration_retains_each_failure_and_clears_it_on_success(self):
        for error, reason in ((OSError(LOADER_ERROR), LOADER_ERROR), (None, START_ERROR)):
            with self.subTest(reason=reason):
                self.load.side_effect = error
                self.get_backend.return_value = None
                self.assertEqual(platform_probe.maskrom_count(), -1)
                self.assertIn(reason, platform_probe.LIBUSB_ERROR or "")
                self.lsusb.assert_not_called()

                self.load.reset_mock()
                self.load.side_effect = None
                self.get_backend.return_value = object()
                self.assertEqual(platform_probe.maskrom_count(), 1)
                self.assertIsNone(platform_probe.LIBUSB_ERROR)
                self.assertEqual(platform_probe.LIBUSB_LOADED, LIBUSB_PATH)
                self.load.assert_not_called()

    def test_linux_libusb_failure_uses_successful_lsusb_count(self):
        platform_probe.host.return_value = ("linux", "x86_64")
        self.patch(sys.modules["usb.core"], "find", side_effect=RuntimeError("no backend"))
        self.lsusb.return_value = 1
        self.assertEqual(platform_probe.maskrom_count(), 1)
        self.lsusb.assert_called_once_with()
        self.assertIsNone(platform_probe.LIBUSB_ERROR)

    def test_preflight_e112_contains_wrapped_loader_reason(self):
        self.patch(sys, "frozen", new=True, create=True)
        wrapped = OSError("Failed to load dynlib/dll")
        wrapped.__cause__ = OSError(LOADER_ERROR)
        self.load.side_effect = wrapped
        self.lsusb.return_value = 0
        host_library = self.patch(ctypes.util, "find_library")
        self.patch(platform_probe, "maskrom_access", return_value=("unknown", ""))
        self.patch(flasher.os.path, "exists", return_value=True)
        self.patch(flasher.os.path, "getsize", return_value=flasher.IMG_SIZE)
        self.patch(flasher, "open", new=mock.mock_open(read_data=flasher.SQUASH_MAGIC), create=True)
        self.patch(flasher, "_probe_helpers")
        with self.assertRaises(FlashError) as caught:
            flasher.preflight("image.squashfs", rep=mock.Mock())
        self.assertEqual(caught.exception.code, "E112")
        self.assertIn(LOADER_ERROR, caught.exception.message)
        self.assertIn("flashing stopped", caught.exception.action)
        self.lsusb.assert_not_called()
        host_library.assert_not_called()

    def test_doctor_reports_reason_on_libusb_and_device_lines(self):
        self.load.side_effect = OSError(LOADER_ERROR)
        reason = f"Cannot load macOS libusb: {LOADER_ERROR}"
        self.patch(platform_probe, "distro_name", return_value="macOS")
        self.patch(bundle, "native", return_value=None)
        self.patch(bundle, "data", return_value=None)
        self.patch(cli.state, "state_dir", return_value="test-state")
        self.patch(cli.state, "load", return_value={})
        self.patch(cli.state, "have_stock_image", return_value=False)
        self.patch(cli.imagebuild, "resolve_ota_config", return_value={})
        self.patch(cli.imagebuild, "describe_ota", return_value="OFF")
        ui = self.patch(cli, "ui")

        self.assertEqual(cli.cmd_doctor(None), 1)
        ui.warn.assert_called_once_with(f"device: cannot enumerate USB ({reason})")
        ui.err.assert_any_call(f"libusb     : {reason}")

    def test_frozen_missing_bundle_never_falls_back(self):
        self.patch(sys, "frozen", new=True, create=True)
        host_library = self.patch(ctypes.util, "find_library", return_value="host.dylib")
        self.isfile.return_value = False
        with self.assertRaisesRegex(RuntimeError, "Missing bundled libusb"):
            platform_probe._bundled_libusb_backend()
        host_library.assert_not_called()
        self.load.assert_not_called()
        self.get_backend.assert_not_called()
