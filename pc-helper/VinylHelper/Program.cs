using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Imaging;
using System.Net.WebSockets;
using System.Text;
using System.Text.Json;
using Windows.Media.Control;

namespace VinylHelper;

/// <summary>
/// Reads whatever Windows is playing (SMTC — catches YouTube Music, Spotify,
/// browsers, anything that registers a media session) and pushes it to the
/// vinyl display over WebSocket.
///
/// Per docs/decisions.md: the ESP32 is the SERVER (#2), so this dials in and
/// owns all reconnect logic. Album art is decoded and resized here and shipped
/// as raw RGB565 (#3) at the full disc diameter (#5, revised) — the display
/// does zero decoding.
/// </summary>
internal static class Program
{
    // Matches VINYL_ART_D / VINYL_ART_BYTES in the firmware header.
    private const int ArtSize = 480;
    private const int ArtBytes = ArtSize * ArtSize * 2;

    private static readonly TimeSpan PollInterval = TimeSpan.FromMilliseconds(250);
    private static readonly TimeSpan ReconnectDelay = TimeSpan.FromSeconds(3);

    /// 8x8 Bayer matrix, same one the firmware uses — see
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

        // Force a full push on every new connection: the display may have
        // rebooted and be showing nothing.
        string? lastTrackKey = null;
        double lastSentMs = -1;          // negative: nothing sent yet
        var lastSentPlaying = (bool?)null;
        var lastSendAt = DateTime.MinValue;

        // Reading commands is a separate pump so a silent display never blocks
        // metadata updates.
        var readerTask = ReadCommandsAsync(ws, sessions, ct);

        while (ws.State == WebSocketState.Open && !ct.IsCancellationRequested)
        {
            var session = sessions.GetCurrentSession();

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
                await Task.Delay(PollInterval, ct);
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
                await Task.Delay(PollInterval, ct);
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
                // whatever it was when the track started — sampling showed
                // Playing with a position stuck at 2:03 for ten seconds — so a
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
                await Task.Delay(PollInterval, ct);
                continue;
            }

            var title = props.Title ?? string.Empty;
            var artist = string.IsNullOrWhiteSpace(props.Artist)
                ? props.AlbumArtist ?? string.Empty
                : props.Artist;


            var trackKey = $"{title}{artist}{duration.Ticks}";
            var trackChanged = trackKey != lastTrackKey;

