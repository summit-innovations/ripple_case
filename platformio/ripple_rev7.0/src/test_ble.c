// #include "test_ble.h"
 
// static const char *TAG = "ble";
 
// #define BLE_TICK_MS        100
// #define BLE_TASK_STACK     4096      // bytes
// #define BLE_TASK_PRIO      5
// #define BLE_MAX_PAYLOAD    32
// #define BLE_DEVICE_NAME    "Ripple"  // <= 8 chars so it fits in the advertisement
// #define PROTO_VERSION      0x01
 
// typedef enum {INIT, ADVERTISE, CONNECT, WRITE, READ} BLE_STATES;
 
// static BLE_STATES current_state;
 
// // ---------------------------------------------------------------------------
// // Shared data
// // NimBLE callbacks run in the NimBLE host task; ble_tick() runs in our task.
// // The S3 has two cores, so anything both touch is guarded by a spinlock.
// // ---------------------------------------------------------------------------
// static portMUX_TYPE      s_lock = portMUX_INITIALIZER_UNLOCKED;
// static volatile bool     s_synced;                                  // host ready to advertise
// static volatile uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;   // NONE = not connected
// static uint8_t           s_own_addr_type;
 
// static uint8_t s_rx_buf[BLE_MAX_PAYLOAD];   // filled by the write callback
// static size_t  s_rx_len;
// static bool    s_rx_ready;
 
// static uint8_t s_msg[BLE_MAX_PAYLOAD];      // copy used by the state machine (READ)
// static size_t  s_msg_len;
// static uint8_t s_tx_buf[BLE_MAX_PAYLOAD];   // reply waiting to be sent (WRITE)
// static size_t  s_tx_len;
 
// static uint16_t s_status_vh, s_devices_vh, s_result_vh;   // filled at GATT registration
 
// // Status per GATT spec: idle, no hearing device, rssi unknown (127), no error, no name
// static const uint8_t IDLE_STATUS[12] = {
//     PROTO_VERSION, 0x00, 0, 0, 0, 0, 0, 0, 0x00, 0x7F, 0x00, 0x00,
// };
 
// // ---------------------------------------------------------------------------
// // GATT service: 35d5000X-4882-4464-bc0e-3bc4654aacb1
// // NimBLE stores 128-bit UUIDs little-endian, so the bytes are reversed.
// // ---------------------------------------------------------------------------
// #define RIPPLE_UUID(x) BLE_UUID128_INIT(0xb1, 0xac, 0x4a, 0x65, 0xc4, 0x3b, 0x0e, 0xbc, 0x64, 0x44, 0x82, 0x48, (x), 0x00, 0xd5, 0x35)
// static const ble_uuid128_t svc_uuid     = RIPPLE_UUID(0x01);
// static const ble_uuid128_t status_uuid  = RIPPLE_UUID(0x02);
// static const ble_uuid128_t devices_uuid = RIPPLE_UUID(0x03);
// static const ble_uuid128_t command_uuid = RIPPLE_UUID(0x04);
// static const ble_uuid128_t result_uuid  = RIPPLE_UUID(0x05);
 
// static int chr_access(uint16_t conn, uint16_t attr,
//                       struct ble_gatt_access_ctxt *ctxt, void *arg);
 
// static const struct ble_gatt_svc_def gatt_svcs[] = {
//     {
//         .type = BLE_GATT_SVC_TYPE_PRIMARY,
//         .uuid = &svc_uuid.u,
//         .characteristics = (struct ble_gatt_chr_def[]) {
//             { .uuid = &status_uuid.u,  .access_cb = chr_access,
//               .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY, .val_handle = &s_status_vh },
//             { .uuid = &devices_uuid.u, .access_cb = chr_access,
//               .flags = BLE_GATT_CHR_F_NOTIFY, .val_handle = &s_devices_vh },
//             { .uuid = &command_uuid.u, .access_cb = chr_access,
//               .flags = BLE_GATT_CHR_F_WRITE },     // write WITH response
//             { .uuid = &result_uuid.u,  .access_cb = chr_access,
//               .flags = BLE_GATT_CHR_F_NOTIFY, .val_handle = &s_result_vh },
//             { 0 }
//         },
//     },
//     { 0 }
// };
 
// // ---------------------------------------------------------------------------
// // Send messages
// // ---------------------------------------------------------------------------
// static int ble_notify(uint16_t val_handle, const uint8_t *data, size_t len)
// {
//     uint16_t conn = s_conn_handle;
//     if (conn == BLE_HS_CONN_HANDLE_NONE) {
//         return BLE_HS_ENOTCONN;
//     }
//     struct os_mbuf *om = ble_hs_mbuf_from_flat(data, len);
//     if (om == NULL) {
//         return BLE_HS_ENOMEM;
//     }
//     return ble_gatts_notify_custom(conn, val_handle, om);
// }
 
// // Sends a message to the phone as a Result notification.
// static int ble_send(const uint8_t *data, size_t len)
// {
//     int rc = ble_notify(s_result_vh, data, len);
//     if (rc != 0) {
//         ESP_LOGW(TAG, "send failed, rc=%d", rc);
//     }
//     return rc;
// }
 
