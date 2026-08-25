#include "Vinyl_Net.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_http_server.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "mdns.h"

/* Hostname the display answers to: vinyl.local */
#define VINYL_MDNS_HOST "vinyl"
#include "cJSON.h"
#include "lvgl.h"
#include "Vinyl_Boot.h"

static const char *NET_TAG = "VinylNet";

/* ------------------------------------------------------------------ bridge
 * The WS handler runs in the httpd task; LVGL 8.2 is single-threaded. All
 * incoming data parks here under a mutex and an lv_timer applies it on the
 * LVGL thread. Art gets its own PSRAM buffer; SetAlbumArt copies out of it. */
static SemaphoreHandle_t bridge_lock;
static vinyl_track_t     staged_track;
static bool              staged_track_pending;
static uint8_t          *staged_art;             /* VINYL_ART_BYTES, PSRAM */
static bool              staged_art_pending;

/* Length of the staged payload, and whether it is JPEG rather than raw RGB565.
 *
 * The art used to be exactly VINYL_ART_BYTES of packed RGB565 and the handler
 * length-checked against that. It now accepts JPEG too, which is variable
 * length, so the size has to travel with the buffer.
 *
 * Why JPEG: at 320 px the raw frame is 200 KB and measured 7-19 SECONDS over
 * WiFi (~26 KB/s sustained, repeatedly, after TCP window, socket timeout, task
 * priority and fragmentation fixes all failed to move it). The same cover as
 * JPEG is 15-30 KB - roughly a tenth - so the transfer finishes in well under a
 * second even at that throughput. The cost is an on-device decode, which is
 * ~40-80 ms once per track change and hides behind the crossfade.
 *
 * This reverses decisions.md #3 ("raw RGB565, zero on-device decode"). That
 * decision was made when art was 450 KB and the ESP32 was the bottleneck; the
 * bottleneck is now demonstrably the link, and a decode that costs 60 ms to
 * save 6 seconds of transfer is the opposite trade. */
static size_t            staged_art_len;
static bool              staged_art_is_jpeg;

/* Second art buffer, so the WS handler and the LVGL bridge never share one.
 *
 * There is a real race with a single buffer, and it produced two symptoms that
 * looked like transport faults but were not:
 *
 *     art size 46149 B, expected 460800 B - ignoring
 *     art: truncated jpeg (49266 B, no EOI) - discarded
 *
 * The bridge passes `staged_art` to Vinyl_UI_SetAlbumArt OUTSIDE the lock (it
 * has to - the decode takes ~300 ms and calls into LVGL, which must not run
 * under a mutex). Meanwhile every track change sends TWO images in quick
 * succession, the thumbnail then the cover. The second one's fragments were
 * being written into the very buffer the first one was still being decoded from,
 * so the JPEG under the decoder had its header overwritten mid-read - no SOI
 * left to detect, or no EOI where one was expected.
 *
 * Double-buffering removes the sharing entirely: the handler always fills the
 * buffer the bridge is NOT reading. `art_write` is the handler's, and they swap
 * when a complete image is published. */
static uint8_t          *staged_art_b;      /* second buffer, same size */
static uint8_t          *art_write;         /* the one the handler fills */
static bool              art_in_use;        /* bridge is reading staged_art */
static bool              any_track_received;

static char              ip_str[20];             /* dotted quad once connected */
static bool              ip_changed;

/* One PC at a time. Tracked so swipe commands know where to go. */
static httpd_handle_t    server;
static int               client_fd = -1;

