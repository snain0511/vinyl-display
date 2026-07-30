# Decisions — Vinyl Music Display

Locked 2026-07-29. Answers to handoff.md Section 5.

## 1. PC-side SMTC helper: **C# / .NET**
First-class WinRT projection. `GlobalSystemMediaTransportControlsSessionManager`,
thumbnail `IRandomAccessStream` reads, and SMTC command calls all work without
shim layers. Ships as a self-contained exe, easy to autostart.

## 2. Transport: **WebSocket, ESP32 = server**
ESP32 hosts the WS server; the PC helper connects out to it. No broker, no extra
infra. ESP32 gets a DHCP reservation or mDNS name. Reconnect logic lives entirely
on the PC side — the ESP32 just listens.

## 3. Album art: **raw RGB565, decoded and resized on PC**
PC decodes the SMTC thumbnail, resizes to exactly the disc diameter, ships raw
RGB565 over a binary WS frame. Zero decode cost on device — blit straight into
PSRAM. Avoids JPEG decode competing with the framebuffer for PSRAM bandwidth.

480 px disc → 480×480×2 B = 450 KB per track change. (Was 78 KB at the original
200 px label; see §5 for why that changed.)

## 4. ESP32 framework: **ESP-IDF + LVGL**
Every knob in the perf notes (`bounce_buffer_size_px`, PSRAM framebuffer alloc,
PSRAM clock, IRAM placement) is IDF-level. Matches prior 7" board experience.
Base: Waveshare's official 2.8C LVGL demo — do not hand-roll ST7701S init.

## 5. Label size + rotation

> **SUPERSEDED 2026-07-29 during M1 design review.** The 200 px label is gone.
> Original text kept below for the record.

**Now: album art fills the whole 480 px disc and rotates with it.** There is no
separate label — the art *is* the record face. Decided by reviewing live mockups
of the alternatives rather than on paper.

- **Art diameter: 480 px.** 480×480×2 B = **450 KB per track change**, up from
  78 KB. Accepted knowingly: PSRAM cost is ~1.35 MB of 8 MB including both
  framebuffers, which leaves room for the M2 rotation cache.
- **Disc treatment: grooves + vignette baked into the art bitmap** at track
  change, plus a fixed sheen overlay that does *not* rotate. Baking matters —
  stacking 26 groove objects would cost per frame *and* shimmer under rotation;
  baked, the spin costs exactly what plain art costs. The bake is ~230k pixel
  ops, so watch for a hitch at track change and chunk it if needed.
- **Rotation: unchanged and still open.** The 36-frame cache target still needs
  M2 measurement. Note the arithmetic is now worse, not better: caching rotated
  frames of a full-bleed 480 px disc is more memory than the old label-plus-ring
  split, so the "thinner band" fallback is more likely to be needed.

### Original §5, superseded
- **Label diameter: 200 px** — LOCKED. ~42% of the 480 px disc, close to real
  vinyl proportions. Drives the PC-side resize target and payload size.
- **Rotation: 36 frames @ 10° — TARGET, not locked.** Naive full-ring caching is
  ~36 × (480×480 − label) × 2 B ≈ 12 MB against 8 MB PSRAM, before the two 450 KB
  framebuffers. Resolve at M2 by measuring real headroom; likely fix is caching a
  thinner groove band composited over a static disc, or fewer frames.

## 5b. Screen layout + progress ring (added 2026-07-29)
- **Progress ring flush to the panel border**, zero inset. 6 px stroke at
  r = 237, so the stroke's outer edge lands exactly on the 480 px boundary.
  Verify on hardware: round panels often lose a pixel or two at the rim, and if
  the ring reads as clipped, 1–2 px of inset fixes it without changing the design.
- **Ring colour: white** — 55 % fill, 9 % track, over a dark hairline shadow that
  keeps it legible on pale covers. Extracting a Vibrant swatch from the album art
  was prototyped and rejected *for v1*: it needs a fallback chain (greyscale and
  near-black covers yield nothing usable) and real covers to tune against. It is
  purely additive later — one `accent` JSON field, one setter — so revisit at M4.
- **Metadata is hidden while playing.** Title and artist fade in on track change,
  dwell 4 s, fade out, so the record stays clean. The ring keeps tracking
  position the whole time.

## 6. Touch scope for v1: **display-only, with two exceptions**

> **AMENDED 2026-07-29.** Still no transport bar and no on-screen buttons, but
> two gestures are in scope for v1.

- **Tap anywhere** reveals the title/artist overlay and restarts the 4 s dwell.
  Tapping again while it is up dismisses it, so metadata is never stuck waiting
  out a timer.
- **Swipe left / right** asks the PC to change track. Left = next, right =
  previous.

Everything else stays deferred. GT911 comes up as part of the Waveshare demo.

## 7. Transport is bidirectional (added 2026-07-29)
Swipe changes decision §2 in one respect: data no longer flows PC → display only.
The display sends `{"cmd":"next"}` / `{"cmd":"prev"}` upstream and the helper
calls SMTC `TrySkipNextAsync` / `TrySkipPreviousAsync`.

**The display never changes track on its own.** It sends the command and waits to
be told what is playing, so the panel can never disagree with the PC. A local
nudge animation covers the round-trip latency so the gesture still feels instant.

## Deferred
- Git is not on PATH on this machine — repo not initialized yet.
- Rotation frame count (see §5), pending M2 measurements.
- Album-art accent extraction for the ring (see §5b), pending M4 and real covers.
- Whether the metadata dwell should also trigger on play/pause, not just track
  change.
