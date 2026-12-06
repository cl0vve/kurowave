<p align="center"><a href="https://github.com/cl0vve/kurowave"><img src="ui/dist/kurowave-logo.png" alt="KuroWave" width="220" /></a></p>
<p align="center"><strong>KuroWave Cockpit Radio for Forza Horizon 6</strong><br><em>by clovve</em></p>

<p align="center">
  <a href="https://github.com/cl0vve/kurowave/blob/main/LICENSE"><img src="https://img.shields.io/badge/License-GPLv3-blue?style=flat-square" alt="GPLv3 License" /></a>
  <a href="https://www.microsoft.com/windows"><img src="https://img.shields.io/badge/Platform-Windows-0078D6?style=flat-square&logo=windows&logoColor=white" alt="Windows" /></a>
  <a href="https://github.com/g0ldyy/fh6-universal-radio"><img src="https://img.shields.io/badge/Core%20Engine-g0ldyy%2Ffh6--universal--radio-E63946?style=flat-square&logo=github&logoColor=white" alt="Core Engine by g0ldyy" /></a>
</p>

**KuroWave** is an open-source custom radio mod for **Forza Horizon 6** featuring a Car Head-Unit / Cockpit web dashboard (`localhost:8420`) and native desktop companion (`KuroWave.exe`). Stream from **Spotify (no Premium required)**, **YouTube / YouTube Music**, **Jellyfin**, or **Local Files** directly through FH6's in-game radio bus so volume, menu ducking, and cutscene fades behave like a built-in station.

## Supported Sources

| Source | How It Works |
|---|---|
| **Spotify (No Premium)** | Paste any public Spotify playlist, album, or track URL. No Spotify Premium or login required — track metadata is resolved from `open.spotify.com/embed` and matched audio streams via `yt-dlp` + `ffmpeg`. |
| **YouTube / YouTube Music** | Paste any video, playlist, or YT Music URL directly in the Cockpit Deck. |
| **Jellyfin** | Stream playlists or favorited tracks from your personal Jellyfin server. |
| **Local Files** | Point at any local folder. MP3, FLAC, WAV, and OGG work natively; M4A, AAC, OPUS, and WMA play via `ffmpeg`. |

## Highlights & Improvements in KuroWave

- **Car Head-Unit / Cockpit Web Dashboard:** Ground-up UI redesign with a 2-column landscape `Deck`, 5-band `Equalizer`, `Settings` auto-save editor, and `Guide` view, plus full mobile LAN remote support (`http://<PC-IP>:8420`).
- **FH6 Dec 2026 Compatibility & Stability:** Includes `tools/patch_radio_xml.py` for clean Dec 2026 `RadioInfo_*.xml` patching, plus upstream FMOD handle-liveness checks (`channel_handle_alive`), audibility fade handling, `yt-dlp` stall/timeout recovery, and Spotify cast deduplication.
- **Rebranded Desktop Companion (`KuroWave.exe`):** Lightweight Win32 + WebView2 shell that waits cleanly until Forza Horizon 6 starts before attaching to `localhost:8420`, and auto-bootstraps `yt-dlp`, `ffmpeg`, and `deno` via `winget`.
- **5-Band Real-Time Equalizer:** 60 Hz, 250 Hz, 1 kHz, 4 kHz, and 12 kHz (`-6 dB` to `+6 dB`) with quick cockpit presets (`Flat`, `Bass Boost`, `Vocal`, `Night Drive`).

## Installation

1. Close **Forza Horizon 6**.
2. Copy the release files (`version.dll`, `KuroWave.exe`, `fh6-radio/`, and `media/`) into your Forza Horizon 6 install folder (next to `forzahorizon6.exe`). Overwrite when prompted.
   - *Note:* If your game folder has outdated `RadioInfo_*.xml` files inside `mediapc\Audio\`, remove or back them up so the game loads the updated `media\Audio\RadioInfo_*.xml` files.
3. Launch Forza Horizon 6, open **Audio Settings**, set **Radio DJ = Off** and **Streamer Mode = On**, and tune the in-game radio to **KuroWave**.
4. Open `KuroWave.exe` or visit `http://localhost:8420` in any browser (or `http://<your-PC-IP>:8420` from your phone).

### Dependencies for Spotify & YouTube

`KuroWave.exe` attempts to install these automatically on first run, or you can install them manually via Command Prompt:

```powershell
winget install yt-dlp.yt-dlp
winget install Gyan.FFmpeg
winget install DenoLand.Deno
```

## Build from Source (Windows / llvm-mingw or MSVC)

```powershell
.\scripts\get-deps.ps1      # fetch header-only dependencies (nlohmann, toml11, miniaudio)
.\scripts\build.ps1         # build version.dll
.\scripts\build-app.ps1     # fetch WebView2 SDK & build KuroWave.exe
```

## Credits & License

Released under the [GNU General Public License v3.0 (GPLv3)](LICENSE).

- **g0ldyy** ([g0ldyy/fh6-universal-radio](https://github.com/g0ldyy/fh6-universal-radio)) — Upstream core engine (`version.dll` FMOD DSP bridge, signature scanner, metadata injector, HTTP server, Local/YouTube/Jellyfin sources, and WebView2 shell). Support upstream: [GitHub Sponsors](https://github.com/sponsors/g0ldyy) · [Ko-fi](https://ko-fi.com/g0ldyy).
- **MyLuxy** ([MyLuxy/fh6-cloudbeats-custom-radio](https://github.com/MyLuxy/fh6-cloudbeats-custom-radio)) — CloudBeats fork adding no-Premium Spotify playlist/album/track resolution.
- **clovve** ([cl0vve/kurowave](https://github.com/cl0vve/kurowave)) — KuroWave rebrand, Cockpit UI redesign, Dec 2026 XML patcher, and stability updates.

## Disclaimer

Unofficial fan-made mod. Not affiliated with Turn 10 Studios, Playground Games, Xbox Game Studios, Microsoft, Google, YouTube, Spotify, or Jellyfin. Use at your own risk.