/* --------------------------------------------------------------- lv bridge */
static void bridge_timer_cb(lv_timer_t *t)
{
    LV_UNUSED(t);

    /* Snapshot under the lock, apply outside it — Vinyl_UI calls invalidate
     * and animation code that has no business running under a mutex. */
    vinyl_track_t track;
    bool apply_track = false, apply_art = false, apply_ip = false;
    char ip[sizeof(ip_str)];

    xSemaphoreTake(bridge_lock, portMAX_DELAY);
    if (staged_track_pending) {
        track = staged_track;
        staged_track_pending = false;
        apply_track = true;
    }
    apply_art = staged_art_pending;   /* copied below, flag cleared after */
    if (ip_changed) {
        memcpy(ip, ip_str, sizeof(ip));
        ip_changed = false;
        apply_ip = true;
    }
    xSemaphoreGive(bridge_lock);

    if (apply_art) {
        /* Mark the buffer busy while it is decoded.
         *
         * The decode happens outside the lock deliberately: a 480 px JPEG takes
         * ~300 ms and calls into LVGL, neither of which belongs under a mutex.
         * art_in_use is what stops the WS handler swapping this buffer out from
         * under the decoder while that is happening. */
        xSemaphoreTake(bridge_lock, portMAX_DELAY);
        art_in_use = true;
        const uint8_t *buf = staged_art;
        const size_t   n   = staged_art_len;
        xSemaphoreGive(bridge_lock);

        Vinyl_UI_SetAlbumArt(buf, n);

        xSemaphoreTake(bridge_lock, portMAX_DELAY);
        art_in_use = false;
        staged_art_pending = false;
        xSemaphoreGive(bridge_lock);
    }
    if (apply_track) {
        Vinyl_UI_SetTrack(&track);
    }
    if (apply_ip && !any_track_received) {
        /* Surface the address on the idle screen so the PC helper can be
         * pointed at it without hunting through router pages. */
        vinyl_track_t idle = {0};
        snprintf(idle.title, sizeof(idle.title), "Nothing playing");
        snprintf(idle.artist, sizeof(idle.artist), "ws://%s/ws", ip);
        Vinyl_UI_SetTrack(&idle);
        Vinyl_UI_RevealMetadata();
    }
}

/* ------------------------------------------------------------------- wifi */
static void wifi_event_cb(void *arg, esp_event_base_t base,
                          int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        /* Report the reason code. On a mesh the interesting failures are
         * NO_AP_FOUND (203) - every node was below the RSSI threshold - and
         * ASSOC_LEAVE / BEACON_TIMEOUT, which mean the node dropped us rather
         * than the credentials being wrong. Without the code these are
         * indistinguishable from a bad password in the log. */
        const wifi_event_sta_disconnected_t *d =
            (const wifi_event_sta_disconnected_t *)data;
        ESP_LOGW(NET_TAG, "WiFi lost (reason %d), reconnecting",
                 d ? d->reason : -1);
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = (const ip_event_got_ip_t *)data;
        xSemaphoreTake(bridge_lock, portMAX_DELAY);
        snprintf(ip_str, sizeof(ip_str), IPSTR, IP2STR(&e->ip_info.ip));
        ip_changed = true;
        xSemaphoreGive(bridge_lock);
        /* Log which node we landed on and how strong it is.
         *
         * The BSSID matters on a mesh: the display and the PC being on
         * different nodes is a connectivity failure all by itself, and it is
         * invisible unless both ends are identified. RSSI is the number that
         * predicts whether a 40 KB cover will actually transfer. */
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            ESP_LOGI(NET_TAG,
                     "got IP %s — WS at ws://%s/ws  [AP %02x:%02x:%02x:%02x:%02x:%02x"
                     " ch %d, rssi %d dBm]",
                     ip_str, ip_str,
                     ap.bssid[0], ap.bssid[1], ap.bssid[2],
                     ap.bssid[3], ap.bssid[4], ap.bssid[5],
                     ap.primary, ap.rssi);
        } else {
            ESP_LOGI(NET_TAG, "got IP %s — WS server at ws://%s/ws", ip_str, ip_str);
        }
    }
}

/* --------------------------------------------------------------------- ws */
static void apply_json_field(const cJSON *obj, const char *key,
                             char *dst, size_t dst_len, bool *changed)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(v) && v->valuestring != NULL) {
        strncpy(dst, v->valuestring, dst_len - 1);
        dst[dst_len - 1] = '\0';
        *changed = true;
    }
}

