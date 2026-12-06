import glob
import os
import re
import sys
import xml.etree.ElementTree as ET

VANILLA_DIR = r"F:\Games\FORZA HORIZON 6\media\Audio"
OUT_DIR = r"E:\forza mods\dist-rebuilt\mediapc\Audio"

SAMPLE_RE = re.compile(r'([ \t]*)<Sample\b[^>]*?(?:\s*/>|>.*?</Sample>)', re.S)
ENTRY_RE = re.compile(r'<Entry\b[^>]*Name="([^"]+)"[^>]*/?>')


def _rebrand_sample(sample_xml: str) -> str:
    # Only rewrite DisplayName and Artist on the <Sample ...> opening tag; preserve markers/loops/BPM
    end_tag = sample_xml.find(">")
    head, tail = sample_xml[: end_tag + 1], sample_xml[end_tag + 1 :]
    head = re.sub(r'DisplayName="[^"]*"', 'DisplayName="KuroWave"', head, count=1)
    head = re.sub(r'Artist="[^"]*"', 'Artist="KuroWave"', head, count=1)
    return head + tail


def patch_streamer_block(block: str) -> str:
    # Drop R9 bank refs inside Streamer Mode <Banks> so leftover fake R9 banks cannot affect playback
    block = re.sub(r'[ \t]*<Bank\s+Name="R9_[^"]+"\s*/>\n?', "", block)

    m_track = re.search(
        r'([ \t]*)<SampleList Type="Track"([^>]*)>(.*?)</SampleList>',
        block,
        flags=re.S,
    )
    if not m_track:
        raise ValueError("Expected <SampleList Type='Track'> in Streamer Mode")

    indent, attrs, body = m_track.group(1), m_track.group(2), m_track.group(3)
    kept_samples: list[str] = []
    kept_names: set[str] = set()
    for sm in SAMPLE_RE.finditer(body):
        full = sm.group(0)
        sn_m = re.search(r'SoundName="([^"]+)"', full)
        if not sn_m:
            continue
        sname = sn_m.group(1)
        if "R9_" in sname:
            continue
        kept_names.add(sname)
        kept_samples.append(_rebrand_sample(full))

    if len(kept_samples) < 50:
        raise ValueError(f"Expected >= 50 non-R9 tracks in Streamer Mode, got {len(kept_samples)}")

    new_track_list = (
        f'{indent}<SampleList Type="Track"{attrs}>\n'
        + "\n".join(kept_samples)
        + f"\n{indent}</SampleList>"
    )
    block = block[: m_track.start()] + new_track_list + block[m_track.end() :]

    for empty_type in ("TrackLFE", "DJ", "Stinger", "StingerLFE"):
        pat = rf'[ \t]*<SampleList Type="{empty_type}" Event="([^"]+)"(?:\s*/>|>.*?</SampleList>)'
        repl = lambda m, t=empty_type: f'      <SampleList Type="{t}" Event="{m.group(1)}" />'
        block, n_emp = re.subn(pat, repl, block, count=1, flags=re.S)
        if n_emp != 1:
            raise ValueError(f"Expected exactly 1 <SampleList Type='{empty_type}'> in Streamer Mode")

    for pl_type in ("FreeRoam", "Event"):
        m_pl = re.search(
            rf'([ \t]*)<PlayList Type="{pl_type}">(.*?)</PlayList>',
            block,
            flags=re.S,
        )
        if not m_pl:
            raise ValueError(f"Expected <PlayList Type='{pl_type}'> in Streamer Mode")
        pl_indent, pl_body = m_pl.group(1), m_pl.group(2)
        kept_entries = [
            f'{pl_indent}  <Entry Name="{em.group(1)}" />'
            for em in ENTRY_RE.finditer(pl_body)
            if em.group(1) in kept_names
        ]
        if len(kept_entries) < 50:
            raise ValueError(f"Expected >= 50 {pl_type} entries, got {len(kept_entries)}")
        new_pl = (
            f'{pl_indent}<PlayList Type="{pl_type}">\n'
            + "\n".join(kept_entries)
            + f"\n{pl_indent}</PlayList>"
        )
        block = block[: m_pl.start()] + new_pl + block[m_pl.end() :]

    return block


def main() -> int:
    os.makedirs(OUT_DIR, exist_ok=True)
    files = sorted(glob.glob(os.path.join(VANILLA_DIR, "RadioInfo_*.xml")))
    if len(files) != 10:
        print(f"ERROR: expected 10 RadioInfo_*.xml files, found {len(files)}", file=sys.stderr)
        return 1

    for src_path in files:
        fname = os.path.basename(src_path)
        with open(src_path, "rb") as f:
            raw = f.read()
        has_bom = raw.startswith(b"\xef\xbb\xbf")
        txt = raw.decode("utf-8-sig").replace("\r\n", "\n")

        m = re.search(r'<RadioStation Name="Streamer Mode"[^>]*>.*?</RadioStation>', txt, re.S)
        if not m:
            raise ValueError(f"Streamer Mode block not found in {fname}")

        patched_block = patch_streamer_block(m.group(0))
        out_txt = txt[: m.start()] + patched_block + txt[m.end() :]

        # Validate well-formed XML and verify anti-recursion multi-track invariants
        root = ET.fromstring(out_txt)
        stations = root.findall(".//RadioStation")
        assert len(stations) == 10, f"{fname}: expected 10 stations, got {len(stations)}"
        sm = [s for s in stations if s.attrib.get("Name") == "Streamer Mode"][0]
        track_samples = sm.find("./SampleList[@Type='Track']").findall("Sample")
        assert len(track_samples) >= 50
        sample_names = set()
        for s in track_samples:
            assert "R9_" not in s.attrib["SoundName"]
            assert s.attrib["DisplayName"] == "KuroWave"
            assert s.attrib["Artist"] == "KuroWave"
            sample_names.add(s.attrib["SoundName"])
        for pl_type in ("FreeRoam", "Event"):
            entries = sm.find(f"./PlayList[@Type='{pl_type}']").findall("Entry")
            assert len(entries) >= 50
            assert all(e.attrib["Name"] in sample_names for e in entries)

        out_bytes = out_txt.replace("\n", "\r\n").encode("utf-8")
        if has_bom:
            out_bytes = b"\xef\xbb\xbf" + out_bytes
        dst_path = os.path.join(OUT_DIR, fname)
        with open(dst_path, "wb") as f:
            f.write(out_bytes)
        print(
            f"OK {fname}: {len(raw):,} -> {len(out_bytes):,} bytes "
            f"({len(track_samples)} non-R9 tracks, clean FreeRoam/Event)"
        )

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
