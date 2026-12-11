/* SPDX-License-Identifier: MIT */
/* Luckfox Lyra Zero W (RK3506B) SPI0/GPIO map for an LR2021.
 * Header numbers are the 40-pin header; gpiochip lines are Linux offsets. */
#ifndef LYRA_PINS_H
#define LYRA_PINS_H

#define LYRA_SPI_DEV "/dev/spidev0.0"
#define LYRA_GPIOCHIP "gpiochip0"
#define LYRA_RESET_LINE 14          /* GPIO0_B6, header 12 */
#define LYRA_BUSY_LINE 17           /* GPIO0_C1, header 38 */
#define LYRA_SPI_HZ 16000000u       /* LR20xx datasheet limit; try more if clean */

#define LYRA_CS0_LINE 10            /* GPIO0_B2, header 24 (spidev CS0) */
#define LYRA_RADIO_CS_LINE 18       /* GPIO0_C2, header 40 (HAT GPIO CS) */
#define LYRA_IRQ_CHIP "gpiochip1"
#define LYRA_IRQ_LINE 25            /* GPIO1_D1, header 36 (display BL conflict) */
#define LYRA_TXEN_CHIP "gpiochip1"
#define LYRA_TXEN_LINE 18           /* GPIO1_C2, header 33 */
#define LYRA_RXEN_CHIP "gpiochip1"
#define LYRA_RXEN_LINE 26           /* GPIO1_D2, header 32 */

#endif