static void handle_text_frame(const char *payload)
{
    cJSON *root = cJSON_Parse(payload);
    if (root == NULL) {
        ESP_LOGW(NET_TAG, "bad JSON frame ignored");
        return;
    }

    xSemaphoreTake(bridge_lock, portMAX_DELAY);
    bool changed = false;
    apply_json_field(root, "title",  staged_track.title,
                     sizeof(staged_track.title), &changed);
    apply_json_field(root, "artist", staged_track.artist,
                     sizeof(staged_track.artist), &changed);

    const cJSON *v;
    if (cJSON_IsNumber(v = cJSON_GetObjectItemCaseSensitive(root, "position_ms"))) {
        staged_track.position_ms = (uint32_t)v->valuedouble; changed = true;
    }
    if (cJSON_IsNumber(v = cJSON_GetObjectItemCaseSensitive(root, "duration_ms"))) {
        staged_track.duration_ms = (uint32_t)v->valuedouble; changed = true;
    }
    /* Log every metadata frame as received, before anything downstream can
     * reinterpret it. The ring bug needs to be attributable to either the wire
     * or the firmware, and this is the only place the raw values exist. */
    ESP_LOGD(NET_TAG, "rx: pos=%lu dur=%lu title='%.24s'",
             (unsigned long)staged_track.position_ms,
             (unsigned long)staged_track.duration_ms,
             staged_track.title);

    if (cJSON_IsBool(v = cJSON_GetObjectItemCaseSensitive(root, "playing"))) {
        staged_track.playing = cJSON_IsTrue(v); changed = true;
    }
    if (changed) {
        staged_track_pending = true;
        any_track_received = true;
    }
    xSemaphoreGive(bridge_lock);

    /* Metadata arriving IS the proof that a helper is connected.
     *
     * The GET-handshake branch above also reports this, but keying the boot
     * state on real received data rather than on the handshake is strictly
     * more robust: it cannot be missed, it re-arms correctly after a silent
     * reconnect (the helper redials without the display seeing a CLOSE), and
     * it is the same condition the rest of the UI already treats as "live".
     * Idempotent, so calling it per frame costs a comparison. */
    Vinyl_Boot_SetHelperConnected(true);

    cJSON_Delete(root);
}

/* Identity probe. See the registration in Vinyl_Net_Init for why this exists.
 *
 * The token is matched EXACTLY by the helper, so it is a contract between the
 * two halves of this project: if it changes here it must change in
 * pc-helper/VinylHelper/Program.cs (DeviceIdToken) or the helper will decide a
 * working display is an impostor and re-resolve on every attempt. */
static esp_err_t id_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "vinyl-display");
}

