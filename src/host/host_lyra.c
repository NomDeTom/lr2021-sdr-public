/* SPDX-License-Identifier: MIT */
/* Luckfox Lyra Zero W local-backend defaults. The SPI0 overlay must already
 * provide spidev0.0; BUSY and RESET are the two GPIO lines the HAL uses. */
#include "host_internal.h"
#include "lyra_pins.h"
#include <stdio.h>
#include <string.h>

void lrh_lyra_defaults(lr2021_host_args *a)
{
    snprintf(a->spidev, sizeof(a->spidev), "%s", LYRA_SPI_DEV);
    snprintf(a->gpiochip, sizeof(a->gpiochip), "%s", LYRA_GPIOCHIP);
    a->reset_line = LYRA_RESET_LINE;
    a->busy_line = LYRA_BUSY_LINE;
    a->spi_hz = LYRA_SPI_HZ;
    snprintf(a->tcxo, sizeof(a->tcxo), "off");
    a->rfsw[0] = 0;
}
