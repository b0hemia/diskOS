# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 diskOS contributors
"""Application service - the install / restore-stock / remove flows, independent
of any front-end. CLI and GUI both call these with a Reporter and a `confirm`
callback, so the two front-ends can never diverge in behaviour or safety checks.

`confirm(summary: dict) -> bool` is the destructive-action gate:
  - CLI: a y/N prompt.
  - GUI: the CONFIRMATION screen (acknowledge checkbox + explicit button),
    driven from the worker thread via a blocking Event.

Each flow returns a result dict; raises BuildError/FlashError on failure.
"""

import hashlib
import os
import struct
import time

from . import basegate, bundle, errors, firmware_catalogue, flasher, imagebuild, state

INSTALL_CONSEQUENCE = (
    "This replaces the Disc's system software to install diskOS. "
    "Reinstalling starts this installer's diskOS version and clears downloaded diskOS updates. "
    "Your settings and music are kept. "
    "Stored data is not wiped, and the SD card is not changed. "
    "Keep the USB cable connected until it finishes.")
INSTALL_STARTUP_NOTE = (
    "If the Disc starts in the FiiO interface, a saved Default UI = Stock may be the reason. "
    "Hold Volume Up while powering on, then set Settings > Device > Startup > Default UI to diskOS.")
RESTORE_CONSEQUENCE = (
    "This replaces the Disc's system software with FiiO's stock firmware and deactivates diskOS. "
    "Stored data is not wiped, and the SD card is not changed. "
    "Keep the USB cable connected until it finishes.")


def require_firmware_dependencies():
    """Check the actual AES backend before starting any firmware work."""
    try:
        from Crypto.Cipher import AES
        AES.new(bytes(32), AES.MODE_CBC, bytes(16))
    except (ImportError, OSError) as exc:
        raise imagebuild.BuildError("pycryptodome AES dependency is missing or cannot load", code="E105",
                                   action="source runs: install the packages in requirements.txt into the Python "
                                          "environment running the installer; standalone builds: re-download "
                                          "or rebuild the installer with those requirements") from exc


def _padded_stock(stock_sq):
    """The stock rootfs padded to the partition size (a new file beside it when padding is needed)."""
    sz = os.path.getsize(stock_sq)
    if sz > imagebuild.IMG_SIZE:
        raise imagebuild.BuildError(
            f"stock rootfs is {sz} bytes > {imagebuild.IMG_SIZE} partition - refusing "
            "(truncating it would produce a corrupt 'stock' image).", code="E240")
    if sz == imagebuild.IMG_SIZE:
        return stock_sq
    padded = stock_sq + ".padded"
    imagebuild._copyfile(stock_sq, padded)
    with open(padded, "r+b") as f:
        f.truncate(imagebuild.IMG_SIZE)
    return padded


def _stage_stock(stock_sq, mver, rep, source):
    """Stage the user's stock image as a PENDING backup generation (the current backup is untouched). It is promoted
    only after a flash run whose base gate proved the Disc is on V{mver}'s base. Returns the generation name."""
    rep.status("Saving your stock rootfs image (committed once the Disc's firmware base is confirmed)")
    base = basegate.CATALOGUE[mver]
    manifest = {"main_os_ver": mver, "base_id": base["id"], "base_name": base["name"],
                "base": {p: {"size": base[p][0], "sha256": base[p][1]} for p in basegate.PARTS},
                "catalogue_sha256": basegate.catalogue_fingerprint().hex(),
                "writer_sha256": flasher.WRITER_SHA256, "source": source,
                "created": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())}
    gen, digest = state.stage_stock_generation(_padded_stock(stock_sq), manifest,
                                               progress=lambda r, t: rep.progress(r, t))
    rep.log(f"stock image staged as backup {gen} (sha256={digest[:16]}...), pending the base check")
    try:
        for g in state.prune_generations(gen):
            rep.log(f"removed old uncommitted backup {g}")
    except Exception as e:
        rep.warning(f"could not tidy old backups: {e}")
    return gen


def _settle(action, pending, rep, note):
    """promote/discard a pending backup. A failure here is reported on its own and NEVER replaces the flash outcome."""
    try:
        if action == "promote":
            state.promote_generation(pending)
        elif not state.discard_generation(pending):
            rep.warning(f"the uncommitted backup {pending} could not be removed; it stays on disk (not current)")
            return
        rep.log(f"backup {pending}: {note}")
    except Exception as e:  # disk full, permissions, ...
        rep.warning(f"the flash outcome stands, but updating the saved-backup record failed ({e}); "
                    f"the backup files are kept in {os.path.dirname(state.generation_paths(pending)[0])}")