static esp_err_t ws_handler(httpd_req_t *req)
{
    if (req->method == HTTP_GET) {
        /* Handshake completed. Remember the peer for upstream commands. */
        client_fd = httpd_req_to_sockfd(req);
        ESP_LOGI(NET_TAG, "PC helper connected (fd %d)", client_fd);
        /* Feeds the boot state machine. Half of the condition that ends the
         * connecting animation - the other half is the first decoded cover. */
        Vinyl_Boot_SetHelperConnected(true);
        return ESP_OK;
    }

    httpd_ws_frame_t frame = { .payload = NULL };
    esp_err_t err = httpd_ws_recv_frame(req, &frame, 0);   /* length probe */
    if (err != ESP_OK) return err;

    if (frame.type == HTTPD_WS_TYPE_TEXT) {
        if (frame.len > 1024) {
            ESP_LOGW(NET_TAG, "oversized text frame (%u B) ignored",
                     (unsigned)frame.len);
            return ESP_OK;
        }
        char buf[1025];
        frame.payload = (uint8_t *)buf;
        err = httpd_ws_recv_frame(req, &frame, frame.len);
        if (err != ESP_OK) return err;
        buf[frame.len] = '\0';
        handle_text_frame(buf);
        return ESP_OK;
    }

    /* ── Album art, reassembled from fragments ──────────────────────────────
     *
     * The helper sends the art as a sequence of 16 KB WebSocket CONTINUATION
     * fragments rather than one 200 KB frame, and this is what makes that
     * possible. It exists to fix a ring freeze, which is worth spelling out
     * because the connection is not obvious:
     *
     * ClientWebSocket allows only one send in flight, so the helper must
     * serialise the art against its 500 ms position heartbeats. A single
     * monolithic send held that lock for the entire transfer - measured at 19.3
     * seconds over WiFi - so no position update reached the display for the
     * duration. The ring sat frozen and then snapped ~60 s forward.
     *
     * Fragmenting lets a heartbeat slip between pieces. But esp_http_server does
     * NOT reassemble fragmented messages: httpd_ws_recv_frame hands up each
     * fragment separately, with .final marking the last. The first attempt at
     * this failed exactly there - "binary frame 16384 B, expected 204800 -
     * dropped", repeatedly, and the art never arrived.
     *
     * So the accumulation happens here. Fragments are appended at art_have until
     * the total matches VINYL_ART_BYTES, and only then is the frame published.
     * A single unfragmented frame of the right size still works unchanged, which
     * keeps this compatible with an older helper. */
    if (frame.type == HTTPD_WS_TYPE_BINARY || frame.type == HTTPD_WS_TYPE_CONTINUE) {
        static size_t art_have = 0;      /* bytes accumulated so far */

        /* A fresh BINARY frame starts a new message; CONTINUE extends the one in
         * progress. Resetting on BINARY means a helper that dies mid-transfer
         * cannot leave a half-filled buffer that corrupts the next cover. */
        if (frame.type == HTTPD_WS_TYPE_BINARY) art_have = 0;

        if (art_write == NULL || frame.len == 0 ||
            art_have + frame.len > VINYL_ART_BYTES) {
            ESP_LOGW(NET_TAG,
                     "art fragment %u B at offset %u overruns %u — resetting",
                     (unsigned)frame.len, (unsigned)art_have,
                     (unsigned)VINYL_ART_BYTES);
            art_have = 0;
            /* Drain it so the stream stays framed. */
            uint8_t sink[256];
            size_t left = frame.len;
            while (left > 0) {
                frame.payload = sink;
                size_t chunk = left > sizeof(sink) ? sizeof(sink) : left;
                if (httpd_ws_recv_frame(req, &frame, chunk) != ESP_OK) break;
                left -= chunk;
            }
            return ESP_OK;
        }

        /* Straight into place at the running offset - no intermediate copy. */
        frame.payload = art_write + art_have;
        err = httpd_ws_recv_frame(req, &frame, frame.len);
        if (err != ESP_OK) {
            art_have = 0;
            return err;
        }
        art_have += frame.len;

        /* When is the image complete?
         *
         * Two payload formats now arrive here and they end differently:
         *
         *   RAW RGB565 - exactly VINYL_ART_BYTES. Complete when that many bytes
         *                have accumulated. This also covers a legacy helper that
         *                sends one unfragmented frame.
         *   JPEG       - variable length, so only the FIN flag says it is done.
         *
         * frame.final is the general answer and the byte count is the fallback
         * for the legacy case, so both are checked. */
        const bool is_jpeg = (art_have >= 2 &&
                              art_write[0] == 0xFF && art_write[1] == 0xD8);

        /* For JPEG, require BOTH the FIN flag and a valid EOI marker.
         *
         * frame.final alone is not enough. A 10047 B payload was published and
         * failed to decode ("jpeg decode failed (10047 B)") because the message
         * was cut short - the sender was cancelled mid-transfer by the
         * supersede-on-track-change logic, and the fragment that happened to be
         * in flight carried FIN. Checking that the data actually ENDS in FFD9
         * catches a truncated image before it reaches the decoder, so the
         * previous cover stays on screen instead of a failed decode.
         *
         * Trailing zero bytes are tolerated: some encoders pad. */
        bool jpeg_eoi = false;
        if (is_jpeg && art_have >= 4) {
            size_t e = art_have;
            while (e > 2 && art_write[e - 1] == 0x00) e--;   /* skip padding */
            jpeg_eoi = (art_write[e - 2] == 0xFF && art_write[e - 1] == 0xD9);
        }

        const bool complete = is_jpeg ? (frame.final && jpeg_eoi)
                                      : (art_have >= VINYL_ART_BYTES);

        /* A FIN without EOI means the transfer was abandoned. Reset so the next
         * BINARY frame starts clean rather than appending to a stale prefix. */
        if (is_jpeg && frame.final && !jpeg_eoi) {
            ESP_LOGW(NET_TAG, "art: truncated jpeg (%u B, no EOI) - discarded",
                     (unsigned)art_have);
            art_have = 0;
            return ESP_OK;
        }

        if (complete) {
            /* Publish by SWAPPING buffers, not by handing over the one we just
             * filled and carrying on writing into it.
             *
             * The bridge decodes outside the lock (a 480 px JPEG takes ~300 ms
             * and calls into LVGL, which must not run under a mutex), and a
             * track change sends the thumbnail and the cover back to back. With
             * one buffer the second image's fragments landed in the buffer the
             * first was still being decoded from, which is what produced
             * "art size N B, expected 460800 B" (SOI overwritten) and
             * "truncated jpeg, no EOI".
             *
             * After the swap the handler owns whichever buffer the bridge is not
             * reading. If the bridge is still busy with the previous image
             * (art_in_use) there is nowhere safe to swap to, so the new image is
             * dropped - one skipped cover is better than a corrupted one, and
             * the next track change resends. */
            xSemaphoreTake(bridge_lock, portMAX_DELAY);
            if (art_in_use) {
                ESP_LOGW(NET_TAG, "art: previous image still decoding - dropped");
                xSemaphoreGive(bridge_lock);
                art_have = 0;
                return ESP_OK;
            }
            uint8_t *done      = art_write;
            art_write          = staged_art;   /* keep filling the other one */
            staged_art         = done;
            staged_art_len     = art_have;
            staged_art_is_jpeg = is_jpeg;
            staged_art_pending = true;
            xSemaphoreGive(bridge_lock);
            art_have = 0;
        }
        return ESP_OK;
    }

    if (frame.type == HTTPD_WS_TYPE_CLOSE) {
        ESP_LOGI(NET_TAG, "PC helper disconnected");
        client_fd = -1;
        Vinyl_Boot_SetHelperConnected(false);
    }
    return ESP_OK;
}

