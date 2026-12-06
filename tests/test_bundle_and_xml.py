import glob
import math
import os
import struct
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


if __name__ == "__main__":
    unittest.main(verbosity=2)