def _flash_with_backup(image, mver, pending, log_name, rep, exclusion=None, append_log=False, hold_survey=False,
                       log_path=None):
    """flash(), then settle the pending backup generation by what the writer's base gate said. hold_survey: a 0xDEAD0013
    refusal (unreadable recovery pages, issue #40) is re-raised with the pending generation still held, for the
    question and the second run; every other refusal discards it with the real reason."""
    try:
        if log_path is None:
            log_path = os.path.join(state.state_dir(), log_name)
        d = flasher.flash(image, mver, log_path=log_path, rep=rep,
                          exclusion=exclusion, append_log=append_log)
    except flasher.BaseRefused as e:
        if hold_survey and e.verdict.get("result") == SURVEY_REFUSAL:
            raise
        if pending:                                    # nothing was written: this backup is not confirmed for the Disc
            v = e.verdict or {}
            why = ("the Disc is on a different base" if v.get("result") == 0xDEAD0008
                   else "nothing was written: " + v.get("meaning", "the base gate refused"))
            if exclusion is not None and v.get("result") == SURVEY_REFUSAL:
                why = basegate.refusal_message(v, mver, confirmed=exclusion["pages"])
            _settle("discard", pending, rep, f"discarded ({why})")
        raise
    except flasher.FlashError as e:
        v = getattr(e, "verdict", None)
        if pending and getattr(e, "pre_launch", False):
            _settle("discard", pending, rep, "discarded (nothing was sent to the Disc)")
        elif pending and v and v.get("result") == 1:   # base proven; the write failed - still the right recovery image
            _settle("promote", pending, rep, "committed (the Disc's base was confirmed before the write failed)")
        elif pending:
            rep.warning(f"flash result unknown - the new stock backup ({pending}) is kept but NOT made current")
        raise
    except BaseException:
        if pending:
            rep.warning(f"flash interrupted - the new stock backup ({pending}) is kept but NOT made current")
        raise
    if pending:
        _settle("promote", pending, rep, "committed")
    return d


# ---- issue #40: unreadable pages in the recovery rootfs (a region diskOS only reads) -----------------------------------
SURVEY_REFUSAL = 0xDEAD0013
RECOVERY_PAGES_ACTION = "recovery-pages"            # confirm() summary: the consent question
RECOVERY_RECONNECT_ACTION = "recovery-pages-reconnect"   # confirm() summary: the Disc back in boot mode for run 2
RECOVERY_UPDATE_WARNING = (
    "Avoid FiiO firmware updates on this Disc until diskOS supports repairing the recovery area. A FiiO update "
    "rewrites the recovery area and then starts from it, so with this page it could leave the Disc unable to start.")
RECONNECT_TEXT = ("Unplug this Disc, turn it fully off, then hold Volume Down and connect it by USB again. "
                  "This takes about 20 minutes.")


def recovery_update_warning(pages):
    subject = "this page" if len(pages) == 1 else "these pages"
    return RECOVERY_UPDATE_WARNING.replace("this page", subject)


class _Declined(Exception):
    """The user said no to the recovery-pages question or to the second run: nothing was written."""


def _sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _pages_text(pages):
    return ("recovery page %d" % pages[0]) if len(pages) == 1 else \
        ("recovery pages " + ", ".join(str(p) for p in pages))


def recovery_pages_text(pages, mver, operation):
    """The CLI consent question."""
    ver = basegate.CATALOGUE[mver]["name"].split(" ")[0]
    return ("Nothing was written.\n"
            f"The main kernel, the recovery kernel and all readable parts of the recovery system matched FiiO {ver}.\n"
            f"The installer could not read {_pages_text(pages)}.\n"
            f"{operation[:1].upper() + operation[1:]} "
            "does not touch the recovery area, so it does not put your Disc at more risk.\n"
            f"{recovery_update_warning(pages)}\n"
            f"Continue with {operation} on this Disc and allow only the listed unreadable pages?\n"
            "All checks run again before anything is written.")