/* Command send: queued onto the httpd task, per the async-send contract. */
typedef struct { char json[32]; int fd; } cmd_work_t;

static void cmd_work_cb(void *arg)
{
    cmd_work_t *w = (cmd_work_t *)arg;
    httpd_ws_frame_t frame = {
        .type = HTTPD_WS_TYPE_TEXT,
        .payload = (uint8_t *)w->json,
        .len = strlen(w->json),
    };
    if (httpd_ws_send_frame_async(server, w->fd, &frame) != ESP_OK) {
        ESP_LOGW(NET_TAG, "cmd send failed");
    }
    free(w);
}

void Vinyl_Net_SendCmd(vinyl_cmd_t cmd)
{
    if (server == NULL || client_fd < 0) {
        ESP_LOGI(NET_TAG, "swipe ignored — no PC connected");
        return;
    }
    cmd_work_t *w = malloc(sizeof(cmd_work_t));
    if (w == NULL) return;
    snprintf(w->json, sizeof(w->json), "{\"cmd\":\"%s\"}",
             cmd == VINYL_CMD_NEXT ? "next" : "prev");
    w->fd = client_fd;
    if (httpd_queue_work(server, cmd_work_cb, w) != ESP_OK) free(w);
}

bool Vinyl_Net_TrackReceived(void)
{
    return any_track_received;
}

