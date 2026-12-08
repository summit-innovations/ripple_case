#pragma once
/*
 * ripple_link: line-based UART link from the nRF5340 to the ESP32-S3.
 *
 * UARTE2, 115200 8N1, TX P1.10 -> ESP32 GPIO2 (D1), RX P1.11 <- ESP32 GPIO1 (D0).
 * Pins and baud rate come from ripple.overlay. One ASCII command or event
 * per line, terminated by '\n'. See firmware/ripple-control-protocol.md.
 */
#include <stdbool.h>
#include <stddef.h>
#include <zephyr/kernel.h>

#define RIPPLE_LINK_LINE_MAX 64 /* longest line accepted from the ESP32, incl. '\0' */

/* Set up the UART and its receive interrupt. Call once. */
int ripple_link_init(void);

/* Copy the next complete received line (without '\n') into buf.
 * Returns false if no line arrived within timeout.
 */
bool ripple_link_get_line(char *buf, size_t size, k_timeout_t timeout);

/* Send one line to the ESP32 (printf format, '\n' is added). Thread-safe. */
void ripple_link_printf(const char *fmt, ...);