// // ---------------------------------------------------------------------------
// // Receive messages
// // ---------------------------------------------------------------------------
 
// // NimBLE calls this when the phone reads Status or writes Command.
// // It only copies data; the state machine does the work in READ.
// static int chr_access(uint16_t conn, uint16_t attr,
//                       struct ble_gatt_access_ctxt *ctxt, void *arg)
// {
//     uint8_t  buf[BLE_MAX_PAYLOAD];
//     uint16_t len = 0;
 
//     switch (ctxt->op) {
//     case BLE_GATT_ACCESS_OP_READ_CHR:            // only Status is readable
//         return os_mbuf_append(ctxt->om, IDLE_STATUS, sizeof IDLE_STATUS) == 0
//                    ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
 
//     case BLE_GATT_ACCESS_OP_WRITE_CHR:           // only Command is writable
//         if (OS_MBUF_PKTLEN(ctxt->om) > sizeof buf) {
//             return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
//         }
//         if (ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof buf, &len) != 0) {
//             return BLE_ATT_ERR_UNLIKELY;
//         }
//         taskENTER_CRITICAL(&s_lock);
//         memcpy(s_rx_buf, buf, len);
//         s_rx_len   = len;
//         s_rx_ready = true;
//         taskEXIT_CRITICAL(&s_lock);
//         return 0;
 
//     default:
//         return BLE_ATT_ERR_UNLIKELY;
//     }
// }
 
// static bool ble_rx_pending(void)
// {
//     return s_rx_ready;
// }
 
// // Copies the last received message into buf. Returns false if there was none.
// static bool ble_receive(uint8_t *buf, size_t *len)
// {
//     bool got = false;
//     taskENTER_CRITICAL(&s_lock);
//     if (s_rx_ready) {
//         memcpy(buf, s_rx_buf, s_rx_len);
//         *len = s_rx_len;
//         s_rx_ready = false;
//         got = true;
//     }
//     taskEXIT_CRITICAL(&s_lock);
//     return got;
// }
 
// // Test handling: check the header and queue a Result reply for WRITE.
// static void handle_message(const uint8_t *msg, size_t len)
// {
//     ESP_LOG_BUFFER_HEX(TAG, msg, len);
 
//     if (len < 3) {
//         ESP_LOGW(TAG, "message too short (%u bytes), ignored", (unsigned)len);
//         return;
//     }
 
//     uint8_t seq  = msg[1];
//     uint8_t op   = msg[2];
//     uint8_t code = 0;                                  // 0 = OK
//     if (msg[0] != PROTO_VERSION)      code = 7;        // unsupported version
//     else if (op < 0x01 || op > 0x05)  code = 1;        // unknown opcode
 
//     s_tx_buf[0] = PROTO_VERSION;
//     s_tx_buf[1] = seq;
//     s_tx_buf[2] = op;
//     s_tx_buf[3] = code;
//     s_tx_len = 4;
 
//     if (code == 0 && op == 0x05) {                     // GET_STATUS: push Status too
//         ble_notify(s_status_vh, IDLE_STATUS, sizeof IDLE_STATUS);
//     }
// }
 
// // ---------------------------------------------------------------------------
// // Connections (NimBLE GAP events)
// // ---------------------------------------------------------------------------
// static bool ble_is_connected(void)
// {
//     return s_conn_handle != BLE_HS_CONN_HANDLE_NONE;
// }
 
// static int gap_event(struct ble_gap_event *e, void *arg)
// {
//     switch (e->type) {
//     case BLE_GAP_EVENT_CONNECT:
//         if (e->connect.status == 0) {
//             s_conn_handle = e->connect.conn_handle;
//             ESP_LOGI(TAG, "phone connected");
//         } else {
//             ESP_LOGW(TAG, "connect failed, status %d", e->connect.status);
//         }
//         break;
 
//     case BLE_GAP_EVENT_DISCONNECT:
//         // Only record it; the state machine sees this and goes back to ADVERTISE
//         s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
//         ESP_LOGI(TAG, "phone disconnected, reason 0x%x", e->disconnect.reason);
//         break;
 
//     case BLE_GAP_EVENT_MTU:
//         ESP_LOGI(TAG, "MTU = %d", e->mtu.value);
//         break;
//     }
//     return 0;
// }
 
// // ---------------------------------------------------------------------------
// // Advertise itself
// // Safe to call every tick: does nothing until the host is ready or while
// // already advertising.
// // ---------------------------------------------------------------------------
// static void ble_advertise(void)
// {
//     if (!s_synced || ble_gap_adv_active()) {
//         return;
//     }
 
//     struct ble_hs_adv_fields f = {0};
//     f.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
//     f.uuids128 = &svc_uuid;
//     f.num_uuids128 = 1;
//     f.uuids128_is_complete = 1;
//     f.name = (const uint8_t *)BLE_DEVICE_NAME;
//     f.name_len = strlen(BLE_DEVICE_NAME);
//     f.name_is_complete = 1;
 
