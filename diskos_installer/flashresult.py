# SPDX-License-Identifier: GPL-3.0-or-later
"""The production result rule: one pure function of the writer's 1 KiB debug readback.

Used by the desktop flasher (flasher.py) as the single result rule. No I/O, no logging, no host, USB or subprocess
imports.

Success requires magic 0x4006E006, DONE 0x55555555, top-level result 0x600DF10C, gate 1 and the expected writer
capacity. A validated gate refusal (E320) needs valid magic/DONE, a recognized refusal in the gate, the identical
top-level refusal and an erase word of exactly zero; any other erase word on that refusal is E321 (UNKNOWN). A
completed gate-1 abort 0xDEAD0001..0xDEAD0006 is a finished failure. Missing, short, poisoned, contradictory or
unrecognized evidence never yields success or "nothing written".
"""
import struct

from . import basegate
from .errors import DEVICE_RESULT_CODES

READBACK_BYTES = 1024
MAGIC = 0x4006E006
DONE = 0x55555555
SUCCESS = 0x600DF10C
PROBE_ONLY = 0x9A7E0B5E
# Logical 128 KiB blocks the production image occupies (flasher.IMG_SIZE = 768 blocks).
NEED_BLOCKS = 100663296 // (128 * 1024)
# The flash chips of the Disc by their READ ID answer (flash/nand_chip.h), for the log and the F103 message only: the
# writer decides. The number is the CHIP_* of the writer; 0 = any other chip.
CHIPS = {1: (b"\xc8\x92", "GD5F2GM7"), 2: (b"\x0b\x12", "XT26G02C")}
# Every build that got as far as the flash chip: the chip and what its page status showed.
K_ID, K_CHIP, K_MAX, K_ODD = range(122, 126)
# The tries of the last block that needed more than one (my_write6.c A_NTRY, A_TRYBLK, A_TRY).
MAX_TRIES = 6
A_NTRY, A_TRYBLK, A_TRY = 32, 33, 104
TRY_STEPS = {
    1: ("reset", {0: "failed"}),
    2: ("unlock", {0: "feature transfer failed"}),
    3: ("erase", {0: "write enable completion unknown",
                  1: "erase command completion unknown",
                  2: "status timeout", 3: "erase failed",
                  5: "status not read"}),
    4: ("program", {0: "write enable completion unknown",
                    1: "data transfer failed",
                    2: "program command completion unknown",
                    3: "status timeout", 4: "program failed",
                    5: "status not read"}),
    5: ("verify", {1: "uncorrectable page", 2: "read error", 3: "wrong data"}),
}


def parse_debug(raw):
    """The writer's debug words from at least 1,024 bytes (256 little-endian uint32). Field offsets mirror
    flash_diskos.sh. Raises ValueError when fewer than 1,024 bytes are given."""
    raw = bytes(raw[:READBACK_BYTES])
    if len(raw) < READBACK_BYTES:
        raise ValueError("short debug readback (%d bytes)" % len(raw))
    w = struct.unpack("<256I", raw)
    nbad = w[20]
    return {
        "magic": w[0],
        "start_block": w[5],
        "nlogblocks": w[6],   # writer's compiled logical-block capacity - MUST cover the whole image
        "done": w[9],
        "skipped": w[10],
        "result": w[16],
        "retried": w[17],
        "worst_retries": w[18],
        "bad_found": nbad,
        "bad_list": [w[40 + i] for i in range(min(nbad, 64))],
    }


def _words(raw):
    raw = bytes(raw[:READBACK_BYTES])
    if len(raw) < READBACK_BYTES:
        return None
    w = struct.unpack("<256I", raw)
    return w if w[0] == MAGIC and w[9] == DONE else None


def _chip(w):
    """(CHIPS number, name for the user, READ ID answer) of the run, or None when it has no chip."""
    answer, chip = struct.pack("<I", w[K_ID]), w[K_CHIP] & 0xFF
    named = next((n for n, (code, _) in CHIPS.items() if answer[:2] == code), 0)
    if w[K_CHIP] >> 8 != 1 or chip != named:
        return None
    code = "%02X %02X" % tuple(answer[:2])
    return chip, "%s, %s" % (code, CHIPS[chip][1] if chip else "not known to this installer"), answer


def _status_text(chip, c0):
    """What the ECC field of C0 says after a page read, by the rule of that chip."""
    n = c0 >> 4 & 15
    if chip == 2:
        return ("no bit errors" if n == 0 else "not correctable" if n == 15 else
                "correction status %d, not described by the maker, accepted by the Disc's own system" % n if n > 8 else
                "%d bit%s corrected" % (n, "" if n == 1 else "s"))
    text = ("no bit errors", "bits corrected", "not correctable",
            "corrected at the limit, refused by the Disc's own system")[n & 3]
    return text if chip else "for a GD5F2GM7 this would be: " + text


def chip_lines(raw):
    """Log lines on the flash chip; [] when this run did not ask it. They never decide the result."""
    w = _words(raw)
    if w and w[K_CHIP] == 0x200:
        return ["flash chip: ID unreadable or inconsistent; stopped before unlock"]
    known = w and _chip(w)
    if not known:
        return []
    chip, name, answer = known
    lines = ["flash chip: ID " + name + (
        "" if chip else "; its page status was read by the rule for C8 92, as in earlier versions (all four bytes: %s)" % answer.hex())]
    if w[K_MAX] >> 8:
        lines.append("most corrected bits in one page: %s, in %d page read(s)" % (
            w[K_MAX] & 255 if w[K_MAX] & 255 <= 8 else _status_text(chip, w[K_MAX] << 4 & 255), w[K_MAX] >> 8))
    if w[K_ODD]:
        lines.append("%d page read(s) had a correction status from 9 to 14, which the chip's maker does not describe" % w[K_ODD])
    return lines


