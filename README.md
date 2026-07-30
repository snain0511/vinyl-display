# Vinyl Music Display

A desk ornament that shows whatever is playing on your PC as a spinning vinyl
record, on a round 480×480 ESP32-S3 panel.

Album art fills the disc and rotates; a progress ring hugs the panel edge; the
track name fades in on change or on tap; swiping asks the PC to change track.

```
┌──────────────────────┐    WiFi / WebSocket    ┌──────────────────────────┐
│ PC (Windows)         │  ────────────────────► │ ESP32-S3-Touch-LCD-2.8C  │
│ VinylHelper (C#)     │   JSON metadata +      │ LVGL vinyl UI            │
│ reads Windows SMTC   │   raw RGB565 art       │ (WebSocket SERVER)       │
│                      │  ◄──────────────────── │ swipe -> next/prev       │
└──────────────────────┘      {"cmd":"next"}    └──────────────────────────┘
```

The ESP32 is the **server**; the PC helper dials in and owns reconnect logic.
Album art is decoded, resized and packed to RGB565 **on the PC**, so the display
does zero image decoding.

## Hardware

**Waveshare ESP32-S3-Touch-LCD-2.8C** — the round one. 480×480 IPS, ST7701S over
RGB, GT911 touch, TCA9554 IO expander, 8 MB octal PSRAM, 16 MB flash.

> The plain "2.8" (240×320) and "2.8B" (480×640) are different boards. This code
> targets the **2.8C** only.

## Layout

```
firmware/vinyl-display/     ESP-IDF 5.5 + LVGL 8.2
  main/Vinyl_UI/            the vinyl screen (disc, ring, metadata, gestures)
  main/Touch_Driver/        GT911 driver (written here; the vendor demo had none)
  main/Net/                 WiFi + WebSocket server, JSON + binary art frames
  main/LCD_Driver/          Waveshare's ST7701S init — do not hand-roll this
pc-helper/VinylHelper/      C# SMTC reader + art pipeline
docs/handoff.md             full project state and history
docs/decisions.md           locked decisions and what superseded them
```

## Build

### Firmware

Needs ESP-IDF **5.5.x**. Copy the credentials template first:

```
cd firmware/vinyl-display
cp sdkconfig.defaults.local.example sdkconfig.defaults.local
#   ... edit it: CONFIG_VINYL_WIFI_SSID / _PASSWORD
idf.py set-target esp32s3
idf.py -p COM3 flash monitor
```

With an empty SSID the UI still runs; it shows "WiFi not set" and never starts
the server. On boot with WiFi, the idle screen displays its own
`ws://<ip>/ws` address.

On Windows, `export.ps1` needs IDF's bundled Python on PATH first:

```powershell
$env:IDF_TOOLS_PATH="C:\Espressif"
$env:IDF_PATH="C:\Espressif\frameworks\esp-idf-v5.5.5"
$env:PATH="C:\Espressif\python_env\idf5.5_py3.11_env\Scripts;$env:PATH"
. "$env:IDF_PATH\export.ps1"
```

### PC helper

Needs the .NET 8 **SDK**.

```
cd pc-helper/VinylHelper
dotnet run -c Release <display-ip>
```

It must keep running for the display to update — it is a foreground console app.

## How it looks / behaves

- **Disc**: full-bleed album art, rotating while playing, paused where it stopped
- **Vignette**: flat through the centre, smootherstep falloff to black at the rim,
  computed at quarter-pixel radius through a 16-bit LUT and applied with a single
  Bayer-dithered quantisation. RGB565 bands *badly* on smooth gradients; this
  pipeline exists to defeat that (see `docs/handoff.md`)
- **Progress ring**: white, flush to the panel border, over a hairline shadow
- **Metadata**: bottom alpha-gradient scrim, fade + 18 px rise, 4 s dwell
- **Touch**: tap reveals/dismisses the name; swipe left/right asks the PC to skip

## Status

M0–M4 are done: the full chain works end to end with real music.

See **[docs/handoff.md](docs/handoff.md)** for what remains and the open issues.
