using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Imaging;
using System.IO;
using System.Net.Http;
using System.Net.WebSockets;
using System.Text;
using System.Text.Json;
using System.Windows;
using System.Windows.Media.Imaging;
using Windows.Media.Control;

// System.Drawing and System.Windows.Media both define PixelFormat(s) and Color.
// The GDI+ ones are used throughout for the resize and packing; WPF's are
// needed only by DecodeAtSize and the icon test, so those get the alias.
using PixelFormat = System.Drawing.Imaging.PixelFormat;
using PixelFormats = System.Windows.Media.PixelFormats;
using WpfPixelFormat = System.Windows.Media.PixelFormat;
using BitmapSource = System.Windows.Media.Imaging.BitmapSource;
using ScaleTransform = System.Windows.Media.ScaleTransform;

namespace VinylHelper;

/// <summary>
/// Reads whatever Windows is playing (SMTC â€” catches YouTube Music, Spotify,
/// browsers, anything that registers a media session) and pushes it to the
/// vinyl display over WebSocket.
///
/// Per docs/decisions.md: the ESP32 is the SERVER (#2), so this dials in and
/// owns all reconnect logic. Album art is decoded and resized here and shipped
/// as raw RGB565 (#3) at the full disc diameter (#5, revised) â€” the display
/// does zero decoding.
/// </summary>
internal static class Program
{
    // Art is sent at the RECORD'S ROTATION SOURCE SIZE, not the disc diameter.
    //
    // This was 480, and the firmware then box-filtered it down to the rotation
    // source. End to end that was four resamples and two dithers: host
    // 600->480 with a Bayer dither, device 480->216 (which AVERAGES the host's
    // dither pattern back into mud), device re-dither during the vignette bake,
    // then a 216->480 nearest upscale every frame.
    //
    // Resampling once, from the 600 px original straight to the size the
    // renderer actually reads, and dithering once at that final resolution, is
    // visibly sharper despite being a fifth of the bytes - the detail was being
    // lost to repeated resampling, not to pixel count.
    //
    // It also cuts the payload 450 KB -> 91 KB, which is most of the
    // track-change latency: that transfer is the slowest step in the path.
    //
    // MUST equal VINYL_RECORD_SRC_D in the firmware's Vinyl_Record.h. The
    // firmware rejects a payload of the wrong length outright, so a mismatch
    // fails loudly rather than rendering garbage.
    private const int ArtSize = 224;
    private const int ArtBytes = ArtSize * ArtSize * 2;

    // Shortest side of the last SMTC thumbnail, set by TryGetArtAsync.
    // Decides whether the slow online lookup happens at all.
    private static int LastThumbSide;

    // At or above this, the SMTC thumbnail is good enough to skip the online
    // lookup entirely.
    //
    // 640, not 400. The art source is resampled to VINYL_RECORD_SRC_D and then
    // upscaled ~2.2x onto the disc, so the source needs real detail to survive
    // the round trip â€” and a thumbnail that merely CLEARS the disc diameter
    // does not. At 400 this threshold was the direct cause of "some album art
    // looks fine, some looks pixelated": tracks whose thumbnail happened to
    // land at 400-500 px skipped the 600 px iTunes cover and were visibly
    // softer than tracks that missed the threshold and got the real lookup.
    //
    // Set above what iTunes returns (600) so the online cover effectively
    // always wins. The thumbnail's job is to be the instant first frame, not
    // the final image; the network path is what supplies the detail.
    private const int GoodThumbSide = 640;

    // Idle poll. SMTC events (see WireSessionEvents) wake the loop the instant
    // anything actually changes, so this is only a safety net for the cases
    // events do not cover -- notably browser sessions, which fire nothing while
    // the position advances. It used to be the ONLY mechanism, which put up to
    // 250 ms of dead time in front of every track change.
    private static readonly TimeSpan PollInterval = TimeSpan.FromMilliseconds(250);

    // Signalled by the SMTC event handlers to cut the idle wait short.
    private static readonly SemaphoreSlim Wake = new(0, 1);

    // Serialises WebSocket sends. The full-resolution cover is fetched on a
    // background task now, so two sends can otherwise overlap -- and
    // ClientWebSocket does not allow that: interleaved frames corrupt the
    // stream and the firmware sees a malformed message.
    private static readonly SemaphoreSlim SendLock = new(1, 1);

    private static void SignalWake()
    {
        // Release only if nobody has already queued a wake; the semaphore is
        // capped at 1 and Release would throw past it.
        if (Wake.CurrentCount == 0)
        {
            try { Wake.Release(); } catch (SemaphoreFullException) { }
        }
    }

    /// <summary>
    /// Subscribe to the events SMTC does raise, so a track change or a
    /// play/pause reaches the display immediately instead of waiting out the
    /// poll. Re-subscribed whenever the current session changes.
    /// </summary>
    private static void WireSessionEvents(
        GlobalSystemMediaTransportControlsSession? session)
    {
        if (session is null) return;
        session.MediaPropertiesChanged += (_, _) => SignalWake();
        session.PlaybackInfoChanged += (_, _) => SignalWake();
        session.TimelinePropertiesChanged += (_, _) => SignalWake();
    }

    /// <summary>
    /// Wait for either an SMTC event or the idle poll, whichever comes first.
    /// This is what turns a track change from "up to 250 ms late" into "as
    /// soon as Windows knows".
    /// </summary>
    private static async Task WaitForChangeAsync(CancellationToken ct)
    {
        try { await Wake.WaitAsync(PollInterval, ct); }
        catch (OperationCanceledException) { }
    }
    private static readonly TimeSpan ReconnectDelay = TimeSpan.FromSeconds(3);

    /// 8x8 Bayer matrix, same one the firmware uses â€” see
    /// docs/handoff.md on RGB565 banding.
    private static readonly int[,] Bayer8 =
    {
        {  0, 32,  8, 40,  2, 34, 10, 42 },
        { 48, 16, 56, 24, 50, 18, 58, 26 },
        { 12, 44,  4, 36, 14, 46,  6, 38 },
        { 60, 28, 52, 20, 62, 30, 54, 22 },
        {  3, 35, 11, 43,  1, 33,  9, 41 },
        { 51, 19, 59, 27, 49, 17, 57, 25 },
        { 15, 47,  7, 39, 13, 45,  5, 37 },
        { 63, 31, 55, 23, 61, 29, 53, 21 },
    };

