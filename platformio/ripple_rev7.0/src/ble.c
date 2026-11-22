#include "ble.h"

#define BLE_DEFAULT_ADDRESS 0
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

static const struct ble_gatt_svc_def echo_svcs[] = 
{
    {
        .type            = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid            = &svc_uuid.u,
        .characteristics = echo_chrs
    },
    { 0 }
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
    return 0;
}

// Configure the BLE
esp_err_t ble_init(void) {
    current_state = INIT;
    // Set up BLE configurations
    // Initialize NVS for the BLE connection
    esp_err_t nvs_error = nvs_flash_init();
    if (nvs_error == ESP_ERR_NVS_NO_FREE_PAGES || nvs_error == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        return nvs_error;
    }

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
    }
    else {
        ESP_LOGE(TAG, "GATT registration failed with code %d", gatt_error);
        return ESP_FAIL; // Generic code to use
    }
    
    // Set Device name and Configure NimBLE
    ble_svc_gap_device_name_set(BLE_DEVICE_NAME);
    nimble_port_freertos_init(nimble_host_task);

    // Create task here using FreeRTOS
    xTaskCreate(ble_sm, "BLE Task", BLE_TASK_STACK, NULL, BLE_TASK_PRIORITY, NULL);
    return ESP_OK;
}

// Send messages

// Receive messages

// Advertise itself

// State machine
void ble_tick(void) {
    // Transitions
    switch(current_state) {
        case INIT:
            // Initialize the state, if anything is needed
            // Wait until the NimBLE has been synced, then begin to advertise
            if (nimble_synced) {current_state = ADVERTISE;}
            break;
        case ADVERTISE:
            // If device requested connection, connect
            break;
        case CONNECT:
            // If data is to be received, move to read
            // If data is to be written, move to written
            // If device was disconnected, move to advertise
            break;
        case WRITE:
            // Immediately go back to connect
            current_state = CONNECT;
            break;
        case READ:
            // Immediately go back to connect
            current_state = CONNECT;
            break;
        default:
            current_state = ADVERTISE;
    }
    // Actions
    switch(current_state) {
        case INIT:
        // Do nothing, wait for sync
            break;
        case ADVERTISE:
            // Call advertise function
            break;
        case CONNECT:
            // Do nothing
            break;
        case WRITE:
            // Write the data to the other device (call the function)
            break;
        case READ:
            // Reda the data from the device (call the function)
            break;
        default:
            current_state = ADVERTISE;
    }

}