# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 diskOS contributors
"""Installed-base gate: what the Disc must already be running before a rootfs can be written, and the flash plan that
tells the NAND writer (flash/my_write6.c) to check it.

A diskOS image replaces only the main rootfs; the kernel and the recovery system stay as they are on the Disc. So an
image built from firmware X may only be written onto a Disc whose main kernel + recovery kernel + recovery rootfs are
exactly X's. The writer checks that ON THE DEVICE, in the same USB session, before it unlocks or erases anything; this
module holds the exact identities (from FiiO's official packages, tools/base_catalogue.py) and builds/reads the plan.

Catalogue: every component reassembled from the official update packages and checked against their signed manifests
(size + SHA-256); V2.57's also measured on a real Disc. The recovery VERSION is not an identity: V2.09 ships a different
"recovery 17" build than V2.28/V2.40.
"""
import hashlib
import struct

# MAIN_OS_VER -> base. Lengths in bytes; each is what the component's own header gives (uImage size+64, squashfs
# bytes_used rounded up to 4 KiB), which is how the writer finds it on the NAND.
CATALOGUE = {
    "209": {"id": "v209-r17a", "name": "V2.09 (recovery 17, early build)",
            "main_kernel": (4415552, "f843cfcc28fe3c0d26bf27e35a2d8d595aa200ef82750200c888af5348f4f033"),
            "recovery_kernel": (4042816, "db8a2a7aaf286c381e8a760481fa13b3168a1716ef510834bdea03495a8876df"),
            "recovery_rootfs": (14151680, "367ea3159ad63c63ea8b2d752d3fa1f4d5fc292171db846c82fcfec360389331")},
    "228": {"id": "v228-r17", "name": "V2.28 (recovery 17)",
            "main_kernel": (4423744, "f3c1820f5258a319eca820e0e6d64a4bac764ae36a9eac5de05f255d8910cfeb"),
            "recovery_kernel": (4042816, "5da45c40894c2101249c91063bc164a67f850e1f0b3e7bdf39856e940c26b314"),
            "recovery_rootfs": (14151680, "b093b73076bf4e6040b0d90f8e1a042818db3a8417ea6da520d3de4c10dbb4c5")},
    "240": {"id": "v240-r17", "name": "V2.40 (recovery 17)",
            "main_kernel": (4423744, "5ce48bb5b5e2149777ed367b4bc68146ff132ec45e3a461e62c916d0a3ab2a7a"),
            "recovery_kernel": (4042816, "5da45c40894c2101249c91063bc164a67f850e1f0b3e7bdf39856e940c26b314"),
            "recovery_rootfs": (14151680, "b093b73076bf4e6040b0d90f8e1a042818db3a8417ea6da520d3de4c10dbb4c5")},
    "257": {"id": "v257-r18", "name": "V2.57 (recovery 18)",
            "main_kernel": (4423744, "1a9484efcb64c391b23910306e867cb628af07e059d0d1ccc13e85269e030ed2"),
            "recovery_kernel": (4051008, "9561ccb7ad1bd752eb421509847760a5a88d4ccb49c8a75eb6710b1e9aaf9113"),
            "recovery_rootfs": (16527360, "73b0f8e834d36c0fae9b23f8832df59195bd0f4252a42a1afe4dd15ce0898780")},
    # V2.73: main kernel = FiiO's OTA-set xImage (uImage header size+64 = file size = 4423744; sha256 of the whole
    # image, as for the other entries). Its recovery is recovery 18, byte-identical to V2.57's (FiiO's recovery
    # ota_v18 manifest and image list are unchanged), so the recovery identities are V2.57's.
    "273": {"id": "v273-r18", "name": "V2.73 (recovery 18)",
            "main_kernel": (4423744, "74c021b70d2f13c15fb0b66f98fef0e26de49b179466fb448b0a21387a6c8153"),
            "recovery_kernel": (4051008, "9561ccb7ad1bd752eb421509847760a5a88d4ccb49c8a75eb6710b1e9aaf9113"),
            "recovery_rootfs": (16527360, "73b0f8e834d36c0fae9b23f8832df59195bd0f4252a42a1afe4dd15ce0898780")},
}
PARTS = ("main_kernel", "recovery_kernel", "recovery_rootfs")


