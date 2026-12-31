/* Shinobi's VMU screen calls the game makes (src/vmu). the first pad holds a
 * VMU in its first socket where the host shows its screen, native_vmu_show
 * set: the game then draws the VMU's pictures, 48 by 32 at a bit each, rows
 * from the top, a row's left pixel in its first byte's high bit, and each
 * write goes to the host. a host with none holds no VMU, and the game draws
 * no picture, as before */
#include <stddef.h>
#include <stdint.h>

#include "native.h"

#define PDD_PORT_A1 1
#define PDD_LCDERR_OK 0
#define PDD_LCDERR_NO_LCD (-2)
#define PDD_LCD_DIRECTION_NORMAL 0

void (*native_vmu_show)(const uint8_t *bitmap);

int32_t pdVmsLcdIsReady(uint32_t port)
{
    return port == PDD_PORT_A1 && native_vmu_show != NULL;
}

/* the screen faces as the host shows it, so the game packs it unturned */
int32_t pdLcdGetDirection(uint32_t port)
{
    (void)port;
    return PDD_LCD_DIRECTION_NORMAL;
}

int32_t pdVmsLcdWrite1(uint32_t port, void *data)
{
    if (!pdVmsLcdIsReady(port) || data == NULL) {
        return PDD_LCDERR_NO_LCD;
    }
    native_vmu_show((const uint8_t *)data);
    return PDD_LCDERR_OK;
}