//     int rc = ble_gap_adv_set_fields(&f);
//     if (rc != 0) {
//         ESP_LOGE(TAG, "adv set fields failed, rc=%d", rc);
//         return;
//     }
 
//     struct ble_gap_adv_params p = {
//         .conn_mode = BLE_GAP_CONN_MODE_UND,   // connectable
//         .disc_mode = BLE_GAP_DISC_MODE_GEN,   // discoverable
//     };
//     rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &p, gap_event, NULL);
//     if (rc != 0) {
//         ESP_LOGE(TAG, "adv start failed, rc=%d", rc);
//         return;
//     }
//     ESP_LOGI(TAG, "advertising as \"%s\"", BLE_DEVICE_NAME);
// }
 
// // ---------------------------------------------------------------------------
// // State machine
// // ---------------------------------------------------------------------------
// static const char *const STATE_NAMES[] = {"INIT", "ADVERTISE", "CONNECT", "WRITE", "READ"};
 
// static void ble_tick(void)     // called only by ble_task, so private
// {
//     BLE_STATES prev = current_state;
 
//     // Transitions
//     switch (current_state) {
//         case INIT:
//             current_state = ADVERTISE;
//             break;
//         case ADVERTISE:
//             if (ble_is_connected()) {           // phone connected
//                 current_state = CONNECT;
//             }
//             break;
//         case CONNECT:
//             if (!ble_is_connected()) {          // phone disconnected
//                 s_tx_len = 0;                   // drop unsent reply
//                 current_state = ADVERTISE;
//             } else if (ble_rx_pending()) {      // data received
//                 current_state = READ;
//             } else if (s_tx_len > 0) {          // data to write
//                 current_state = WRITE;
//             }
//             break;
//         case WRITE:
//             current_state = CONNECT;
//             break;
//         case READ:
//             current_state = CONNECT;
//             break;
//         default:
//             current_state = ADVERTISE;
//     }
 
//     if (current_state != prev) {
//         ESP_LOGI(TAG, "%s -> %s", STATE_NAMES[prev], STATE_NAMES[current_state]);
//     }
 
//     // Actions
//     switch (current_state) {
//         case INIT:
//             break;
//         case ADVERTISE:
//             ble_advertise();
//             break;
//         case CONNECT:
//             break;
//         case WRITE:
//             ble_send(s_tx_buf, s_tx_len);
//             s_tx_len = 0;
//             break;
//         case READ:
//             if (ble_receive(s_msg, &s_msg_len)) {
//                 handle_message(s_msg, s_msg_len);
//             }
//             break;
//         default:
//             break;
//     }
// }
 
// // ---------------------------------------------------------------------------
// // Configure the BLE
// // ---------------------------------------------------------------------------
// static void on_sync(void)
// {
//     ble_hs_util_ensure_addr(0);
//     ble_hs_id_infer_auto(0, &s_own_addr_type);
//     s_synced = true;            // ble_advertise() can now start advertising
// }
 
// static void on_reset(int reason)
// {
//     s_synced = false;
//     ESP_LOGW(TAG, "NimBLE host reset, reason=%d", reason);
// }
 
// static void nimble_host_task(void *param)
// {
//     nimble_port_run();          // returns only if nimble_port_stop() is called
//     nimble_port_freertos_deinit();
// }
 
// static void ble_task(void *arg)
// {
//     TickType_t last_wake = xTaskGetTickCount();
//     for (;;) {
//         ble_tick();
//         vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(BLE_TICK_MS));
//     }
// }
 
// void ble_init(void)
// {
//     current_state = INIT;       // set before the task starts running
 
//     // NVS is required by the BLE stack
//     esp_err_t err = nvs_flash_init();
//     if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
//         ESP_ERROR_CHECK(nvs_flash_erase());
//         err = nvs_flash_init();
//     }
//     ESP_ERROR_CHECK(err);
 
//     // NimBLE stack + Ripple service
//     ESP_ERROR_CHECK(nimble_port_init());
//     ble_hs_cfg.sync_cb  = on_sync;
//     ble_hs_cfg.reset_cb = on_reset;
//     ble_svc_gap_init();
//     ble_svc_gatt_init();
//     int rc = ble_gatts_count_cfg(gatt_svcs);
//     if (rc == 0) {
//         rc = ble_gatts_add_svcs(gatt_svcs);
//     }
//     if (rc != 0) {
//         ESP_LOGE(TAG, "GATT registration failed, rc=%d", rc);
//         return;
//     }
//     ble_svc_gap_device_name_set(BLE_DEVICE_NAME);
//     nimble_port_freertos_init(nimble_host_task);
 
//     // State machine task
//     if (xTaskCreate(ble_task, "ble_sm", BLE_TASK_STACK, NULL, BLE_TASK_PRIO, NULL) != pdPASS) {
//         ESP_LOGE(TAG, "task create failed");
//         return;
//     }
//     ESP_LOGI(TAG, "init done (tick %d ms)", BLE_TICK_MS);
// }