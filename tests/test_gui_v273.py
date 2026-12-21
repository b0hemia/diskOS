# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 diskOS contributors
"""GUI V2.73: the existing firmware dropdown gains V2.73, fed by FiiO's OTA set (never a ZIP). Fake seams; no network."""
import os
import sys
import unittest
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.dirname(__file__))
from diskos_installer import firmware_resolve as fr, gui  # noqa: E402
import test_gui_firmware as tgf  # noqa: E402

REF = "/cache/SNOWSKY_DISC_update_20260909_v257.zip"
V273ZIP = "/fixtures/SNOWSKY_DISC_update_20261216_v273.zip"

class V273(unittest.TestCase):
    _app, pump, texts, click, row = (tgf.FirmwareFlow._app, tgf.FirmwareFlow.pump, tgf.FirmwareFlow.texts,
                                     tgf.FirmwareFlow.click, tgf.FirmwareFlow.row)

    def _pick(self, label):
        self.app.fw_ver_var.set(label)
        self.app._fw_dropdown()

    def _launched(self, mode):
        app = self.app
        seen = []
        with mock.patch.object(gui.service, "do_install", side_effect=lambda p, r, c: seen.append(dict(p)) or {}), \
                mock.patch.object(gui.service, "do_restore", side_effect=lambda p, r, c: seen.append(dict(p)) or {}):
            app._on_action()
            if app._fw_busy or app.state != gui.RUNNING:
                return None
            self.pump(lambda: seen, "launch")
        return seen[0]

    def _ready(self):
        app = self.app
        self._pick("V2.73")
        with mock.patch.object(app, "_ota_fetch", return_value="d"):
            app.fw_get.invoke()
            self.pump(lambda: not app._fw_busy)

    def test_dropdown_lists_v273_and_keeps_v257_preselected(self):
        app = self._app()
        self.assertEqual(list(app.fw_combo.cget("values"))[:2], ["V2.57", "V2.73"])
        self.assertEqual(app.fw_ver_var.get(), "V2.57")
        self.assertNotIn("latest", " ".join(app.fw_combo.cget("values")))

    def test_selecting_v273_shows_the_help_line(self):
        self._app()
        self._pick("V2.73")
        self.assertEqual(self.texts(), ["Downloads FiiO V2.73 from FiiO. Internet is needed the first time. "
                                        "A V2.57 or V2.73 ZIP may also be needed to check recovery."])

    def test_get_firmware_uses_the_ota_path_never_the_zip_catalogue(self):
        app = self._app()
        self._pick("V2.73")
        seen = []

        def fetch(progress, cancel):
            seen.append(cancel)
            progress(5 * 10 ** 6, 10 ** 7)
            return "dir"
        with mock.patch.object(app, "_ota_fetch", side_effect=fetch):
            app.fw_get.invoke()
            self.pump(lambda: not app._fw_busy)
        self.assertEqual(len(seen), 1)
        self.assertEqual(self.fake.calls, [])
        self.assertIsNone(self.fake.cb)                      # resolve_firmware (ZIP catalogue) never ran
        self.assertEqual(app._fw_verified, gui.OTA_READY)
        self.assertEqual(app.fw_var.get(), "")
        self.assertTrue(self.row()["ok"])
        self.assertIn("FiiO V2.73 firmware verified.", self.texts())

    def test_ota_failure_offers_retry_and_not_found_in_downloads(self):
        app = self._app()
        self._pick("V2.73")
        with mock.patch.object(app, "_ota_fetch", side_effect=gui.firmware_resolve.FirmwareResolveError("no route")):
            app.fw_get.invoke()
            self.pump(lambda: not app._fw_busy)
        self.assertIn("Retry", self.texts())
        self.assertNotIn("Check Downloads", self.texts())
        self.assertFalse(self.row()["ok"])

    def test_zip_entry_and_browse_are_shown_for_every_version(self):
        app = self._app()
        mapped = lambda: (bool(app.fw_entry.winfo_manager()), bool(app.fw_browse.winfo_manager()))
        for label in ("V2.57", "V2.73", "V2.40", "V2.57"):
            self._pick(label)
            self.assertEqual(mapped(), (True, True), label)

    def test_browse_and_typed_zip_are_verified_as_v273(self):
        app = self._app()
        self._pick("V2.73")
        with mock.patch("tkinter.filedialog.askopenfilename", return_value=V273ZIP) as ask:
            app._pick_firmware()
        ask.assert_called_once()
        self.pump(lambda: app._fw_verified == V273ZIP, "verification")
        self.assertIn(("identify", V273ZIP, "273"), self.fake.calls)
        self.assertIn("FiiO V2.73 firmware verified.", self.texts())
        self.assertEqual(str(app.fw_err.cget("text")), "")
        self.assertTrue(self.row()["ok"])               # the ZIP is its own recovery reference: nothing else asked

    def test_a_verified_v273_zip_launches_with_firmware_and_base_and_no_recovery_zip(self):
        app = self._app()
        self._pick("V2.73")
        app.fw_var.set(V273ZIP)
        app._fw_manual()
        self.pump(lambda: app._fw_verified == V273ZIP, "verification")
        for fn in ("do_install", "do_restore"):
            with self.subTest(fn=fn):
                if fn == "do_restore":
                    app._set_mode("restore")
                    self._pick("V2.73")
                    app.restore_fw_var.set(V273ZIP)
                    app._fw_manual()
                    self.pump(lambda: app._fw_verified == V273ZIP and not app._fw_busy, "verification")
                seen = []
                with mock.patch.object(gui.service, fn, side_effect=lambda p, r, c: seen.append(dict(p)) or {}), \
                        mock.patch.object(app, "_ref_zip_path", side_effect=AssertionError("reference not needed")):
                    app._on_action()
                    self.pump(lambda: seen, "launch")
                self.assertEqual((seen[0]["firmware"], seen[0]["base"], "recovery_zip" in seen[0]), (V273ZIP, "273", False))

    def test_get_firmware_clears_a_v273_zip_path_and_goes_back_to_the_set(self):
        app = self._app()
        self._pick("V2.73")
        app.fw_var.set(V273ZIP)
        with mock.patch.object(app, "_ota_fetch", return_value="d"):
            app.fw_get.invoke()
            self.pump(lambda: not app._fw_busy)
        self.assertEqual((app.fw_var.get(), app._fw_verified), ("", gui.OTA_READY))

    def test_browse_for_the_recovery_reference_takes_either_zip(self):
        app = self._app()
        self._need_ref()
        with mock.patch("tkinter.filedialog.askopenfilename", return_value=V273ZIP) as ask:
            app._pick_ref()
            self.pump(lambda: not app._fw_busy, "verification")
        self.assertIn("V2.57 or V2.73", ask.call_args.kwargs["title"])
        self.assertIn(("identify", V273ZIP, ("257", "273")), self.fake.calls)
        self.assertEqual(app._ref_zip, V273ZIP)
        self.assertEqual(app._fw_verified, gui.OTA_READY)

    def test_install_needs_the_set_then_passes_base_273(self):
        app = self._app()
        self._pick("V2.73")
        self.assertIsNone(self._launched("install"))
        self._ready()
        with mock.patch.object(app, "_ref_zip_path", return_value=REF):
            p = self._launched("install")
        self.assertEqual((p["base"], p["recovery_zip"], "firmware" in p), ("273", REF, False))
        self.assertEqual(p["variant"], "public")

    def test_restore_273_passes_base_and_no_firmware(self):
        app = self._app()
        app._set_mode("restore")
        self._ready()
        with mock.patch.object(app, "_ref_zip_path", return_value=None):
            p = self._launched("restore")
        self.assertEqual(p, {"base": "273", "recovery_zip": None})

    def test_default_path_params_are_unchanged(self):
        app = self._app()
        self.fake.cached = REF
        app.fw_get.invoke()
        self.pump(lambda: not app._fw_busy)
        seen = []
        with mock.patch.object(gui.service, "do_install", side_effect=lambda p, r, c: seen.append(dict(p)) or {}):
            app._on_action()                       # verifies the file first, then continues on its own
            self.pump(lambda: seen, "launch")
        p = seen[0]
        self.assertNotIn("base", p)
        self.assertNotIn("recovery_zip", p)
        self.assertEqual(p["firmware"], REF)

    def test_selector_visible_with_a_saved_backup_and_shortcut_kept(self):
        app = self._app(saved=True)
        app._set_mode("restore")
        self.assertIsNotNone(app.fw_get)
        self.assertEqual(app.fw_ver_var.get(), "V2.57")
        self.assertTrue(self.row()["ok"])
        seen = []
        with mock.patch.object(gui.service, "do_restore", side_effect=lambda p, r, c: seen.append(dict(p)) or {}):
            app._on_action()
            self.pump(lambda: seen)
        self.assertEqual(seen, [{"firmware": None}])

    def test_recovery_retry_keeps_273_and_supplies_the_reference_zip(self):
        app = self._app()
        self._ready()
        app._handle("failed", {"error": "need the reference", "required_firmware": "257"})
        self.assertEqual(app.fw_ver_var.get(), "V2.73")
        self.assertEqual(app._fw_version(), "273")
        self.assertIn("Get V2.57 ZIP", self.texts())
        self.fake.cached = REF
        self.click("Get V2.57 ZIP")
        self.pump(lambda: not app._fw_busy)
        self.assertEqual(app._ref_zip, REF)
        self.assertEqual(app._fw_verified, gui.OTA_READY)
        with mock.patch.object(gui.os.path, "isfile", return_value=True):
            p = self._launched("install")
        self.assertEqual((p["base"], p["recovery_zip"]), ("273", REF))
    def _need_ref(self):
        app = self.app
        self._ready()
        app._handle("failed", {"error": "need the reference", "required_firmware": "257"})

    def test_ref_cancel_then_retry_stays_on_v257(self):
        app = self._app()
        self._need_ref()
        self.click("Get V2.57 ZIP")
        self.assertTrue(app._fw_busy)
        self.assertEqual(app._fw_verified, gui.OTA_READY)       # the reference run keeps V2.73 readiness
        app._fw_cancel()
        self.assertIn("Get V2.57 ZIP", self.texts())
        self.assertNotIn("Retry", self.texts())
        self.assertEqual(app._fw_verified, gui.OTA_READY)
        with mock.patch.object(app, "_ota_fetch") as ota:
            self.click("Get V2.57 ZIP")
            self.pump(lambda: self.fake.cb is not None, "reference download")
            app._fw_cancel()
        ota.assert_not_called()
        self.assertTrue(app._ref_needed())
        self.assertFalse(self.row()["ok"])

    def test_failed_ref_download_with_a_downloads_zip_fills_ref_not_the_field(self):
        app = self._app()
        self._need_ref()
        self.fake.handle.err = gui.firmware_download.NetworkError("down") if hasattr(
            gui.firmware_download, "NetworkError") else RuntimeError("down")
        self.fake.handle.gate.set()
        self.fake.scan = tgf.firmware_local.ScanResult("found", path=REF)
        self.click("Get V2.57 ZIP")
        self.pump(lambda: not app._fw_busy)
        self.assertEqual(app._ref_zip, REF)
        self.assertEqual(app.fw_var.get(), "")
        self.assertEqual(app._fw_verified, gui.OTA_READY)

    def test_failed_ref_download_keeps_the_recovery_buttons(self):
        app = self._app()
        self._need_ref()
        self.fake.handle.err = RuntimeError("down")
        self.fake.handle.gate.set()
        self.click("Get V2.57 ZIP")
        self.pump(lambda: not app._fw_busy)
        self.assertIn("Browse for V2.57 or V2.73 ZIP...", self.texts())
        self.assertTrue(app._ref_needed())

    def test_launch_is_blocked_until_the_reference_zip_exists(self):
        app = self._app()
        self._need_ref()
        seen = []
        with mock.patch.object(gui.service, "do_install", side_effect=lambda p, r, c: seen.append(p) or {}):
            app._on_action()
        self.assertEqual(seen, [])
        self.assertNotEqual(app.state, gui.RUNNING)
        self.assertIn("Checking recovery needs an official V2.57 or V2.73 ZIP.", self.texts())

    def test_late_ota_completion_after_cancel_does_not_restore_readiness(self):
        app = self._app()
        self._pick("V2.73")
        import threading
        gate = threading.Event()
        with mock.patch.object(app, "_ota_fetch", side_effect=lambda pr, c: gate.wait(5) and "d"):
            app.fw_get.invoke()
            app._fw_cancel()
            gate.set()
            for _ in range(20):
                try:
                    app._handle(*app.q.get(timeout=0.1))
                except Exception:
                    pass
        self.assertIsNone(app._fw_verified)
        self.assertFalse(self.row()["ok"])

    def test_saved_v273_restore_launches_with_base_and_recovery_stays_on_273(self):
        app = self._app(saved=True)
        app._set_mode("restore")
        self.fake.plan_version = "273"
        seen = []
        with mock.patch.object(gui.service, "do_restore", side_effect=lambda p, r, c: seen.append(dict(p)) or {}), \
                mock.patch.object(app, "_ref_zip_path", return_value=None):
            app._on_action()
            self.pump(lambda: seen, "launch")
        self.assertEqual(seen, [{"base": "273", "recovery_zip": None}])
        self.assertEqual(app.fw_ver_var.get(), "V2.73")
        app._handle("failed", {"error": "x", "required_firmware": "257"})
        self.assertEqual(app._fw_version(), "273")
        self.assertIn("Get V2.57 ZIP", self.texts())

    def test_saved_v273_restore_stays_blocked_after_back_and_a_version_switch(self):
        app = self._app(saved=True)
        app._set_mode("restore")
        self.fake.plan_version = "273"
        seen = []
        with mock.patch.object(gui.service, "do_restore", side_effect=lambda p, r, c: seen.append(dict(p)) or {}), \
                mock.patch.object(app, "_ref_zip_path", return_value=None):
            app._on_action()
            self.pump(lambda: seen, "launch")
            app._handle("failed", {"error": "x", "required_firmware": "257"})
            app._back_to_start()
            self._pick("V2.57")
            self.assertEqual(app.restore_fw_var.get(), "")
            app._on_action()                       # plan says V2.73 again, then the recovery prompt must stop it
            self.pump(lambda: app._fw_version() == "273" and not app._fw_busy, "plan")
        self.assertEqual(len(seen), 1)
        self.assertIn(gui.REF_LINE, self.texts())
        self.assertIn("Get V2.57 ZIP", self.texts())

    def test_dropdown_round_trip_keeps_the_reference_fetch_behind_get_firmware(self):
        app = self._app()
        self._need_ref()
        self._pick("V2.57")
        self._pick("V2.73")
        self.assertIn("Get V2.57 ZIP", self.texts())
        self.assertIn("Browse for V2.57 or V2.73 ZIP...", self.texts())
        self.assertEqual(tuple(app._fw_row), gui.REF_ROW)
        vers = []
        orig = self.fake.resolve_firmware
        self.fake.resolve_firmware = lambda ver, lock, cb: vers.append(ver) or orig(ver, lock, cb)
        with mock.patch.object(app, "_ota_fetch") as ota:
            app.fw_get.invoke()                    # the main button, not the recovery one
            self.pump(lambda: vers, "reference fetch")
            app._fw_cancel()
        self.assertEqual(vers, ["257"])
        ota.assert_not_called()

    def test_disk_full_during_the_reference_download_keeps_all_recovery_buttons(self):
        app = self._app()
        self._need_ref()
        self.fake.handle.err = gui.firmware_download.DiskFull("Not enough space to save the firmware")
        self.fake.handle.gate.set()
        self.click("Get V2.57 ZIP")
        self.pump(lambda: not app._fw_busy)
        texts = self.texts()
        self.assertIn("Get V2.57 ZIP", texts)
        self.assertIn("Browse for V2.57 or V2.73 ZIP...", texts)
        self.assertNotIn("Retry", texts)
        self.assertTrue(app._ref_needed())

    def test_recovery_zip_is_resolved_off_the_tk_thread(self):
        import threading
        app = self._app()
        self._ready()
        threads = []

        def cached(ver, lock=None):
            threads.append((threading.current_thread(), lock))
            return REF
        with mock.patch.object(gui.firmware_catalogue, "cached", side_effect=cached):
            p = self._launched("install")
        self.assertEqual(p["recovery_zip"], REF)
        self.assertEqual(len(threads), 1)
        self.assertIsNot(threads[0][0], threading.main_thread())
        self.assertIs(threads[0][1], app.run_lock)


if __name__ == "__main__":
    unittest.main()