def catalogue_fingerprint():
    """SHA-256 of the catalogue in a canonical form; recorded in every plan and backup manifest."""
    h = hashlib.sha256()
    for ver in sorted(CATALOGUE):
        e = CATALOGUE[ver]
        h.update(("%s|%s|" % (ver, e["id"])).encode())
        for p in PARTS:
            h.update(("%d:%s|" % e[p]).encode())
    return h.digest()


# ---- the flash plan the writer reads at BLOB (0xa0b00000) --------------------------------------------------------------
BLOB_MAGIC = 0x42534744      # "DGSB"
BLOB_SCHEMA = 1              # the plain plan: every page of all three base partitions must read and match
BLOB_SCHEMA_CONFIRMED = 2    # a plan listing the recovery-rootfs pages the user confirmed as unreadable (issue #40)
WRITER_SCHEMAS = 2           # the pinned writer's descriptor capability: it reads schema 1 and schema 2 plans
BLOB_WORDS = 68
PAGE = 2048
MAX_EXCLUDED = 8             # at most 8 unreadable recovery-rootfs pages, never its first page
# the three base partitions in physical 128 KiB blocks (my_write6.c PART_START / PART_BLOCKS), 64 pages per block
PART_BLOCKS = {"main_kernel": (16, 64), "recovery_kernel": (1104, 64), "recovery_rootfs": (1168, 200)}
PART_LABEL = {"main_kernel": "main kernel", "recovery_kernel": "recovery kernel", "recovery_rootfs": "recovery rootfs"}


def _digest_words(hexdigest):
    """A SHA-256 as the writer holds it: 8 words, word i = big-endian bytes 4i..4i+3."""
    b = bytes.fromhex(hexdigest)
    return [int.from_bytes(b[4 * i:4 * i + 4], "big") for i in range(8)]