    private static async Task<int> Main(string[] args)
    {
        // vinyl.local, not a hardcoded address. The display's DHCP lease does
        // move -- it has been .130, .124 and .106 across sessions -- and every
        // move used to mean editing this line. The firmware advertises the
        // name over mDNS (see Vinyl_Net_Init); Windows 10+ resolves .local
        // natively. An explicit IP still works as the first argument.
        var host = args.FirstOrDefault(a => !a.StartsWith('-')) ?? "vinyl.local";
        var uri = new Uri($"ws://{host}/ws");

        Console.WriteLine($"Vinyl helper -> {uri}");
        Console.WriteLine("Ctrl+C to stop.\n");

        using var cts = new CancellationTokenSource();
        Console.CancelKeyPress += (_, e) => { e.Cancel = true; cts.Cancel(); };

        GlobalSystemMediaTransportControlsSessionManager sessions;
        try
        {
            sessions = await GlobalSystemMediaTransportControlsSessionManager
                .RequestAsync();
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"Cannot reach the Windows media session API: {ex.Message}");
            return 1;
        }

        // Outer loop: the display may reboot or drop off WiFi at any time, and
        // the helper is the side that reconnects (decision #2).
        while (!cts.IsCancellationRequested)
        {
            try
            {
                await RunSessionAsync(uri, sessions, cts.Token);
            }
            catch (OperationCanceledException) when (cts.IsCancellationRequested)
            {
                break;
            }
            catch (Exception ex)
            {
                Console.WriteLine($"  disconnected: {ex.Message}");
            }

            if (cts.IsCancellationRequested) break;
            Console.WriteLine($"  retrying in {ReconnectDelay.TotalSeconds:0}s...");
            try { await Task.Delay(ReconnectDelay, cts.Token); }
            catch (OperationCanceledException) { break; }
        }