def _prepare_recovery_retry(first, image, mver, log_path, rep, confirm, firmware_zip, operation,
                            flash_summary, previous):
    """Verify the readback and obtain consent while the backup is pending."""

    def refuse(message, why, *, required_firmware=None):
        error = flasher.BaseRefused(message, first.verdict, raw=first.raw)
        error.no_offer_reason = why
        error.required_firmware = required_firmware
        raise error

    def checked_image_digest():
        try:
            return _sha256_file(image)
        except OSError as exc:
            refuse("Nothing was written. The installer could not reread the image. "
                   "Start again with the original image.",
                   f"could not reread the image: {exc}")

    image_sha = checked_image_digest()
    reference = previous["recovery_rootfs"] if previous is not None else None
    if previous is None and firmware_zip:
        try:
            reference = os.path.join(state.build_dir(), "recovery_rootfs.reference")
            if mver == OTA_SET_BASE:
                from . import firmware_resolve
                ident = firmware_resolve.identify_zip(
                    firmware_zip, expected=firmware_catalogue.RECOVERY_REFERENCES)
                with firmware_catalogue.verified_zip(
                        firmware_zip, ident.version, state.build_dir()) as snapshot:
                    imagebuild.extract_recovery_rootfs(snapshot, mver, reference)
            else:
                imagebuild.extract_recovery_rootfs(firmware_zip, mver, reference)
        except Exception as e:                      # any failure to build the reference: no offer (fail closed)
            refuse(basegate.refusal_message(first.verdict, mver), f"no verified reference recovery rootfs: {e}")
    raw = first.raw
    if previous is not None:
        if image_sha != previous["image_sha256"]:
            refuse("Nothing was written: the image changed. Start again.", "the image changed between the runs")
        schema_at = basegate.G_SCHEMA * 4
        if not raw or len(raw) < 1024 or struct.unpack_from("<I", raw, schema_at)[0] != basegate.BLOB_SCHEMA_CONFIRMED:
            refuse(first.message, "the changed page list did not come from a complete schema-2 readback")
        # The writer reports the same survey fields for both plans. It hashes the pages it actually
        # found unreadable before comparing the page lists. Check schema 2 above, then pass a copy
        # with the schema field adapted for the existing schema-1 survey validator.
        raw = bytearray(raw)
        struct.pack_into("<I", raw, schema_at, basegate.BLOB_SCHEMA)
    pages, why = basegate.survey_offer(raw, mver, image_sha, reference)
    if previous is not None and (pages is None or pages == previous["pages"]):
        refuse(first.message, why or "the reported page list did not change")
    if pages is None:
        if why.startswith("no reference"):
            version = basegate.CATALOGUE[mver]["name"].split(" ")[0]
            message = ("Nothing was written: the recovery system has unreadable pages. "
                       "To check the rest of it against FiiO's firmware, ")
            if mver == OTA_SET_BASE:
                # V2.73's recovery is the V2.57 one (same sha), so either official ZIP is the reference
                message += "use FiiO's official V2.57 or V2.73 firmware ZIP (their recovery systems are the same)"
                if getattr(confirm, "recheck_recovery_pages", False) is True:
                    refuse(message + " and try again.", why, required_firmware="257")
                refuse(message + " as the recovery reference and run the command again "
                       "(--recovery-zip <V2.57 or V2.73 zip>).", why)
            if getattr(confirm, "recheck_recovery_pages", False) is True:
                refuse(message + f"select FiiO's official {version} firmware ZIP and try again.",
                       why, required_firmware=mver)
            refuse(message + f"run the command again with FiiO's official {version} firmware zip (--firmware <zip>).",
                   why)
        refuse(basegate.refusal_message(first.verdict, mver), why)
    # Only front ends that explicitly support both recovery confirmations may proceed.
    if not getattr(confirm, "recovery_pages", False):
        refuse(f"Nothing was written: the installer could not read {_pages_text(pages)} of the recovery system. "
               "To continue, use the installer app or the command-line installer, which explain the risk and ask "
               "you first.", "the confirmation callback does not support unreadable recovery pages")
    if not confirm({"action": RECOVERY_PAGES_ACTION, "pages": list(pages), "operation": operation,
                    "version": basegate.CATALOGUE[mver]["name"].split(" ")[0],
                    "text": recovery_pages_text(pages, mver, operation)}):
        raise _Declined("you declined to continue with unreadable recovery pages")
    stamp = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    line = (f"user confirmed at {stamp}: continue with recovery rootfs logical page(s) {list(pages)} excluded "
            + ("(attempt 2 follows)" if previous is None else "(another attempt follows)"))
    rep.log(line)
    flasher._append_text(log_path, [line])
    st = state.load()
    st.update({"recovery_pages_confirmed": list(pages), "confirmed_at": stamp, "recovery_pages_excluded": None,
               "base_id": basegate.CATALOGUE[mver]["id"]})
    _save_state_soft(st, rep)
    if not confirm({"action": RECOVERY_RECONNECT_ACTION, "text": RECONNECT_TEXT}):
        raise _Declined("the second run was cancelled")
    if getattr(confirm, "recheck_recovery_pages", False) is True:
        flasher.preflight(image, rep)
        if not confirm(flash_summary):
            raise _Declined("the flash was cancelled")
    if checked_image_digest() != image_sha:
        refuse("Nothing was written: the image changed after the first run. Start again.",
               "the image changed between the runs")
    return {"pages": list(pages), "recovery_rootfs": reference, "image_sha256": image_sha}, st


