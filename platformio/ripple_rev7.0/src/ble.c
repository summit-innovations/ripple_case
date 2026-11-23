#include "ble.h"

#define BLE_DEFAULT_ADDRESS 0
#define BLE_NUM_SERVICES 1
#define NUS_UUID(x) BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, \
                                     0x93, 0xf3, 0xa3, 0xb5, (x), 0x00, 0x40, 0x6e)

static const char* TAG = "ble";

typedef enum {INIT, ADVERTISE, CONNECT, WRITE, READ} BLE_STATES;

static BLE_STATES current_state;
static bool nimble_synced = false;

// Define UUIDs for the service
static const ble_uuid128_t svc_uuid = NUS_UUID(0x01);
static const ble_uuid128_t rx_uuid  = NUS_UUID(0x02);
static const ble_uuid128_t tx_uuid  = NUS_UUID(0x03);

static uint16_t s_tx_handle;   // NimBLE fills this in; you use it to notify on TX
static uint8_t s_own_addr_type;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static volatile uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;   // NONE = not connected


// Defining the characteristics for the service
static const struct ble_gatt_chr_def echo_chrs[] = 
{
    { // Defining the RX service
        .uuid = &rx_uuid.u,
        .access_cb = echo_chr_access,
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP
    },
    {
        .uuid = &tx_uuid.u,
        .access_cb = echo_chr_access,
        .flags      = BLE_GATT_CHR_F_NOTIFY,
        .val_handle = &s_tx_handle
    },
    {0}
};

// Define the services to be used (only one in this case)
static const struct ble_gatt_svc_def echo_svcs[] = 
{
    {
        .type            = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid            = &svc_uuid.u,
        .characteristics = echo_chrs
    },
    { 0 }
};

// Shared with the NimBLE callback: only touch under s_lock
static uint8_t rx_buffer[BLE_MESSAGE_LEN];
static uint16_t rx_len;
static volatile bool s_rx_ready = false;

// State machine's copy of the received message (+1 for the '\0')
static uint8_t msg_buffer[BLE_MESSAGE_LEN + 1];
static uint16_t msg_len;

// Reply built in READ, sent in WRITE (write_len > 0 means "reply waiting")
static volatile bool s_tx_ready = false;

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

int echo_chr_access(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg) {
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {           // only Command is writable
        uint8_t  buf[BLE_MESSAGE_LEN];                     // local scratch copy
        uint16_t len = 0;
        if (OS_MBUF_PKTLEN(ctxt->om) > BLE_MESSAGE_LEN) {
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }
        else if (ble_hs_mbuf_to_flat(ctxt->om, buf, BLE_MESSAGE_LEN, &len) != 0) {
            return BLE_ATT_ERR_UNLIKELY;
        }
        taskENTER_CRITICAL(&s_lock);
        memcpy(rx_buffer, buf, len);
        rx_len   = len;
        s_rx_ready = true;
        taskEXIT_CRITICAL(&s_lock);
    }
    return 0;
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

// Configure the BLE
esp_err_t ble_init(void) {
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
    int gatt_error = ble_gatts_count_cfg(echo_svcs);
    if (gatt_error == 0) {
        gatt_error = ble_gatts_add_svcs(echo_svcs);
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
            s_rx_ready = false;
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
            // Write the data to the other device (call the function)
            ESP_LOGI(TAG, "Response from write: %d", ble_write(s_tx_handle, s_conn_handle, msg_buffer, msg_len));
            break;
        case READ:
            // Read the data from the device (call the function)
            if (echo_take_message(msg_buffer, &msg_len)) {
                msg_buffer[msg_len] = '\0';                    // safe: buffer is LEN + 1
                ESP_LOGI(TAG, "Message received from phone: %s", msg_buffer);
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