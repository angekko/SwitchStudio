<div align="center">

<img src="app/icon.jpg" alt="SwitchStudio Logo" width="128" height="128" style="border-radius: 24px;" />

# SwitchStudio

**Standalone 720p30 / 720p60 Gameplay Recorder, Broadcast USB Microphone Studio & Direct Live Streamer for Nintendo Switch (Atmosphère CFW)**

**Zero PC · Zero Capture Card · Zero OBS**

[![Build SwitchStudio](https://github.com/angekko/SwitchStudio/actions/workflows/build.yml/badge.svg)](https://github.com/angekko/SwitchStudio/actions/workflows/build.yml)
![Version](https://img.shields.io/badge/version-v3.4.0%20%2F%20sys--studio%20v1.6.0-00d8ff?style=flat)
![Platform](https://img.shields.io/badge/platform-Nintendo%20Switch%20(Atmosph%C3%A8re)-e60012?style=flat)
![License](https://img.shields.io/badge/license-GPL--3.0-green?style=flat)

🇺🇸 **English** · [🇧🇷 Português (Brasil)](README.pt-BR.md)

</div>

---

## What is SwitchStudio?

**SwitchStudio** turns your Nintendo Switch (with Atmosphère CFW) into a **100% standalone recording studio and live-streaming console**.

Record hours of 720p gameplay at 30 or 60 fps with dual-track audio straight to your microSD card, OR broadcast live directly from your Switch over Wi-Fi to **YouTube, Twitch, Kick, or any Custom RTMP/RTMPS server** — with or without a microphone, **without ever touching a PC or capture card**.

## Screenshots

The **Record** tab puts the recording shortcut and the main options first; scroll down for sound, voice and everything else. There you can test your microphone, balance voice and game audio, and set how much the game volume drops when you speak.

[![Record tab with the L + R + Up shortcut, frames per second, Record Everything and microphone options](docs/screenshots/record.jpg)](docs/screenshots/record.jpg)

| Live · YouTube, Twitch, Kick and custom RTMP | System · Shortcuts and audio diagnostics |
| :---: | :---: |
| [![Live tab with the platforms, the stream key and the Arm live button](docs/screenshots/live.jpg)](docs/screenshots/live.jpg) | [![System showing controller shortcuts, the last session status and microphone diagnostics](docs/screenshots/system.jpg)](docs/screenshots/system.jpg) |

*Record and Live: v3.4.0 screens drawn on a PC by the app's own code, so the letters look slightly different on the console. System: v3.2.0 on a Switch OLED.*

### Key Features

| Feature | Details |
|---|---|
| **Direct Live Streaming (Zero PC)** | Native **RTMP & RTMPS (TLS 1.2)** publisher straight from the Switch to **YouTube**, **Twitch**, **Kick**, or **Custom RTMP/RTMPS** (including local LAN OBS/NGINX). |
| **Game-Only OR Game + Voice Live** | Works seamlessly with **game audio only** (no mic required!) or mixed with your USB / 3.5mm headset microphone. |
| **Universal USB Headset 24-bit Mic MITM** | Surgical `usb:hs` MITM unlocks the microphone of **any UAC1 USB headset** (wireless dongles & wired headsets) while keeping game audio 100% native on the headset speakers. |
| **Broadcast Voice DSP** | Real-time **80 Hz high-pass pop filter**, hysteresis **Noise Gate**, **3.5:1 vocal compressor**, **Auto-Ducking** (lowers game volume while you talk), and soft limiter. |
| **Zero-Gap 720p Dual-Track MKV Recorder (30 or 60 fps)** | Asynchronous RAM ring buffer (1 MiB, 3.5 MiB at 60 fps) writes gapless `720p H.264 + 48 kHz PCM` recordings straight to `/videos/SwitchStudio/*.mkv` with **Track 1 (Game+Voice Stereo)** and **Track 2 (Isolated Voice Mono)** + FAT32 auto-split + Highlight bookmarks. |
| **Built-in OLED Companion App & Video Player** | 60 FPS GPU-accelerated UI (`SDL2` + native Switch font), live voice oscilloscope & VU meter, 3-second DSP voice monitor, touchscreen + controller navigation, and built-in **720p MKV player (30 and 60 fps)** with instant audio-track switching (`X`) and highlight jumping (`ZL`/`ZR`). |
| **Auto Bilingual UI (EN / PT-BR)** | Automatically matches your Nintendo Switch system language (Portuguese or English) with instant live switching in Settings. |
| **RAM-Only Stream Key Security** | Stream keys are transferred strictly over local IPC (`ss:live`) in RAM, **never written to the microSD card**, and zeroed immediately on clear or reboot. |

---

## Installation (30 Seconds)

1. Download the latest **`SwitchStudio-v3.4.0.zip`** from the [Releases](https://github.com/angekko/SwitchStudio/releases) page.
2. Extract the archive straight onto the **root of your microSD card**:
   ```text
   sdmc:/
   ├── atmosphere/exefs_patches/SwitchStudio/
   │   └── (2 × .ips)
   ├── atmosphere/contents/420000000000c000/
   │   ├── exefs.nsp
   │   ├── mitm.lst
   │   ├── toolbox.json
   │   └── flags/boot2.flag
   └── switch/SwitchStudio/
       └── SwitchStudio.nro
   ```
3. **Reboot your Switch** into Atmosphère CFW.
4. Open **SwitchStudio** from the Homebrew Menu!

> **Tested on:** Nintendo Switch OLED — Horizon OS 23.5.0 + Atmosphère CFW.  
> **Note:** SwitchStudio uses the console's own recorder (`grc:d`). On system 23.5.0 it records everything the TV shows: games, the HOME menu, homebrew and settings. On other system versions it records games only (see [Record Everything](#4-record-everything-on-by-default)).

---

## Quick Start Guide

### 1. Going Live (YouTube, Twitch, Kick & Custom RTMP/RTMPS)
1. Open **SwitchStudio** and press **`R`** to switch to the **Live** tab.
2. Press **`Left` / `Right`** (or tap) to select your platform:
   * **YouTube:** Pre-configured for `rtmps://a.rtmps.youtube.com:443/live2` *(Tip: enable Auto-Start & Auto-Stop in YouTube Studio so you never need to touch your phone/PC).*
   * **Twitch:** Pre-configured for Twitch Global RTMPS Ingest (`rtmps://ingest.global-contribute.live-video.net:443/app`).
   * **Kick:** Press **`ZL`** (or tap the URL box) to enter your Kick Dashboard RTMPS URL.
   * **Custom RTMP:** Press **`ZL`** to enter any `rtmps://host:port/app` or plain `rtmp://ip:1935/live` server (e.g., local OBS/NGINX).
3. Press **`A`** to enter your **Stream Key** (stored in RAM only — never saved to SD).
4. Press **`X`** to **Arm Live** (or **`Y`** for a 15-second **Dry Run** that verifies connection, H.264 capture, and AAC encoding without publishing!).
5. Exit SwitchStudio with **`+`**, launch your game, and **hold `L + R + Down` for 1.5 seconds** to go live!
   * **Fast blinking blue HOME LED:** Connecting / waiting for keyframe
   * **Slow breathing blue HOME LED:** **LIVE ON AIR!**
   * Repeat **`L + R + Down` (1.5s)** to stop the stream cleanly.

### 2. Local MKV Recording & Highlights
| In-Game Shortcut | Action |
|---|---|
| **`L + R + Up`** *(or double-tap Capture)* | Start / Stop 720p Dual-Track MKV recording |
| **`L + R + Right`** *(or single-tap Capture while recording)* | Bookmark Highlight timestamp (`*_highlights.txt`) |
| **`L + R + Down` (hold 1.5s)** | Start / Stop armed Live Stream |

Recordings are saved to `sdmc:/videos/SwitchStudio/rec_YYYYMMDD_HHMMSS.mkv` (~48 MB/min dual-track at 30 fps, ~70 MB/min at 60 fps) and can be watched directly inside the **Videos** tab!

### 3. 60 fps (optional)
1. In the **Record** tab, set **Frames per Second** to **60 fps**.
2. **Reboot the console.** The system only reads this choice when it starts. To go back, choose **30 fps** and reboot.

Good to know:
* It changes the system's own recorder, so it also applies to the Capture button: clips get shorter than 30 s and the Album shows twice their length.
* Demanding games may run a little slower. Games that run at 30 fps gain nothing.
* A live at 60 fps needs about 10 Mb/s of upload. Twitch recommends up to 6 Mb/s, so 30 fps is safer there. In the one live at 60 fps measured on a console so far, some pictures were lost (about 50 fps on average), so use 30 fps when the live matters.
* The app edits only three lines of `/atmosphere/config/system_settings.ini` (and of `cfw_system_settings.ini`, if your pack has it) and keeps the original in `/config/switchstudio/`.
* The **System** tab shows the frame rate and the lost frames of the last session. Details are in `/config/switchstudio/capture_report.log`.

### 4. Record Everything (on by default)
There is nothing to set up: after the first reboot, `L + R + Up` also works in the HOME menu, homebrew and settings, and a recording goes on when you open or close a game. To record games only, turn off **Record Everything** in the **Record** tab and reboot.

Good to know:
* **Everything on the TV gets into the video and the live:** notifications, friend names and whatever you type. Enter your stream key before you start.
* The 30-second clips of the Capture button show menus too.
* It works on system **23.5.0**. On any other version the option says it is not available yet, and the rest works as before. After a system update, look for a new SwitchStudio version.
* Nothing of the system is modified on disk. Two small files in `/atmosphere/exefs_patches/SwitchStudio/` change a few instructions in memory when the console starts, and only in the exact programs they were made for. If the console ever fails to start after copying them, delete that folder from the card on a PC.

---

## Troubleshooting

* **Recording does not start (error LED after about 20 s):** the screen gives no video to the system. With **Record Everything** off or not available, this is the case for the HOME menu, homebrew, many ports and games that block the Capture button. The **System** tab shows why the last session stopped.
* **A wireless headset (USB dongle) mic is not found:** if `status.log` shows `REPLUG_HEADSET`, unplug and replug the dongle once; SwitchStudio has already learned where its mic is. Bluetooth headsets are not supported.
* **Other homebrew closes while the module is on:** create the empty file `sdmc:/config/switchstudio/no_usb_mitm.flag` and reboot. This turns off only the USB mic part; recording and live keep working. Then open an [issue](https://github.com/angekko/SwitchStudio/issues) saying whether it helped, with `sdmc:/config/switchstudio/status.log` and the newest report from `sdmc:/atmosphere/crash_reports/`.

---

## Architecture & Safety (Anti-Brick Design)

SwitchStudio was engineered from day one to be **lightweight, non-intrusive, and crash-safe**:

* **Tiny Footprint (~2.8 MiB total static RAM, plus 4 MiB at 60 fps when the console has it to spare; Core 3 only):** Runs entirely on Horizon OS's background core (`Core 3`) so games keep 100% of Cores 0–2.
* **Hardware Video Passthrough + Fast AAC:** Streams the Switch's native `grc:d` H.264 hardware encoder output byte-for-byte (zero video transcoding!) while encoding mixed stereo audio to **AAC-LC 48 kHz 128 kbps** via `vo-aacenc` in `< 1 ms` per 21.3 ms audio block (~4.5% CPU budget).
* **Audio-Priority Ring Buffer (1 MiB, 2 MiB at 60 fps):** Reserves 64 KiB strictly for audio packets during Wi-Fi spikes + 45-second loading-screen resilience (`TCP_NODELAY`, 128 KiB socket send buffer, 8 KiB RTMP chunks).
* **Dead-Man's Switch (Bootloop Protection):** `sys-studio` writes a `boot_pending.flag` on startup and clears it once stable (~3s). If a boot ever fails before stabilization, the next boot automatically enters **Safe Mode** and clears `mitm.lst` so your console can never bootloop.
* **Zero Fatal Aborts:** Audited at every build via CI (`aarch64-none-elf-nm`) to guarantee **zero `fatalThrow` and zero `diagAbort`** calls in `sys-studio`.
* **Surgical `usb:hs` MITM:** Never modifies `QueryAvailableInterfaces` array lengths (preventing Horizon OS `audio` crashes) and never blocks USB speakers/DACs — only releases USB headset microphone IN interfaces so SwitchStudio can capture 24-bit/16-bit isochronous voice cleanly.

---

## Building from Source

Requires Docker with the official [`devkitpro/devkita64:latest`](https://hub.docker.com/r/devkitpro/devkita64) toolchain image:

```bash
docker run --rm -v "$(pwd):/src" -w /src devkitpro/devkita64:latest bash -c "make test && make release"
```

Outputs are generated in `release/sd/` ready to copy to your microSD card.

---

## Credits & Acknowledgments

* **Created by:** [**angekko**](https://github.com/angekko)
* **AI Engineering Partners:** Co-engineered with **Google Gemini (Antigravity)** across architecture, `usb:hs` MITM, broadcast DSP, OLED GPU UI, and multi-platform RTMP/RTMPS streaming.
* **Open-Source Foundations:**
  * [Atmosphère](https://github.com/Atmosphere-NX/Atmosphere) & [devkitPro / libnx](https://github.com/switchbrew/libnx)
  * [VisualOn AAC Encoder (`vo-aacenc`)](https://github.com/mstorsjo/vo-aacenc) (Apache 2.0)
  * [SDL2](https://www.libsdl.org/), `SDL2_ttf`, `SDL2_image` & [FFmpeg](https://ffmpeg.org/)

## License

Released under the **GNU General Public License v3.0** — see [LICENSE](LICENSE) for details.