/* ------------------------------------------------------------------- init */
void Vinyl_Net_Init(void)
{
    bridge_lock = xSemaphoreCreateMutex();
    /* TWO receive buffers, so the WS handler never writes into the image the
     * LVGL bridge is decoding. See the art_in_use comment above for the race
     * this closes. 460 KB each at a 480 px source; PSRAM is 8 MB. */
    staged_art   = heap_caps_malloc(VINYL_ART_BYTES, MALLOC_CAP_SPIRAM);
    staged_art_b = heap_caps_malloc(VINYL_ART_BYTES, MALLOC_CAP_SPIRAM);
    art_write    = staged_art_b;
    if (staged_art == NULL || staged_art_b == NULL) {
        ESP_LOGE(NET_TAG, "no PSRAM for art receive buffers (%u B x2)",
                 (unsigned)VINYL_ART_BYTES);
        /* Fall back to single-buffered: art still arrives, and the race is
         * only reachable when two images land inside one decode. */
        if (staged_art == NULL) staged_art = staged_art_b;
        art_write = staged_art;
    }
    /* Applies staged data on the LVGL thread. 50 ms is far faster than the
     * PC's 250 ms position cadence. */
    lv_timer_create(bridge_timer_cb, 50, NULL);

    if (strlen(CONFIG_VINYL_WIFI_SSID) == 0) {
        ESP_LOGW(NET_TAG, "no WiFi SSID configured (menuconfig -> Vinyl) — net idle");
        vinyl_track_t idle = {0};
        snprintf(idle.title, sizeof(idle.title), "Nothing playing");
        snprintf(idle.artist, sizeof(idle.artist), "WiFi not set");
        Vinyl_UI_SetTrack(&idle);
        return;
    }

    ESP_LOGI(NET_TAG, "pre-WiFi internal heap: %u B free, %u B largest block",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));

    /* NVS backs WiFi calibration data. The stock demo did this inside its
     * Wireless module, which is no longer compiled. */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *sta_netif = esp_netif_create_default_wifi_sta();

    /* Static IP, if configured: stop the DHCP client BEFORE the interface
     * comes up and set the address directly.
     *
     * This is worth ~1.2 s of startup, measured on hardware rather than
     * assumed. The boot trace showed association completing at 1.83 s and the
     * DHCP lease not landing until 3.0-4.0 s, so the exchange - DISCOVER,
     * OFFER, REQUEST, ACK, each with its own timeout and retry - was the
     * single largest block of firmware-side startup left after the earlier
     * work. Everything downstream of it (mDNS answering, the WS server
     * accepting, the helper's first metadata) waits on GOT_IP.
     *
     * The order matters: esp_netif_dhcpc_stop must happen while the interface
     * is still down. Called after esp_wifi_start it races the client, which
     * has already sent a DISCOVER, and the address gets overwritten by the
     * lease when it arrives.
     *
     * ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED is not an error here - it just
     * means the client had not started yet, which is exactly what we want. */
#if CONFIG_VINYL_STATIC_IP
    {
        esp_err_t derr = esp_netif_dhcpc_stop(sta_netif);
        if (derr != ESP_OK && derr != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
            ESP_LOGW(NET_TAG, "dhcpc_stop: %s", esp_err_to_name(derr));
        }

        esp_netif_ip_info_t ip = {0};
        ip.ip.addr      = esp_ip4addr_aton(CONFIG_VINYL_IP_ADDR);
        ip.gw.addr      = esp_ip4addr_aton(CONFIG_VINYL_IP_GATEWAY);
        ip.netmask.addr = esp_ip4addr_aton(CONFIG_VINYL_IP_NETMASK);

        /* A malformed address here would leave the interface with 0.0.0.0 and
         * no obvious explanation, so fail loudly and fall back to DHCP rather
         * than booting into a display that silently never connects. */
        if (ip.ip.addr == 0 || ip.netmask.addr == 0) {
            ESP_LOGE(NET_TAG, "bad static IP config (%s/%s) - using DHCP",
                     CONFIG_VINYL_IP_ADDR, CONFIG_VINYL_IP_NETMASK);
            esp_netif_dhcpc_start(sta_netif);
        } else if (esp_netif_set_ip_info(sta_netif, &ip) != ESP_OK) {
            ESP_LOGE(NET_TAG, "set_ip_info failed - using DHCP");
            esp_netif_dhcpc_start(sta_netif);
        } else {
            /* DNS is not needed by the display itself (the iTunes lookup runs
             * on the PC), but an unset resolver is a trap for any later
             * outbound request, so set it while we are here. */
            esp_netif_dns_info_t dns = {0};
            dns.ip.type = ESP_IPADDR_TYPE_V4;
            dns.ip.u_addr.ip4.addr = esp_ip4addr_aton(CONFIG_VINYL_IP_DNS);
            if (dns.ip.u_addr.ip4.addr) {
                esp_netif_set_dns_info(sta_netif, ESP_NETIF_DNS_MAIN, &dns);
            }
            ESP_LOGI(NET_TAG, "static IP %s gw %s mask %s (DHCP skipped)",
                     CONFIG_VINYL_IP_ADDR, CONFIG_VINYL_IP_GATEWAY,
                     CONFIG_VINYL_IP_NETMASK);
        }
    }
#else
    (void)sta_netif;
