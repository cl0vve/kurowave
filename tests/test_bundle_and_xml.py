import glob
import importlib.util
import math
import os
from pathlib import Path
import struct
import tempfile
import unittest
import xml.etree.ElementTree as ET
import zipfile
from PIL import Image

DIST = r"E:\forza mods\dist-rebuilt"


def _audio_overlay_dir() -> str:
    for rel in (r"mediapc\Audio", r"media\Audio"):
        candidate = os.path.join(DIST, rel)
        if os.path.isdir(candidate):
            return candidate
    return os.path.join(DIST, r"mediapc\Audio")


class KuroWaveBundleTests(unittest.TestCase):
    def test_required_dist_files_exist(self):
        audio_dir = _audio_overlay_dir()
        for rel in [
            "version.dll",
            "KuroWave.exe",
            r"fh6-radio\WebView2Loader.dll",
            r"fh6-radio\config.toml",
            r"fh6-radio\ui\index.html",
            r"fh6-radio\ui\kurowave-logo.png",
            r"fh6-radio\ui\kurowave-mark.png",
        ]:
            self.assertTrue(os.path.isfile(os.path.join(DIST, rel)), f"Missing {rel}")
        for rel in [
            r"FMODBanks\R9_Tracks_CU1.bank",
            r"FMODBanks\R9_Tracks_CU1.assets.bank",
        ]:
            self.assertFalse(
                os.path.exists(os.path.join(audio_dir, rel)),
                f"Obsolete fake bank override present (conflicts with stock R9): {rel}",
            )

    def test_no_obsolete_cloudbeats_files_in_dist(self):
        for rel in [
            "HorizonCloudBeats.exe",
            r"fh6-radio\ui\CloudBeats.png",
            r"fh6-radio\ui\horizonlogo.png",
        ]:
            self.assertFalse(os.path.exists(os.path.join(DIST, rel)), f"Obsolete file present: {rel}")

    def test_logo_png_transparent_corners(self):
        for name in ["kurowave-logo.png", "kurowave-mark.png"]:
            with Image.open(os.path.join(DIST, r"fh6-radio\ui", name)) as im:
                self.assertEqual(im.mode, "RGBA")
                w, h = im.size
                for pt in [(0, 0), (w - 1, 0), (0, h - 1), (w - 1, h - 1)]:
                    self.assertEqual(im.getpixel(pt)[3], 0, f"{name} corner {pt} not transparent")

    def test_html_credits_and_zero_em_dash(self):
        with open(os.path.join(DIST, r"fh6-radio\ui\index.html"), encoding="utf-8") as f:
            html = f.read()
        self.assertEqual(html.count("\u2014"), 0)
        for marker in [
            "g0ldyy",
            "GPLv3",
            "github.com/sponsors/g0ldyy",
            "ko-fi.com/g0ldyy",
            "github.com/g0ldyy/fh6-universal-radio",
            "by <strong>clovve</strong>",
        ]:
            self.assertIn(marker, html)

    def test_radio_xmls_dec2026_patched(self):
        audio_dir = _audio_overlay_dir()
        xmls = sorted(glob.glob(os.path.join(audio_dir, "RadioInfo_*.xml")))
        self.assertEqual(len(xmls), 10)
        for p in xmls:
            with open(p, "rb") as f:
                raw = f.read()
            self.assertEqual(raw.count(b"CloudBeats"), 0, f"CloudBeats found in {p}")
            ET.fromstring(raw)
            root = ET.fromstring(raw.decode("utf-8-sig"))
            stations = root.findall(".//RadioStation")
            self.assertEqual(len(stations), 10)
            sm = [s for s in stations if s.attrib.get("Name") == "Streamer Mode"][0]
            samples = sm.find("./SampleList[@Type='Track']").findall("Sample")
            self.assertGreaterEqual(len(samples), 50, f"Too few Streamer Mode tracks in {p} (triggers 0x28af1fe recursion)")
            sample_names = set()
            for s in samples:
                sname = s.attrib["SoundName"]
                self.assertNotIn("R9_", sname, f"R9 track left in {p}: {sname}")
                self.assertEqual(s.attrib["DisplayName"], "KuroWave")
                self.assertEqual(s.attrib["Artist"], "KuroWave")
                sample_names.add(sname)
            for empty_type in ("TrackLFE", "DJ", "Stinger", "StingerLFE"):
                sl = sm.find(f"./SampleList[@Type='{empty_type}']")
                self.assertEqual(len(sl.findall("Sample")), 0, f"Non-empty {empty_type} in {p}")
            for pl in ("FreeRoam", "Event"):
                entries = sm.find(f"./PlayList[@Type='{pl}']").findall("Entry")
                self.assertGreaterEqual(len(entries), 50, f"Too few {pl} entries in {p}")
                for e in entries:
                    self.assertIn(e.attrib["Name"], sample_names, f"Dangling {pl} entry in {p}")

    def test_ingame_anthem_zip_patched_with_kurowave(self):
        for rel in (
            r"mediapc\UI\Textures\Anthem.zip",
            r"mediapc\UI\Textures\HiRes\Anthem.zip",
        ):
            zpath = os.path.join(DIST, rel)
            self.assertTrue(os.path.isfile(zpath), f"Missing {rel}")
            with zipfile.ZipFile(zpath, "r") as z:
                entry = "HUD/RadioLogos/Streamer_Mode.swatchbin"
                self.assertIn(entry, z.namelist())
                data = z.read(entry)
            header_size = struct.unpack_from("<I", data, 8)[0]
            self.assertEqual(header_size, 140)
            hcxt = data.find(b"HCXT")
            self.assertGreaterEqual(hcxt, 0)
            w, h = struct.unpack_from("<II", data, hcxt + 0x20)
            expected_bc7 = math.ceil(w / 4) * math.ceil(h / 4) * 16
            self.assertEqual(len(data) - header_size, expected_bc7)
            self.assertGreater(len(data) - header_size, 0)

    @staticmethod
    def _parse_extra_tags(extra: bytes):
        pos = 0
        out = []
        while pos + 4 <= len(extra):
            tag, sz = struct.unpack_from("<HH", extra, pos)
            val = extra[pos + 4 : pos + 4 + sz]
            out.append((tag, val))
            pos += 4 + sz
        return out

    def test_anthem_zip_no_stale_forza_0x1123_extra_field(self):
        for rel in (
            r"mediapc\UI\Textures\Anthem.zip",
            r"mediapc\UI\Textures\HiRes\Anthem.zip",
        ):
            zpath = os.path.join(DIST, rel)
            with zipfile.ZipFile(zpath, "r") as z, open(zpath, "rb") as raw_f:
                self.assertIsNone(z.testzip(), f"CRC failure in {rel}")
                for info in z.infolist():
                    raw_f.seek(info.header_offset)
                    sig, _, _, _, _, _, _, _, _, fn_len, ex_len = struct.unpack_from(
                        "<IHHHHHIIIHH", raw_f.read(30)
                    )
                    self.assertEqual(sig, 0x04034B50)
                    raw_f.seek(fn_len, os.SEEK_CUR)
                    local_extra = raw_f.read(ex_len)
                    payload_off = info.header_offset + 30 + fn_len + ex_len
                    for src_label, extra_bytes in (("CD", info.extra), ("LFH", local_extra)):
                        for tag, val in self._parse_extra_tags(extra_bytes):
                            if tag == 0x1123 and len(val) >= 4:
                                offset_val = struct.unpack_from("<I", val, 0)[0]
                                self.assertEqual(
                                    offset_val,
                                    payload_off,
                                    f"{rel} {info.filename} ({src_label}) stale 0x1123 offset "
                                    f"{offset_val} != {payload_off}",
                                )

    def test_convert_logo_update_zip_strips_forza_0x1123(self):
        script_path = Path(__file__).resolve().parent.parent / "scripts" / "convert_logo.py"
        spec = importlib.util.spec_from_file_location("convert_logo", script_path)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)

        with tempfile.TemporaryDirectory() as td:
            zp = Path(td) / "Anthem.zip"
            stale_extra = b"\x23\x11\x04\x00\x00\x10\x00\x00"
            with zipfile.ZipFile(zp, "w", compression=zipfile.ZIP_DEFLATED) as z:
                for fn, payload in [
                    ("A_Current.swatchbin", b"burG" + b"\x00" * 64),
                    ("HUD/RadioLogos/Streamer_Mode.swatchbin", b"burG" + b"\x01" * 64),
                ]:
                    zi = zipfile.ZipInfo(fn)
                    zi.compress_type = zipfile.ZIP_DEFLATED
                    zi.extra = stale_extra
                    z.writestr(zi, payload)
                tpl_info = z.getinfo("HUD/RadioLogos/Streamer_Mode.swatchbin")

            mod.update_zip(zp, "HUD/RadioLogos/Streamer_Mode.swatchbin", b"burG" + b"\x02" * 64, tpl_info)

            with zipfile.ZipFile(zp, "r") as z:
                self.assertIsNone(z.testzip())
                for info in z.infolist():
                    tags = [t for t, _ in self._parse_extra_tags(info.extra)]
                    self.assertNotIn(0x1123, tags, f"{info.filename} still has 0x1123 extra field")


if __name__ == "__main__":
    unittest.main(verbosity=2)
