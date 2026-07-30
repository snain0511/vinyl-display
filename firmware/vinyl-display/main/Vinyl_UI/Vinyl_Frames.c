#include "Vinyl_Frames.h"
#include "Vinyl_UI.h"

#include <string.h>
#include <math.h>
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *FRAMES_TAG = "VinylFrames";

/* Two sets: one on screen, one being built. */
typedef struct {
    lv_color_t  *pixels[VINYL_FRAME_COUNT];
    lv_img_dsc_t dsc[VINYL_FRAME_COUNT];
    bool         ready;
} frame_set_t;

static frame_set_t sets[2];
static volatile int live_set = -1;      /* -1 until the first build completes */
static int          build_set;

/* Build state. The generation counter is what makes rapid track skipping safe:
 * every build tags itself, and a slice belonging to an older generation simply
 * stops instead of finishing work nobody wants. */
static const lv_color_t *build_src;
static uint32_t          build_gen;
static uint32_t          build_frame;
static bool              building;
static lv_timer_t       *build_timer;

/* Fixed-point sin/cos per frame, precomputed once — the rotation inner loop
 * must not touch floating point. Q16. */
static int32_t frame_sin[VINYL_FRAME_COUNT];
static int32_t frame_cos[VINYL_FRAME_COUNT];

static void build_timer_cb(lv_timer_t *t);

bool Vinyl_Frames_Init(void)
{
    for (int i = 0; i < VINYL_FRAME_COUNT; i++) {
        const double a = (2.0 * M_PI * i) / VINYL_FRAME_COUNT;
        frame_sin[i] = (int32_t)lround(sin(a) * 65536.0);
        frame_cos[i] = (int32_t)lround(cos(a) * 65536.0);
    }

    /* Refuse up front rather than allocating until the heap is dry. A partial
     * build previously consumed every spare byte and then returned false —
     * leaving the disc canvas with no PSRAM at all, which panicked on the first
     * null deref. Leave headroom for the canvas, staging and WiFi buffers. */
    const size_t need = (size_t)2 * VINYL_FRAME_COUNT * VINYL_FRAME_BYTES;
    const size_t have = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    const size_t reserve = 1024 * 1024;          /* canvas + staging + net */
    if (have < need + reserve) {
        ESP_LOGW(FRAMES_TAG, "need %u KB + %u KB reserve, have %u KB — skipping",
                 (unsigned)(need / 1024), (unsigned)(reserve / 1024),
                 (unsigned)(have / 1024));
        return false;
    }

    for (int s = 0; s < 2; s++) {
        for (int i = 0; i < VINYL_FRAME_COUNT; i++) {
            sets[s].pixels[i] = heap_caps_malloc(VINYL_FRAME_BYTES,
                                                 MALLOC_CAP_SPIRAM);
            if (sets[s].pixels[i] == NULL) {
                ESP_LOGE(FRAMES_TAG, "PSRAM exhausted at set %d frame %d", s, i);
                /* Hand back everything taken so far — the caller still needs
                 * PSRAM for the canvas it is about to allocate. */
                for (int fs = 0; fs <= s; fs++) {
                    for (int fi = 0; fi < VINYL_FRAME_COUNT; fi++) {
                        free(sets[fs].pixels[fi]);
                        sets[fs].pixels[fi] = NULL;
                    }
                }
                return false;
            }
            lv_img_dsc_t *d = &sets[s].dsc[i];
            d->header.cf = LV_IMG_CF_TRUE_COLOR;
            d->header.always_zero = 0;
            d->header.reserved = 0;
            d->header.w = VINYL_FRAME_D;
            d->header.h = VINYL_FRAME_D;
            d->data_size = VINYL_FRAME_BYTES;
            d->data = (const uint8_t *)sets[s].pixels[i];
        }
    }

    ESP_LOGI(FRAMES_TAG, "2 sets x %d frames x %u B = %u KB in PSRAM",
             VINYL_FRAME_COUNT, (unsigned)VINYL_FRAME_BYTES,
             (unsigned)(2 * VINYL_FRAME_COUNT * VINYL_FRAME_BYTES / 1024));
    return true;
}

