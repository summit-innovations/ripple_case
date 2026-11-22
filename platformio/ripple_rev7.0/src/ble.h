#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_check.h"
#include "nvs_flash.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "host/util/util.h"

#define BLE_PERIOD_MS 100
#define BLE_TASK_STACK 4096
#define BLE_TASK_PRIORITY 3
#define BLE_DEVICE_NAME "Ripple"

// Configure the BLE
esp_err_t ble_init(void);

// Used to read and write messages
int echo_chr_access(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg);

// State machine
void ble_tick(void);