#endif

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                               wifi_event_cb, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                               wifi_event_cb, NULL));

    wifi_config_t sta = {0};
    strncpy((char *)sta.sta.ssid, CONFIG_VINYL_WIFI_SSID,
            sizeof(sta.sta.ssid) - 1);
    strncpy((char *)sta.sta.password, CONFIG_VINYL_WIFI_PASSWORD,
            sizeof(sta.sta.password) - 1);

    /* Pick the STRONGEST access point, not the first one that answers.
     *
     * This network is a mesh: several nodes share one SSID on different
     * channels, and the default scan method (WIFI_FAST_SCAN) associates to the
     * first beacon it hears, whichever that happens to be. On this desk that
     * was repeatedly a distant node at -80 to -88 dBm while a much closer one
     * was available.
     *
     * That is not merely slow - it broke connectivity outright. The PC sits on
     * one node and the display ended up on another, and the mesh did not
     * bridge between them: pings to the display came back "destination host
     * unreachable" from the PC's own address and its ARP table had no entry at
     * all, so the WebSocket could never be established even though both ends
     * were happily associated and the display held a valid static IP.
     *
     * WIFI_ALL_CHANNEL_SCAN sweeps every channel and sorts by signal, so the
     * display lands on the node it can actually hear well. Costs a few hundred
     * milliseconds at boot - the scan has to visit every channel rather than
     * stopping at the first hit - which is a fair price for a link that works.
     *
     * SORT_BY_SIGNAL rather than by security: every node here advertises the
     * same SSID and the same WPA2-PSK, so signal is the only axis that
     * distinguishes them. */
    sta.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    sta.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;

    /* NO RSSI THRESHOLD.
     *
     * One was tried at -75 dBm, on the reasoning that association succeeds
     * well below the point where TCP is reliable and a weak node should be
     * rejected during the scan rather than after. On this network that is
     * wrong, and the hardware said so immediately: every node was below the
     * threshold, so the driver refused them all and the log filled with
     * "WiFi lost (reason 212)" - ROAMING - on a ~2.4 s cycle, with no
     * association at any point.
     *
     * The board simply cannot hear a strong AP from this desk. Given that, a
     * weak link is strictly better than none, and sorting by signal (above)
     * already extracts the best available node without also being able to
     * veto it. Leave the threshold at its default of 0, meaning "no minimum".
     *
     * If the display is ever somewhere with real coverage, a threshold is
     * still the right idea - but it must be set below the weakest node the
     * device is ever expected to use, and here that is about -90. */
    sta.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
    ESP_ERROR_CHECK(esp_wifi_start());

    /* Power save OFF. This is the single biggest connection-latency fix, and
     * it was found by measurement rather than by reading the code.
     *
     * The default is WIFI_PS_MIN_MODEM: the radio sleeps between DTIM beacons
     * and only wakes to check for buffered traffic. That is right for a
     * battery device and wrong for one on USB power whose whole job is to
     * react to a PC on the same LAN.
     *
     * What made it expensive here is this AP in particular. From the boot log:
     *
     *     wifi:AP's beacon interval = 307200 us, DTIM period = 1
     *
     * 307 ms between beacons, three times the usual 102 ms. Every inbound
     * packet that arrives while the radio is asleep waits up to a full beacon
     * period, and a TCP handshake is several round trips - so the cost lands
     * repeatedly on exactly the operations that decide how fast the helper
     * connects. Measured from the PC before this change, TCP connect to the
     * display took 237 / 405 / 1291 ms on a quiet LAN, where it should be a
     * handful of milliseconds. DHCP took 2.2 s of the 4.0 s boot.
     *
     * The cost is power the board is not trying to save: it runs from USB and
     * drives a 480x480 backlight, which dwarfs the radio either way. */
    esp_err_t pserr = esp_wifi_set_ps(WIFI_PS_NONE);
    if (pserr != ESP_OK) {
        ESP_LOGW(NET_TAG, "could not disable WiFi power save (%s)",
                 esp_err_to_name(pserr));
    }

    /* Advertise as vinyl.local so the helper does not need the IP.
     *
     * The address is DHCP-assigned and does move — it has been .130, .124 and
     * .106 across sessions, and every move meant editing the helper's
     * hardcoded default. Non-fatal by design: if mDNS fails the display still
     * works, the helper just needs the address passed explicitly. */
    esp_err_t merr = mdns_init();
    if (merr == ESP_OK) {
        mdns_hostname_set(VINYL_MDNS_HOST);
        mdns_instance_name_set("Vinyl Music Display");
        mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
        ESP_LOGI(NET_TAG, "mDNS up: %s.local", VINYL_MDNS_HOST);
    } else {
        ESP_LOGW(NET_TAG, "mDNS init failed (%s) — helper needs the IP",
                 esp_err_to_name(merr));
    }

    httpd_config_t hcfg = HTTPD_DEFAULT_CONFIG();
    hcfg.lru_purge_enable = true;

    /* Socket timeouts, raised from the 5 s default.
     *
     * The album art is a single ~200 KB binary frame, and receiving it competes
     * with a render task that holds core 1 for ~35 ms at a stretch. If a
     * transfer pauses long enough mid-frame the server decides the peer is dead
     * and closes the connection; the helper reconnects and resends the whole
     * cover, which shows up as art that takes several seconds to appear and as
     * the intermittent disconnects.
     *
     * 30 s is far longer than any legitimate transfer needs and costs nothing:
     * a genuinely dead peer is still reaped, just later, and lru_purge_enable
     * above means a stuck socket cannot block a new connection. */
    hcfg.recv_wait_timeout = 30;
    hcfg.send_wait_timeout = 30;

    /* The handler copies 200 KB into PSRAM and takes the bridge lock; the
     * default 4 KB stack is thin for that plus LWIP's own frames underneath. */
    hcfg.stack_size = 8192;

    /* PIN THE SERVER TO CORE 0. This is the §11.4 spike.
     *
     * The default is tskNO_AFFINITY, so the httpd task is free to run on
     * either core - and when it lands on core 1 it competes directly with the
     * render task, which owns that core precisely so nothing interrupts it.
     * Measured: `rotate` is a flat 16.1-16.4 ms with no client attached and
     * swings 18-29 ms whenever a socket is open, and the elevation PERSISTS
     * after the socket closes, which is what a task that has migrated and
     * stayed there looks like.
     *
     * The obvious explanation was ruled out first. The theory was that real
     * album art thrashes the PSRAM cache where the flat placeholder does not,
     * since the rotation reads the source scatteredly - but pushing a
     * deliberately flat, single-colour cover (a 2.9 KB JPEG, essentially zero
     * entropy) reproduced the swing exactly. It is not the artwork.
     *
     * Core 0 is where everything else that tolerates being descheduled
     * already lives: LVGL, WiFi, mDNS and the LVGL bridge timer. The render
     * task keeps core 1 to itself, which is the invariant the whole
     * architecture is built on and the one this setting was quietly breaking. */
    hcfg.core_id = 0;

    ESP_ERROR_CHECK(httpd_start(&server, &hcfg));

    static const httpd_uri_t ws_uri = {
        .uri = "/ws",
        .method = HTTP_GET,
        .handler = ws_handler,
        .is_websocket = true,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &ws_uri));

    /* IDENTITY ENDPOINT. This exists because of the §17.3 fault.
     *
     * The helper caches the last address the display resolved to and probes it
     * with a TCP connect before reusing it. When the board's DHCP lease moved
     * and a DIFFERENT DEVICE took the old address, that probe still succeeded -
     * a TCP connect proves only that something is listening on port 80, not
     * that it is this display. The helper dialled the impostor forever, and the
     * only symptom was a WebSocket handshake reporting "status code '200' when
     * status code '101' was expected", which reads like a broken server and
     * sent a whole session looking at firmware.
     *
     * A GET of /id returns a fixed token, so the probe can ask "are you the
     * display?" instead of "is anything there?". Anything else - a 200 with the
     * wrong body, a 404, a timeout - means the address is stale and the helper
     * re-resolves the name.
     *
     * Deliberately trivial: no state, no JSON, no allocation, and it must stay
     * that way. It answers before WiFi has a helper attached and its whole
     * purpose is to be the cheapest possible proof of identity. */
    static const httpd_uri_t id_uri = {
        .uri = "/id",
        .method = HTTP_GET,
        .handler = id_handler,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &id_uri));

    ESP_LOGI(NET_TAG, "WS server up, waiting for WiFi + PC helper");
}