/* Render one rotated frame.
 *
 * Inverse mapping: walk the DESTINATION and sample the source, so every output
 * pixel is written exactly once and there are no gaps — the forward mapping
 * leaves holes. Source reads are scattered by nature, but this runs 36 times
 * per track rather than continuously, which is the whole point.
 *
 * The source is VINYL_ART_D square; the frame is VINYL_FRAME_D square, so the
 * sprite is also downscaled by the ratio between them in the same pass. */
static void render_frame(frame_set_t *set, int idx)
{
    const int32_t cs = frame_cos[idx];
    const int32_t sn = frame_sin[idx];

    const int   half   = VINYL_FRAME_D / 2;
    const int   src_c  = VINYL_ART_D / 2;
    /* Q16 scale from destination pixels to source pixels. */
    const int32_t scale = (int32_t)(((int64_t)VINYL_ART_D << 16) / VINYL_FRAME_D);

    lv_color_t *dst = set->pixels[idx];
    const int32_t r2 = (int32_t)half * half;

    for (int y = 0; y < VINYL_FRAME_D; y++) {
        const int dy = y - half;
        lv_color_t *row = &dst[(size_t)y * VINYL_FRAME_D];

        for (int x = 0; x < VINYL_FRAME_D; x++) {
            const int dx = x - half;

            /* Outside the disc: transparent-black. The record is round, so the
             * bounding box corners are never shown. */
            if ((int32_t)dx * dx + (int32_t)dy * dy > r2) {
                row[x] = lv_color_black();
                continue;
            }

            /* Rotate the destination offset backwards into source space. */
            const int32_t sx_q = ((int32_t)dx * cs + (int32_t)dy * sn) >> 16;
            const int32_t sy_q = ((int32_t)dy * cs - (int32_t)dx * sn) >> 16;

            const int32_t sx = ((sx_q * scale) >> 16) + src_c;
            const int32_t sy = ((sy_q * scale) >> 16) + src_c;

            if (sx < 0 || sx >= VINYL_ART_D || sy < 0 || sy >= VINYL_ART_D) {
                row[x] = lv_color_black();
                continue;
            }
            row[x] = build_src[(size_t)sy * VINYL_ART_D + sx];
        }
    }
}

static void build_timer_cb(lv_timer_t *t)
{
    const uint32_t my_gen = build_gen;

    /* One frame per tick: ~57 k pixels, small enough not to drop a spin step,
     * and the whole set lands in well under a second. */
    render_frame(&sets[build_set], (int)build_frame);
    build_frame++;

    /* A newer build superseded this one while the slice ran. */
    if (my_gen != build_gen) return;

    if (build_frame >= VINYL_FRAME_COUNT) {
        sets[build_set].ready = true;
        live_set  = build_set;              /* atomic-enough: single word */
        build_set = 1 - build_set;
        building  = false;
        lv_timer_del(t);
        build_timer = NULL;
        ESP_LOGI(FRAMES_TAG, "frame set live (gen %u)", (unsigned)my_gen);
    }
}

void Vinyl_Frames_Build(const lv_color_t *src)
{
    if (sets[0].pixels[0] == NULL) return;   /* init failed */

    build_src   = src;
    build_gen++;                              /* supersede anything in flight */
    build_frame = 0;
    building    = true;

    if (build_timer == NULL) {
        build_timer = lv_timer_create(build_timer_cb, 1, NULL);
    }
}

bool Vinyl_Frames_Building(void)
{
    return building;
}

const lv_img_dsc_t *Vinyl_Frames_Get(uint32_t step)
{
    const int s = live_set;
    if (s < 0 || !sets[s].ready) return NULL;
    return &sets[s].dsc[step % VINYL_FRAME_COUNT];
}
