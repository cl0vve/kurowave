import glob
import os
import re
import sys
import xml.etree.ElementTree as ET

VANILLA_DIR = r"F:\Games\FORZA HORIZON 6\media\Audio"
OUT_DIR = r"E:\forza mods\dist-rebuilt\media\Audio"

CARRIER_SAMPLE_LIST = """      <SampleList Type="Track" Event="/Master/Radio/Track">
        <Sample SoundName="HZ6_R9_PeterBroderick_EyesClosedandTraveling" SampleLength="13230000" SampleRate="44100" DisplayName="KuroWave" Artist="KuroWave" IsXCloudModeSafe="true">
          <Marker Name="VeryStart" Position="-1" />
          <Marker Name="TrackStart" Position="0" />
          <Marker Name="DJDrop" Position="1000000" />
          <Marker Name="TrackDrop" Position="1000000" />
          <Marker Name="TrackLoopStart" Position="0" />
          <Marker Name="TrackLoopEnd" Position="13230000" />
          <Marker Name="DJSegment" Position="6000000" />
          <Marker Name="PostDrop" Position="7000000" />
          <Marker Name="PostRaceLoopStart" Position="0" />
          <Marker Name="PostRaceLoopEnd" Position="13230000" />
          <Marker Name="StingerStart" Position="13230000" />
          <Marker Name="DJStart" Position="13230000" />
          <Marker Name="End" Position="13230000" />
          <Marker Name="Loop1Start" Position="-1" />
          <Marker Name="Loop1End" Position="-1" />
          <Marker Name="Loop2Start" Position="-1" />
          <Marker Name="Loop2End" Position="-1" />
          <Marker Name="Loop3Start" Position="-1" />
          <Marker Name="Loop3End" Position="-1" />
          <Marker Name="Loop4Start" Position="-1" />
          <Marker Name="Loop4End" Position="-1" />
          <Marker Name="Loop5Start" Position="-1" />
          <Marker Name="Loop5End" Position="-1" />
          <Marker Name="Section1" Position="-1" />
          <Marker Name="Section2" Position="-1" />
          <Marker Name="Section3" Position="-1" />
          <Marker Name="Section4" Position="-1" />
          <Marker Name="Section5" Position="-1" />
          <Marker Name="BinkTransition" Position="-1" />
          <Loop Name="TrackMain" StartMarker="TrackLoopStart" EndMarker="TrackLoopEnd" />
          <Loop Name="TrackPostRace" StartMarker="PostRaceLoopStart" EndMarker="PostRaceLoopEnd" />
          <Loop Name="Loop1" StartMarker="Loop1Start" EndMarker="Loop1End" />
          <Loop Name="Loop2" StartMarker="Loop2Start" EndMarker="Loop2End" />
          <Loop Name="Loop3" StartMarker="Loop3Start" EndMarker="Loop3End" />
          <Loop Name="Loop4" StartMarker="Loop4Start" EndMarker="Loop4End" />
          <Loop Name="Loop5" StartMarker="Loop5Start" EndMarker="Loop5End" />
          <BPM Value="120.0" Start="0" />
        </Sample>
      </SampleList>"""

CARRIER_ENTRY = '        <Entry Name="HZ6_R9_PeterBroderick_EyesClosedandTraveling" />'


def patch_streamer_block(block: str) -> str:
    block, n_track = re.subn(
        r'[ \t]*<SampleList Type="Track"[^>]*>.*?</SampleList>',
        CARRIER_SAMPLE_LIST,
        block,
        count=1,
        flags=re.S,
    )
    if n_track != 1:
        raise ValueError("Expected exactly 1 <SampleList Type='Track'> in Streamer Mode")

    for empty_type in ("TrackLFE", "DJ", "Stinger", "StingerLFE"):
        pat = rf'[ \t]*<SampleList Type="{empty_type}" Event="([^"]+)"(?:\s*/>|>.*?</SampleList>)'
        repl = lambda m, t=empty_type: f'      <SampleList Type="{t}" Event="{m.group(1)}" />'
        block, n_emp = re.subn(pat, repl, block, count=1, flags=re.S)
        if n_emp != 1:
            raise ValueError(f"Expected exactly 1 <SampleList Type='{empty_type}'> in Streamer Mode")

    for pl_type in ("FreeRoam", "Event"):
        pat = rf'[ \t]*<PlayList Type="{pl_type}">.*?</PlayList>'
        repl = f'      <PlayList Type="{pl_type}">\n{CARRIER_ENTRY}\n      </PlayList>'
        block, n_pl = re.subn(pat, repl, block, count=1, flags=re.S)
        if n_pl != 1:
            raise ValueError(f"Expected exactly 1 <PlayList Type='{pl_type}'> in Streamer Mode")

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

        # Validate well-formed XML and verify structure
        root = ET.fromstring(out_txt)
        stations = root.findall(".//RadioStation")
        assert len(stations) == 10, f"{fname}: expected 10 stations, got {len(stations)}"
        sm = [s for s in stations if s.attrib.get("Name") == "Streamer Mode"][0]
        track_samples = sm.find("./SampleList[@Type='Track']").findall("Sample")
        assert len(track_samples) == 1
        assert track_samples[0].attrib["SoundName"] == "HZ6_R9_PeterBroderick_EyesClosedandTraveling"
        assert track_samples[0].attrib["DisplayName"] == "KuroWave"
        for pl_type in ("FreeRoam", "Event"):
            entries = sm.find(f"./PlayList[@Type='{pl_type}']").findall("Entry")
            assert len(entries) == 1 and entries[0].attrib["Name"] == "HZ6_R9_PeterBroderick_EyesClosedandTraveling"

        out_bytes = out_txt.replace("\n", "\r\n").encode("utf-8")
        if has_bom:
            out_bytes = b"\xef\xbb\xbf" + out_bytes
        dst_path = os.path.join(OUT_DIR, fname)
        with open(dst_path, "wb") as f:
            f.write(out_bytes)
        print(f"OK {fname}: {len(raw):,} -> {len(out_bytes):,} bytes (10 stations, 1 carrier sample, clean playlists)")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