        Console.WriteLine("Stopped.");
        return 0;
    }

    private static async Task RunSessionAsync(
        Uri uri,
        GlobalSystemMediaTransportControlsSessionManager sessions,
        CancellationToken ct)
    {
        using var ws = new ClientWebSocket();
        await ws.ConnectAsync(uri, ct);
        Console.WriteLine("connected");

        // The cover upgrade runs on a background task; this session must not
        // dispose the socket out from under it. Tracked so the `finally` below
        // can wait for it to settle.
        Task coverTask = Task.CompletedTask;

        // Subscribe to SMTC so a track change or a play/pause wakes the loop
        // immediately instead of waiting out the poll. Re-wired whenever the
        // current session changes (a different app takes over playback).
        GlobalSystemMediaTransportControlsSession? wiredSession = null;
        sessions.CurrentSessionChanged += (_, _) => SignalWake();

        // Force a full push on every new connection: the display may have
        // rebooted and be showing nothing.
        string? lastTrackKey = null;
        double lastSentMs = -1;          // negative: nothing sent yet
        var lastSentPlaying = (bool?)null;
        var lastSendAt = DateTime.MinValue;

        // Frozen-position tracking.
        //
        // Browser sessions (YouTube Music in particular, which is the primary
        // source here) report PlaybackStatus = Playing but never advance
        // Position â€” sampling showed it stuck at its start value indefinitely.
        // The display cannot tell that apart from a genuinely stalled track, so
        // it either shows a progress ring pinned near zero for the whole song or,
        // worse, keeps re-anchoring its own interpolation to the stale value.
        //
        // These track the last DISTINCT position SMTC reported and when it was
        // seen, so a frozen session can be extrapolated from the wall clock.
        double lastRawMs = -1;
        var lastRawAt = DateTime.UtcNow;
        var positionFrozen = false;

        // Reading commands is a separate pump so a silent display never blocks
        // metadata updates.
        var readerTask = ReadCommandsAsync(ws, sessions, ct);

        try
        {
        while (ws.State == WebSocketState.Open && !ct.IsCancellationRequested)
        {
            var session = sessions.GetCurrentSession();

            // Attach handlers to whichever session is current now.
            if (!ReferenceEquals(session, wiredSession))
            {
                WireSessionEvents(session);
                wiredSession = session;
            }

            if (session is null)
            {
                if (lastTrackKey != null)
                {
                    await SendJsonAsync(ws, new
                    {
                        title = "Nothing playing",
                        artist = "",
                        position_ms = 0,
                        duration_ms = 0,
                        playing = false,
                    }, ct);
                    lastTrackKey = null;
                }
                await WaitForChangeAsync(ct);
                continue;
            }

            Windows.Media.Control.GlobalSystemMediaTransportControlsSessionMediaProperties props;
            try
            {
                props = await session.TryGetMediaPropertiesAsync();
            }
            catch
            {
                // The session can vanish between the two calls.
                await WaitForChangeAsync(ct);
                continue;
            }

            bool playing;
            TimeSpan position, duration;
            try
            {
                var playback = session.GetPlaybackInfo();
                var reportedPlaying = playback?.PlaybackStatus ==
                    GlobalSystemMediaTransportControlsSessionPlaybackStatus.Playing;
                (position, duration) = ReadTimeline(session.GetTimelineProperties());

                // Trust the status flag. Browser sessions freeze Position at
                // whatever it was when the track started â€” sampling showed
                // Playing with a position stuck at 2:03 for ten seconds â€” so a
                // "position is advancing" heuristic reads a playing track as
                // paused and is strictly worse than the flag itself.
                playing = reportedPlaying;
            }
            catch (Exception ex)
            {
                // A session tearing down mid-poll, or reporting values the
                // projection cannot marshal. Skip this tick rather than
                // dropping the whole connection.
                Console.WriteLine($"  skipped a poll: {ex.Message}");
                await WaitForChangeAsync(ct);
                continue;
            }

            var title = props.Title ?? string.Empty;
            var artist = string.IsNullOrWhiteSpace(props.Artist)
                ? props.AlbumArtist ?? string.Empty
                : props.Artist;


            var trackKey = $"{title}{artist}{duration.Ticks}";
            var trackChanged = trackKey != lastTrackKey;

            // Extrapolate a frozen position from the wall clock.
            //
            // If SMTC keeps reporting the same Position while claiming to be
            // Playing, it is not telling us where the track IS â€” it is telling
            // us where the track started. YouTube Music in a browser does
            // exactly this, and it is the primary source here, so without this
            // the progress ring sits near zero for an entire song.
            //
            // The estimate re-anchors the instant SMTC reports a real change (a
            // seek, or an app that updates properly), so a session that behaves
            // snaps back to the truth instead of drifting on our guess.
            var now = DateTime.UtcNow;
            if (trackChanged)
            {
                // Reset rather than carrying the previous song's freeze state.
                lastRawMs = position.TotalMilliseconds;
                lastRawAt = now;
                positionFrozen = false;
            }
            else if (Math.Abs(position.TotalMilliseconds - lastRawMs) > 250)
            {
                // SMTC moved on its own, so it is NOT frozen and the estimate is
                // not wanted. Re-anchor to the reported value.
                //
                // This is where the ring's random jumping came from. While
                // extrapolating, lastRawMs stayed pinned at the value the freeze
                // started from while the estimate ran ahead of it in real time.
                // Every genuine SMTC update then arrived hundreds or thousands
                // of ms away from the number being broadcast, and the difference
                // was sent to the display as a single discontinuous leap â€” the
                // firmware log caught one of 53 seconds.
                //
                // Clearing positionFrozen here is what stops the estimate and
                // the truth from diverging in the first place.
                lastRawMs = position.TotalMilliseconds;
                lastRawAt = now;
                positionFrozen = false;
            }
            else if (playing && (now - lastRawAt) > TimeSpan.FromSeconds(3))
            {
                // 3 s, not 700 ms.
                //
                // The window has to be longer than the interval between real
                // SMTC updates, or a session that reports once a second gets
                // misread as frozen in the gap between two perfectly good
                // updates â€” and then the extrapolation fights the next one.
                // Measured on this machine, YouTube Music in Brave updates
                // about once a second, so 700 ms was inside the normal gap and
                // declared a freeze on a healthy session every time.
                // 700 ms of "Playing" without movement. Real playback crosses
                // 250 ms well inside that, and the shorter window matters: until
                // it fires the ring sits at the stale position, so a long delay
                // reads on the panel as the progress being seconds behind.
                if (!positionFrozen)
                    Console.WriteLine("  position frozen â€” extrapolating from the clock");
                positionFrozen = true;
            }

            // Gate the send on the RAW position, before extrapolation.
            //
            // This must not use the extrapolated value. The estimate advances
            // continuously by construction, so comparing it against lastSentMs
            // is always true â€” the helper then sends at the full poll rate, and
            // every send re-anchors the firmware's own interpolation. Two clocks
            // driving the same ring made it jump around instead of sweeping.
            //
            // The firmware interpolates between updates, so the send rate only
            // needs to carry corrections, not motion.
            var positionMoved = lastSentMs < 0 ||
                Math.Abs(position.TotalMilliseconds - lastSentMs) > 400;

            if (positionFrozen && playing)
            {
                var est = lastRawMs + (now - lastRawAt).TotalMilliseconds;
                if (duration > TimeSpan.Zero && est > duration.TotalMilliseconds)
                    est = duration.TotalMilliseconds;
                position = TimeSpan.FromMilliseconds(est);
            }
            // Play/pause must reach the display the moment it flips, or the
            // disc keeps spinning after a pause until the next position tick.
            var playStateChanged = lastSentPlaying != playing;
            // Heartbeat: browser sessions freeze Position, so the "moved" gate
            // above can stay false forever and nothing would ever be sent
            // again â€” including the playing flag the spin depends on.
            var heartbeatDue = (DateTime.UtcNow - lastSendAt) > TimeSpan.FromMilliseconds(500);

            if (trackChanged || positionMoved || playStateChanged || heartbeatDue)
            {
                await SendJsonAsync(ws, new
                {
                    title,
                    artist,
                    position_ms = (long)position.TotalMilliseconds,
                    duration_ms = (long)duration.TotalMilliseconds,
                    playing,
                }, ct);
                // The RAW position, not the extrapolated one that was just sent.
                // positionMoved compares against this to decide whether SMTC has
                // genuinely moved; storing the estimate here would make that
                // comparison self-referential and it would fire every poll.
                lastSentMs = lastRawMs;
                lastSendAt = DateTime.UtcNow;
                if (playStateChanged)
                {
                    Console.WriteLine($"  {(playing ? "playing" : "paused")}");
                    lastSentPlaying = playing;
                }
            }

            /* Prefetch the album's cover while the current track plays.
             *
             * There is no "next track" in SMTC — it exposes the current session
             * only — so the next best thing is to warm the cache by ALBUM.
             * iTunes returns one artwork URL per album, so the moment any track
             * from it has been fetched, every other track on it is a cache hit
             * and its cover appears with no network at all.
             *
             * Runs off the critical path and only once per album, and the
             * results land in the same LRU the live path reads, so a skip
             * forward within an album is instant instead of a 3-4 s wait. */
            if (!string.IsNullOrWhiteSpace(props.AlbumTitle))
            {
                var albumKey = $"a:{artist}\n{props.AlbumTitle}";
                var shouldPrefetch = false;
                lock (Prefetched)
                {
                    if (!Prefetched.Contains(albumKey))
                    {
                        Prefetched.Add(albumKey);
                        if (Prefetched.Count > 32) Prefetched.Clear();
                        shouldPrefetch = true;
                    }
                }
                if (shouldPrefetch)
                {
                    var alb = props.AlbumTitle;
                    var art = artist;
                    _ = Task.Run(async () =>
                    {
                        try { await PrefetchAlbumAsync(art, alb, ct); }
                        catch { /* best effort; the live path still works */ }
                    }, ct);
                }
            }

            if (trackChanged)
            {
                Console.WriteLine($"  {title} - {artist}");
                lastTrackKey = trackKey;

                // Two-stage art, because the good cover is slow to get.
                //
                // The iTunes path is two sequential HTTPS round trips -- a
                // search, then a 1200x1200 download -- plus a decode and
                // rescale. Measured 3-4 s on real tracks, and it used to run
                // BEFORE anything was sent, so the disc kept showing the
                // previous album for all of it.
                //
                // Stage 1: the SMTC thumbnail, which Windows already has in
                // memory. Only 120x120, so it is soft, but it is the right
                // album and it lands almost instantly.
                var thumb = await TryGetArtAsync(ct, props);
                if (thumb is not null)
                {
                    await SendLock.WaitAsync(ct);
                    try
                    {
                        await ws.SendAsync(thumb, WebSocketMessageType.Binary, true, ct);
                    }
                    finally { SendLock.Release(); }
                    Console.WriteLine($"    thumbnail sent ({thumb.Length / 1024} KB)");
                }

                // Stage 2: the full-resolution cover, off the critical path --
                // but only when the thumbnail is actually too small to carry
                // the disc. YouTube Music hands SMTC a 544x544 image, which is
                // already larger than the 480 px disc, so for YT Music this
                // skips the network entirely and the art is simply instant.
                if (thumb is not null && LastThumbSide >= GoodThumbSide)
                {
                    Console.WriteLine(
                        $"    thumbnail is {LastThumbSide}px â€” good enough, skipping online lookup");
                    // Commit the track key BEFORE leaving the iteration.
                    //
                    // This `continue` used to jump past the assignment at the
                    // bottom of the loop, so lastTrackKey kept the PREVIOUS
                    // track's value indefinitely. Every later cover upgrade then
                    // compared its keyAtRequest against a stale key: the guard
                    // that exists to drop artwork for a track that has already
                    // been skipped either dropped the right cover or let a wrong
                    // one through, which is the "wrong album art" symptom.
                    lastTrackKey = trackKey;
                    await WaitForChangeAsync(ct);
                    continue;
                }

                // Fire-and-forget so the loop keeps servicing position and
                // play/pause while the download runs; the firmware crossfades
                // whatever arrives, so the upgrade reads as the art sharpening
                // rather than as a second, jarring change.
                var keyAtRequest = trackKey;
                coverTask = Task.Run(async () =>
                {
                    try
                    {
                        var full = await TryFetchCoverAsync(title, artist, ct);
                        if (full is null) return;
                        // Drop it if the track moved on while we were fetching --
                        // otherwise a fast skip paints the wrong album.
                        if (keyAtRequest != lastTrackKey) return;
                        await SendLock.WaitAsync(ct);
                        try
                        {
                            // Re-check under the lock, and treat a socket that
                            // died while we were downloading as a normal
                            // outcome rather than an error: the main loop is
                            // already reconnecting and will resend everything.
                            if (ws.State != WebSocketState.Open) return;
                            await ws.SendAsync(full, WebSocketMessageType.Binary, true, ct);
                            Console.WriteLine($"    cover sent ({full.Length / 1024} KB)");
                        }
                        finally { SendLock.Release(); }
                    }
                    catch (OperationCanceledException) { }
                    catch (WebSocketException) { /* socket closed mid-upgrade */ }
                    catch (ObjectDisposedException) { /* socket already gone */ }
                    catch (InvalidOperationException) { /* aborted between check and send */ }
                    catch (Exception ex)
                    {
                        Console.WriteLine($"    cover upgrade failed: {ex.Message}");
                    }
                }, ct);
            }

            await WaitForChangeAsync(ct);
        }
        }
        finally
        {
            // Let an in-flight cover upgrade finish (or fail) before `using`
            // disposes the socket underneath it. Without this the download
            // outlived the session and surfaced as a spurious
            // "WebSocket is in an invalid state ('Aborted')" disconnect.
            try { await coverTask.WaitAsync(TimeSpan.FromSeconds(8), CancellationToken.None); }
            catch { /* best-effort on shutdown */ }
        }

        try { await readerTask.WaitAsync(TimeSpan.FromSeconds(1), CancellationToken.None); }
        catch { /* reader is best-effort on shutdown */ }
    }

    /// <summary>
    /// Applies swipe commands coming back from the display. The display never
    /// changes track itself â€” it asks, we act, and the next poll reports the
    /// result back, so the panel can never disagree with what is playing.
    /// </summary>
    private static async Task ReadCommandsAsync(
        ClientWebSocket ws,
        GlobalSystemMediaTransportControlsSessionManager sessions,
        CancellationToken ct)
    {
        var buffer = new byte[512];
        try
        {
            while (ws.State == WebSocketState.Open && !ct.IsCancellationRequested)
            {
                var result = await ws.ReceiveAsync(buffer, ct);
                if (result.MessageType == WebSocketMessageType.Close) return;
                if (result.MessageType != WebSocketMessageType.Text) continue;

                var text = Encoding.UTF8.GetString(buffer, 0, result.Count);
                string? cmd;
                try
                {
                    using var doc = JsonDocument.Parse(text);
                    cmd = doc.RootElement.TryGetProperty("cmd", out var v)
                        ? v.GetString()
                        : null;
                }
                catch { continue; }

                var session = sessions.GetCurrentSession();
                if (session is null || cmd is null) continue;

                Console.WriteLine($"  <- {cmd}");
                if (cmd == "next") await session.TrySkipNextAsync();
                else if (cmd == "prev") await session.TrySkipPreviousAsync();
            }
        }
        catch (OperationCanceledException) { }
        catch (WebSocketException) { }
    }

    /// <summary>
    /// Pulls a usable position/duration pair out of SMTC's timeline. Sessions
    /// are free to report garbage â€” live streams especially â€” so this never
    /// throws and never returns anything the firmware cannot divide by.
    /// </summary>
    private static (TimeSpan Position, TimeSpan Duration) ReadTimeline(
        GlobalSystemMediaTransportControlsSessionTimelineProperties timeline)
    {
        // A day is well past any real track; beyond it, treat as unbounded.
        var maxSane = TimeSpan.FromHours(24);

        // Each property is read through its own guard: the WinRT projection
        // converts to TimeSpan at the property boundary, so a session reporting
        // a nonsense end time throws on the *getter*, not on our arithmetic.
        if (!TryRead(() => timeline.StartTime, out var start) ||
            !TryRead(() => timeline.EndTime, out var end) ||
            !TryRead(() => timeline.Position, out var position))
        {
            return (TimeSpan.Zero, TimeSpan.Zero);
        }

        if (end <= start || end - start > maxSane)
            return (TimeSpan.Zero, TimeSpan.Zero);

        var duration = end - start;
        position -= start;

        if (position < TimeSpan.Zero) position = TimeSpan.Zero;
        if (position > duration) position = duration;
        return (position, duration);
    }

    private static bool TryRead(Func<TimeSpan> getter, out TimeSpan value)
    {
        try
        {
            value = getter();
            return true;
        }
        catch (OverflowException) { }
        catch (ArgumentOutOfRangeException) { }
        value = TimeSpan.Zero;
        return false;
    }

    private static async Task SendJsonAsync(ClientWebSocket ws, object payload,
                                            CancellationToken ct)
    {
        var json = JsonSerializer.SerializeToUtf8Bytes(payload);
        // Serialised against the background cover upload â€” ClientWebSocket
        // permits only one send in flight, and interleaved frames corrupt the
        // stream.
        await SendLock.WaitAsync(ct);
        try
        {
            await ws.SendAsync(json, WebSocketMessageType.Text, true, ct);
        }
        finally { SendLock.Release(); }
    }

    private static readonly HttpClient Http = new()
    {
        Timeout = TimeSpan.FromSeconds(6),
    };

    // Recently fetched covers, keyed by "artist\ntitle", already packed to
    // RGB565. Skipping back a track, replaying, or a playlist looping should
    // not repeat a multi-second download for art we just had. Each entry is
    // 450 KB, so the cap is deliberately small.
    private const int CoverCacheMax = 8;
    private static readonly Dictionary<string, byte[]> CoverCache = new();
    private static readonly List<string> CoverCacheOrder = new();

    // True short side of each cached SMTC thumbnail, by content hash. Needed
    // because a cache hit skips the decode that would otherwise measure it, and
    // the size decides whether the online lookup runs.
    private static readonly Dictionary<string, int> ThumbSides = new();

    // Track keys whose cover has already been prefetched, so a prefetch is
    // attempted once rather than on every poll while the track plays.
    private static readonly HashSet<string> Prefetched = new();

    private static byte[]? CoverCacheGet(string key)
    {
        lock (CoverCache)
        {
            if (!CoverCache.TryGetValue(key, out var v)) return null;

            // Promote on hit. Without this the eviction order is insertion
            // order, not use order, so a cover fetched a while ago and played
            // constantly is evicted ahead of one fetched recently and never
            // played again — which is precisely backwards for an album on
            // repeat.
            CoverCacheOrder.Remove(key);
            CoverCacheOrder.Add(key);
            return v;
        }
    }

    private static void CoverCachePut(string key, byte[] art)
    {
        lock (CoverCache)
        {
            if (CoverCache.ContainsKey(key))
            {
                CoverCacheOrder.Remove(key);
                CoverCacheOrder.Add(key);
                return;
            }
            CoverCache[key] = art;
            CoverCacheOrder.Add(key);
            while (CoverCacheOrder.Count > CoverCacheMax)
            {
                CoverCache.Remove(CoverCacheOrder[0]);
                CoverCacheOrder.RemoveAt(0);
            }
        }
    }

    /// <summary>
    /// Best available cover for the track.
    ///
    /// SMTC thumbnails are tiny â€” 120x120 from YouTube Music â€” and upscaling
    /// one 4x to fill a 480 px disc looks exactly as bad as it sounds. So the
    /// artwork is looked up on the iTunes Search API (public, no key) at native
    /// 600x600 first, and the SMTC thumbnail is only the fallback for tracks
    /// with no match.
    /// </summary>
    /// <summary>
    /// If the SMTC thumbnail is a YouTube preview, refetch it at full size.
    ///
    /// Returns null when this is not a YouTube session, or when no larger
    /// version exists, so the caller falls through to the normal path.
    ///
    /// The thumbnail reference's ToString() carries the source URI for browser
    /// sessions; i.ytimg.com URLs contain the video ID in a fixed position
    /// (/vi/&lt;id&gt;/name.jpg), which is all that is needed to build the
    /// higher-resolution names.
    /// </summary>
    private static async Task<byte[]?> TryUpgradeYouTubeThumbAsync(
        GlobalSystemMediaTransportControlsSessionMediaProperties props,
        CancellationToken ct)
    {
        /* DEAD END, kept documented so it is not attempted again.
         *
         * The idea was sound: YouTube serves the same frame at several sizes
         * under predictable i.ytimg.com names, so a video ID would be enough to
         * fetch maxresdefault (1280x720) instead of the 150x83 preview SMTC
         * hands over.
         *
         * The ID is not obtainable. props.Thumbnail is an
         * IRandomAccessStreamReference and its ToString() returns the bare type
         * name — "Windows.Storage.Streams.RandomAccessStreamReference" —
         * verified on hardware. There is no URI anywhere in the SMTC surface;
         * the thumbnail is an opaque stream by design, which is the same reason
         * decisions.md #3 has the PC decoding art in the first place.
         *
         * Getting a video ID would need a different source entirely: the
         * browser's own tab URL (a native-messaging extension), or YouTube's
         * API with OAuth. Both are much larger changes than the picture quality
         * justifies. */
        string? id = null;
        if (id is null) return null;

        var cached = CoverCacheGet("yt:" + id);
        if (cached is not null)
        {
            LastThumbSide = 720;   // whatever we stored was a real upgrade
            Console.WriteLine("    youtube thumbnail from cache");
            return cached;
        }

        foreach (var name in new[] { "maxresdefault", "sddefault", "hqdefault" })
        {
            try
            {
                var url = $"https://i.ytimg.com/vi/{id}/{name}.jpg";
                var bytes = await Http.GetByteArrayAsync(url, ct);
                using var ms = new MemoryStream(bytes);

                ms.Position = 0;
                var probe = BitmapDecoder.Create(
                    ms, BitmapCreateOptions.None, BitmapCacheOption.OnLoad).Frames[0];
                var side = Math.Min(probe.PixelWidth, probe.PixelHeight);

                // hqdefault is 480x360 letterboxed; anything under ~180 on the
                // short side is not an upgrade worth having.
                if (side < 180) continue;

                ms.Position = 0;
                using var bmp = DecodeAtSize(ms, ArtSize * 2);
                var packed = ToRgb565Disc(bmp);
                CoverCachePut("yt:" + id, packed);
                LastThumbSide = side;
                Console.WriteLine(
                    $"    youtube {probe.PixelWidth}x{probe.PixelHeight} ({name}) -> {ArtSize}px source");
                return packed;
            }
            catch { /* try the next size down */ }
        }
        return null;
    }

    private static async Task<byte[]?> GetBestArtAsync(
        string title, string artist,
        GlobalSystemMediaTransportControlsSessionMediaProperties props,
        CancellationToken ct)
    {
        var online = await TryFetchCoverAsync(title, artist, ct);
        if (online is not null) return online;

        Console.WriteLine("    no online cover, using SMTC thumbnail");
        return await TryGetArtAsync(ct, props);
    }

    /// <summary>
    /// Warm the cover cache for every track on an album, in the background.
    ///
    /// One iTunes album lookup returns the artwork URL shared by all its
    /// tracks, so a single download covers the whole record. Each track is then
    /// keyed into the same LRU the live path reads, which turns a skip within
    /// the album from a 3-4 second wait into a cache hit.
    ///
    /// Deliberately quiet: failures are ignored, and it never sends anything to
    /// the display. Its only job is to make a later fetch unnecessary.
    /// </summary>
    private static async Task PrefetchAlbumAsync(
        string artist, string album, CancellationToken ct)
    {
        if (string.IsNullOrWhiteSpace(album)) return;

        var term = Uri.EscapeDataString($"{artist} {album}".Trim());
        var url = $"https://itunes.apple.com/search?term={term}" +
                  "&entity=album&limit=1";

        using var resp = await Http.GetAsync(url, ct);
        if (!resp.IsSuccessStatusCode) return;

        using var doc = JsonDocument.Parse(await resp.Content.ReadAsByteArrayAsync(ct));
        var results = doc.RootElement.GetProperty("results");
        if (results.GetArrayLength() == 0) return;

        if (!results[0].TryGetProperty("collectionId", out var idEl)) return;
        var artUrl = results[0].GetProperty("artworkUrl100").GetString();
        if (artUrl is null) return;
        artUrl = artUrl.Replace("100x100bb", "1200x1200bb");

        var bytes = await Http.GetByteArrayAsync(artUrl, ct);
        using var ms = new MemoryStream(bytes);
        using var bmp = DecodeAtSize(ms, ArtSize * 2);
        var packed = ToRgb565Disc(bmp);

        // Now list the album's tracks and key the same artwork under each, so
        // TryFetchCoverAsync finds it without any network.
        var lookup = $"https://itunes.apple.com/lookup?id={idEl.GetRawText()}" +
                     "&entity=song&limit=60";
        using var lresp = await Http.GetAsync(lookup, ct);
        if (!lresp.IsSuccessStatusCode) return;

        using var ldoc = JsonDocument.Parse(await lresp.Content.ReadAsByteArrayAsync(ct));
        var items = ldoc.RootElement.GetProperty("results");
        var n = 0;
        foreach (var item in items.EnumerateArray())
        {
            if (!item.TryGetProperty("trackName", out var tn)) continue;
            var t = tn.GetString();
            if (string.IsNullOrWhiteSpace(t)) continue;

            var aName = item.TryGetProperty("artistName", out var an)
                      ? an.GetString() ?? artist : artist;
            CoverCachePut($"{aName}\n{t}", packed);
            n++;
        }
        if (n > 0)
            Console.WriteLine($"    prefetched '{album}' cover for {n} tracks");
    }

    private static async Task<byte[]?> TryFetchCoverAsync(
        string title, string artist, CancellationToken ct)
    {
        if (string.IsNullOrWhiteSpace(title)) return null;

        var cacheKey = $"{artist}\n{title}";
        var cached = CoverCacheGet(cacheKey);
        if (cached is not null)
        {
            Console.WriteLine("    cover from cache");
            return cached;
        }

        try
        {
            var term = Uri.EscapeDataString($"{artist} {title}".Trim());
            var url = $"https://itunes.apple.com/search?term={term}" +
                      "&entity=song&limit=1";

            using var resp = await Http.GetAsync(url, ct);
            if (!resp.IsSuccessStatusCode) return null;

            using var doc = JsonDocument.Parse(
                await resp.Content.ReadAsByteArrayAsync(ct));
            var results = doc.RootElement.GetProperty("results");
            if (results.GetArrayLength() == 0) return null;

            var artUrl = results[0].GetProperty("artworkUrl100").GetString();
            if (artUrl is null) return null;

            // The 100x100 URL is a template: swap the size segment for a real
            // one.
            //
            // 1200, back up from 600. The earlier reasoning â€” that 600 already
            // oversamples a 480 px disc â€” was measuring the wrong target. The
            // art is resampled to VINYL_RECORD_SRC_D (216), not to 480, and
            // then upscaled ~2.2x by the rotation, so what matters is how much
            // real detail survives into that small source. Downsampling 1200 to
            // 216 in two steps carries visibly more than 600 to 216 does,
            // because the intermediate halving is a proper box average rather
            // than a single wide bicubic jump.
            //
            // The extra bytes are on the PC's connection, not the ESP32's: the
            // wire payload to the display is a fixed 91 KB regardless.
            artUrl = artUrl.Replace("100x100bb", "1200x1200bb");

            var bytes = await Http.GetByteArrayAsync(artUrl, ct);
            using var ms = new MemoryStream(bytes);
            using var bmp = DecodeAtSize(ms, ArtSize * 2);
            // Size is logged because it is the single best predictor of how the
            // art will look on the panel: anything that arrives well under
            // 1200 has been upscaled by Apple and will stay soft no matter what
            // the resampling chain does with it.
            Console.WriteLine($"    cover {bmp.Width}x{bmp.Height} from iTunes -> {ArtSize}px source");
            var packed = ToRgb565Disc(bmp);
            CoverCachePut(cacheKey, packed);
            return packed;
        }
        catch (Exception ex)
        {
            Console.WriteLine($"    cover lookup failed: {ex.Message}");
            return null;
        }
    }

    /// <summary>
    /// SMTC hands thumbnails over as a stream, not a URL, so the bytes are read
    /// here, decoded, cropped square, scaled to the disc, and packed to RGB565
    /// little-endian â€” byte-identical to what the firmware memcpys into its
    /// canvas.
    /// </summary>
    private static async Task<byte[]?> TryGetArtAsync(CancellationToken ct,
        Windows.Media.Control.GlobalSystemMediaTransportControlsSessionMediaProperties props)
    {
        if (props.Thumbnail is null) return null;

        try
        {
            using var streamRef = await props.Thumbnail.OpenReadAsync();
            using var netStream = streamRef.AsStreamForRead();
            using var ms = new MemoryStream();
            await netStream.CopyToAsync(ms);
            ms.Position = 0;

            /* Cache on a hash of the thumbnail BYTES, not on title/artist.
             *
             * SMTC hands the same image back for every track on an album, and
             * for live/remix variants whose titles differ. Keying on the
             * content means those all hit one entry, and it also catches the
             * case a string key cannot: the same title from a different source
             * with genuinely different art. */
            var thumbHash = Convert.ToHexString(
                System.Security.Cryptography.SHA256.HashData(ms.GetBuffer().AsSpan(0, (int)ms.Length)))
                .Substring(0, 16);
            var thumbCached = CoverCacheGet("t:" + thumbHash);
            if (thumbCached is not null)
            {
                lock (ThumbSides)
                {
                    LastThumbSide = ThumbSides.TryGetValue(thumbHash, out var s) ? s : 0;
                }
                return thumbCached;
            }

            /* The ORIGINAL dimensions, read before any scaling. DecodeAtSize
             * may scale the bitmap down, and both the app-icon heuristic and
             * the "is this good enough to skip the lookup" test need to know
             * how big the art actually was, not how big it was decoded to. */
            ms.Position = 0;
            var probe = BitmapDecoder.Create(
                ms, BitmapCreateOptions.None, BitmapCacheOption.OnLoad).Frames[0];
            var trueW = probe.PixelWidth;
            var trueH = probe.PixelHeight;

            /* App-icon test on the PROBE, which still has its alpha channel.
             * DecodeAtSize converts to Bgr24 and drops it, so the transparency
             * half of the heuristic has to run here or not at all. */
            if (LooksLikeAppIcon(probe))
            {
                Console.WriteLine(
                    $"    ignoring {trueW}x{trueH} app icon, not album art");
                LastThumbSide = 0;
                return null;
            }

            ms.Position = 0;
            using var source = DecodeAtSize(ms, ArtSize * 2);

            /* Upgrade a YouTube thumbnail to its full-resolution original.
             *
             * A browser session hands SMTC whatever the page put in its media
             * metadata, and for YouTube that is a 150x83 (or 120x90) preview.
             * Cropped square and upscaled onto a 480 px disc that is roughly a
             * 2.7x magnification of an 83 px image, which is exactly the "very
             * low res" complaint - and no amount of resampling can recover
             * detail that was never sent.
             *
             * But the URL is a template. i.ytimg.com serves the same frame at
             * several sizes under predictable names, so the video ID is enough
             * to fetch maxresdefault (1280x720) and get real pixels. The ID is
             * recoverable from the thumbnail URL SMTC exposes.
             *
             * Tried in descending order because maxresdefault does not exist
             * for every video; hqdefault (480x360) always does. */
            var ytUpgrade = await TryUpgradeYouTubeThumbAsync(props, ct);
            if (ytUpgrade is not null) return ytUpgrade;

            /* Reject the browser's own icon.
             *
             * During a track transition a browser session briefly hands SMTC
             * the APPLICATION icon rather than album art â€” the Brave logo, in
             * this case â€” and it arrives looking like a perfectly good
             * thumbnail. Two properties give it away, and both have to be
             * tested because either alone has false positives:
             *
             *   - it carries real transparency, which album art never does
             *     (JPEG cannot express it and covers are opaque anyway), and
             *   - it is small and exactly square, the shape of an icon asset.
             *
             * Left in, it is displayed as the cover for a moment on every
             * change, and worse it sets LastThumbSide, which can convince the
             * helper the thumbnail is good enough to skip the iTunes lookup
             * entirely â€” so the wrong image sticks for the whole track. */
            // The TRUE size, not the decoded size — this decides whether the
            // slow online lookup is worth doing at all.
            LastThumbSide = Math.Min(trueW, trueH);
            Console.WriteLine($"    thumbnail {trueW}x{trueH} from SMTC");

            var packed = ToRgb565Disc(source);
            CoverCachePut("t:" + thumbHash, packed);
            lock (ThumbSides) { ThumbSides[thumbHash] = LastThumbSide; }
            return packed;
        }
        catch (Exception ex)
        {
            Console.WriteLine($"    art unavailable: {ex.Message}");
            return null;
        }
    }

    /// <summary>
    /// True if this thumbnail is almost certainly an application icon rather
    /// than album art.
    ///
    /// Requires BOTH signals, because each on its own misfires: plenty of real
    /// covers are small and square, and a PNG cover can be stored in a format
    /// that carries an unused alpha channel. An image that is small, exactly
    /// square AND actually transparent at its corners is an icon.
    /// </summary>
    private static bool LooksLikeAppIcon(BitmapSource bmp)
    {
        if (bmp.PixelWidth != bmp.PixelHeight) return false;
        if (bmp.PixelWidth > 256) return false;

        // Needs a real alpha channel to be an icon by this test.
        var fmt = bmp.Format;
        if (fmt != PixelFormats.Bgra32 && fmt != PixelFormats.Pbgra32 &&
            fmt != PixelFormats.Rgba64 && fmt != PixelFormats.Prgba64)
        {
            return false;
        }

        var conv = new FormatConvertedBitmap();
        conv.BeginInit();
        conv.Source = bmp;
        conv.DestinationFormat = PixelFormats.Bgra32;
        conv.EndInit();

        // Sample the four corners. Icons are round or padded and leave these
        // transparent; a cover fills its frame edge to edge.
        var w = conv.PixelWidth;
        var h = conv.PixelHeight;
        var px = new byte[4];
        var transparent = 0;
        foreach (var (x, y) in new[] { (0, 0), (w - 1, 0), (0, h - 1), (w - 1, h - 1) })
        {
            conv.CopyPixels(new Int32Rect(x, y, 1, 1), px, 4, 0);
            if (px[3] < 128) transparent++;
        }
        return transparent >= 3;
    }

    /// <summary>
    /// Decode a JPEG/PNG straight to approximately <paramref name="targetPx"/>
    /// on its short side, rather than decoding at full size and resampling.
    ///
    /// WIC (behind BitmapDecoder) can scale during decode, which for a
    /// 1200x1200 JPEG means it never materialises the full-size bitmap at all.
    /// That is both faster and lower-peak-memory than `new Bitmap(stream)`
    /// followed by a resize, and it is what makes fetching 1200px covers
    /// affordable — the previous code decoded 1.4M pixels to keep 50k.
    ///
    /// Decoded to 2x the final size, not 1x: the halving chain in
    /// ToRgb565Disc still wants headroom to average over, and WIC's decode-time
    /// scaler is a box filter that is good at powers of two but not a
    /// substitute for the final bicubic step.
    /// </summary>
    private static Bitmap DecodeAtSize(Stream stream, int targetPx)
    {
        stream.Position = 0;
        var decoder = BitmapDecoder.Create(
            stream, BitmapCreateOptions.None, BitmapCacheOption.OnLoad);
        var frame = decoder.Frames[0];

        var shortSide = Math.Min(frame.PixelWidth, frame.PixelHeight);
        BitmapSource src = frame;
        if (shortSide > targetPx)
        {
            var scale = (double)targetPx / shortSide;
            src = new TransformedBitmap(frame, new ScaleTransform(scale, scale));
        }

        var conv = new FormatConvertedBitmap();
        conv.BeginInit();
        conv.Source = src;
        conv.DestinationFormat = PixelFormats.Bgr24;
        conv.EndInit();

        var w = conv.PixelWidth;
        var h = conv.PixelHeight;
        var stride = w * 3;
        var buf = new byte[h * stride];
        conv.CopyPixels(buf, stride, 0);

        var bmp = new Bitmap(w, h, PixelFormat.Format24bppRgb);
        var data = bmp.LockBits(new Rectangle(0, 0, w, h),
                                ImageLockMode.WriteOnly, PixelFormat.Format24bppRgb);
        try
        {
            for (var y = 0; y < h; y++)
            {
                System.Runtime.InteropServices.Marshal.Copy(
                    buf, y * stride, data.Scan0 + y * data.Stride, stride);
            }
        }
        finally { bmp.UnlockBits(data); }
        return bmp;
    }

    /// <summary>
    /// Radial vignette keep-factor for a source pixel, 0..1.
    ///
    /// Verbatim from the signed-off mockup, which expresses it as a DARKENING
    /// amount v out of 255 rather than as a keep fraction:
    ///
    ///     v = 46                          for d &lt;= 150
    ///     t = min(1, (d - 150) / 90)
    ///     s = t*t*(3 - 2*t)               smoothstep
    ///     v = 46 + s * (235 - 46)         for d &gt; 150
    ///     keep = 1 - v/255
    ///
    /// d is in DISC pixels (0..240), so a source pixel's radius has to be
    /// scaled up by the ratio the rotation will upscale it by. This is valid
    /// only because the vignette is radially symmetric about the same centre
    /// the record turns about: a source pixel keeps its radius under rotation,
    /// so a radial function baked here lands at the same screen radius at every
    /// angle.
    ///
    /// Supersampled 4x4 within the pixel. The source is upscaled ~2.2x, so
    /// evaluating the curve once at the pixel centre bakes a staircase that the
    /// upscale then magnifies into visible concentric steps. Averaging over the
    /// area the pixel will actually occupy is what removes them - the ESP32 did
    /// this too, at 16 float samples per pixel on the render core; here it is
    /// free.
    /// </summary>
    private const double DiscD = 480.0;          // VINYL_RECORD_D
    private const double VigFlatR = 150.0;
    private const double VigRampLen = 90.0;
    private const double VigVCentre = 46.0;
    private const double VigVRim = 235.0;

    private static double VignetteKeep(int px, int py)
    {
        // Source -> disc pixel scale, and the centre in source coordinates.
        const double scale = DiscD / ArtSize;
        const double c = ArtSize / 2.0;

        var sum = 0.0;
        for (var sy = 0; sy < 4; sy++)
        {
            var dy = (py + (sy + 0.5) / 4.0 - c) * scale;
            for (var sx = 0; sx < 4; sx++)
            {
                var dx = (px + (sx + 0.5) / 4.0 - c) * scale;
                var d = Math.Sqrt(dx * dx + dy * dy);

                var v = VigVCentre;
                if (d > VigFlatR)
                {
                    var t = Math.Min(1.0, (d - VigFlatR) / VigRampLen);
                    var s = t * t * (3.0 - 2.0 * t);
                    v = VigVCentre + s * (VigVRim - VigVCentre);
                }
                sum += 1.0 - v / 255.0;
            }
        }
        return sum / 16.0;
    }

    private static byte[] ToRgb565Disc(Bitmap source)
    {
        // Repeated halving down to within 2x of the target, then one final
        // bicubic step.
        //
        // GDI+ bicubic samples a fixed small neighbourhood, so a single large
        // reduction â€” 1200 -> 216 is 5.6x â€” simply misses most source pixels
        // and aliases: fine detail in album art turns into speckle, which reads
        // on the panel as the image being low resolution. Halving is the case
        // where a bicubic kernel does cover the whole source area, so each step
        // is a true average and nothing is skipped.
        //
        // This used to halve ONCE regardless of how large the source was, which
        // was enough for a 480 px target but not for 216: covers still arrived
        // via a 2.8x final jump. Looping fixes that for any input size.
        Bitmap? intermediate = null;
        var side0 = Math.Min(source.Width, source.Height);

        // Square-crop up front so the halving loop stays square and centred.
        if (source.Width != source.Height)
        {
            var sq = new Bitmap(side0, side0, PixelFormat.Format24bppRgb);
            using (var gc = Graphics.FromImage(sq))
            {
                gc.InterpolationMode = InterpolationMode.HighQualityBicubic;
                gc.PixelOffsetMode = PixelOffsetMode.HighQuality;
                gc.DrawImage(source,
                             new Rectangle(0, 0, side0, side0),
                             (source.Width - side0) / 2, (source.Height - side0) / 2,
                             side0, side0, GraphicsUnit.Pixel);
            }
            intermediate?.Dispose();
            intermediate = sq;
            source = sq;
        }

        while (Math.Min(source.Width, source.Height) >= ArtSize * 2)
        {
            var half = Math.Min(source.Width, source.Height) / 2;
            var step = new Bitmap(half, half, PixelFormat.Format24bppRgb);
            using (var gh = Graphics.FromImage(step))
            {
                gh.InterpolationMode = InterpolationMode.HighQualityBicubic;
                gh.PixelOffsetMode = PixelOffsetMode.HighQuality;
                gh.DrawImage(source, new Rectangle(0, 0, half, half),
                             0, 0, source.Width, source.Height, GraphicsUnit.Pixel);
            }
            intermediate?.Dispose();
            intermediate = step;
            source = step;
        }

        using var square = new Bitmap(ArtSize, ArtSize, PixelFormat.Format24bppRgb);
        using (var g = Graphics.FromImage(square))
        {
            g.InterpolationMode = InterpolationMode.HighQualityBicubic;
            g.PixelOffsetMode = PixelOffsetMode.HighQuality;
            g.SmoothingMode = SmoothingMode.HighQuality;
            g.CompositingQuality = CompositingQuality.HighQuality;
            // Clamp the source so bicubic sampling cannot smear the edge pixels.
            using var attrs = new ImageAttributes();
            attrs.SetWrapMode(WrapMode.TileFlipXY);

            // Centre-crop to a square first: covers are usually square already,
            // but stretching a non-square one onto a spinning disc looks wrong.
            var side = Math.Min(source.Width, source.Height);
            var srcRect = new Rectangle(
                (source.Width - side) / 2,
                (source.Height - side) / 2,
                side, side);

            g.DrawImage(source, new Rectangle(0, 0, ArtSize, ArtSize),
                        srcRect.X, srcRect.Y, srcRect.Width, srcRect.Height,
                        GraphicsUnit.Pixel, attrs);
        }

        var outBytes = new byte[ArtBytes];
        var data = square.LockBits(
            new Rectangle(0, 0, ArtSize, ArtSize),
            ImageLockMode.ReadOnly, PixelFormat.Format24bppRgb);
        try
        {
            var stride = data.Stride;
            var rowBuf = new byte[stride];
            var o = 0;
            for (var y = 0; y < ArtSize; y++)
            {
                System.Runtime.InteropServices.Marshal.Copy(
                    data.Scan0 + y * stride, rowBuf, 0, stride);

                for (var x = 0; x < ArtSize; x++)
                {
                    // GDI+ 24bpp is BGR in memory.
                    var b = (double)rowBuf[x * 3 + 0];
                    var g8 = (double)rowBuf[x * 3 + 1];
                    var r = (double)rowBuf[x * 3 + 2];

                    // Vignette, baked here rather than on the display.
                    //
                    // The ESP32 used to do this: a 4x4 supersample of the
                    // falloff curve per pixel over the whole source, plus its
                    // own dither, on every track change. That is ~46k pixels x
                    // 16 samples of float work on a 240 MHz core that is
                    // already the bottleneck, and it forced a SECOND
                    // quantisation of art this method had just carefully
                    // dithered - the device was re-dithering an image that was
                    // already RGB565, which is where a lot of the mud came from.
                    //
                    // Here it is exact 64-bit float on full-precision RGB, and
                    // it costs nothing measurable. The curve is the signed-off
                    // mockup's, in DISC pixel space, so it has to be evaluated
                    // against the radius this source pixel will occupy once the
                    // rotation upscales it - hence the DiscScale factor.
                    var keep = VignetteKeep(x, y);
                    r *= keep; g8 *= keep; b *= keep;

                    // Ordered dither at the 8->5/6 bit drop, applied ONCE, after
                    // every other pixel operation. Truncating instead posterises
                    // smooth artwork into bands, and dithering before the
                    // vignette would have the multiply smear the noise pattern.
                    var th = Bayer8[y & 7, x & 7];
                    var r5 = Math.Min(31, ((int)r + (th >> 3)) >> 3);
                    var g6 = Math.Min(63, ((int)g8 + (th >> 4)) >> 2);
                    var b5 = Math.Min(31, ((int)b + (th >> 3)) >> 3);

                    var v = (ushort)((r5 << 11) | (g6 << 5) | b5);
                    // Little-endian, matching lv_color_t on the ESP32.
                    outBytes[o++] = (byte)(v & 0xFF);
                    outBytes[o++] = (byte)(v >> 8);
                }
            }
        }
        finally
        {
            square.UnlockBits(data);
            intermediate?.Dispose();
        }

        return outBytes;
    }
}
