#include "test_ble.h"

#define BLE_DEFAULT_ADDRESS 0
#define BLE_NUM_SERVICES 1
#define BLE_PROTO_VERSION 0x01

#define OP_START_SCAN          0x01
#define OP_STOP_SCAN           0x02
#define OP_CONNECT             0x03
#define OP_DISCONNECT          0x04
#define OP_GET_STATUS          0x05

#define RES_OK                 0
#define RES_UNKNOWN_OP         1
#define RES_BAD_ARGS           2
#define RES_BUSY               3
#define RES_NRF_TIMEOUT        4
#define RES_NRF_ERROR          5
#define RES_NOT_CONNECTED      6
#define RES_BAD_VERSION        7

#define LINK_IDLE              0
#define RSSI_UNKNOWN           127
#define HD_NAME_MAX            20
#define STATUS_MAX_LEN         (12 + HD_NAME_MAX)
#define DEVICES_MAX_LEN        (11 + HD_NAME_MAX)
#define DEVICES_FLAG_SCAN_DONE 0x01

// 35d5XXXX-4882-4464-bc0e-3bc4654aacb1, bytes reversed for NimBLE
#define RIPPLE_UUID(x) BLE_UUID128_INIT(0xb1, 0xac, 0x4a, 0x65, 0xc4, 0x3b, 0x0e, 0xbc, \
                                        0x64, 0x44, 0x82, 0x48, (x), 0x00, 0xd5, 0x35)

static const char* TAG = "ble";

typedef enum {INIT, ADVERTISE, CONNECT, WRITE, READ} BLE_STATES;

static BLE_STATES current_state;
static bool nimble_synced = false;

// Define UUIDs for the service
static const ble_uuid128_t svc_uuid     = RIPPLE_UUID(0x01);
static const ble_uuid128_t status_uuid  = RIPPLE_UUID(0x02);
static const ble_uuid128_t devices_uuid = RIPPLE_UUID(0x03);
static const ble_uuid128_t command_uuid = RIPPLE_UUID(0x04);
static const ble_uuid128_t result_uuid  = RIPPLE_UUID(0x05);

static uint16_t s_status_handle;    // replaces s_tx_handle
static uint16_t s_devices_handle;
static uint16_t s_result_handle;

static uint8_t s_own_addr_type;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static volatile uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;   // NONE = not connected


// Defining the characteristics for the service
// static const struct ble_gatt_chr_def echo_chrs[] =
// {
//     { // Defining the RX service
//         .uuid = &rx_uuid.u,
//         .access_cb = echo_chr_access,
//         .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP
//     },
//     {
//         .uuid = &tx_uuid.u,
//         .access_cb = echo_chr_access,
//         .flags      = BLE_GATT_CHR_F_NOTIFY,
//         .val_handle = &s_tx_handle
//     },
//     {0}
// };

// // Define the services to be used (only one in this case)
// static const struct ble_gatt_svc_def echo_svcs[] =
// {
//     {
//         .type            = BLE_GATT_SVC_TYPE_PRIMARY,
//         .uuid            = &svc_uuid.u,
//         .characteristics = echo_chrs
//     },
//     { 0 }
// };

// Access callbacks are defined further down; the table below needs them declared first
static int status_access(uint16_t conn_handle, uint16_t attr_handle,
                         struct ble_gatt_access_ctxt *ctxt, void *arg);
static int command_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg);
static int notify_only_access(uint16_t conn_handle, uint16_t attr_handle,
                              struct ble_gatt_access_ctxt *ctxt, void *arg);

static const struct ble_gatt_chr_def ripple_chrs[] =
{
    { .uuid = &status_uuid.u,  .access_cb = status_access,
      .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY, .val_handle = &s_status_handle },
    { .uuid = &devices_uuid.u, .access_cb = notify_only_access,
      .flags = BLE_GATT_CHR_F_NOTIFY,                       .val_handle = &s_devices_handle },
    { .uuid = &command_uuid.u, .access_cb = command_access,
      .flags = BLE_GATT_CHR_F_WRITE },
    { .uuid = &result_uuid.u,  .access_cb = notify_only_access,
      .flags = BLE_GATT_CHR_F_NOTIFY,                       .val_handle = &s_result_handle },
    { 0 }
};

static const struct ble_gatt_svc_def ripple_svcs[] =
{
    { .type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &svc_uuid.u, .characteristics = ripple_chrs },
    { 0 }
};

// Shared with the NimBLE callback: only touch under s_lock
static uint8_t rx_buffer[BLE_MESSAGE_LEN];
static uint16_t rx_len;
static volatile bool s_rx_ready = false;

