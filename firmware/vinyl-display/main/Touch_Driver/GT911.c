#include "GT911.h"

#include "I2C_Driver.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *GT911_TAG = "GT911";

/* GT911 register map (16-bit addresses, big-endian on the wire). */
#define GT911_REG_PRODUCT_ID   0x8140   /* 4 ASCII bytes, "911\0" */
#define GT911_REG_STATUS       0x814E   /* bit7 = data ready, low nibble = touch count */
#define GT911_REG_POINT1       0x8150   /* x lo, x hi, y lo, y hi, size lo, size hi, .. */

/* Address depends on the INT strap at reset; both appear in the field, so we
 * probe. 0 = not found (driver stays inert, gestures simply never fire). */
static uint8_t gt911_addr;

/* The project's I2C_Read/I2C_Write only speak 8-bit register addresses; the
 * GT911 wants 16-bit. Same bus, same legacy driver (which serialises access
 * with a per-port mutex, so LVGL polling here is safe against Driver_Loop's
 * sensor reads on the other core) — just a two-byte register prefix. */
static esp_err_t gt911_read(uint16_t reg, uint8_t *buf, size_t len)
{
    const uint8_t reg_be[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF) };
    return i2c_master_write_read_device(I2C_MASTER_NUM, gt911_addr,
                                        reg_be, sizeof(reg_be), buf, len,
                                        pdMS_TO_TICKS(I2C_MASTER_TIMEOUT_MS));
}

static esp_err_t gt911_write_byte(uint16_t reg, uint8_t val)
{
    const uint8_t frame[3] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF), val };
    return i2c_master_write_to_device(I2C_MASTER_NUM, gt911_addr,
                                      frame, sizeof(frame),
                                      pdMS_TO_TICKS(I2C_MASTER_TIMEOUT_MS));
}

void Touch_Init(void)
{
    /* No reset dance: the board's touch/LCD reset lines hang off the TCA9554
     * and were already exercised during LCD bring-up, and toggling them again
     * here could re-strap the I2C address mid-boot. Probe both addresses. */
    static const uint8_t candidates[] = { 0x5D, 0x14 };

    for (size_t i = 0; i < sizeof(candidates); i++) {
        gt911_addr = candidates[i];
        uint8_t id[4] = {0};
        if (gt911_read(GT911_REG_PRODUCT_ID, id, sizeof(id)) == ESP_OK) {
            ESP_LOGI(GT911_TAG, "found at 0x%02X, product id \"%c%c%c\"",
                     gt911_addr, id[0], id[1], id[2]);
            /* Clear any stale ready flag so the first real touch is clean. */
            gt911_write_byte(GT911_REG_STATUS, 0);
            return;
        }
    }

    gt911_addr = 0;
    ESP_LOGW(GT911_TAG, "not found on I2C bus — touch gestures disabled");
}

bool Touch_Read(uint16_t *x, uint16_t *y)
{
    if (gt911_addr == 0) return false;

    uint8_t status = 0;
    if (gt911_read(GT911_REG_STATUS, &status, 1) != ESP_OK) return false;

    /* bit7: coordinates ready. Without it the data registers are stale. */
    if ((status & 0x80) == 0) return false;

    const uint8_t touches = status & 0x0F;
    bool pressed = false;

    if (touches > 0) {
        uint8_t p[4];
        if (gt911_read(GT911_REG_POINT1, p, sizeof(p)) == ESP_OK) {
            uint16_t rx = (uint16_t)(p[0] | (p[1] << 8));
            uint16_t ry = (uint16_t)(p[2] | (p[3] << 8));
            if (rx > GT911_MAX_X) rx = GT911_MAX_X;
            if (ry > GT911_MAX_Y) ry = GT911_MAX_Y;
            *x = rx;
            *y = ry;
            pressed = true;
        }
    }

    /* Must be cleared after every ready flag, or the GT911 stops updating. */
    gt911_write_byte(GT911_REG_STATUS, 0);
    return pressed;
}