def _confirm_recovery_pages(first, image, mver, pending, log_name, rep, confirm, firmware_zip, operation,
                            flash_summary):
    previous = None
    log_path = None
    recheck = getattr(confirm, "recheck_recovery_pages", False) is True
    while True:
        try:
            if log_path is None:
                log_path = os.path.join(state.state_dir(), log_name)
            exclusion, st = _prepare_recovery_retry(
                first, image, mver, log_path, rep, confirm, firmware_zip, operation, flash_summary, previous)
        except BaseException as exc:
            why = getattr(exc, "no_offer_reason", None)
            if why is not None:
                reason = f"nothing was written: {why}"
            elif isinstance(exc, _Declined) and exc.args:
                reason = f"nothing was written: {exc}"
            else:
                detail = str(exc) or type(exc).__name__
                reason = f"second flash did not start: {detail}"
            try:
                if why is not None:
                    rep.log(f"recovery pages: no confirmation offered ({why})")
            finally:
                if pending:
                    _settle("discard", pending, rep, f"discarded ({reason})")
            raise
        try:
            d = _flash_with_backup(image, mver, pending, log_name, rep, exclusion=exclusion,
                                   append_log=True, log_path=log_path, hold_survey=recheck)
        except flasher.FlashError as exc:
            verdict = getattr(exc, "verdict", None)
            if recheck and isinstance(exc, flasher.BaseRefused) and verdict.get("result") == SURVEY_REFUSAL:
                first, previous = exc, exclusion
                continue
            if verdict and verdict.get("result") == 1 and "survey" in verdict:
                st["recovery_pages_excluded"] = [lg for lg, _ in verdict["survey"]["pages"]]
                _save_state_soft(st, rep)
            raise
        break
    excluded = [lg for lg, _ in d["gate"]["survey"]["pages"]]
    st = state.load()
    st.update({"recovery_pages_excluded": excluded})
    _save_state_soft(st, rep)
    return d, excluded


def _flash_or_confirm(image, mver, pending, log_name, rep, confirm, firmware_zip, operation, flash_summary):
    """The first run; on unreadable recovery pages, the question and the second run. Returns (debug, excluded pages)."""
    try:
        return _flash_with_backup(image, mver, pending, log_name, rep, hold_survey=True), []
    except flasher.BaseRefused as first:
        if first.verdict.get("result") != SURVEY_REFUSAL:
            raise
        return _confirm_recovery_pages(first, image, mver, pending, log_name, rep, confirm, firmware_zip, operation,
                                       flash_summary)


def _still_unreadable(excluded):
    return "%s %s still unreadable and %s left out of the check, as you confirmed." % (
        _pages_text(excluded).capitalize(), "is" if len(excluded) == 1 else "are",
        "was" if len(excluded) == 1 else "were")


def _save_stock(stock_sq, rep):
    """Copy the user's bone-stock image into state (padded to the partition size) as the COMMITTED backup, with no
    flash involved (used by tests and tooling). Returns its sha256."""
    rep.status("Saving your stock rootfs image (so diskOS can always be deactivated/reverted)")
    sz = os.path.getsize(stock_sq)
    if sz > imagebuild.IMG_SIZE:
        # NEVER truncate a larger image - a truncated file can still look flashable
        # (hsqs magic + right size) yet be a corrupt, unbootable stock.
        raise imagebuild.BuildError(
            f"stock rootfs is {sz} bytes > {imagebuild.IMG_SIZE} partition - refusing "
            "(truncating it would produce a corrupt 'stock' image).", code="E240")
    if sz < imagebuild.IMG_SIZE:
        padded = stock_sq + ".padded"
        imagebuild._copyfile(stock_sq, padded)
        with open(padded, "r+b") as f:
            f.truncate(imagebuild.IMG_SIZE)
        src = padded
    else:
        src = stock_sq
    digest = state.save_stock_image(src, progress=lambda r, t: rep.progress(r, t))
    rep.ok(f"bone-stock image saved (sha256={digest[:16]}...)")
    return digest


