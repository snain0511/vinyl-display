using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Imaging;
using System.IO;
using System.Net;
using System.Net.Http;
using System.Net.WebSockets;
using System.Text;
using System.Text.Json;
using System.Windows;
using System.Windows.Media.Imaging;
using Windows.Media.Control;
using Windows.Foundation;          /* TypedEventHandler, for un/subscribing */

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
    // Send album art as JPEG rather than raw RGB565.
    //
    // Set false to go back to raw, which needs no on-device decode but is ~10x
    // the bytes (200 KB against 15-30 KB at 320 px) and measured 7-19 s per
    // cover over WiFi. The firmware accepts both - it sniffs the JPEG SOI marker
    // - so the two ends can be flipped independently.
    private static readonly bool SendJpeg =
        Environment.GetEnvironmentVariable("VINYL_RAW_ART") is null;

    // 480 - the SAME size as the disc, so there is no upscaling at all.
    //
    // This is the resolution fix, and JPEG is what made it affordable. Every
    // earlier value (192/224/240/320) was smaller than the 480 px disc and got
    // magnified by nearest-neighbour, which is a visible softness: at 320 the
    // upscale is 1.5x, so every output pixel is a stretched source pixel.
    //
    // 480 was measured earlier this session and REVERTED because as raw RGB565 it
    // is 450 KB - it ran at 21.5 FPS because rotate had to read a 468 KB source
    // out of PSRAM, and the transfer was hopeless. As JPEG the payload is ~40 KB,
    // so the wire cost is irrelevant; only the PSRAM read remains, and that is
    // the price of 1:1 sharpness.
    //
    // MUST equal VINYL_RECORD_SRC_D in the firmware's Vinyl_Record.h.
    private const int ArtSize = 384;
    private const int ArtBytes = ArtSize * ArtSize * 2;

    // Size to scale down to DURING the JPEG decode (the FluentFlyout trick from
    // handoff 10.8 - WIC scales while decoding, so a 1200px cover is never
    // materialised at full size).
    //
    // 4x the art size, NOT 2x, and the factor is load-bearing. ToRgb565Disc
    // halves repeatedly while the image is >= ArtSize*2 and then makes one
    // bicubic step, because GDI+'s bicubic samples a narrow neighbourhood and a
    // single wide reduction misses most source pixels. At a 448 decode target
    // that loop never runs at all: the decoder has already done the wide
    // reduction (1200 -> 448 in one step, inside WIC), and the chain built to
    // avoid exactly that is bypassed.
    //
    // At 896 the pipeline is 896 -> 448 -> 224, which is what it was designed
    // for. Measured on three covers, final 224px source against a properly
    // resampled reference:
    //
    //              PSNR    detail
    //     448px   27.47     59.24
    //     896px   29.47     64.70     <- both metrics agree
    //
    // Note this was ALSO checked the other way: decoding at full size (no
    // decode scaling) is WORSE than 896 (28.20 / 61.29), because the halving
    // loop then starts from 1200 and 1200 -> 600 -> 300 leaves a final 300 ->
    // 224 step that is neither a halving nor a small ratio.
    //
    // Do not "simplify" this to a one-step resize. WPF's own HighQuality (Fant)
    // mode and a plain Linear scale from the full image were both measured and
    // both are worse than this chain - Linear badly so, aliasing hard enough to
    // score 144% of the reference's gradient energy while its PSNR was 19 dB.
    private const int DecodeTarget = ArtSize * 4;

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
    // Handlers held so they can be UNSUBSCRIBED before re-wiring.
    //
    // Without this the subscriptions leak and multiply. WinRT hands out a fresh
    // wrapper object for the same underlying session on many GetCurrentSession()
    // calls, so the ReferenceEquals check in the loop reports "new session"
    // repeatedly and re-subscribes each time - while the old subscriptions stay
    // live on the same underlying session.
    //
    // The symptom on the wire: every metadata frame arriving 2, 4, then 6 times
    // (seen in the firmware log), each one re-anchoring the ring's
    // interpolation. It compounds for as long as the helper runs.
    private static TypedEventHandler<GlobalSystemMediaTransportControlsSession, MediaPropertiesChangedEventArgs>? _hMedia;
    private static TypedEventHandler<GlobalSystemMediaTransportControlsSession, PlaybackInfoChangedEventArgs>? _hPlayback;
    private static TypedEventHandler<GlobalSystemMediaTransportControlsSession, TimelinePropertiesChangedEventArgs>? _hTimeline;
    private static GlobalSystemMediaTransportControlsSession? _wiredTo;

    private static void WireSessionEvents(
        GlobalSystemMediaTransportControlsSession? session)
    {
        // Detach from whatever we were on first.
        if (_wiredTo is not null)
        {
            try
            {
                if (_hMedia is not null) _wiredTo.MediaPropertiesChanged -= _hMedia;
                if (_hPlayback is not null) _wiredTo.PlaybackInfoChanged -= _hPlayback;
                if (_hTimeline is not null) _wiredTo.TimelinePropertiesChanged -= _hTimeline;
            }
            catch { /* the old session may already be gone; nothing to undo */ }
            _wiredTo = null;
        }

        if (session is null) return;

        _hMedia = (_, _) => SignalWake();
        _hPlayback = (_, _) => SignalWake();
        _hTimeline = (_, _) => SignalWake();
        session.MediaPropertiesChanged += _hMedia;
        session.PlaybackInfoChanged += _hPlayback;
        session.TimelinePropertiesChanged += _hTimeline;
        _wiredTo = session;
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
    /// Reconnect backoff. Starts almost immediately and grows to a ceiling,
    /// rather than the flat 3 s this used to wait.
    ///
    /// The flat delay was a measured part of the startup cost. Power the
    /// display and the helper on together and the helper's first dial lands
    /// before the display has an IP (the firmware reaches "WS server up" at
    /// 1.1 s but DHCP does not complete until ~4.0 s), so the first attempt
    /// always fails - and the old code then simply waited 3 s, most of which
    /// the display spent already listening.
    ///
    /// Fast retries cost nothing on a LAN: a refused connection to a host that
    /// is up returns in microseconds. The ceiling keeps a display that is off
    /// from being hammered.
    private static readonly TimeSpan ReconnectDelayMin = TimeSpan.FromMilliseconds(250);
    private static readonly TimeSpan ReconnectDelayMax = TimeSpan.FromSeconds(3);

    /// Last address `vinyl.local` resolved to, reused as a fast path.
    ///
    /// Cold mDNS resolution measured at **2716 ms** on this machine (warm
    /// lookups are 0 ms, so the cost is entirely the first query after the
    /// cache expires). That is pure latency on the path that decides how fast
    /// the display shows anything, and it is avoidable: the display's DHCP
    /// lease is stable across reboots in practice, so the previous address is
    /// almost always still correct. It is only ever a HINT - if connecting to
    /// it fails, the next attempt resolves the name properly.
    private static IPAddress? CachedAddress;
    private static readonly string CacheFile = Path.Combine(
        Path.GetTempPath(), "vinyl-helper-last-ip.txt");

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

        // Load the last known address so the very first dial can skip mDNS.
        try
        {
            if (File.Exists(CacheFile) &&
                IPAddress.TryParse(File.ReadAllText(CacheFile).Trim(), out var cached))
                CachedAddress = cached;
        }
        catch { /* the cache is an optimisation; never fail because of it */ }

        var backoff = ReconnectDelayMin;

        // Wake the poll loop when Windows switches which app owns playback.
        // Subscribed ONCE, here, rather than per connection attempt - see the
        // note in RunSessionAsync for the leak that caused.
        sessions.CurrentSessionChanged += (_, _) => SignalWake();

        // Outer loop: the display may reboot or drop off WiFi at any time, and
        // the helper is the side that reconnects (decision #2).
        while (!cts.IsCancellationRequested)
        {
            try
            {
                await RunSessionAsync(uri, sessions, cts.Token);
                backoff = ReconnectDelayMin;   // a good session resets the ramp
            }
            catch (OperationCanceledException) when (cts.IsCancellationRequested)
            {
                break;
            }
            catch (Exception ex)
            {
                Console.WriteLine($"  disconnected: {ex.Message}");

                // A NON-101 HANDSHAKE MEANS THE WRONG HOST, NOT A BROKEN ONE.
                //
                // ClientWebSocket reports "status code '200' when status code
                // '101' was expected" when the thing at this address answers
                // HTTP but does not speak WebSocket. The display always speaks
                // WebSocket on /ws, so this cannot be the display - it is some
                // other device that has taken the address the cache holds.
                //
                // The /id probe in IsReachableAsync should already have caught
                // that, and this is the backstop for the case it cannot: a
                // device that happens to answer /id correctly but then fails
                // the upgrade, or a cache written by an older build. Dropping
                // the hint forces the next attempt through mDNS.
                //
                // Handshake failures are the ONLY case that clears the cache.
                // A refused or timed-out connection must keep it, because the
                // overwhelmingly common cause of those is the display
                // rebooting - and its mDNS responder is down at the same time,
                // so discarding the hint leaves the helper with no way to find
                // it at all. See the note in ResolveTargetAsync.
                if (ex.Message.Contains("'101'") && CachedAddress is not null)
                {
                    Console.WriteLine(
                        $"  {CachedAddress} answered HTTP but not WebSocket - " +
                        "that is not the display. Dropping the cached address.");
                    CachedAddress = null;
                    try { File.Delete(CacheFile); } catch { /* best effort */ }
                }
            }

            if (cts.IsCancellationRequested) break;

            // Exponential backoff from 250 ms to 3 s. A display that is
            // booting is reachable within a second or two, and retrying
            // quickly is what turns "helper started first" from a 3 s penalty
            // into a near-instant connect.
            Console.WriteLine($"  retrying in {backoff.TotalMilliseconds:0} ms...");
            try { await Task.Delay(backoff, cts.Token); }
            catch (OperationCanceledException) { break; }
            backoff = TimeSpan.FromMilliseconds(
                Math.Min(backoff.TotalMilliseconds * 2, ReconnectDelayMax.TotalMilliseconds));
        }

        Console.WriteLine("Stopped.");
        return 0;
    }

    /// <summary>
    /// Turn the configured host into something dialable, as fast as safely
    /// possible.
    ///
    /// An explicit IP on the command line is used as-is. For `vinyl.local`
    /// the cached address from the previous run is TRIED FIRST, because a cold
    /// mDNS lookup measured 2716 ms on this machine against 0 ms warm, and the
    /// display's DHCP lease rarely moves between reboots.
    ///
    /// The cache is only a hint. It is probed with a short TCP connect, and if
    /// that fails the name is resolved properly - so a display that genuinely
    /// changed address costs one failed probe, not a wrong answer.
    /// </summary>
    private static async Task<Uri> ResolveTargetAsync(Uri uri, CancellationToken ct)
    {
        // A literal address needs no help.
        if (IPAddress.TryParse(uri.Host, out _)) return uri;

        if (CachedAddress is not null &&
            await IsReachableAsync(CachedAddress, uri.Port, 400, ct))
        {
            return new UriBuilder(uri) { Host = CachedAddress.ToString() }.Uri;
        }

        try
        {
            var addrs = await Dns.GetHostAddressesAsync(uri.Host, ct);
            var v4 = Array.Find(addrs, a => a.AddressFamily ==
                        System.Net.Sockets.AddressFamily.InterNetwork);
            if (v4 is not null)
            {
                CachedAddress = v4;      // refresh: the display may have moved
                return new UriBuilder(uri) { Host = v4.ToString() }.Uri;
            }
        }
        catch (Exception ex)
        {
            Console.WriteLine($"  {uri.Host} did not resolve: {ex.Message}");
        }

        // KEEP the cached address rather than discarding it.
        //
        // This is a bug that hardware testing caught. The first version set
        // CachedAddress = null as soon as one probe failed, on the reasoning
        // that a stale address should not be trusted. But the overwhelmingly
        // common reason for a failed probe is that the display is REBOOTING -
        // during which its mDNS responder is also down, so the lookup below
        // fails too ("vinyl.local did not resolve: No such host is known").
        // The helper then had neither a cached address nor a name, and simply
        // retried the failing lookup forever.
        //
        // Keeping the hint costs one 400 ms probe per attempt and recovers the
        // moment the display is back. A display that genuinely moved is picked
        // up by the refresh above as soon as mDNS answers again.
        if (CachedAddress is not null)
            return new UriBuilder(uri) { Host = CachedAddress.ToString() }.Uri;

        // Let ClientWebSocket try the name itself as a last resort.
        return uri;
    }

    /// Token the display's /id endpoint returns. Contract with the firmware:
    /// see id_handler in firmware/vinyl-display/main/Net/Vinyl_Net.c. If it
    /// changes there it must change here, or the helper decides a working
    /// display is an impostor and re-resolves on every single attempt.
    private const string DeviceIdToken = "vinyl-display";

    /// One HttpClient for the whole process. HttpClient is meant to be shared;
    /// one per probe leaks sockets in TIME_WAIT. The per-probe deadline comes
    /// from the CancellationToken, so the client itself has no timeout.
    private static readonly HttpClient Probe =
        new() { Timeout = Timeout.InfiniteTimeSpan };

    /// <summary>
    /// Probe used to validate the cached address.
    ///
    /// THIS ASKS "ARE YOU THE DISPLAY?", NOT "IS ANYTHING THERE?", and the
    /// difference is a whole debugging session - see handoff.md 17.3.
    ///
    /// The previous version opened a TCP connection and returned
    /// client.Connected. That succeeds against ANY device listening on the
    /// port. When the display's DHCP lease moved and another device took its
    /// old address, the probe passed, the stale cache was reused, and every
    /// attempt failed with
    ///
    ///     The server returned status code '200' when status code '101' was expected
    ///
    /// forever - because the impostor answered HTTP but did not speak
    /// WebSocket. That message names the symptom and hides the cause: it reads
    /// as a broken WebSocket server and is actually the wrong host entirely.
    ///
    /// GET /id returns a known token, so a wrong device fails the probe and the
    /// name gets re-resolved. Costs one small HTTP round trip on a LAN, against
    /// the ~2.7 s cold mDNS lookup this cache exists to avoid.
    /// </summary>
    private static async Task<bool> IsReachableAsync(
        IPAddress addr, int port, int timeoutMs, CancellationToken ct)
    {
        using var timeout = CancellationTokenSource.CreateLinkedTokenSource(ct);
        timeout.CancelAfter(timeoutMs);
        try
        {
            // Bracketed for IPv6; harmless for IPv4.
            var hostPart = addr.AddressFamily ==
                System.Net.Sockets.AddressFamily.InterNetworkV6
                    ? $"[{addr}]" : addr.ToString();
            var body = await Probe.GetStringAsync(
                $"http://{hostPart}:{port}/id", timeout.Token);
            return body.Trim() == DeviceIdToken;
        }
        catch { return false; }
    }

    private static async Task RunSessionAsync(
        Uri uri,
        GlobalSystemMediaTransportControlsSessionManager sessions,
        CancellationToken ct)
    {
        using var ws = new ClientWebSocket();

        // Keep the socket warm. Without this a display that drops off WiFi is
        // only noticed when a send finally fails, which can be tens of seconds
        // - and until then the helper believes it is connected and the display
        // shows stale metadata.
        ws.Options.KeepAliveInterval = TimeSpan.FromSeconds(10);

        var swConnect = System.Diagnostics.Stopwatch.StartNew();
        var target = await ResolveTargetAsync(uri, ct);
        var resolveMs = swConnect.ElapsedMilliseconds;

        await ws.ConnectAsync(target, ct);
        swConnect.Stop();

        // Remember what worked, so the next start skips the mDNS query.
        if (IPAddress.TryParse(target.Host, out var good))
        {
            CachedAddress = good;
            try { await File.WriteAllTextAsync(CacheFile, good.ToString(), ct); }
            catch { /* best effort */ }
        }

        Console.WriteLine($"connected to {target.Host}"
                          + $" (resolve {resolveMs} ms, connect {swConnect.ElapsedMilliseconds - resolveMs} ms)");

        // The cover upgrade runs on a background task; this session must not
        // dispose the socket out from under it. Tracked so the `finally` below
        // can wait for it to settle.
        Task coverTask = Task.CompletedTask;

        // Cancels art still being fetched/sent for a track that has been skipped
        // past. Recreated per track change; see the call site.
        CancellationTokenSource? artCts = null;

        // Subscribe to SMTC so a track change or a play/pause wakes the loop
        // immediately instead of waiting out the poll. Re-wired whenever the
        // current session changes (a different app takes over playback).
        GlobalSystemMediaTransportControlsSession? wiredSession = null;
        string? wiredSessionId = null;

        // When the current session first went missing. MinValue = present.
        // Used to distinguish a momentary SMTC blip during a track change from a
        // player that has genuinely stopped; see the `session is null` branch.
        var sessionGoneAt = DateTime.MinValue;
        // NOT subscribed here - see Main, where this is wired exactly once.
        //
        // This line used to live in RunSessionAsync, which runs once per
        // CONNECTION ATTEMPT, while `sessions` is created once in Main and
        // lives for the whole process. Nothing ever unsubscribed, so every
        // reconnect - every display reboot, every WiFi blip - added another
        // handler to the same long-lived object, forever.
        //
        // It is the same class of bug the per-session handlers already guard
        // against (see WireSessionEvents, which holds them in fields precisely
        // so they can be detached); the manager-level one was simply missed.
        // Subscribing once in Main is the smallest correct fix, because the
        // manager outlives every session anyway.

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
            //
            // Compared by SOURCE APP ID, not by reference. WinRT frequently
            // returns a new wrapper object for the same underlying session, so
            // ReferenceEquals reported a change on many iterations and re-wired
            // the events every time. WireSessionEvents now unsubscribes first,
            // so that would no longer leak, but re-wiring dozens of times a
            // second is still pointless work.
            var sessionId = session?.SourceAppUserModelId;
            if (sessionId != wiredSessionId || wiredSession is null)
            {
                WireSessionEvents(session);
                wiredSession = session;
                wiredSessionId = sessionId;
            }

            if (session is null)
            {
                // A MOMENTARY null session is not "nothing playing".
                //
                // This is the duplicate-art bug. SMTC drops the current session
                // for a few polls during an ordinary track change, and this
                // branch used to announce "Nothing playing" and clear
                // lastTrackKey immediately. The next poll then saw the same track
                // as brand new, so the whole art pipeline ran again - and again,
                // for each null blip. Measured on hardware: the SAME thumbnail
                // sent four times, 27-33 s each, all queued on SendLock. That
                // queue was the 46 second gap in position updates, and it is the
                // real reason album art "takes a long time".
                //
                // Requiring the gap to persist means a track change rides through
                // it on the previous key, and only a genuinely stopped player -
                // app closed, playback ended - clears the display.
                if (lastTrackKey != null)
                {
                    if (sessionGoneAt == DateTime.MinValue)
                        sessionGoneAt = DateTime.UtcNow;

                    if (DateTime.UtcNow - sessionGoneAt > TimeSpan.FromSeconds(3))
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
                        sessionGoneAt = DateTime.MinValue;
                    }
                }
                await WaitForChangeAsync(ct);
                continue;
            }

            // The session is back (or never left): cancel any pending timeout.
            sessionGoneAt = DateTime.MinValue;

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


            // Keyed on title+artist only, NOT on duration.
            //
            // Including duration.Ticks made every track change fire two or
            // three times. SMTC does not update its timeline atomically: for
            // the first few polls after a skip it reports the NEW title with
            // the OLD duration, then corrects. Each combination is a different
            // key, so the helper announced a track change per variation and the
            // firmware ran Vinyl_Record_ResetPosition on each one - slamming the
            // ring to a position measured against a duration that did not
            // belong to it. That is the ring misbehaving on song changes.
            //
            // Title+artist is the identity of a track as far as this display is
            // concerned. Two different songs with the same name by the same
            // artist would be missed, which is far less bad than resetting the
            // ring three times on every skip.
            var trackKey = title + "\u0001" + artist;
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
            else if (!playing)
            {
                // PAUSED: keep the anchor pinned to now, and never let the
                // freeze detector arm.
                //
                // This is the "jumpy on resume" bug. A paused session reports
                // the same Position forever, which looks exactly like the
                // frozen-browser case the extrapolation exists for. The
                // `playing` guard below stopped it from EXTRAPOLATING while
                // paused, but nothing stopped lastRawAt from ageing - so a
                // 30 second pause left (now - lastRawAt) at 30 seconds, and the
                // moment playback resumed the extrapolation added the entire
                // pause to the position.
                //
                // Caught on hardware: resume produced three snaps in four
                // seconds, 50.2 -> 55.5 -> back to 48.7, which is exactly the
                // paused duration being added and then corrected away by the
                // next real SMTC update.
                //
                // Re-anchoring every tick while paused means the freeze timer
                // starts from zero at the instant of resume, which is what it
                // should have been measuring all along.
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
                        PrefetchedOrder.Enqueue(albumKey);
                        /* Evict the OLDEST, do not wipe the set.
                         *
                         * Clear() meant album 33 re-triggered a prefetch for
                         * every album seen before it, which is the opposite of
                         * what a "have we already done this one" set is for. */
                        while (Prefetched.Count > 32)
                        {
                            var oldest = PrefetchedOrder.Dequeue();
                            Prefetched.Remove(oldest);
                        }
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

                // EVERYTHING art-related below runs on a background task.
                //
                // This is the "ring sync takes a long time" fix. All of it used
                // to be awaited inline, which blocks the poll loop - and the poll
                // loop is the only thing that sends position updates. Measured on
                // hardware: a track change was followed by THIRTY-THREE SECONDS
                // with no position frame at all, during which the ring sat frozen
                // at 0:00 and then snapped 3 s forward when the loop finally
                // resumed:
                //
                //     118271  RESET to 126 / 317000     <- track change
                //     151298  DUR 317000->317293        <- 33 s later
                //     151352  in=3178 proj=114 SNAP
                //
                // The blocking calls are TryGetArtAsync (reads the SMTC thumbnail
                // stream and resamples it to the source size) and, when the cover
                // is not cached, the iTunes search plus a 1200x1200 download.
                // Neither has any business holding up a 500 ms heartbeat.
                //
                // Moving the whole block off the loop means position keeps
                // flowing while art is fetched, so the ring tracks the new track
                // from the first frame instead of waiting for the artwork.
                var keyForArt = trackKey;
                var propsForArt = props;
                var titleForArt = title;
                var artistForArt = artist;

                /* Cancel any art still in flight for a PREVIOUS track.
                 *
                 * Without this, a rapid skip leaves the old track's 200 KB
                 * transfer holding SendLock while the new one queues behind it,
                 * so the display waits out artwork it is never going to show.
                 * The token is checked between fragments, so an abandoned send
                 * stops within one 16 KB chunk. */
                artCts?.Cancel();
                artCts?.Dispose();
                artCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
                var artToken = artCts.Token;

                coverTask = Task.Run(async () =>
                {
                    try
                    {
                        await SendArtForTrackAsync(ws, propsForArt, titleForArt,
                                                   artistForArt, keyForArt,
                                                   () => lastTrackKey, artToken);
                    }
                    catch (OperationCanceledException) { }
                    catch (WebSocketException) { /* socket closed mid-transfer */ }
                    catch (ObjectDisposedException) { /* socket already gone */ }
                    catch (InvalidOperationException) { /* aborted mid-send */ }
                    catch (Exception ex)
                    {
                        Console.WriteLine($"    art failed: {ex.Message}");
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
            artCts?.Dispose();
        }

        try { await readerTask.WaitAsync(TimeSpan.FromSeconds(1), CancellationToken.None); }
        catch { /* reader is best-effort on shutdown */ }
    }

    /// <summary>
    /// Fetch and send the artwork for one track. Runs on a background task so it
    /// never blocks the poll loop that carries position updates -- see the call
    /// site for what happened when it did.
    ///
    /// `currentKey` is read fresh at each step rather than captured, so a fast
    /// skip abandons work for a track that is no longer playing instead of
    /// painting the wrong album.
    /// </summary>
    private static async Task SendArtForTrackAsync(
        ClientWebSocket ws,
        Windows.Media.Control.GlobalSystemMediaTransportControlsSessionMediaProperties props,
        string title,
        string artist,
        string trackKey,
        Func<string?> currentKey,
        CancellationToken ct)
    {
        // Stage 1: the SMTC thumbnail. Windows already has it in memory, so it
        // is the fastest thing that is definitely the RIGHT album - it exists to
        // stop a track change showing the previous cover during a slow lookup.
        var thumb = await TryGetArtAsync(ct, props);
        if (trackKey != currentKey()) return;   // skipped while we worked

        // Is a sharper cover already in hand, with no network needed?
        //
        // When it is, the thumbnail is pure waste: a 120x120 image upscaled to
        // fill the disc, about to be replaced within the second, costing a full
        // ~200 KB transfer AND its own 420 ms crossfade on the device. Albums
        // are prefetched on their first track, so after the first song of an
        // album this is the common case.
        var cachedCover = PeekCoverCache($"{artist}\n{title}");

        if (thumb is not null && cachedCover is null)
        {
            var swThumb = System.Diagnostics.Stopwatch.StartNew();
            await SendBinaryChunkedAsync(ws, thumb, ct);
            swThumb.Stop();
            Console.WriteLine($"    thumbnail sent ({thumb.Length / 1024} KB"
                              + $" in {swThumb.ElapsedMilliseconds} ms)");
        }
        else if (cachedCover is not null)
        {
            Console.WriteLine("    cover already cached - skipping thumbnail");
        }

        // Stage 2: the full-resolution cover, unless the thumbnail was already
        // big enough to carry the disc on its own (YouTube Music hands SMTC a
        // 544x544 image, which needs no network at all).
        if (thumb is not null && LastThumbSide >= GoodThumbSide)
        {
            Console.WriteLine(
                $"    thumbnail is {LastThumbSide}px - good enough, skipping online lookup");
            return;
        }

        var swFetch = System.Diagnostics.Stopwatch.StartNew();
        var full = await TryFetchCoverAsync(title, artist, ct);
        swFetch.Stop();
        if (full is null) return;

        // Drop it if the track moved on while we were fetching - otherwise a
        // fast skip paints the wrong album.
        if (trackKey != currentKey()) return;

        // Chunked, so the position heartbeat can slip between fragments instead
        // of waiting out the whole transfer. A socket that died while we were
        // downloading is a normal outcome, not an error: the main loop is already
        // reconnecting and will resend everything.
        var swSend = System.Diagnostics.Stopwatch.StartNew();
        await SendBinaryChunkedAsync(ws, full, ct);
        swSend.Stop();

        // Split so the two costs can be told apart: a slow "cover appears" is
        // either the iTunes fetch+resample or the WiFi transfer, and those need
        // different fixes.
        Console.WriteLine($"    cover sent ({full.Length / 1024} KB)"
            + $" fetch+resize {swFetch.ElapsedMilliseconds} ms,"
            + $" wire {swSend.ElapsedMilliseconds} ms"
            + $" ({full.Length / 1024.0 / Math.Max(1, swSend.ElapsedMilliseconds) * 1000.0:F0} KB/s)");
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

    /// <summary>
    /// Send a large binary payload as a sequence of WebSocket CONTINUATION
    /// fragments, releasing the send lock between each one.
    ///
    /// THIS IS THE RING-FREEZE FIX. A cover is ~200 KB and can take many seconds
    /// to clock out over WiFi. ClientWebSocket allows only one send in flight, so
    /// SendLock has to serialise it against the position heartbeats - and a
    /// single monolithic SendAsync held that lock for the entire transfer. Every
    /// heartbeat queued behind it, so the display got NO position update for the
    /// duration. Measured on hardware: a 19.3 s cover send produced a 27 second
    /// gap, during which the ring sat frozen and then snapped 60 s forward.
    ///
    /// Fragmenting the message keeps it a single logical frame on the wire (the
    /// firmware still receives one binary frame of exactly the expected length,
    /// so nothing changes on that side) while giving the heartbeat a chance to
    /// take the lock between fragments. The ring keeps sweeping while art loads.
    ///
    /// 16 KB fragments: small enough that a heartbeat waits only about one
    /// fragment's worth of time, large enough that per-fragment overhead is
    /// negligible.
    ///
    /// REQUIRES matching firmware. esp_http_server does not reassemble
    /// fragmented messages on its own - it hands each fragment up separately -
    /// so Vinyl_Net's ws_handler accumulates them at a running offset until
    /// VINYL_ART_BYTES have arrived. A first attempt at this without that
    /// firmware side failed loudly and usefully:
    ///
    ///     binary frame 16384 B, expected 204800 - dropped
    ///
    /// If art ever stops arriving after a helper upgrade, check that the
    /// firmware has the HTTPD_WS_TYPE_CONTINUE branch.
    /// </summary>
    private static async Task SendBinaryChunkedAsync(
        ClientWebSocket ws, byte[] payload, CancellationToken ct)
    {
        const int ChunkSize = 16 * 1024;

        // Small payloads go as one frame.
        //
        // Fragmenting exists to stop a long transfer monopolising SendLock and
        // starving the position heartbeat. A JPEG cover is 10-30 KB and clears
        // the link in single-digit milliseconds, so there is nothing to yield
        // for - and one frame cannot be truncated by a mid-transfer cancel, which
        // is what produced "jpeg decode failed (10047 B)" on the device.
        if (payload.Length <= ChunkSize * 2)
        {
            await SendLock.WaitAsync(ct);
            try
            {
                if (ws.State != WebSocketState.Open) return;
                await ws.SendAsync(payload, WebSocketMessageType.Binary, true, ct);
            }
            finally { SendLock.Release(); }
            return;
        }

        for (var offset = 0; offset < payload.Length; offset += ChunkSize)
        {
            var len = Math.Min(ChunkSize, payload.Length - offset);
            var isLast = offset + len >= payload.Length;
            var seg = new ArraySegment<byte>(payload, offset, len);

            await SendLock.WaitAsync(ct);
            try
            {
                if (ws.State != WebSocketState.Open) return;
                // endOfMessage only on the final fragment; the rest are
                // continuations of the same binary message.
                await ws.SendAsync(seg, WebSocketMessageType.Binary, isLast, ct);
            }
            finally { SendLock.Release(); }

            // Yield so a heartbeat waiting on the lock actually gets it rather
            // than losing the race to this loop's next iteration.
            if (!isLast) await Task.Yield();
        }
    }

    private static readonly HttpClient Http = new()
    {
        Timeout = TimeSpan.FromSeconds(6),
    };

    // Recently fetched covers, keyed by "artist\ntitle", already packed to
    // RGB565. Skipping back a track, replaying, or a playlist looping should
    // not repeat a multi-second download for art we just had. Each entry is
    // 450 KB, so the cap is deliberately small.
    /* 64, raised from 8.
     *
     * The prefetch (PrefetchAlbumAsync) inserts up to 60 entries from one
     * album in a single pass, so at a cap of 8 it evicted 52 of its own
     * entries plus every thumbnail and YouTube entry sharing this dictionary -
     * the feature reliably destroyed the cache it exists to fill.
     *
     * The old cap's justification ("each entry is 450 KB") predates the JPEG
     * switch. Entries are now 20-40 KB, so 64 of them is a few megabytes of PC
     * RAM, which is nothing on the machine running this. */
    private const int CoverCacheMax = 64;
    private static readonly Dictionary<string, byte[]> CoverCache = new();
    private static readonly List<string> CoverCacheOrder = new();

    // True short side of each cached SMTC thumbnail, by content hash. Needed
    // because a cache hit skips the decode that would otherwise measure it, and
    // the size decides whether the online lookup runs.
    private static readonly Dictionary<string, int> ThumbSides = new();

    // Track keys whose cover has already been prefetched, so a prefetch is
    // attempted once rather than on every poll while the track plays.
    private static readonly HashSet<string> Prefetched = new();

    /// Insertion order for Prefetched, so the 32-entry cap can evict the
    /// OLDEST album instead of clearing the whole set - clearing meant album
    /// 33 re-triggered a prefetch for every album seen before it. Only ever
    /// touched under `lock (Prefetched)`, like the set itself.
    private static readonly Queue<string> PrefetchedOrder = new();

    /// <summary>
    /// Is this cover already cached? Deliberately does NOT promote the entry:
    /// this is a "would the real fetch be instant" test used to decide whether
    /// the SMTC thumbnail is worth sending at all, not a use of the artwork.
    /// Promoting here would distort the LRU order with lookups that never
    /// actually consumed anything.
    /// </summary>
    private static byte[]? PeekCoverCache(string key)
    {
        lock (CoverCache)
        {
            return CoverCache.TryGetValue(key, out var v) ? v : null;
        }
    }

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
                // Same target as the iTunes path. These rarely exceed it
                // (maxresdefault is 1280x720, so the short side is 720) and
                // DecodeAtSize only scales when the source is larger, but the
                // constant keeps every art path on one resampling chain.
                using var bmp = DecodeAtSize(ms, DecodeTarget);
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

    // ── Matching an iTunes result to what is actually playing ───────────────
    //
    // This exists because the display sometimes showed artwork for a
    // completely different record. The cause was that both lookups asked for
    // `limit=1` and then used results[0] with NO CHECK that it was the right
    // song. iTunes always answers with its best guess, so a search that finds
    // nothing good still returns something - a karaoke version, a tribute
    // band, a compilation by another artist, or an unrelated track that
    // happens to share a title. "Best guess" is not "match", and the helper
    // was treating them as the same thing.
    //
    // The fix is to ask for several candidates and verify them, rather than to
    // trust the ranking. Verification is deliberately lenient about FORM and
    // strict about IDENTITY: metadata differs harmlessly in punctuation,
    // case, bracketed suffixes and featured-artist credits, but an artist who
    // is simply a different person is never acceptable.

    /// <summary>
    /// Reduce a title or artist to something comparable across sources.
    ///
    /// Strips bracketed suffixes ("(Remastered 2011)", "[Explicit]"), featured
    /// credits, punctuation and case, then collapses whitespace. SMTC and
    /// iTunes disagree on all of these constantly for the same recording, so
    /// comparing raw strings would reject correct matches far more often than
    /// it rejects wrong ones.
    /// </summary>
    private static string NormaliseForMatch(string? s)
    {
        if (string.IsNullOrWhiteSpace(s)) return string.Empty;

        var t = s.ToLowerInvariant();

        // Bracketed material is almost always an edition or version note, and
        // the two sources rarely agree on it.
        t = System.Text.RegularExpressions.Regex.Replace(t, @"\([^)]*\)", " ");
        t = System.Text.RegularExpressions.Regex.Replace(t, @"\[[^\]]*\]", " ");

        // Featured credits: SMTC often folds them into the artist field while
        // iTunes keeps them in the track name, or the reverse.
        t = System.Text.RegularExpressions.Regex.Replace(
            t, @"(feat|ft|featuring|with).*$", " ");

        // "&" vs "and" is a pure formatting difference between the two.
        t = t.Replace("&", " and ");

        // Anything that is not a letter or digit is noise for this purpose.
        t = System.Text.RegularExpressions.Regex.Replace(t, @"[^a-z0-9]+", " ");
        return t.Trim();
    }

    /// <summary>
    /// True when two names refer to the same thing, allowing for one being a
    /// fuller form of the other.
    ///
    /// Containment rather than equality: iTunes returns "Radiohead" where SMTC
    /// says "Radiohead, Thom Yorke", and a remaster suffix survives
    /// normalisation often enough to matter. A minimum length stops a short
    /// fragment from matching everything - without it "a" would be contained
    /// in every artist on record.
    /// </summary>
    private static bool NamesAgree(string a, string b)
    {
        if (a.Length == 0 || b.Length == 0) return false;
        if (a == b) return true;
        if (a.Length >= 4 && b.Contains(a)) return true;
        if (b.Length >= 4 && a.Contains(b)) return true;
        return false;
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
        // limit=10 and verified, for the same reason as the track lookup - but
        // it matters MORE here. This path writes one artwork under up to 60
        // cache keys, so a single wrong match poisons a whole album's worth of
        // future lookups and the display then shows that wrong cover without
        // touching the network again. An unverified results[0] was the worst
        // place in the helper to be guessing.
        var url = $"https://itunes.apple.com/search?term={term}" +
                  "&entity=album&limit=10";

        using var resp = await Http.GetAsync(url, ct);
        if (!resp.IsSuccessStatusCode) return;

        using var doc = JsonDocument.Parse(await resp.Content.ReadAsByteArrayAsync(ct));
        var results = doc.RootElement.GetProperty("results");
        if (results.GetArrayLength() == 0) return;

        var wantArtist = NormaliseForMatch(artist);
        var wantAlbum = NormaliseForMatch(album);

        JsonElement? pick = null;
        foreach (var cand in results.EnumerateArray())
        {
            if (!cand.TryGetProperty("collectionId", out _)) continue;
            var candArtist = NormaliseForMatch(
                cand.TryGetProperty("artistName", out var an) ? an.GetString() : null);
            if (!NamesAgree(wantArtist, candArtist)) continue;

            var candAlbum = NormaliseForMatch(
                cand.TryGetProperty("collectionName", out var cn) ? cn.GetString() : null);
            // BOTH must agree here, unlike the track path. A prefetch is
            // speculative - nothing is waiting on it - so there is no cost to
            // declining a doubtful match, and every reason to, given how many
            // entries it writes.
            if (NamesAgree(wantAlbum, candAlbum)) { pick = cand; break; }
        }

        if (pick is null) return;

        if (!pick.Value.TryGetProperty("collectionId", out var idEl)) return;
        var artUrl = pick.Value.GetProperty("artworkUrl100").GetString();
        if (artUrl is null) return;
        artUrl = artUrl.Replace("100x100bb", "1200x1200bb");

        var bytes = await Http.GetByteArrayAsync(artUrl, ct);
        using var ms = new MemoryStream(bytes);
        using var bmp = DecodeAtSize(ms, DecodeTarget);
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
            // limit=10, not 1. See NormaliseForMatch: the top hit is iTunes'
            // best GUESS, and taking it unverified is what put another band's
            // record on the display. Asking for a handful and choosing the
            // first that actually matches costs nothing extra on the wire -
            // the response is small JSON and only one artwork is downloaded.
            var url = $"https://itunes.apple.com/search?term={term}" +
                      "&entity=song&limit=10";

            using var resp = await Http.GetAsync(url, ct);
            if (!resp.IsSuccessStatusCode) return null;

            using var doc = JsonDocument.Parse(
                await resp.Content.ReadAsByteArrayAsync(ct));
            var results = doc.RootElement.GetProperty("results");
            if (results.GetArrayLength() == 0) return null;

            // Pick the first candidate whose ARTIST agrees, preferring one
            // whose title agrees too.
            //
            // The artist is the load-bearing test. A wrong artist is always
            // wrong artwork, and it is the case that actually happened - a
            // cover version or tribute record answering a search for the
            // original. Titles are much noisier between sources (live, remix,
            // remaster, radio edit), so a title mismatch alone is not enough
            // to reject a result from the right artist.
            var wantArtist = NormaliseForMatch(artist);
            var wantTitle = NormaliseForMatch(title);

            JsonElement? best = null;
            foreach (var cand in results.EnumerateArray())
            {
                var candArtist = NormaliseForMatch(
                    cand.TryGetProperty("artistName", out var an) ? an.GetString() : null);
                if (!NamesAgree(wantArtist, candArtist)) continue;

                var candTitle = NormaliseForMatch(
                    cand.TryGetProperty("trackName", out var tn) ? tn.GetString() : null);
                if (NamesAgree(wantTitle, candTitle)) { best = cand; break; }
            }

            // NO "right artist, any track" FALLBACK.
            //
            // It was tempting - artwork from the correct artist feels close
            // enough - but it is wrong often enough to be worse than nothing.
            // Measured against the live API: searching "The Weeknd Blinding
            // Lights (Remastered)" returns ten tracks by The Weeknd and none
            // of them is Blinding Lights, so a fallback would confidently show
            // the cover of "Secrets" instead. Different album, different
            // colours, no relation to what is playing.
            //
            // Requiring the TITLE to agree as well means a doubtful lookup
            // declines, and declining leaves the SMTC thumbnail on screen -
            // lower resolution, but always the right record.

            if (best is null)
            {
                // Nothing from the right artist. Returning null keeps whatever
                // is already on screen - normally the SMTC thumbnail, which is
                // low resolution but is guaranteed to be the correct track.
                // That is strictly better than a sharp picture of the wrong
                // record, which is the trade this whole block exists to make.
                Console.WriteLine($"    no iTunes match for '{artist} - {title}'"
                                  + " - keeping the thumbnail");
                return null;
            }

            var artUrl = best.Value.GetProperty("artworkUrl100").GetString();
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
            using var bmp = DecodeAtSize(ms, DecodeTarget);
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

    // ── Vignette geometry, opened up ────────────────────────────────────────
    //
    // These were VigFlatR=132 / VigRampLen=108 / VigVCentre=46, and together
    // they were the reason the art looked DULL. Two separate problems:
    //
    //   1. VigVCentre=46 meant the flat middle of the disc kept only 82%
    //      brightness. Nothing on the disc was ever shown at full intensity -
    //      every cover was pre-dimmed by 18% before it reached the panel, which
    //      is exactly the "dull, not HDR" look. The centre is now UNTOUCHED.
    //
    //   2. The ramp started at r=132 of 240, so the falloff covered the outer
    //      45% of the radius - more than half the disc's AREA was actively being
    //      darkened. Pushed out to 186, so the art is full strength across the
    //      middle and the vignette is a rim treatment rather than a wash over
    //      everything.
    //
    // The rim still reaches true black (VigVRim=255) so the disc fades into the
    // bezel and the white progress ring keeps a dark ground, but it now does that
    // over the last ~22% of the radius instead of the last 45%.
    private const double VigFlatR = 186.0;
    private const double VigRampLen = 54.0;
    private const double VigVCentre = 0.0;

    // 255 = the rim goes to TRUE BLACK, not the mockup's 235.
    //
    // At 235 the outermost ring of the disc keeps 8% brightness, which on the
    // panel reads as a grey halo around the artwork rather than the record
    // fading into the bezel - the disc looked like it had a lighter outline. It
    // also fought the progress ring, which is drawn white over those same
    // pixels and needs a dark ground to stay legible.
    //
    // Taking it to 255 means keep = 0 exactly at the rim, so the edge pixels
    // are genuinely black and the disc reads as unlit at its circumference.
    //
    // The ramp starts earlier and runs longer to match (132 rather than 150,
    // over 108 px rather than 90): reaching full black in the original 90 px
    // would have made the falloff steeper and put a hard dark band at the edge.
    // Starting sooner and travelling further keeps the gradient gentle while
    // ending darker - a deeper vignette, not a harsher one.
    private const double VigVRim = 255.0;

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

    // ── Unsharp mask, applied on the PC before the vignette and the dither ──
    //
    // WHY THIS EXISTS. The firmware upscales this source 2.14x to fill the
    // 480 px disc (224 -> 480), and no sampler can invent the detail that
    // magnification spreads out. Measured offline against the original cover at
    // the firmware's exact fixed-point geometry, with detail as mean gradient
    // energy inside the disc and the original resampled straight to 480 as the
    // reference (81.8):
    //
    //     224 nearest              detail 45.3   crawl 35.1
    //     224 bilinear             detail 25.7   crawl 21.0
    //     224 bilinear + this      detail 41.0   crawl 32.7
    //
    // "crawl" is the mean frame-to-frame pixel delta at 1 degree steps - the
    // "edges shimmer as the disc turns" artefact. Bilinear cuts it by ~40% but
    // pays for it in sharpness; pre-sharpening here buys most of that sharpness
    // back, so the two together are close to nearest's detail with much of
    // bilinear's calm. It also helps the nearest path on its own.
    //
    // It is FREE on the device: this method already resamples once per track
    // change, and the ESP32 is the bottleneck, not this PC.
    //
    // WHERE IT SITS IN THE CHAIN, which is load-bearing:
    //   - AFTER the resize, because sharpening is meant to counteract the
    //     softness the downscale introduces.
    //   - BEFORE the vignette, or the multiply would scale the halo along with
    //     the image and the correction would vary by radius.
    //   - BEFORE the single dither, or it would amplify the dither noise into
    //     visible speckle rather than sharpening real edges.
    //
    // Parameters: radius 1 (a 3x3 Gaussian - at this resolution a wider kernel
    // haloes rather than sharpens), amount 0.8, threshold 2/255. The threshold
    // is what keeps flat regions - skies, plain backgrounds, the many covers
    // that are mostly flat colour - from gaining texture that is not in the
    // original. Measured across three covers the effect is strongly
    // content-dependent: a detailed photographic cover gains a lot, a flat
    // graphic cover barely changes, which is the correct behaviour.
    // 0.0 = OFF, and it is off deliberately. See the measurements below.
    //
    // Sharpening was added here to counteract the softness of the upscale, and
    // on a STILL disc it does that. But the disc is not still, and unsharp adds
    // precisely the high-frequency content that temporal aliasing feeds on: on
    // the Currents cover, at a 320px source, it took the frame-to-frame delta
    // from 33.6 to 50.7, a 51% increase in shimmer, for detail that the eye
    // cannot resolve on a spinning record anyway.
    //
    // Measured, rendered disc, mean frame-to-frame delta at the real spin rate:
    //
    //     source  treatment    detail   crawl
    //       320   sharpened     84.9    50.7
    //       320   plain         56.6    33.6
    //       240   plain         36.0    22.1
    //       240   soft r=0.5    20.5    12.8
    //
    // The whole point of raising the source resolution was clarity; spending
    // that clarity on a filter that makes the motion worse is backwards. If a
    // still-image sharpness boost is ever wanted again, do it at a much lower
    // amount and re-measure crawl, not just detail.
    /* static readonly, NOT const.
     *
     * As consts the compiler proved `if (SharpenAmount > 0.0)` dead and
     * emitted CS0162 for it and for the Prefilter call, and UnsharpMask /
     * Prefilter became uncompiled dead code with them. These are measured
     * tuning knobs (see the comments below for what the measurements were), so
     * the right outcome is that they stay live and settable, not that the
     * warning is suppressed or the code deleted. A static field read once per
     * track change costs nothing. */
    private static readonly double SharpenAmount = 0.0;
    private static readonly double SharpenThreshold = 2.0;

    // ── Anti-alias prefilter ────────────────────────────────────────────────
    //
    // THE fix for rotation shimmer, and the only change measured to improve
    // both sharpness and stability at once. Everything else tried here traded
    // one for the other.
    //
    // The principle is mipmapping's, and it is standard graphics practice:
    // shimmer comes from sampling a texture that carries detail finer than the
    // output grid can represent stably. Rotating such a texture makes each
    // output pixel land on a different texel every frame, so fine detail pops.
    // The cure is to low-pass the source to the sampling rate BEFORE it is
    // sampled - not to interpolate harder at sample time.
    //
    // What makes it work here is pairing it with a 1:1 source. Previously the
    // source was smaller than the disc (224/320 vs 480) and nearest-neighbour
    // MAGNIFIED it, which reintroduces hard texel edges at 1.5-2.1x size, and
    // those edges are what crawl. At ArtSize == 480 there is no magnification:
    // one source pixel is one disc pixel, so rotation is a near-rigid
    // re-indexing. The prefilter then removes what still aliases.
    //
    // Measured on the rendered, rotating disc - fidelity is PSNR against an
    // ideally-resampled reference (gradient energy is not used: it rewards the
    // hard fake edges that ARE the artefact), crawl is mean frame-to-frame
    // delta:
    //
    //                                  fidelity   crawl
    //     320px nearest (previous)       19.56    22.40
    //     480px 1:1, sigma=0.7           21.25    20.02
    //     480px 1:1, sigma=0.9           20.09    14.40   <- chosen
    //     480px 1:1, sigma=1.1           18.92    10.22
    //
    // 0.9 sits at the knee: crawl is cut ~36% against the old configuration
    // while fidelity still improves. Raising it further keeps buying calm but
    // starts visibly softening the art. Verified on three covers, detailed and
    // flat; the flat ones barely move either way, as expected.
    //
    // Free on the ESP32 - this runs on the PC, once per track change.
    //
    // 0.0 = OFF, because the 480px 1:1 source it was designed for was reverted
    // (21.5 FPS against ~30; see VINYL_RECORD_SRC_D). The two go together and
    // must be re-enabled together: at the current 320px the source is MAGNIFIED
    // 1.5x after this filter runs, so blurring here would soften the artwork
    // without removing the aliasing, which is caused by the magnification
    // itself rather than by the source's own frequency content.
    //
    // Set back to 0.9 if and only if ArtSize goes to 480.
    private static readonly double PrefilterSigma = 0.0;

    private static void Prefilter(double[] r, double[] g, double[] b)
    {
        // Separable Gaussian. Radius 3*sigma covers the kernel to <1/1000.
        var sigma = PrefilterSigma;
        var rad = Math.Max(1, (int)Math.Ceiling(3.0 * sigma));
        var k = new double[2 * rad + 1];
        var sum = 0.0;
        for (var i = -rad; i <= rad; i++)
        {
            var v = Math.Exp(-0.5 * (i * i) / (sigma * sigma));
            k[i + rad] = v;
            sum += v;
        }
        for (var i = 0; i < k.Length; i++) k[i] /= sum;

        foreach (var plane in new[] { r, g, b })
        {
            var tmp = new double[plane.Length];

            // Horizontal, clamping at the edges. Clamp rather than wrap: the
            // rim is vignetted to black anyway, but wrapping would fold the
            // opposite side of the cover into the average.
            for (var y = 0; y < ArtSize; y++)
            {
                var row = y * ArtSize;
                for (var x = 0; x < ArtSize; x++)
                {
                    var acc = 0.0;
                    for (var i = -rad; i <= rad; i++)
                    {
                        var sx = x + i;
                        if (sx < 0) sx = 0; else if (sx >= ArtSize) sx = ArtSize - 1;
                        acc += plane[row + sx] * k[i + rad];
                    }
                    tmp[row + x] = acc;
                }
            }

            // Vertical.
            for (var x = 0; x < ArtSize; x++)
            {
                for (var y = 0; y < ArtSize; y++)
                {
                    var acc = 0.0;
                    for (var i = -rad; i <= rad; i++)
                    {
                        var sy = y + i;
                        if (sy < 0) sy = 0; else if (sy >= ArtSize) sy = ArtSize - 1;
                        acc += tmp[sy * ArtSize + x] * k[i + rad];
                    }
                    plane[y * ArtSize + x] = acc;
                }
            }
        }
    }

    private static void UnsharpMask(double[] r, double[] g, double[] b)
    {
        // Separable 3x3 Gaussian (1 2 1)/4 in each axis.
        static double[] Blur(double[] src)
        {
            var tmp = new double[src.Length];
            var dst = new double[src.Length];

            for (var y = 0; y < ArtSize; y++)
            {
                var row = y * ArtSize;
                for (var x = 0; x < ArtSize; x++)
                {
                    // Clamp at the edges rather than wrapping: the disc's rim is
                    // already darkened to near-black by the vignette, so edge
                    // behaviour here is invisible, but wrapping would pull the
                    // opposite side of the cover into the sample.
                    var xm = x > 0 ? x - 1 : 0;
                    var xp = x < ArtSize - 1 ? x + 1 : ArtSize - 1;
                    tmp[row + x] = (src[row + xm] + 2.0 * src[row + x] + src[row + xp]) * 0.25;
                }
            }

            for (var x = 0; x < ArtSize; x++)
            {
                for (var y = 0; y < ArtSize; y++)
                {
                    var ym = y > 0 ? y - 1 : 0;
                    var yp = y < ArtSize - 1 ? y + 1 : ArtSize - 1;
                    dst[y * ArtSize + x] =
                        (tmp[ym * ArtSize + x] + 2.0 * tmp[y * ArtSize + x] + tmp[yp * ArtSize + x]) * 0.25;
                }
            }
            return dst;
        }

        static void Apply(double[] plane, double[] blurred)
        {
            for (var i = 0; i < plane.Length; i++)
            {
                var diff = plane[i] - blurred[i];
                // Below the threshold the difference is noise or flat colour,
                // not an edge, and amplifying it just adds grain.
                if (diff > -SharpenThreshold && diff < SharpenThreshold) continue;

                var v = plane[i] + SharpenAmount * diff;
                // Clamp in full precision. Letting this overflow and wrap would
                // put bright speckle on exactly the high-contrast edges the
                // sharpening is here to improve.
                plane[i] = v < 0.0 ? 0.0 : (v > 255.0 ? 255.0 : v);
            }
        }

        Apply(r, Blur(r));
        Apply(g, Blur(g));
        Apply(b, Blur(b));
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

        // Read the whole square into a float plane before any per-pixel work.
        //
        // The unsharp pass below needs neighbouring pixels, so it cannot run in
        // the streaming row loop the vignette and dither use.
        var planeR = new double[ArtSize * ArtSize];
        var planeG = new double[ArtSize * ArtSize];
        var planeB = new double[ArtSize * ArtSize];
        {
            var d0 = square.LockBits(
                new Rectangle(0, 0, ArtSize, ArtSize),
                ImageLockMode.ReadOnly, PixelFormat.Format24bppRgb);
            try
            {
                var stride0 = d0.Stride;
                var rb = new byte[stride0];
                for (var y = 0; y < ArtSize; y++)
                {
                    System.Runtime.InteropServices.Marshal.Copy(
                        d0.Scan0 + y * stride0, rb, 0, stride0);
                    for (var x = 0; x < ArtSize; x++)
                    {
                        var i = y * ArtSize + x;
                        // GDI+ 24bpp is BGR in memory.
                        planeB[i] = rb[x * 3 + 0];
                        planeG[i] = rb[x * 3 + 1];
                        planeR[i] = rb[x * 3 + 2];
                    }
                }
            }
            finally { square.UnlockBits(d0); }
        }

        if (SharpenAmount > 0.0) UnsharpMask(planeR, planeG, planeB);
        if (PrefilterSigma > 0.0) Prefilter(planeR, planeG, planeB);

        // ── JPEG, not raw RGB565 ────────────────────────────────────────────
        //
        // The raw frame is ArtSize^2 * 2 = 200 KB at 320 px, and the WiFi link
        // to the board measured ~26 KB/s sustained - 7 to 19 seconds per cover.
        // That number survived a 32 KB TCP window, 30 s socket timeouts, giving
        // the network task priority over the renderer, and 16 KB fragmentation.
        // The bottleneck is bytes, so the fix is fewer bytes: the same image as
        // JPEG q90 is 15-30 KB, about a tenth, and the device decodes it in tens
        // of milliseconds behind the crossfade.
        //
        // Note what this makes unnecessary: the Bayer dither below. It exists
        // because a smooth ramp quantised straight to RGB565 bands into visible
        // contours, and it was applied at the 8->5/6 bit drop. A JPEG carries 8
        // bits per channel, so the quantisation happens on the DEVICE when the
        // decoder writes into an RGB565 sprite - dithering here would just be
        // high-frequency noise for the encoder to spend bits on and then have
        // quantised anyway. The vignette and the resample are still done here,
        // where they are exact.
        if (SendJpeg)
        {
            using var jbmp = new Bitmap(ArtSize, ArtSize, PixelFormat.Format24bppRgb);
            var jdata = jbmp.LockBits(new Rectangle(0, 0, ArtSize, ArtSize),
                                      ImageLockMode.WriteOnly,
                                      PixelFormat.Format24bppRgb);
            try
            {
                var jstride = jdata.Stride;
                var jrow = new byte[jstride];
                for (var y = 0; y < ArtSize; y++)
                {
                    for (var x = 0; x < ArtSize; x++)
                    {
                        var i = y * ArtSize + x;
                        var keep = VignetteKeep(x, y);
                        // GDI+ 24bpp is BGR in memory.
                        jrow[x * 3 + 0] = (byte)Math.Clamp(planeB[i] * keep, 0, 255);
                        jrow[x * 3 + 1] = (byte)Math.Clamp(planeG[i] * keep, 0, 255);
                        jrow[x * 3 + 2] = (byte)Math.Clamp(planeR[i] * keep, 0, 255);
                    }
                    System.Runtime.InteropServices.Marshal.Copy(
                        jrow, 0, jdata.Scan0 + y * jstride, jstride);
                }
            }
            finally { jbmp.UnlockBits(jdata); }

            var enc = ImageCodecInfo.GetImageEncoders()
                                    .First(c => c.FormatID == ImageFormat.Jpeg.Guid);
            using var pars = new EncoderParameters(1);
            // q95, up from q90.
            //
            // q90 was chosen while the goal was minimising bytes, and it is a
            // sensible default - but the byte budget turned out to be enormous.
            // Even at 480 px a q95 cover is ~40-60 KB against the 450 KB the raw
            // format needed, so the transfer is still effectively free, and the
            // extra quality goes straight into the fine detail that makes a cover
            // look sharp rather than smooth.
            //
            // Not q100: that stops discarding anything and roughly doubles the
            // size for a difference nobody can see through a subsequent
            // quantisation to RGB565.
            // Fully qualified: System.Text.Encoder is also in scope.
            pars.Param[0] = new EncoderParameter(
                System.Drawing.Imaging.Encoder.Quality, 95L);

            // Log the MOST STRONGLY COLOURED pixel, in 5/6/5, to compare against
            // the firmware's line of the same name.
            //
            // Deliberately not the centre pixel: on the cover this was first
            // tested with, the centre was r=20 b=23, so a red/blue swap in the
            // firmware was indistinguishable from JPEG rounding and went
            // unnoticed until the panel was actually looked at. Choosing the
            // pixel with the largest |r-b| makes a swap obvious in the log.
            //
            // Same coarse grid and same tie-breaking as the firmware, so the two
            // pick the same pixel.
            {
                var bestD = -1; var bx = 0; var by = 0;
                for (var y = 8; y < ArtSize - 8; y += 8)
                {
                    for (var x = 8; x < ArtSize - 8; x += 8)
                    {
                        var i2 = y * ArtSize + x;
                        var k2 = VignetteKeep(x, y);
                        var r2 = (int)Math.Clamp(planeR[i2] * k2, 0, 255) >> 3;
                        var b2 = (int)Math.Clamp(planeB[i2] * k2, 0, 255) >> 3;
                        var d2 = Math.Abs(r2 - b2);
                        if (d2 > bestD) { bestD = d2; bx = x; by = y; }
                    }
                }
                var bi = by * ArtSize + bx;
                var bk = VignetteKeep(bx, by);
                var br2 = (int)Math.Clamp(planeR[bi] * bk, 0, 255) >> 3;
                var bg2 = (int)Math.Clamp(planeG[bi] * bk, 0, 255) >> 2;
                var bb2 = (int)Math.Clamp(planeB[bi] * bk, 0, 255) >> 3;
                Console.WriteLine($"    jpeg most-coloured px: r={br2} g={bg2} b={bb2} (|r-b|={bestD})");
            }

            using var ms2 = new MemoryStream();
            jbmp.Save(ms2, enc, pars);
            intermediate?.Dispose();

            // Debug hatch: send a fixed test image instead of the real cover.
            //
            // Set VINYL_PROBE_ART to a JPEG path (see scratchpad/mkprobe.py,
            // which writes pure red/green/blue/white quadrants). The firmware's
            // quadrant probe then reports what it decoded, which settles channel
            // order and bit packing without needing to eyeball the panel or
            // reason about a real cover's colours.
            var probe = Environment.GetEnvironmentVariable("VINYL_PROBE_ART");
            if (!string.IsNullOrEmpty(probe) && File.Exists(probe))
            {
                Console.WriteLine($"    PROBE: sending {probe} instead of the cover");
                return File.ReadAllBytes(probe);
            }

            // Debug hatch: dump exactly what goes on the wire, so the encoder's
            // output can be inspected directly instead of inferred from a pixel
            // log. Off unless the env var is set.
            var dumpTo = Environment.GetEnvironmentVariable("VINYL_DUMP_ART");
            if (!string.IsNullOrEmpty(dumpTo))
            {
                try { File.WriteAllBytes(dumpTo, ms2.ToArray()); }
                catch { /* debug aid only */ }
            }

            return ms2.ToArray();
        }

        var outBytes = new byte[ArtBytes];
        {
            var o = 0;
            for (var y = 0; y < ArtSize; y++)
            {
                for (var x = 0; x < ArtSize; x++)
                {
                    var i = y * ArtSize + x;
                    var b = planeB[i];
                    var g8 = planeG[i];
                    var r = planeR[i];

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
        intermediate?.Dispose();

        return outBytes;
    }
}
