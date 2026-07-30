#include "Vinyl_Panel.h"

/* Plain mutex, not a recursive one: neither writer re-enters the panel while
 * holding it, and a recursive mutex would hide it if one ever did. */
static SemaphoreHandle_t panel_mux;

void Vinyl_Panel_LockInit(void)
{
    if (panel_mux == NULL) {
        panel_mux = xSemaphoreCreateMutex();
    }
}

bool Vinyl_Panel_Lock(TickType_t ticks)
{
    /* Before init (early boot: LCD_Init's own clears) there is no contention
     * yet — the record task does not exist. Allow the write through rather
     * than dropping frames that have no one to race with. */
    if (panel_mux == NULL) return true;
    return xSemaphoreTake(panel_mux, ticks) == pdTRUE;
}

void Vinyl_Panel_Unlock(void)
{
    if (panel_mux != NULL) {
        xSemaphoreGive(panel_mux);
    }
}
