#pragma once
/*
 * Ripple control state machine for the nRF5340 (LE Audio gateway).
 *
 *   start drivers,
 *   configure pins
 *        |
 *        v
 *     [INIT] --(READY to ESP32)--> [WAIT_ESP32] --SCAN--> [POLL] <-----------------+
 *                                       |                 |  ^ no device selected |
 *                                       +----CONNECT------+  |                     |
 *                                                         v  |                     |
 *                                                     [CONNECT] --unable--> [CONNECT_FAILED]
 *                                                         |  ^ while not connected (send message)
 *                                      connected (LE Audio stream up)
 *                                      Mealy: I2S clocks start -> Teensy capture,
 *                                             STATE streaming -> ESP32 starts the beam
 *                                                         v
 *                                                      [STREAM] --link lost / DISCONNECT--> [POLL]
 *
 *   [CONNECT] --every ear dropped on out-of-sync keys (bonds deleted)--> [WAIT_PAIRING]
 *   [WAIT_PAIRING]: scan up to 30 s, STATE 2 error 8 ("put it in pairing mode")
 *        --device seen at its own address--> [CONNECT] (fresh pairing)
 *        --30 s, nothing--> [CONNECT_FAILED] (STATE 5 error 8)
 *        --DISCONNECT--> [POLL]
 *
 * The ESP32-S3 drives it over UART (ripple_link). Pairing, service discovery,
 * codec setup and LC3 streaming stay in Nordic's unicast client; this module
 * only decides when to scan, what to connect to, and reports progress.
 */

/* Start the UART link and the state machine thread. Call once from main()
 * after Bluetooth and the audio system are initialized.
 */
int ripple_sm_init(void);

#include <stdbool.h>
#include <zephyr/bluetooth/addr.h>

/* True while ripple_sm is pairing again with a device that lost our bond, or after it
 * dropped our own bond with a device (key missing, or keys out of sync) until the next
 * pairing completes. Its server_store entry is kept in both cases, so main.c then
 * holds service discovery back until pairing completes (running GATT discovery during
 * key distribution stalls both, ending in an ATT timeout).
 */
bool ripple_sm_repairing(const bt_addr_le_t *addr);

/* Called by main.c when pairing completes for addr. */
void ripple_sm_repair_done(const bt_addr_le_t *addr);

struct bt_conn;

/* Called by bt_mgmt.c for every link the nRF creates, instead of plain
 * bt_conn_set_security(conn, BT_SECURITY_L2). Pairs from scratch every time rather than
 * encrypting with stored keys (the Galaxy Buds' copy goes stale, and a stale key ends in a
 * dead link plus "pairing mode needed"). Returns bt_conn_set_security()'s result.
 */
int ripple_sm_secure_new_link(struct bt_conn *conn);