// State machine's copy of the received message (+1 for the '\0')
static uint8_t msg_buffer[BLE_MESSAGE_LEN + 1];
static uint16_t msg_len;

// Set in READ after a command is processed, cleared after WRITE sends the notifications
static volatile bool s_tx_ready = false;

typedef struct {
    uint8_t link_state;
    uint8_t addr[6];          // LSB first, all zeros = none
    uint8_t addr_type;
    int8_t  rssi;
    uint8_t error_code;
    uint8_t name_len;         // keep <= HD_NAME_MAX when you set it
    uint8_t name[HD_NAME_MAX];
} ripple_status_t;

static ripple_status_t s_status = { .link_state = LINK_IDLE, .rssi = RSSI_UNKNOWN };

// Only touched by the state machine task (READ fills, WRITE sends)
static uint8_t  result_buf[4];
static bool     result_pending;
static uint8_t  devices_buf[DEVICES_MAX_LEN];
static uint16_t devices_len;
static bool     status_pending;

// Copies the cache under the lock, encodes outside it. out must hold STATUS_MAX_LEN.
static uint16_t build_status(uint8_t *out)
{
    ripple_status_t st;
    taskENTER_CRITICAL(&s_lock);
    st = s_status;
    taskEXIT_CRITICAL(&s_lock);

    out[0]  = BLE_PROTO_VERSION;
    out[1]  = st.link_state;
    memcpy(&out[2], st.addr, 6);
    out[8]  = st.addr_type;
    out[9]  = (uint8_t)st.rssi;
    out[10] = st.error_code;
    out[11] = st.name_len;
    memcpy(&out[12], st.name, st.name_len);
    return 12 + st.name_len;
}

// Define Advertisement params
static struct ble_hs_adv_fields adv_fields = {
    .flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP,
    .uuids128 = &svc_uuid,
    .num_uuids128 = BLE_NUM_SERVICES,
    .uuids128_is_complete = 1,
    .name = (const uint8_t *)BLE_DEVICE_NAME,
    .name_is_complete = 1
};

// Define Connection params
static struct ble_gap_adv_params adv_params = {
    .conn_mode = BLE_GAP_CONN_MODE_UND,   // connectable
    .disc_mode = BLE_GAP_DISC_MODE_GEN,   // discoverable
};


static void ble_sync(void)
{
    ble_hs_util_ensure_addr(BLE_DEFAULT_ADDRESS);
    ble_hs_id_infer_auto(0, &s_own_addr_type);
    nimble_synced = true;            // ble_advertise() can now start advertising
}

static void ble_reset(int error_code)
{
    nimble_synced = false;
    ESP_LOGW(TAG, "NimBLE host reset, error_code=%d", error_code);
}

// The task for the BLE state machine. It will tick every 100 ms
static void ble_sm(void* arg) {
    TickType_t last_wake = xTaskGetTickCount();
    while(1) {
        ble_tick();
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(BLE_PERIOD_MS));
    }
}

// The task for the NimBLE stack
static void nimble_host_task(void *arg)
{
    nimble_port_run();          // returns only if nimble_port_stop() is called
    nimble_port_freertos_deinit();
}

// int echo_chr_access(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg) {
//     if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {           // only Command is writable
//         uint8_t  buf[BLE_MESSAGE_LEN];                     // local scratch copy
//         uint16_t len = 0;
//         if (OS_MBUF_PKTLEN(ctxt->om) > BLE_MESSAGE_LEN) {
//             return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
//         }
//         else if (ble_hs_mbuf_to_flat(ctxt->om, buf, BLE_MESSAGE_LEN, &len) != 0) {
//             return BLE_ATT_ERR_UNLIKELY;
//         }
//         taskENTER_CRITICAL(&s_lock);
//         memcpy(rx_buffer, buf, len);
//         rx_len   = len;
//         s_rx_ready = true;
//         taskEXIT_CRITICAL(&s_lock);
//     }
//     return 0;
// }

static int status_access(uint16_t conn_handle, uint16_t attr_handle,
                         struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    uint8_t  buf[STATUS_MAX_LEN];
    uint16_t len = build_status(buf);
    return (os_mbuf_append(ctxt->om, buf, len) == 0) ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int command_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    uint16_t pkt_len = OS_MBUF_PKTLEN(ctxt->om);
    if (pkt_len < 3 || pkt_len > BLE_MESSAGE_LEN) {      // need version + seq + opcode
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    uint8_t  buf[BLE_MESSAGE_LEN];
    uint16_t len = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof buf, &len) != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    taskENTER_CRITICAL(&s_lock);
    memcpy(rx_buffer, buf, len);
    rx_len     = len;
    s_rx_ready = true;
    taskEXIT_CRITICAL(&s_lock);
    return 0;
}

