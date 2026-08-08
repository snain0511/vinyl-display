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
        /* SetAlbumArt memcpys into its own staging immediately, so holding the
         * flag through this call (not the lock) is enough: a new frame arriving
         * mid-copy just re-raises the flag for the next tick. */
        Vinyl_UI_SetAlbumArt(staged_art, VINYL_ART_BYTES);
        xSemaphoreTake(bridge_lock, portMAX_DELAY);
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
        ESP_LOGW(NET_TAG, "WiFi lost, reconnecting");
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = (const ip_event_got_ip_t *)data;
        xSemaphoreTake(bridge_lock, portMAX_DELAY);
        snprintf(ip_str, sizeof(ip_str), IPSTR, IP2STR(&e->ip_info.ip));
        ip_changed = true;
        xSemaphoreGive(bridge_lock);
        ESP_LOGI(NET_TAG, "got IP %s — WS server at ws://%s/ws", ip_str, ip_str);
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
    ESP_LOGW(NET_TAG, "rx: pos=%lu dur=%lu title='%.24s'",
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

    cJSON_Delete(root);
}

static esp_err_t ws_handler(httpd_req_t *req)
{
    if (req->method == HTTP_GET) {
        /* Handshake completed. Remember the peer for upstream commands. */
        client_fd = httpd_req_to_sockfd(req);
        ESP_LOGI(NET_TAG, "PC helper connected (fd %d)", client_fd);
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

    if (frame.type == HTTPD_WS_TYPE_BINARY) {
        if (frame.len != VINYL_ART_BYTES || staged_art == NULL) {
            ESP_LOGW(NET_TAG, "binary frame %u B, expected %u — dropped",
                     (unsigned)frame.len, (unsigned)VINYL_ART_BYTES);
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
        frame.payload = staged_art;
        err = httpd_ws_recv_frame(req, &frame, VINYL_ART_BYTES);
        if (err != ESP_OK) return err;
        xSemaphoreTake(bridge_lock, portMAX_DELAY);
        staged_art_pending = true;
        xSemaphoreGive(bridge_lock);
        return ESP_OK;
    }

    if (frame.type == HTTPD_WS_TYPE_CLOSE) {
        ESP_LOGI(NET_TAG, "PC helper disconnected");
        client_fd = -1;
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
    staged_art = heap_caps_malloc(VINYL_ART_BYTES, MALLOC_CAP_SPIRAM);
    if (staged_art == NULL) {
        ESP_LOGE(NET_TAG, "no PSRAM for art receive buffer");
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
    esp_netif_create_default_wifi_sta();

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
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
    ESP_ERROR_CHECK(esp_wifi_start());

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
    ESP_ERROR_CHECK(httpd_start(&server, &hcfg));

    static const httpd_uri_t ws_uri = {
        .uri = "/ws",
        .method = HTTP_GET,
        .handler = ws_handler,
        .is_websocket = true,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &ws_uri));

    ESP_LOGI(NET_TAG, "WS server up, waiting for WiFi + PC helper");
}
