<div align="center">

# Vinyl Music Display

**A small round screen for your desk that shows whatever your PC is playing as a spinning vinyl record.**

![ESP32-S3](https://img.shields.io/badge/ESP32--S3-ESP--IDF%205.5-E7352C?logo=espressif&logoColor=white)
![Display](https://img.shields.io/badge/display-480×480%20round-222)
![.NET](https://img.shields.io/badge/PC%20helper-.NET%208-512BD4?logo=dotnet&logoColor=white)
![Windows](https://img.shields.io/badge/host-Windows%2010%2F11-0078D6?logo=windows&logoColor=white)

</div>

---

Play something in Spotify, YouTube, Apple Music, a browser tab or anything else that shows up in the Windows media overlay. The album art lands on a 2.8" round display, spinning like a record on a turntable, with the track title, artist and a progress ring around the edge. Swipe to skip. That's it. No app to open and no account to link.

It's built from two parts:

| Part | Runs on | What it does |
| --- | --- | --- |
| **Firmware** | Waveshare ESP32-S3-Touch-LCD-2.8C | Hosts a WebSocket server, decodes the artwork and draws the record at 20–30 FPS |
| **PC helper** | Windows 10 / 11 | Reads the system's "now playing" info, finds good cover art and streams it to the display |

## Features

- **Spinning full-bleed artwork.** The cover is cropped to a disc and rotated in real time, with a subtle vignette and dithering so gradients don't band.
- **Progress ring** around the rim that follows the track position, including seeks and pauses.
- **Track info scrim.** Title and artist sit on a soft gradient. Tap the screen to show them, and tap again to hide them.
- **Swipe gestures.** Swipe right for next and left for previous. The command goes back to Windows, so it works with any player.
- **Boot animation.** A short intro, a "connecting" state, then an iris transition into the live record once the PC is found.
- **Zero-config networking.** The display advertises itself as `vinyl.local` over mDNS, so the helper finds it with no IP typing. A static IP is optional.
- **Auto-reconnect** on both ends. Reboot the PC or unplug the display and they pick up where they left off.
- **Better cover art.** Windows often hands over a tiny or letterboxed thumbnail. The helper looks up a high-resolution version (YouTube / iTunes) and caches the last 64 covers.
- **Background mode.** The helper can start hidden at login, with no console window and no taskbar icon.

## How it works

```mermaid
flowchart LR
    subgraph PC["Windows PC"]
        P["Any media player<br/>(Spotify, browser, ...)"] --> S["Windows media session<br/>(SMTC)"]
        S --> H["VinylHelper<br/>(.NET 8)"]
        C[("Cover cache<br/>+ online lookup")] <--> H
    end
    subgraph D["ESP32-S3 display"]
        W["WebSocket server<br/>ws://vinyl.local/ws"] --> R["Record renderer<br/>(JPEG decode, rotate, compose)"]
        R --> L["480×480 RGB panel"]
        T["GT911 touch"] --> W
    end
    H -- "track JSON + JPEG art" --> W
    W -- "next / prev" --> H
```

1. The helper subscribes to the Windows **System Media Transport Controls** session, which every modern player reports to.
2. When the track changes, it sends a JSON metadata message, then the artwork as a 384 × 384 JPEG in a binary frame.
3. The display decodes the art into PSRAM once. After that it rotates and composites the disc every frame, drawing the progress ring and text on top.
4. Swipes on the touch panel go back to the helper as commands, and the helper calls *skip next / previous* on the active media session.

## Hardware

| | |
| --- | --- |
| **Board** | [Waveshare ESP32-S3-Touch-LCD-2.8C](https://www.waveshare.com/esp32-s3-touch-lcd-2.8c.htm) |
| **MCU** | ESP32-S3, dual-core 240 MHz, 8 MB PSRAM |
| **Panel** | 2.8" round IPS, 480 × 480, ST7701S over 16-bit RGB |
| **Touch** | GT911 capacitive |
| **IO expander** | TCA9554 (panel reset / backlight) |
| **Power** | USB-C |

A 3D-printable case is in [`hardware/case/vinyl-case-circle.stl`](hardware/case/vinyl-case-circle.stl).

## Getting started

### 1. Flash the firmware

You need **ESP-IDF 5.5.x** ([install guide](https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/get-started/)).

```bash
cd firmware/vinyl-display

# Wi-Fi credentials live in a gitignored file
cp sdkconfig.defaults.local.example sdkconfig.defaults.local
# edit it: set CONFIG_VINYL_WIFI_SSID and CONFIG_VINYL_WIFI_PASSWORD

idf.py set-target esp32s3
idf.py build
idf.py -p COM3 flash monitor     # use your board's port
```

If you leave the SSID empty you get a display-only build. The UI runs and shows *"WiFi not set"*.

<details>
<summary><b>Optional: static IP</b></summary>

Run `idf.py menuconfig` and open **Vinyl Display → Network**. Enable `VINYL_STATIC_IP` and fill in the address, gateway, netmask and DNS. mDNS still works, so the helper can keep using `vinyl.local`.

</details>

<details>
<summary><b>Windows shortcut</b></summary>

[`tools/idf_build.ps1`](tools/idf_build.ps1) loads the ESP-IDF environment and builds (or flashes with the `flash` argument) in one step:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tools\idf_build.ps1          # build
powershell -NoProfile -ExecutionPolicy Bypass -File tools\idf_build.ps1 flash    # flash
```

Edit the ESP-IDF path and COM port at the top of the script to match your setup.

</details>

### 2. Run the PC helper

You need the **.NET 8 SDK** on Windows 10 (19041) or later.

```powershell
cd pc-helper/VinylHelper
dotnet run -c Release              # finds the display at vinyl.local
dotnet run -c Release 192.168.1.50 # or point it at an address directly
```

Start playing something and the record should appear within a second or two.

### 3. Run it at startup (optional)

Build a single self-contained exe:

```powershell
cd pc-helper/VinylHelper
dotnet publish -c Release -r win-x64 --self-contained true `
  -p:PublishSingleFile=true -o ..\dist
```

Then press <kbd>Win</kbd> + <kbd>R</kbd>, type `shell:startup`, and put a shortcut to [`pc-helper/start-hidden.vbs`](pc-helper/start-hidden.vbs) in that folder. The script starts `dist\VinylHelper.exe` with no window. If you want to see its log, run the exe from a terminal.

## Protocol

Everything goes over a single WebSocket at `ws://<display>/ws`. The display is the server.

**PC → display, text frame:** track state

```json
{
  "title": "Song Title",
  "artist": "Artist Name",
  "position_ms": 73500,
  "duration_ms": 215000,
  "playing": true
}
```

**PC → display, binary frame:** cover art, a 384 × 384 JPEG (quality 95). The display decodes it once per track.

**Display → PC, text frame:** touch commands

```json
{ "cmd": "next" }
{ "cmd": "prev" }
```

This is simple enough that you could write another client, for example a Linux MPRIS bridge or a phone app, in an afternoon.

## Project layout

```
vinyl-music-display/
├── firmware/vinyl-display/     ESP-IDF project
│   └── main/
│       ├── Vinyl_UI/           record renderer, boot animation, text, UI state machine
│       ├── Net/                Wi-Fi, mDNS, WebSocket server
│       ├── LCD_Driver/         ST7701S init + panel glue
│       ├── Touch_Driver/       GT911
│       └── ...                 board support (I2C, IO expander, RTC, IMU, SD)
├── pc-helper/
│   ├── VinylHelper/            .NET 8 console app (SMTC → WebSocket)
│   └── start-hidden.vbs        windowless launcher for autostart
├── hardware/case/              printable enclosure
├── tools/                      asset converters (Lottie / SVG → C), serial capture, build helper
└── docs/                       design notes and decisions
```

## Performance notes

Spinning a 480 × 480 image at 30 FPS on a microcontroller is mostly limited by **PSRAM bandwidth**, not CPU. A few things keep it smooth:

- The artwork is decoded once, at 384 px, then scaled up and rotated in a single pass each frame.
- The frame is composed in horizontal bands in internal SRAM and pushed to the panel band by band, which keeps PSRAM traffic low.
- The disc's static parts (vignette, dither pattern, ring background) are worked out ahead of time, not per pixel per frame.
- A shadow curve is applied during decode so dark covers look properly black on the IPS panel.
- Optional serial telemetry reports frame timing, the worst frame and per-task CPU use, which helps when tracking down stutter.

Typical result: **21–31 FPS** depending on the cover's detail, with no tearing.

## Troubleshooting

| Symptom | Things to check |
| --- | --- |
| Stuck on "connecting" | Is the helper running? Are both devices on the same network? Try passing the display's IP instead of `vinyl.local`. |
| `vinyl.local` doesn't resolve | Some routers block mDNS. Use a static IP (see above) and pass it to the helper. |
| Wrong or blurry cover | The online lookup didn't find a match, so it fell back to the thumbnail Windows provides. |
| Nothing shows for a player | The player has to report to the Windows media overlay, the box that appears when you press a media key. |
| "WiFi not set" | `sdkconfig.defaults.local` is missing or the SSID is empty. Rebuild after filling it in. |

## Roadmap

- [ ] Play / pause on tap-and-hold
- [ ] Volume via a circular drag gesture
- [ ] Linux (MPRIS) and macOS helpers
- [ ] Idle clock face when nothing is playing
- [ ] OTA firmware updates

## Acknowledgements

- [Waveshare](https://www.waveshare.com/) for the board and its reference drivers
- [Espressif ESP-IDF](https://github.com/espressif/esp-idf) and the `espressif/mdns` component
- [LovyanGFX / M5GFX](https://github.com/lovyan03/LovyanGFX) for fast sprite rotation
- [LVGL](https://lvgl.io/)
