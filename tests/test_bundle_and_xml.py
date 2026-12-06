import glob
import os
import unittest
import xml.etree.ElementTree as ET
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
            self.assertTrue(os.path.isfile(os.path.join(audio_dir, rel)), f"Missing {rel} in {audio_dir}")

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
            self.assertEqual(len(samples), 1)
            self.assertEqual(samples[0].attrib["DisplayName"], "KuroWave")
            self.assertEqual(samples[0].attrib["Artist"], "KuroWave")
            for pl in ("FreeRoam", "Event"):
                entries = sm.find(f"./PlayList[@Type='{pl}']").findall("Entry")
                self.assertEqual(len(entries), 1)
                self.assertEqual(entries[0].attrib["Name"], "HZ6_R9_PeterBroderick_EyesClosedandTraveling")


if __name__ == "__main__":
    unittest.main(verbosity=2)
