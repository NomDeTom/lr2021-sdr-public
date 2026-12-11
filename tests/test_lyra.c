/* SPDX-License-Identifier: MIT */
/* The lyra preset must match the documented SPI0/GPIO map and allow overrides. */
#include "lr2021_host.h"
#include "../src/host/host_internal.h"
#include "lyra_pins.h"
#include <stdio.h>
#include <string.h>

static int fail(const char *what)
{
    fprintf(stderr, "test_lyra: %s\n", what);
    return 1;
}

int main(void)
{
    lr2021_host_args a;
    lr2021_host_args_init(&a);
    if(lr2021_host_args_set(&a, "lyra", "1")) return fail("lyra key refused");
    if(strcmp(a.spidev, LYRA_SPI_DEV)) return fail("spidev");
    if(strcmp(a.gpiochip, LYRA_GPIOCHIP)) return fail("gpiochip");
    if(a.reset_line != LYRA_RESET_LINE) return fail("reset line");
    if(a.busy_line != LYRA_BUSY_LINE) return fail("busy line");
    if(strcmp(lrh_reset_chip(&a), LYRA_GPIOCHIP)) return fail("reset chip default");
    if(strcmp(lrh_busy_chip(&a), LYRA_GPIOCHIP)) return fail("busy chip default");
    if(a.spi_hz != LYRA_SPI_HZ) return fail("spi_hz");
    if(strcmp(a.tcxo, "off")) return fail("tcxo");
    if(a.rfsw[0]) return fail("rfsw not empty");
    if(lr2021_host_args_set(&a, "spi_hz", "26000000")) return fail("spi_hz override refused");
    if(a.spi_hz != 26000000u) return fail("spi_hz override");
    if(lr2021_host_args_set(&a, "lyra", "0") != -1) return fail("bad lyra value accepted");
    return 0;
}
