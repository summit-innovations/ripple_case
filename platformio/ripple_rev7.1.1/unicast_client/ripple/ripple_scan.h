#pragma once
/*
 * ripple_scan: finds LE Audio devices for the "Poll for devices" state.
 *
 * Runs an active scan and keeps a small table of connectable devices that
 * advertise an LE Audio service (ASCS, PACS, CAS or HAS). The state machine
 * drains new or renamed entries with ripple_scan_take_report() and sends them
 * to the ESP32 ("collect data into a buffer, send buffer over UART").
 */
#include <stdbool.h>
#include <stdint.h>
#include <zephyr/bluetooth/addr.h>

#define RIPPLE_NAME_MAX 20 /* bytes; same limit as the phone app */

struct ripple_dev {
	bt_addr_le_t addr;
	int8_t rssi;
	char name[RIPPLE_NAME_MAX + 1];
};

/* Clear the device table and start scanning. */
int ripple_scan_start(void);

/* Stop scanning. The table is kept so a device can still be looked up. */
int ripple_scan_stop(void);

bool ripple_scan_is_running(void);

/* Next device that is new or got a new name since it was last reported. */
bool ripple_scan_take_report(struct ripple_dev *out);

/* Look up a device from the current table (for its name and RSSI). */
bool ripple_scan_lookup(const bt_addr_le_t *addr, struct ripple_dev *out);
