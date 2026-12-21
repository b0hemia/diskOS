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