def _ensure_full_size(image_path, rep):
    """Repad a saved stock image that is SHORTER than IMG_SIZE up to IMG_SIZE with zero padding (the same
    convention _save_stock and validate_stock_rootfs use), so the 768-block writer covers the whole image.
    Fixes old 580-block/76 MB backups that would otherwise fail the exact-size preflight (E121). A backup
    LARGER than IMG_SIZE is real corruption - reject rather than truncate (truncation could hide it)."""
    sz = os.path.getsize(image_path)
    if sz == imagebuild.IMG_SIZE:
        return image_path
    if sz > imagebuild.IMG_SIZE:
        raise flasher.FlashError(
            f"saved stock image is {sz} bytes > {imagebuild.IMG_SIZE} - refusing (truncating it could "
            "hide a corrupt image)", code="E142",
            action="delete the saved image and rebuild it from FiiO's firmware .zip")
    padded = image_path + ".restorepad"   # next to the saved backup (an existing state dir)
    imagebuild._copyfile(image_path, padded)
    with open(padded, "r+b") as f:
        f.truncate(imagebuild.IMG_SIZE)   # zero-fills the tail to the partition size
    rep.log(f"repadded saved stock image {sz} -> {imagebuild.IMG_SIZE} bytes for the 768-block writer")
    return padded


def _save_state_soft(st, rep):
    """Persist state, but NEVER let a bookkeeping failure masquerade as a flash
    failure. Call only AFTER a verified flash."""
    try:
        state.save(st)
    except Exception as e:  # disk full, permissions, etc.
        rep.warning(f"could not save local installer history: {e}")


OTA_SET_BASE = "273"      # the one base whose stock rootfs comes from FiiO's OTA set (or the V2.73 ZIP carrying it)


def _untrusted_273():
    return imagebuild.BuildError(
        "V2.73 images are only built from FiiO's signed OTA set (or FiiO's official V2.73 ZIP) for a Disc running "
        "V2.73; another firmware ZIP or a stock image file is not accepted for it.", code="E270",
        action="choose V2.73 as the Disc's firmware and let the installer fetch it or pass FiiO's V2.73 ZIP, "
               "or use the matching older firmware")


def _fetch_ota_set_rootfs(stock_sq, work, rep):
    """V2.73: FiiO published no ZIP. The stock rootfs comes only from the signed OTA set (our pins first, then the
    manifest signature), fetched into the user's cache; a user-supplied ZIP or rootfs is never trusted for it."""
    from . import otaset
    set_dir = otaset.fetch(os.path.join(state.state_dir(), "otaset", "ota_v" + otaset.PINS.version))
    otaset.stock_rootfs(set_dir, stock_sq, work, rep)


def _zip273(params):
    """True when params["firmware"] is FiiO's official V2.73 ZIP (whole-file size + SHA-256 pin)."""
    fw = params.get("firmware")
    if not fw or params.get("stock"):
        return False
    try:
        if os.path.getsize(fw) != firmware_catalogue.CATALOGUE[OTA_SET_BASE].size:
            return False
        firmware_catalogue.verify(fw, OTA_SET_BASE)
    except (OSError, ValueError):
        return False
    return True


def _with_zip273_base(params):
    """For the V2.73 ZIP, make the base explicit (an explicit other base is a mismatch); True when it is that ZIP."""
    if not _zip273(params):
        return params, False
    _check_selected_base(params, OTA_SET_BASE)
    return dict(params, base=OTA_SET_BASE), True


def _zip_273_rootfs(zip_path, stock_sq, work, rep):
    """V2.73 from FiiO's official ZIP: its main_os/ota_v273 files are checked against the same pins and signed
    manifest as the OTA-set download (otaset.stock_rootfs_from_zip)."""
    from . import otaset
    otaset.stock_rootfs_from_zip(zip_path, stock_sq, work, rep)


def _recovery_zip(params):
    """The ZIP the recovery-page reference is read from. For V2.73 it is the V2.73 ZIP the user installed from, else
    FiiO's V2.57 or V2.73 ZIP given as recovery_zip (recovery 18 is the same in all; the catalogue check still has
    to pass). Without a ZIP, the V2.73 firmware itself still comes from the OTA set."""
    if params.get("base") == OTA_SET_BASE:
        return params.get("firmware") or params.get("recovery_zip")
    return params.get("firmware")


def _check_selected_base(params, mver):
    selected = params.get("base")
    if selected is not None and selected != mver:
        raise imagebuild.BuildError(
            f"Selected firmware V{selected} does not match the stock image V{mver}.",
            code="E270", action="choose the Disc's firmware and a matching stock image")