// Devices and Result are notify-only; NimBLE still requires a non-NULL access_cb
static int notify_only_access(uint16_t conn_handle, uint16_t attr_handle,
                              struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    return BLE_ATT_ERR_UNLIKELY;
}

static bool echo_take_message(uint8_t *buf, uint16_t *len)
{
    bool got = false;
    taskENTER_CRITICAL(&s_lock);
    if (s_rx_ready) {
        memcpy(buf, rx_buffer, rx_len);
        *len       = rx_len;
        s_rx_ready = false;
        got        = true;
    }
    taskEXIT_CRITICAL(&s_lock);
    return got;
}

int gap_event(struct ble_gap_event *e, void *arg)
{
    switch (e->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (e->connect.status == 0) {
            s_conn_handle = e->connect.conn_handle;
            ESP_LOGI(TAG, "phone connected");
        } else {
            ESP_LOGW(TAG, "connect failed, status %d", e->connect.status);
        }
        break;

    case BLE_GAP_EVENT_DISCONNECT:
        // Only record it; the state machine sees this and goes back to ADVERTISE
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        ESP_LOGI(TAG, "phone disconnected, reason 0x%x", e->disconnect.reason);
        break;

    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "MTU = %d", e->mtu.value);
        break;
    }
    return 0;
}

static void process_command(const uint8_t *cmd, uint16_t len)
{
    uint8_t seq = cmd[1];
    uint8_t op  = cmd[2];
    uint8_t code;

    if (cmd[0] != BLE_PROTO_VERSION) {
        code = RES_BAD_VERSION;
    } else {
        switch (op) {
        case OP_START_SCAN:                        // args: duration_sec (u8)
            if (len != 4) { code = RES_BAD_ARGS; break; }
            // No nRF yet: report "scan finished, nothing found" immediately
            devices_buf[0]  = BLE_PROTO_VERSION;
            devices_buf[1]  = DEVICES_FLAG_SCAN_DONE;
            memset(&devices_buf[2], 0, 6);
            devices_buf[8]  = 0;
            devices_buf[9]  = (uint8_t)RSSI_UNKNOWN;
            devices_buf[10] = 0;
            devices_len = 11;
            code = RES_OK;
            break;
        case OP_STOP_SCAN:
            code = (len == 3) ? RES_OK : RES_BAD_ARGS;
            break;
        case OP_CONNECT:                           // args: addr (6) + addr_type (1)
            code = (len == 10) ? RES_NRF_TIMEOUT : RES_BAD_ARGS;   // TODO: forward to nRF
            break;
        case OP_DISCONNECT:
            code = (len == 3) ? RES_NOT_CONNECTED : RES_BAD_ARGS;  // TODO: forward to nRF
            break;
        case OP_GET_STATUS:
            if (len != 3) { code = RES_BAD_ARGS; break; }
            status_pending = true;
            code = RES_OK;
            break;
        default:
            code = RES_UNKNOWN_OP;
            break;
        }
    }

    result_buf[0] = BLE_PROTO_VERSION;
    result_buf[1] = seq;
    result_buf[2] = op;
    result_buf[3] = code;
    result_pending = true;
}

// Configure the BLE
esp_err_t test_ble_init(void) {
    current_state = INIT;
    // Set up BLE configurations
    // Initialize NVS for the BLE connection
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "NVS erase failed");
        err = nvs_flash_init();
    }
    ESP_RETURN_ON_ERROR(err, TAG, "NVS init failed");

    // Set up NimBLE port
    esp_err_t nimble_error = nimble_port_init();
    ESP_RETURN_ON_ERROR(nimble_error, TAG, "NimBLE port reported error: %s", esp_err_to_name(nimble_error));

    // Configure callback functions for syncing and resetting
    ble_hs_cfg.sync_cb  = ble_sync;
    ble_hs_cfg.reset_cb = ble_reset;

    // Set up GAP services
    ble_svc_gap_init();

    // Set up ESP32 S3 as GATT server
    ble_svc_gatt_init();

    // Set up GATT services
    int gatt_error = ble_gatts_count_cfg(ripple_svcs);
    if (gatt_error == 0) {
        gatt_error = ble_gatts_add_svcs(ripple_svcs);
        if (gatt_error) {
            ESP_LOGE(TAG, "GATT registration failed with code %d", gatt_error);
            return ESP_FAIL; // Generic code to use
        }
    }

    // Set Device name and Configure NimBLE
    ble_svc_gap_device_name_set(BLE_DEVICE_NAME);
    nimble_port_freertos_init(nimble_host_task);

    // Create task here using FreeRTOS
    xTaskCreate(ble_sm, "BLE Task", BLE_TASK_STACK, NULL, BLE_TASK_PRIORITY, NULL);
    return ESP_OK;
}