def try_lines(raw):
    """Log lines on the tries of the last block that needed more than one."""
    w = _words(raw)
    if not w or not w[A_NTRY]:
        return []
    chip = (_chip(w) or (0,))[0]
    return ["failed tries at physical block %d:" % w[A_TRYBLK]] + [
        "  try %d: %s" % (i + 1, _try_text(chip, *w[A_TRY + 3 * i:A_TRY + 3 * i + 3]))
        for i in range(min(w[A_NTRY], MAX_TRIES))]


def block_failure(raw):
    """The words for the user's F103 message: the chip and how the last try at the block ended; "" for any other end."""
    w = _words(raw)
    if not w or w[16] != 0xDEAD0003 or not w[A_NTRY] or w[A_TRYBLK] != w[17] or not _chip(w):
        return ""
    chip, name, _ = _chip(w)
    i = 3 * (min(w[A_NTRY], MAX_TRIES) - 1)
    return "flash chip %s; block %d, last of %d tries: %s" % (
        name, w[17], min(w[A_NTRY], MAX_TRIES), _try_text(chip, *w[A_TRY + i:A_TRY + i + 3]))


def _try_text(chip, a, b, c):
    name, details = TRY_STEPS.get(a >> 28, ("step %d" % (a >> 28), {}))
    detail = (a >> 24) & 15
    out = name + (" page %d" % (a & 0xFF) if a >> 28 in (4, 5) else "") + ": " + details.get(detail, "detail %d" % detail)
    wrong = " at byte %d (0x%02X, should be 0x%02X)" % (c >> 16, c & 255, (c >> 8) & 255)
    if a >> 28 == 5 and detail == 3:
        out += wrong
    elif a >> 28 == 5 and b & (1 << 26):                 # refused by its status; the bytes were compared all the same
        out += ", all its bytes are right" if b & (1 << 27) else ", bytes wrong from" + wrong[3:]
    regs = ["status 0x%02X" % (b & 255)] if b & (1 << 24) else ["status unknown"]
    if a >> 28 == 5 and b & (1 << 24):
        regs[0] += ": " + _status_text(chip, b & 255)
    return "%s (%s)" % (out, ", ".join(regs))


def classify_readback(raw, need_blocks=NEED_BLOCKS):
    """Classify the writer's readback. Pure: no I/O, no logging. Returns a dict with:
      kind: "E302" (short), "E321", "E320", "E310", "E311" or "OK";
      completed: True only when the writer is known to have finished (E320, a finished abort, E311, OK);
      debug, verdict: parse_debug() and basegate.read_verdict() (None for E302);
      fcode, name: the device result code and its meaning ("F000"/"UNKNOWN..." unless validated);
      ok, cap_ok, need_blocks, length (bytes given, at most 1,024 are read)."""
    raw = bytes(raw[:READBACK_BYTES])
    out = {"kind": None, "completed": False, "debug": None, "verdict": None, "fcode": "F000", "name": "UNKNOWN",
           "ok": False, "cap_ok": False, "need_blocks": need_blocks, "length": len(raw)}
    if len(raw) < READBACK_BYTES:
        out["kind"] = "E302"
        return out
    d = parse_debug(raw)
    verdict = basegate.read_verdict(raw)
    out["debug"], out["verdict"] = d, verdict
    complete = d["magic"] == MAGIC and d["done"] == DONE
    refusal = verdict["result"] in basegate.GATE_CODES and verdict["result"] not in (1, PROBE_ONLY)
    if complete and refusal and d["result"] == verdict["result"]:
        # the gate refused: the writer returned before unlocking/erasing anything
        if struct.unpack_from("<I", raw, basegate.G_ERASING * 4)[0] != 0:
            out["kind"] = "E321"
            return out
        out["kind"], out["completed"] = "E320", True
        return out
    ok = complete and d["result"] == SUCCESS and verdict["result"] == 1
    # DONE alone is insufficient: accept only success or a known post-gate abort.
    out["completed"] = complete and verdict["result"] == 1 and (ok or 0xDEAD0001 <= d["result"] <= 0xDEAD0006)
    # SAFETY: the writer only programs its compiled NLOGBLOCKS (dbg[6]) logical blocks. If that is
    # fewer than the image occupies, the TAIL is silently dropped - and squashfs keeps its
    # inode/directory/fragment tables at the tail, so a truncated image mounts-fails and won't
    # boot, WHILE the device still reports SUCCESS for the part it did write. Require the writer's
    # capacity to cover the whole image. (This is exactly the 580-vs-768 bug; this check catches it.)
    out["cap_ok"] = d["nlogblocks"] == need_blocks
    fcode, name = DEVICE_RESULT_CODES.get(d["result"], ("F000", "UNKNOWN")) if complete else ("F000", "UNKNOWN")
    if not ok and "nothing written" in name:
        fcode, name = "F000", "UNKNOWN (unvalidated refusal)"
    out["fcode"], out["name"], out["ok"] = fcode, name, ok
    out["kind"] = "E310" if not ok else "E311" if not out["cap_ok"] else "OK"
    return out
