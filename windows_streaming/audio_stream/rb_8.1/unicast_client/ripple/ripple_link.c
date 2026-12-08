#include "ripple_link.h"

#include <stdarg.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/printk.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(ripple_link, LOG_LEVEL_INF);

/* Which serial port carries the Ripple control link:
 *  - ripple_cdc (ripple-usb-cdc.overlay): USB serial port on the nRF's own USB (J3),
 *    next to the USB audio. One cable to the laptop.
 *  - uart2 (ripple.overlay [+ ripple-usb.overlay]): P1.10/P1.11 to the ESP32, or the
 *    debugger's VCOM0 on the laptop demo.
 */
#if DT_NODE_EXISTS(DT_NODELABEL(ripple_cdc))
#define RIPPLE_UART_NODE  DT_NODELABEL(ripple_cdc)
#else
#define RIPPLE_UART_NODE  DT_NODELABEL(uart2)
#endif
#define RIPPLE_TX_MAX     96 /* longest line sent to the controller, incl. '\n' */
#define RIPPLE_RX_QUEUE   8  /* complete lines waiting for the state machine */

struct link_line {
	char text[RIPPLE_LINK_LINE_MAX];
};

static const struct device *const uart_dev = DEVICE_DT_GET(RIPPLE_UART_NODE);

K_MSGQ_DEFINE(rx_lines, sizeof(struct link_line), RIPPLE_RX_QUEUE, 4);
K_MUTEX_DEFINE(tx_lock);

/* Line being assembled. Only touched from the UART callback. */
static struct link_line rx_partial;
static size_t rx_len;
static bool rx_overflow;

static void rx_byte(uint8_t c)
{
	if (c == '\r') {
		return;
	}

	if (c == '\n') {
		if (!rx_overflow && rx_len > 0) {
			rx_partial.text[rx_len] = '\0';
			/* Queue full: drop the line; the controller times out and retries. */
			(void)k_msgq_put(&rx_lines, &rx_partial, K_NO_WAIT);
		}
		rx_len = 0;
		rx_overflow = false;
		return;
	}

	if (rx_len < RIPPLE_LINK_LINE_MAX - 1) {
		rx_partial.text[rx_len++] = (char)c;
	} else {
		rx_overflow = true; /* too long: discard the whole line */
	}
}

/* Runs in interrupt context for uart2 and in the CDC ACM workqueue for USB. */
static void uart_isr(const struct device *dev, void *user_data)
{
	uint8_t c;

	ARG_UNUSED(user_data);

	if (!uart_irq_update(dev)) {
		return;
	}

	if (!uart_irq_rx_ready(dev)) {
		return;
	}

	while (uart_fifo_read(dev, &c, 1) == 1) {
		rx_byte(c);
	}
}

int ripple_link_init(void)
{
	int ret;

	if (!device_is_ready(uart_dev)) {
		LOG_ERR("Serial port for the Ripple link is not ready");
		return -ENODEV;
	}

	ret = uart_irq_callback_user_data_set(uart_dev, uart_isr, NULL);
	if (ret) {
		LOG_ERR("UART interrupt setup failed: %d", ret);
		return ret;
	}

	uart_irq_rx_enable(uart_dev);
	LOG_INF("Ripple link ready on %s", uart_dev->name);
	return 0;
}

bool ripple_link_get_line(char *buf, size_t size, k_timeout_t timeout)
{
	struct link_line line;

	if (k_msgq_get(&rx_lines, &line, timeout) != 0) {
		return false;
	}

	strncpy(buf, line.text, size - 1);
	buf[size - 1] = '\0';
	return true;
}

/* On USB, bytes sent while no PC program has the port open are dropped by the CDC ACM
 * driver (it never blocks), so the state machine keeps running with nothing attached.
 */
void ripple_link_printf(const char *fmt, ...)
{
	char out[RIPPLE_TX_MAX];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintk(out, sizeof(out) - 1, fmt, ap);
	va_end(ap);

	if (n < 0) {
		return;
	}
	if (n > (int)sizeof(out) - 2) {
		n = sizeof(out) - 2; /* truncated */
	}
	out[n++] = '\n';

	k_mutex_lock(&tx_lock, K_FOREVER);
	for (int i = 0; i < n; i++) {
		uart_poll_out(uart_dev, out[i]);
	}
	k_mutex_unlock(&tx_lock);

	LOG_DBG("-> %.*s", n - 1, out);
}