// Is BLE connected?
bool ble_is_connected(void) {
    return s_conn_handle != BLE_HS_CONN_HANDLE_NONE;
}

// Has a message been received and needs to be read to the LOG?
bool ble_is_read(void) {
    return s_rx_ready;
}

bool ble_is_write(void) {
    return s_tx_ready;
}

// Send messages
int ble_write(uint16_t tx_handle, uint16_t conn_handle, uint8_t* buffer, uint16_t buffer_len) {
    uint16_t conn = conn_handle;
    struct os_mbuf *om = ble_hs_mbuf_from_flat(buffer, buffer_len);
    return ble_gatts_notify_custom(conn, tx_handle, om);
}

// State machine
void ble_tick(void) {
    // Transitions
    switch(current_state) {
        case INIT:
            // Initialize the state, if anything is needed
            // Wait until the NimBLE has been synced, then begin to advertise
            if (nimble_synced) {
                current_state = ADVERTISE;
                ble_advertise();
            }
            break;
        case ADVERTISE:
            // If device requested connection, connect
            if (ble_is_connected()) {
                current_state = CONNECT;
            }
            break;
        case CONNECT:
            // If data is to be received, move to read
            if (ble_is_read()) {
                current_state = READ;
            }
            // If data is to be written, move to write
            if (ble_is_write()) {
                current_state = WRITE;
            }
            // If device was disconnected, move to advertise
            if (!ble_is_connected()) {
                // Drop anything queued for the old connection
                s_tx_ready     = false;
                result_pending = false;
                devices_len    = 0;
                status_pending = false;
                current_state = ADVERTISE;
                ble_advertise();
            }
            break;
        case WRITE:
            // Immediately go back to connect
            if (!ble_is_connected()) {
                current_state = ADVERTISE;
                ble_advertise();
            }
            s_tx_ready = false;
            current_state = CONNECT;
            break;
        case READ:
            // Immediately go back to connect
            if (!ble_is_connected()) {
                current_state = ADVERTISE;
                ble_advertise();
            }
            s_tx_ready = true;
            current_state = CONNECT;
            break;
        default:
            current_state = ADVERTISE;
            ble_advertise();
    }
    // Actions
    switch(current_state) {
        case INIT:
        // Do nothing, wait for sync
            break;
        case ADVERTISE:
            // Do nothing
            break;
        case CONNECT:
            // Do nothing
            break;
        case WRITE:
            // Send what READ queued: Result first (the app waits on it), then Devices, then Status
            if (result_pending) {
                int rc = ble_write(s_result_handle, s_conn_handle, result_buf, sizeof result_buf);
                if (rc != 0) {
                    ESP_LOGW(TAG, "Result notify failed, rc=%d", rc);
                }
                result_pending = false;
            }
            if (devices_len > 0) {
                int rc = ble_write(s_devices_handle, s_conn_handle, devices_buf, devices_len);
                if (rc != 0) {
                    ESP_LOGW(TAG, "Devices notify failed, rc=%d", rc);
                }
                devices_len = 0;
            }
            if (status_pending) {
                uint8_t  status_buf[STATUS_MAX_LEN];
                uint16_t status_len = build_status(status_buf);
                int rc = ble_write(s_status_handle, s_conn_handle, status_buf, status_len);
                if (rc != 0) {
                    ESP_LOGW(TAG, "Status notify failed, rc=%d", rc);
                }
                status_pending = false;
            }
            break;
        case READ:
            // Read the data from the device (call the function)
            // if (echo_take_message(msg_buffer, &msg_len)) {
            //     msg_buffer[msg_len] = '\0';                    // safe: buffer is LEN + 1
            //     ESP_LOGI(TAG, "Message received from phone: %s", msg_buffer);
            // }
            if (echo_take_message(msg_buffer, &msg_len)) {
                ESP_LOG_BUFFER_HEX(TAG, msg_buffer, msg_len);
                process_command(msg_buffer, msg_len);
            }
            break;
        default:
            current_state = ADVERTISE;
            ble_advertise();
    }

}

// Advertise itself
void ble_advertise(void) {
    // Describe the advertise content
    adv_fields.name_len = strlen(BLE_DEVICE_NAME);
    int rc = ble_gap_adv_set_fields(&adv_fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "adv set fields failed, rc=%d", rc);
        return;
    }
    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &adv_params, gap_event, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "adv start failed, rc=%d", rc);
        return;
    }
    ESP_LOGI(TAG, "advertising as \"%s\"", BLE_DEVICE_NAME);

}