def check_excluded(main_os_ver, pages):
    """The confirmed-page list of a schema-2 plan as the writer requires it: 1..8 strictly increasing recovery-rootfs
    logical pages, never page 0, inside the catalogue length. Returns the list; raises ValueError otherwise."""
    pages = list(pages)
    npages = -(-CATALOGUE[main_os_ver]["recovery_rootfs"][0] // PAGE)
    if not 1 <= len(pages) <= MAX_EXCLUDED:
        raise ValueError("between 1 and %d excluded pages are allowed, got %d" % (MAX_EXCLUDED, len(pages)))
    for i, p in enumerate(pages):
        if type(p) is not int or not 1 <= p < npages or (i and p <= pages[i - 1]):
            raise ValueError("excluded pages must be increasing logical pages 1..%d: %r" % (npages - 1, pages))
    return pages


def masked_recovery_digest(main_os_ver, recovery_rootfs_path, pages):
    """SHA-256 (hex) of the catalogue recovery rootfs of `main_os_ver` with exactly `pages` (logical 2 KiB pages) zeroed,
    as the writer hashes an unreadable page. The reference bytes must first match the catalogue exactly (size +
    SHA-256): the masked digest is derived from those same verified bytes. Raises ValueError otherwise."""
    pages = check_excluded(main_os_ver, pages)
    length, sha = CATALOGUE[main_os_ver]["recovery_rootfs"]
    with open(recovery_rootfs_path, "rb") as f:
        data = f.read(length + 1)
    if len(data) != length or hashlib.sha256(data).hexdigest() != sha:
        raise ValueError("the reference recovery rootfs is not FiiO's %s recovery rootfs" % CATALOGUE[main_os_ver]["name"])
    masked = bytearray(data)
    for p in pages:
        end = min((p + 1) * PAGE, length)
        masked[p * PAGE:end] = bytes(end - p * PAGE)
    return hashlib.sha256(bytes(masked)).hexdigest()


def validate_exclusion(exclusion):
    if not isinstance(exclusion, dict) or set(exclusion) != {
            "pages", "recovery_rootfs", "image_sha256"}:
        raise ValueError("invalid recovery-page confirmation")
    if (not isinstance(exclusion["pages"], list)
            or not isinstance(exclusion["recovery_rootfs"], str)
            or not isinstance(exclusion["image_sha256"], str)):
        raise ValueError("confirmation requires a page list, reference path and image digest")


def build_plan(main_os_ver, image_path, excluded=None, recovery_rootfs_path=None,
               expected_image_sha256=None):
    """The immutable plan for writing `image_path` (a padded diskOS/stock rootfs image) onto a Disc that must be on the
    base of `main_os_ver`. Returns the 272-byte blob. Raises KeyError for a version without a complete base entry.
    With `excluded` (only after the user confirmed exactly those unreadable recovery-rootfs pages, issue #40): a
    schema-2 plan whose recovery-rootfs digest is the catalogue one with those pages zeroed, computed from the verified
    reference bytes at `recovery_rootfs_path`. Everything else is as in the schema-1 plan."""
    base = CATALOGUE[main_os_ver]
    rr_sha = base["recovery_rootfs"][1]
    if excluded is not None:
        if recovery_rootfs_path is None:
            raise ValueError("a plan with excluded pages needs the verified reference recovery rootfs")
        excluded = check_excluded(main_os_ver, excluded)
        rr_sha = masked_recovery_digest(main_os_ver, recovery_rootfs_path, excluded)
    h = hashlib.sha256()
    size = 0
    with open(image_path, "rb") as f:
        while True:
            chunk = f.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
            size += len(chunk)
    if expected_image_sha256 is not None and h.hexdigest() != expected_image_sha256:
        raise ValueError("the image changed after the first run; start again")
    w = [BLOB_MAGIC, BLOB_SCHEMA, BLOB_WORDS * 4, 0] if excluded is None else \
        [BLOB_MAGIC, BLOB_SCHEMA_CONFIRMED, BLOB_WORDS * 4, 1]
    w += list(struct.unpack("<4I", base["id"].encode().ljust(16, b"\0")[:16]))
    for p in PARTS:
        length, sha = base[p]
        w += [length] + _digest_words(rr_sha if p == "recovery_rootfs" else sha)
    w += [size] + _digest_words(h.hexdigest())
    w += list(struct.unpack(">8I", catalogue_fingerprint()))
    if excluded is None:
        w += [0] * 8                                      # reserved, must be zero
    else:
        w += excluded + [0xFFFFFFFF] * (8 - len(excluded))
    body = struct.pack("<60I", *w)
    w += list(struct.unpack(">8I", hashlib.sha256(body).digest()))
    assert len(w) == BLOB_WORDS
    return struct.pack("<%dI" % BLOB_WORDS, *w)


# ---- reading the writer's verdict ------------------------------------------------------------------------------------
G_RESULT, G_A0, G_B0, G_PART, G_ECC_CORR, G_ECC_BAD, G_IMG_SHA, G_SUBCODE, G_ERASING, G_VARIANT, G_BADPOS = \
    128, 129, 130, 131, 161, 162, 163, 171, 172, 173, 200
G_SCHEMA, G_SURV_N, G_RECOVERED, G_SURV = 174, 224, 225, 226   # survey: count, re-read recoveries, 8 x {logical, physical}

GATE_CODES = {
    1: "base verified",
    0x9A7E0B5E: "probe: base read (nothing checked, nothing written)",
    0xDEAD0001: "the NAND did not respond to reset",
    0xDEAD0007: "the flash plan was missing or damaged",
    0xDEAD0008: "the Disc is not on the firmware base this image was built for",
    0xDEAD0009: "the image in the device's memory is not the one the plan was made for",
    0xDEAD000A: "the NAND was not in its power-on state (ECC off or already unlocked)",
    0xDEAD000B: "a base partition has an unreadable page (uncorrectable ECC)",
    0xDEAD000C: "a base partition's bad-block marker could not be read reliably",
    0xDEAD000D: "a base partition has no good blocks",
    0xDEAD000E: "a base partition page could not be read",
    0xDEAD0010: "the kernel partition does not hold a kernel image",
    0xDEAD0011: "the recovery partition does not hold a squashfs",
    0xDEAD0012: "a base component claims to be longer than its partition",
    0xDEAD0013: "the recovery system has unreadable pages",
    0xDEAD0015: "the flash chip did not identify itself",
}


def _hex(words):
    return b"".join(struct.pack(">I", x) for x in words).hex()


def read_verdict(dbg):
    """Parse the writer's 1 KiB debug block. Returns a dict: result code, observed base parts (length + sha256, for the
    parts it got to), the catalogue base they match (or None), and flags."""
    w = struct.unpack("<256I", dbg[:1024])
    obs, bad_pos = {}, {}
    for i, p in enumerate(PARTS):
        o = w[G_PART + 10 * i:G_PART + 10 * i + 10]
        if o[0]:
            obs[p] = (o[0], _hex(o[1:9]) if any(o[1:9]) else None, o[9])   # (len, sha or None, bad blocks)
        bad_pos[p] = [b for b in w[G_BADPOS + 8 * i:G_BADPOS + 8 * i + min(o[9], 8)]]
    matched = None
    if all(p in obs and obs[p][1] for p in PARTS):
        for ver, e in CATALOGUE.items():
            if all(obs[p][0] == e[p][0] and obs[p][1] == e[p][1] for p in PARTS):
                matched = ver
                break
    n = w[G_SURV_N]
    survey = {"count": n, "recovered": w[G_RECOVERED],
              "pages": [(w[G_SURV + 2 * i], w[G_SURV + 2 * i + 1]) for i in range(min(n, MAX_EXCLUDED))]}
    return {"result": w[G_RESULT], "meaning": GATE_CODES.get(w[G_RESULT], "unknown result 0x%08X" % w[G_RESULT]),
            "subcode": w[G_SUBCODE], "a0": w[G_A0], "b0": w[G_B0], "ecc_corrected": w[G_ECC_CORR],
            "ecc_bad_page": None if w[G_ECC_BAD] == 0xFFFFFFFF else w[G_ECC_BAD],
            "erase_started": w[G_ERASING] == 1, "variant": w[G_VARIANT], "schema": w[G_SCHEMA], "observed": obs,
            "matched_base": matched, "bad_positions": bad_pos, "image_sha256": _hex(w[G_IMG_SHA:G_IMG_SHA + 8]),
            "survey": survey}


def page_region(page):
    """(partition, block, page-in-block) for a physical NAND page inside a base partition, else (None, block, page)."""
    block, pg = divmod(page, 64)
    for p in PARTS:
        start, nblk = PART_BLOCKS[p]
        if start <= block < start + nblk:
            return p, block, pg
    return None, block, pg


def describe_page(page):
    """'physical page N (recovery rootfs, block B page P)' for logs and messages."""
    p, block, pg = page_region(page)
    return "physical page %d (%s, block %d page %d)" % (page, PART_LABEL.get(p, "outside the base partitions"), block, pg)


def parts_summary(verdict, target_ver):
    """'main kernel V2.57 ok; recovery kernel V2.57 ok; recovery rootfs length ok' - what the gate saw of each base
    part against the target base (a part it did not get to is 'not read')."""
    want = CATALOGUE[target_ver]
    ver = want["name"].split(" ")[0]
    out = []
    for p in PARTS:
        o = verdict["observed"].get(p)
        if o is None:
            state = "not read"
        elif o[0] != want[p][0]:
            state = "length differs"
        elif o[1] is None or (p == "recovery_rootfs" and verdict.get("survey", {}).get("count")):
            state = "length ok"             # no digest, or one with unreadable pages zeroed (checked by the host)
        elif o[1] == want[p][1]:
            state = ver + " ok"
        else:
            state = "differs from " + ver
        out.append("%s %s" % (PART_LABEL[p], state))
    return "; ".join(out)


def survey_lines(verdict):
    """The log line for a reported recovery-rootfs survey (logical page, its offset and physical page)."""
    s = verdict["survey"]
    pages = ", ".join("logical %d (offset 0x%X), physical %d" % (lg, lg * PAGE, ph) for lg, ph in s["pages"])
    more = "" if s["count"] <= len(s["pages"]) else " (+%d more not listed)" % (s["count"] - len(s["pages"]))
    return ("recovery rootfs unreadable: %d page(s): %s%s; pages recovered on re-read: %d"
            % (s["count"], pages or "none", more, s["recovered"]))


def refusal_message(verdict, target_ver, confirmed=None):
    """Plain words for a refused flash (nothing was written). `confirmed`: the page list of a schema-2 run."""
    want = CATALOGUE[target_ver]["name"]
    have = verdict.get("matched_base")
    if verdict["result"] == 0xDEAD0008:
        if confirmed is not None or verdict.get("survey", {}).get("count"):
            return ("Nothing was written. The Disc did not match the required firmware base, "
                    "and unreadable recovery pages were reported during this operation. "
                    "A FiiO firmware update could switch the Disc into damaged recovery. "
                    "Keep the flash log and get help before attempting an update.")
        if have and {have, target_ver} == {"257", "273"}:
            return ("Nothing was written. This Disc is running %s, but %s was selected. Choose the version the Disc "
                    "reports and start again. No firmware downgrade is needed."
                    % (CATALOGUE[have]["name"], want))
        if have:
            return ("Nothing was written. This Disc is running %s, but the selected image is built for %s. A diskOS "
                    "install only replaces the main system; the kernel and recovery come from FiiO's full update. "
                    "Install FiiO's full %s update first, let it finish and boot once, then run the installer again."
                    % (CATALOGUE[have]["name"], want, want.split(" ")[0]))
        return ("Nothing was written. This Disc's kernel/recovery are not a FiiO release this installer knows, so it "
                "cannot confirm the image fits. Install FiiO's full %s update first, then run the installer again."
                % want.split(" ")[0])
    if verdict["result"] == 0xDEAD000A:
        return "Nothing was written. Unplug the Disc, turn it fully off, enter boot mode again and retry."
    if verdict["result"] == 0xDEAD0015:
        return ("Nothing was written. The Disc's flash chip did not identify itself. Unplug the Disc, turn it fully off, "
                "enter boot mode again and retry.")
    if verdict["result"] == 0xDEAD000B and verdict.get("ecc_bad_page") is not None:
        part = page_region(verdict["ecc_bad_page"])[0]
        return ("Nothing was written: the %s has an unreadable page (page %d). Keep the log and get help; do not use "
                "tools that skip this check." % (PART_LABEL.get(part, "base partition"), verdict["ecc_bad_page"]))
    if verdict["result"] == 0xDEAD0013:
        n = verdict["survey"]["count"]
        if confirmed is not None:
            if n == 0:
                return "Nothing was written. All previously unreadable recovery pages could be read this time."
            return "Nothing was written. The unreadable recovery pages changed since you confirmed."
        return ("Nothing was written: the recovery system has %d unreadable page(s). Keep the log and get help; do "
                "not use tools that skip this check." % n)
    return "Nothing was written: %s." % verdict["meaning"]


def survey_offer(raw, target_ver, image_sha256, recovery_rootfs_path):
    """Issue #40: may the user be asked to continue with the unreadable recovery-rootfs pages this readback reports?
    Returns (pages, None) when every condition holds, else (None, reason). `raw` must be this run's fresh readback,
    `image_sha256` the host's hash of the image it sent, `recovery_rootfs_path` the reference reassembled from the
    official zip (or None). Conditions: a complete production refusal 0xDEAD0013 under a schema-1 plan with nothing
    erased; the image the writer hashed is this image; the main kernel and the recovery kernel are exactly the target's
    (length + SHA-256) and the recovery rootfs has the target's length; 1..8 unreadable pages, listed completely, as
    strictly increasing logical pages >= 1 inside the recovery rootfs whose physical pages lie in the recovery rootfs
    blocks and agree with the reported bad blocks; and the writer's digest of the recovery rootfs (unreadable pages
    hashed as zeros) equals the verified reference with exactly those pages zeroed, so every readable byte matched."""
    raw = bytes(raw or b"")[:1024]
    if len(raw) < 1024:
        return None, "short readback"
    w = struct.unpack("<256I", raw)
    v = read_verdict(raw)
    if w[0] != 0x4006E006 or w[9] != 0x55555555:
        return None, "the writer did not finish"
    if w[16] != 0xDEAD0013 or v["result"] != 0xDEAD0013:
        return None, "not an unreadable-recovery-pages refusal"
    if w[G_ERASING] != 0 or v["variant"] != 1 or v["schema"] != BLOB_SCHEMA:
        return None, "not a schema-1 production gate refusal with nothing erased"
    if v["image_sha256"] != image_sha256:
        return None, "the writer checked a different image"
    want, obs = CATALOGUE[target_ver], v["observed"]
    for p in ("main_kernel", "recovery_kernel"):
        if p not in obs or (obs[p][0], obs[p][1]) != tuple(want[p]):
            return None, "the %s is not the target's" % PART_LABEL[p]
    rr = obs.get("recovery_rootfs")
    if rr is None or rr[0] != want["recovery_rootfs"][0] or rr[1] is None:
        return None, "the recovery rootfs length is not the target's"
    s = v["survey"]
    n = s["count"]
    if not 1 <= n <= MAX_EXCLUDED or len(s["pages"]) != n:
        return None, "%d unreadable recovery pages (at most %d can be confirmed)" % (n, MAX_EXCLUDED)
    start, nblk = PART_BLOCKS["recovery_rootfs"]
    npages = -(-want["recovery_rootfs"][0] // PAGE)
    nbad = rr[2]
    bads = v["bad_positions"]["recovery_rootfs"]
    if any(not start <= b < start + nblk for b in bads) or bads != sorted(set(bads)):
        return None, "inconsistent bad-block report"
    if npages > (nblk - nbad) * 64:
        return None, "the recovery rootfs does not fit its reported good blocks"
    reported_good = {}
    prev = (0, -1)
    for lg, ph in s["pages"]:
        blk, pg = divmod(ph, 64)
        if not (prev[0] < lg < npages and ph > prev[1] and start <= blk < start + nblk and pg == lg % 64
                and blk >= start + lg // 64):
            return None, "inconsistent unreadable-page report"
        if blk in bads or reported_good.setdefault(blk, lg // 64) != lg // 64:
            return None, "unreadable page does not map to its block"
        prev = (lg, ph)
    least = most = 0
    truncated = nbad > len(bads)
    for blk in range(start, start + nblk):
        if blk in bads:
            continue
        if blk in reported_good:
            rank = reported_good[blk]
            if not least <= rank <= most:
                return None, "unreadable page does not map to its block"
            least = most = rank + 1
        elif truncated and blk > bads[-1]:
            # An unreported bad block can occur only after the last recorded one.
            most += 1
        else:
            least += 1
            most += 1
    if not least <= nblk - nbad <= most:
        return None, "inconsistent recovery bad-block count"
    pages = [lg for lg, _ in s["pages"]]
    if not recovery_rootfs_path:
        return None, "no reference recovery rootfs (the official firmware zip is needed)"
    try:
        masked = masked_recovery_digest(target_ver, recovery_rootfs_path, pages)
    except (OSError, ValueError) as e:
        return None, "reference recovery rootfs unusable: %s" % e
    if masked != rr[1]:
        return None, "a readable part of the recovery system differs from FiiO's"
    return pages, None