def do_install(params, rep, confirm):
    """params: dict(firmware=?, stock=?, ui_binary=?, variant='public'|'dev').
    Extract -> save bone-stock -> build -> confirm -> flash. Returns result dict."""
    if params.get("firmware") and not params.get("stock"):
        require_firmware_dependencies()
    params, zip273 = _with_zip273_base(params)
    ui_bin = params.get("ui_binary") or bundle.data("mq_ui", required=False)
    if not ui_bin or not os.path.exists(ui_bin):
        raise imagebuild.BuildError("no diskOS UI binary (bundled 'mq_ui' missing).", code="E102",
                                   action="the install is incomplete; re-download the installer")
    variant = params.get("variant", "public")

    work = state.build_dir()
    st = state.load()
    st.update({"phase": "prepared", "variant": variant})
    state.save(st)

    # 1) obtain the stock rootfs + save it as the restore image
    stock_sq = os.path.join(work, "stock_rootfs.squashfs")
    if params.get("base") == OTA_SET_BASE:
        if params.get("stock") or (params.get("firmware") and not zip273):
            raise _untrusted_273()
        if zip273:
            _zip_273_rootfs(params["firmware"], stock_sq, work, rep)
        else:
            _fetch_ota_set_rootfs(stock_sq, work, rep)
    elif params.get("stock"):
        imagebuild._copyfile(params["stock"], stock_sq)
    elif params.get("firmware"):
        imagebuild.extract_stock_rootfs(params["firmware"], stock_sq, work, rep=rep)
    else:
        raise imagebuild.BuildError("need a firmware .zip or a stock rootfs.squashfs.", code="E140",
                                   action="pass your official FiiO firmware .zip")
    # Validate the stock image is a genuine, supported, known-good Disc rootfs BEFORE it overwrites
    # the saved recovery copy - so a wrong/corrupt image can't destroy a good recovery then abort.
    # The install policy (INSTALL_FW) is checked here too, for the same reason: refusing an unsupported
    # firmware must leave the saved recovery image untouched.
    mver = imagebuild.validate_stock_rootfs(stock_sq, rep, allow_override=False)
    if (mver == OTA_SET_BASE) != (params.get("base") == OTA_SET_BASE):
        # V2.73 only via the OTA set for a V2.73 Disc; and a V2.73 Disc never gets another firmware's rootfs
        raise _untrusted_273()
    _check_selected_base(params, mver)
    imagebuild.require_installable(mver)
    if mver not in basegate.CATALOGUE:
        raise imagebuild.BuildError(f"no known firmware base for V{mver}", code="E226",
                                   action="this firmware version is not supported by this installer")

    # 2) build the diskOS image
    out_bin = os.path.join(work, f"diskos_{variant}.bin")
    ota_cfg = imagebuild.resolve_ota_config(params.get("ota_rootpub"), no_ota=bool(params.get("no_ota")))
    imagebuild.build_image(stock_sq, ui_bin, variant, out_bin, work, rep=rep,
                           ota_rootpub=params.get("ota_rootpub"), no_ota=bool(params.get("no_ota")))

    # 3) preflight + confirm (destructive gate), then flash
    flasher.preflight(out_bin, rep)
    summary = {
        "action": "install",
        "variant": variant,
        "image": out_bin,
        "ota": imagebuild.describe_ota(ota_cfg),
        "duration": "about 20 minutes",
        "consequence": INSTALL_CONSEQUENCE,
        "requires": (f"The Disc must already run FiiO's full {basegate.CATALOGUE[mver]['name']} "
                     "(kernel + recovery). The writer checks this before changing anything and stops "
                     "with nothing written if it doesn't match."),
    }
    if not confirm(summary):
        rep.warning("aborted before flashing (nothing written to the device).")
        return {"ok": False, "aborted": True}
    # staged only now (after the confirmation), so a failed build/preflight/cancel never leaves a backup behind
    pending = _stage_stock(stock_sq, mver, rep, "install")

    st.update({"phase": "flash-started"})
    _save_state_soft(st, rep)
    # From here, flash() either raises (real failure) or returns verified. A later
    # state-save error must NOT turn a verified flash into a reported failure.
    try:
        d, excluded = _flash_or_confirm(out_bin, mver, pending, "last-flash.log", rep, confirm,
                                        _recovery_zip(params), "installing diskOS", summary)
    except _Declined:
        rep.warning("aborted (nothing written to the device).")
        return {"ok": False, "aborted": True}
    if excluded:                                       # the confirmation recorded its own fields in the state file
        st = state.load()
    st.update({"phase": "flash-verified", "installed": True,
               "installed_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())})
    _save_state_soft(st, rep)
    if excluded:
        rep.ok("Installed. " + _still_unreadable(excluded))
    rep.ok("diskOS flashed and verified. Power-cycle the device to boot it.")
    result = {"ok": True, "debug": d, "startup_note": INSTALL_STARTUP_NOTE}
    if excluded:
        result["recovery_note"] = _still_unreadable(excluded)
    return result


def _usable_273_backup():
    """True when a saved stock backup exists, its record is not damaged, and the record says V2.73. A V2.57 or older
    backup (installed before FiiO's own V2.73 update) or an unrecorded legacy one cannot restore a V2.73 Disc."""
    pst, _why = state.pointer_status()
    if pst == "damaged" or not state.have_stock_image():
        return False
    gen = state.current_generation()
    m = state.read_manifest(gen) if gen else None
    if not (m and m.get("main_os_ver") == OTA_SET_BASE):
        return False
    try:                       # same validation the resolver applies: an unreadable image is rebuilt, not trusted
        return imagebuild.validate_stock_rootfs(state.stock_paths()[0], None) == OTA_SET_BASE
    except errors.DiskOSError:
        return False


def do_restore(params, rep, confirm):
    """Reflash a stock rootfs (deactivates diskOS; leaves /usr/data files). With a firmware .zip, that firmware's rootfs
    is used (and becomes the saved backup once the Disc's base is confirmed); otherwise the saved backup. Either way the
    writer first proves the Disc's kernel + recovery belong to that firmware - a V2.40 backup is never written onto a
    V2.57 Disc."""
    pending = None
    params, zip273 = _with_zip273_base(params)
    ota273 = params.get("base") == OTA_SET_BASE
    if ota273 and (params.get("stock") or (params.get("firmware") and not zip273)):
        raise _untrusted_273()
    if ota273 and (zip273 or not _usable_273_backup()):
        # V2.73 with the user's V2.73 ZIP, or with no usable saved backup: rebuild the stock rootfs from the signed
        # OTA files (that ZIP's copy, or the download), as install does
        work = state.build_dir()
        stock_sq = os.path.join(work, "stock_rootfs.squashfs")
        if zip273:
            require_firmware_dependencies()
            _zip_273_rootfs(params["firmware"], stock_sq, work, rep)
        else:
            _fetch_ota_set_rootfs(stock_sq, work, rep)
        mver = imagebuild.validate_stock_rootfs(stock_sq, rep, allow_override=False)
        if mver != OTA_SET_BASE:
            raise _untrusted_273()
        pending = _stage_stock(stock_sq, mver, rep, "restore OTA set")
        stock_bin = state.generation_paths(pending)[0]
    elif params.get("firmware"):
        require_firmware_dependencies()
        work = state.build_dir()
        stock_sq = os.path.join(work, "stock_rootfs.squashfs")
        imagebuild.extract_stock_rootfs(params["firmware"], stock_sq, work, rep=rep)
        mver = imagebuild.validate_stock_rootfs(stock_sq, rep)
        if mver == OTA_SET_BASE:                       # V2.73 bytes only from the signed OTA set, never a ZIP
            raise _untrusted_273()
        if mver not in basegate.CATALOGUE:
            raise flasher.FlashError(f"no known firmware base for V{mver}", code="E143",
                                     action="this firmware version is not supported by this installer")
        _check_selected_base(params, mver)
        pending = _stage_stock(stock_sq, mver, rep, "restore --firmware")
        stock_bin = state.generation_paths(pending)[0]
    else:
        pst, why = state.pointer_status()
        if pst == "damaged":
            raise flasher.FlashError(
                f"the saved stock backup record is damaged: {why}", code="E145",
                action="restore with FiiO's firmware .zip instead (restore-stock --firmware <zip>)")
        if not state.have_stock_image():
            raise flasher.FlashError(
                "no saved bone-stock image", code="E141",
                action="provide FiiO's firmware .zip so I can rebuild your stock rootfs image")
        stock_bin, _ = state.stock_paths()
        # An OLD saved backup (from a prior installer that built 580-block/76 MB images) can be smaller than
        # IMG_SIZE; the 768-block writer needs the full partition-size image, so repad a short one first.
        stock_bin = _ensure_full_size(stock_bin, rep)
        # Never restore-flash an unvalidated image: product/version/known-good-hash, not just size+magic.
        mver = imagebuild.validate_stock_rootfs(stock_bin, rep)
        _check_selected_base(params, mver)
        gen = state.current_generation()
        m = state.read_manifest(gen) if gen else None
        if m is not None and "main_os_ver" not in m:
            m = None                                   # saved without a base record: treat like a legacy backup
        if mver == OTA_SET_BASE and m is None:
            raise _untrusted_273()
        if m is not None and m.get("main_os_ver") != mver:
            raise flasher.FlashError(
                f"the saved backup's record says V{m.get('main_os_ver')} but its image is V{mver} - refusing",
                code="E144", action="restore with your firmware .zip instead (restore-stock --firmware ...)")
        if mver not in basegate.CATALOGUE:
            raise flasher.FlashError(f"no known firmware base for the saved V{mver} backup", code="E143",
                                     action="restore with a supported firmware .zip instead")
        if m is None:
            # a backup from an older installer: re-save it WITH its base record; committed after the base check
            pending = _stage_stock(stock_bin, mver, rep, "legacy backup")
            stock_bin = state.generation_paths(pending)[0]
    try:
        flasher.preflight(stock_bin, rep)
    except BaseException:
        if pending:
            _settle("discard", pending, rep, "discarded (nothing was sent to the Disc)")
        raise
    summary = {
        "action": "restore-stock",
        "image": stock_bin,
        "duration": "about 20 minutes",
        "consequence": RESTORE_CONSEQUENCE,
        "requires": (f"This stock image is FiiO {basegate.CATALOGUE[mver]['name']}. The Disc must already run that "
                     "firmware's kernel + recovery; the writer checks this first and stops with nothing written "
                     "if it doesn't match."),
    }
    if not confirm(summary):
        if pending:
            _settle("discard", pending, rep, "discarded (restore cancelled)")
        rep.warning("aborted (device unchanged).")
        return {"ok": False, "aborted": True}

    st = state.load()
    st.update({"phase": "restore-started"})
    _save_state_soft(st, rep)
    try:
        d, excluded = _flash_or_confirm(stock_bin, mver, pending, "last-restore.log", rep, confirm,
                                        _recovery_zip(params), "restoring stock firmware", summary)
    except _Declined:
        rep.warning("aborted (device unchanged).")
        return {"ok": False, "aborted": True}
    except flasher.BaseRefused as e:
        have = e.verdict.get("matched_base")
        if have == OTA_SET_BASE and mver != have and not params.get("firmware") and not ota273:
            raise flasher.BaseRefused(
                f"Nothing was written. Your saved stock backup is FiiO {basegate.CATALOGUE[mver]['name']}, but this "
                f"Disc is on {basegate.CATALOGUE[have]['name']}. Choose V2.73 and download FiiO's update "
                "or restore with FiiO's official V2.73 ZIP (--firmware <zip>).",
                e.verdict, code=e.code, action=None)
        if have and have != mver and not params.get("firmware") and not ota273:
            raise flasher.BaseRefused(
                f"Nothing was written. Your saved stock backup is FiiO {basegate.CATALOGUE[mver]['name']}, but this "
                f"Disc is on {basegate.CATALOGUE[have]['name']}. To restore stock on this Disc, run restore-stock "
                f"with FiiO's V{have[0]}.{have[1:]} firmware .zip (restore-stock --firmware <zip>).",
                e.verdict, code=e.code, action=None)
        raise
    if excluded:                                       # the confirmation recorded its own fields in the state file
        st = state.load()
    st.update({"phase": "restore-verified", "installed": False})
    _save_state_soft(st, rep)
    if excluded:
        rep.ok("Stock restored. " + _still_unreadable(excluded))
    rep.ok("Stock system reflashed. Power-cycle to boot stock.")
    rep.warning("This deactivates diskOS but is not a byte-for-byte factory wipe: the diskOS "
                "files under /usr/data (a separate partition) remain, inert - they do nothing "
                "without the boot hook this reflash removed. (The UI embedded in the diskOS "
                "rootfs is gone, since this reflash overwrote that partition with stock.)")
    result = {"ok": True, "debug": d}
    if excluded:
        result["recovery_note"] = _still_unreadable(excluded)
    return result


def do_remove(params, rep, confirm):
    """Remove saved state and owned GUI logs; retain the executable and USB driver."""
    if state.load().get("installed") and not params.get("force"):
        if not confirm({"action": "remove-tool",
                        "consequence": "diskOS still appears to be on the device. This only "
                                       "removes saved installer state and owned GUI logs from THIS "
                                       "computer (run restore-stock first to clear the device)."}):
            return {"ok": False, "aborted": True}
    d, errors = state.wipe_all()
    from . import gui_entry
    try:
        gui_entry.remove_logs()
    except OSError:
        errors.append((gui_entry.LOG_FOLDER, "GUI log cleanup refused or failed; close other installer windows "
                       "and check for redirected or foreign log files before retrying"))
    if errors:
        rep.error(f"could not fully remove {len(errors)} saved state/log item(s):")
        for p, m in errors[:8]:
            rep.log(f"  {p}: {m}")
        return {"ok": False, "errors": errors, "removed": d}
    rep.ok(f"removed all tool state and GUI logs: {d}")
    return {"ok": True, "removed": d}