            // Send metadata when the track changes or the position moved enough
            // to matter on a 480 px ring (~1 px of arc). Compare in
            // milliseconds, not by subtracting TimeSpans: the "nothing sent
            // yet" sentinel is far enough from any real position that TimeSpan
            // subtraction overflows.
            var positionMoved = lastSentMs < 0 ||
                Math.Abs(position.TotalMilliseconds - lastSentMs) > 400;
            // Play/pause must reach the display the moment it flips, or the
            // disc keeps spinning after a pause until the next position tick.
            var playStateChanged = lastSentPlaying != playing;
            // Heartbeat: browser sessions freeze Position, so the "moved" gate
            // above can stay false forever and nothing would ever be sent
            // again — including the playing flag the spin depends on.
            var heartbeatDue = (DateTime.UtcNow - lastSendAt) > TimeSpan.FromSeconds(1);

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
                lastSentMs = position.TotalMilliseconds;
                lastSendAt = DateTime.UtcNow;
                if (playStateChanged)
                {
                    Console.WriteLine($"  {(playing ? "playing" : "paused")}");
                    lastSentPlaying = playing;
                }
            }

            if (trackChanged)
            {
                Console.WriteLine($"  {title} - {artist}");
                lastTrackKey = trackKey;

                // Art is 450 KB; only ship it when the track actually changes.
                var art = await GetBestArtAsync(title, artist, props, ct);
                if (art is not null)
                {
                    await ws.SendAsync(art, WebSocketMessageType.Binary, true, ct);
                    Console.WriteLine($"    art sent ({art.Length / 1024} KB)");
                }
            }

            await Task.Delay(PollInterval, ct);
        }

        try { await readerTask.WaitAsync(TimeSpan.FromSeconds(1), CancellationToken.None); }
        catch { /* reader is best-effort on shutdown */ }
    }

    /// <summary>
    /// Applies swipe commands coming back from the display. The display never
    /// changes track itself — it asks, we act, and the next poll reports the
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
    /// are free to report garbage — live streams especially — so this never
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
        await ws.SendAsync(json, WebSocketMessageType.Text, true, ct);
    }

    private static readonly HttpClient Http = new()
    {
        Timeout = TimeSpan.FromSeconds(6),
    };

    /// <summary>
    /// Best available cover for the track.
    ///
    /// SMTC thumbnails are tiny — 120x120 from YouTube Music — and upscaling
    /// one 4x to fill a 480 px disc looks exactly as bad as it sounds. So the
    /// artwork is looked up on the iTunes Search API (public, no key) at native
    /// 600x600 first, and the SMTC thumbnail is only the fallback for tracks
    /// with no match.
    /// </summary>
    private static async Task<byte[]?> GetBestArtAsync(
        string title, string artist,
        GlobalSystemMediaTransportControlsSessionMediaProperties props,
        CancellationToken ct)
    {
        var online = await TryFetchCoverAsync(title, artist, ct);
        if (online is not null) return online;

        Console.WriteLine("    no online cover, using SMTC thumbnail");
        return await TryGetArtAsync(props);
    }

    private static async Task<byte[]?> TryFetchCoverAsync(
        string title, string artist, CancellationToken ct)
    {
        if (string.IsNullOrWhiteSpace(title)) return null;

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
            // one. 1200 is the largest most catalogue art actually carries, and
            // reducing 1200 -> 480 keeps far more detail than 600 -> 480.
            artUrl = artUrl.Replace("100x100bb", "1200x1200bb");

            var bytes = await Http.GetByteArrayAsync(artUrl, ct);
            using var ms = new MemoryStream(bytes);
            using var bmp = new Bitmap(ms);
            Console.WriteLine($"    cover {bmp.Width}x{bmp.Height} from iTunes");
            return ToRgb565Disc(bmp);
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
    /// little-endian — byte-identical to what the firmware memcpys into its
    /// canvas.
    /// </summary>
    private static async Task<byte[]?> TryGetArtAsync(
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

            using var source = new Bitmap(ms);
            return ToRgb565Disc(source);
        }
        catch (Exception ex)
        {
            Console.WriteLine($"    art unavailable: {ex.Message}");
            return null;
        }
    }

    private static byte[] ToRgb565Disc(Bitmap source)
    {
        // Two-step reduction when the source is much larger than the disc.
        // GDI+ bicubic undersamples on a single big jump — halving first, then
        // resampling to 480, keeps noticeably more detail on 1200 px covers.
        Bitmap? intermediate = null;
        var side0 = Math.Min(source.Width, source.Height);
        if (side0 >= ArtSize * 2)
        {
            var half = side0 / 2;
            intermediate = new Bitmap(half, half, PixelFormat.Format24bppRgb);
            using var gh = Graphics.FromImage(intermediate);
            gh.InterpolationMode = InterpolationMode.HighQualityBicubic;
            gh.PixelOffsetMode = PixelOffsetMode.HighQuality;
            var crop0 = new Rectangle(
                (source.Width - side0) / 2, (source.Height - side0) / 2,
                side0, side0);
            gh.DrawImage(source, new Rectangle(0, 0, half, half),
                         crop0, GraphicsUnit.Pixel);
            source = intermediate;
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
                    var b = rowBuf[x * 3 + 0];
                    var g8 = rowBuf[x * 3 + 1];
                    var r = rowBuf[x * 3 + 2];

                    // Ordered dither at the 8->5/6 bit drop. Truncating instead
                    // posterises smooth artwork into bands on the panel; this
                    // is the same discipline the firmware's vignette uses.
                    var th = Bayer8[y & 7, x & 7];
                    var r5 = Math.Min(31, (r + (th >> 3)) >> 3);
                    var g6 = Math.Min(63, (g8 + (th >> 4)) >> 2);
                    var b5 = Math.Min(31, (b + (th >> 3)) >> 3);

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
