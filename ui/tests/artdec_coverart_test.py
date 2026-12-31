# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 diskOS contributors
"""End-to-end tests for Ogg embedded artwork using the standalone diskos-artdec helper."""
import base64
import binascii
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path


def png_chunk(kind, data):
    crc = binascii.crc32(kind + data) & 0xffffffff
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", crc)


def png_image(extra_text=b""):
    chunks = [
        png_chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 2, 0, 0, 0)),
        png_chunk(b"IDAT", zlib.compress(b"\x00\xff\x00\x00")),
    ]
    if extra_text:
        chunks.append(png_chunk(b"tEXt", b"Comment\x00" + extra_text))
    chunks.append(png_chunk(b"IEND", b""))
    return b"\x89PNG\r\n\x1a\n" + b"".join(chunks)


def ogg_page(body, lacing, sequence, flags):
    if sum(lacing) != len(body):
        raise ValueError("Ogg lacing does not match the page body")
    page = bytearray(
        b"OggS\x00" + bytes([flags])
        + struct.pack("<QII", 0, 1, sequence)
        + b"\x00\x00\x00\x00"
        + bytes([len(lacing)]) + bytes(lacing)
        + body
    )
    crc = 0
    for byte in page:
        crc ^= byte << 24
        for _ in range(8):
            if crc & 0x80000000:
                crc = ((crc << 1) ^ 0x04c11db7) & 0xffffffff
            else:
                crc = (crc << 1) & 0xffffffff
    page[22:26] = struct.pack("<I", crc)
    return bytes(page)


def ogg_file(codec, comment):
    if codec == "vorbis":
        ident = (
            b"\x01vorbis" + struct.pack("<I", 0) + b"\x01"
            + struct.pack("<I", 44100) + struct.pack("<iii", 0, 0, 0)
            + b"\xb8\x01"
        )
        tag, framing = b"\x03vorbis", b"\x01"
    elif codec == "opus":
        ident = (
            b"OpusHead" + b"\x01\x01"
            + struct.pack("<HIhB", 0, 48000, 0, 0)
        )
        tag, framing = b"OpusTags", b""
    else:
        raise ValueError(f"unsupported fixture codec: {codec}")

    vendor = b"manual-test"
    comments = (
        struct.pack("<I", len(vendor)) + vendor
        + struct.pack("<I", 1)
        + struct.pack("<I", len(comment)) + comment
        + framing
    )
    comment_packet = tag + comments
    pages = [ogg_page(ident, [len(ident)], 0, 2)]

    sequence = 1
    continued = False
    while len(comment_packet) >= 255:
        pages.append(ogg_page(comment_packet[:255], [255], sequence, int(continued)))
        comment_packet = comment_packet[255:]
        sequence += 1
        continued = True
    pages.append(ogg_page(comment_packet, [len(comment_packet)], sequence, int(continued)))
    return b"".join(pages)


def picture_block(image):
    mime = b"image/png"
    return (
        struct.pack(">I", 3)
        + struct.pack(">I", len(mime)) + mime
        + struct.pack(">I", 0)
        + struct.pack(">IIII", 0, 0, 0, 0)
        + struct.pack(">I", len(image)) + image
    )


class ArtdecCoverArtTests(unittest.TestCase):
    helper = None

    def run_fixture(self, name, codec, comment, expected_status):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            source = root / f"{name}.ogg"
            output = root / name
            source.write_bytes(ogg_file(codec, comment))
            output.mkdir()

            result = subprocess.run(
                [str(self.helper), "art", str(source), str(output)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(
                result.returncode, expected_status,
                f"{name}: stderr={result.stderr!r}",
            )
            if expected_status == 0:
                for filename in ("c.bmp", "t.bmp", "b.bmp"):
                    with self.subTest(output=filename):
                        artifact = output / filename
                        self.assertTrue(artifact.is_file())
                        self.assertGreater(artifact.stat().st_size, 0)

    def test_case_insensitive_vorbis_coverart(self):
        image = png_image()
        self.run_fixture("vorbis-coverart", "vorbis",
                         b"cOvErArT=" + base64.b64encode(image), 0)

    def test_opus_coverart(self):
        image = png_image()
        self.run_fixture("opus-coverart", "opus",
                         b"COVERART=" + base64.b64encode(image), 0)

    def test_coverart_value_split_across_ogg_pages(self):
        image = png_image(b"x" * 230)
        self.run_fixture("split-coverart", "vorbis",
                         b"COVERART=" + base64.b64encode(image), 0)

    def test_metadata_block_picture_still_works(self):
        image = png_image()
        comment = b"METADATA_BLOCK_PICTURE=" + base64.b64encode(picture_block(image))
        self.run_fixture("metadata-block", "vorbis", comment, 0)

    def test_coverartmime_alone_is_not_a_picture(self):
        self.run_fixture("mime-only", "vorbis", b"COVERARTMIME=image/png", 3)


if __name__ == "__main__":
    if len(sys.argv) < 2:
        raise SystemExit(f"usage: {sys.argv[0]} <diskos-artdec executable>")
    ArtdecCoverArtTests.helper = Path(sys.argv.pop(1)).resolve()
    unittest.main()
