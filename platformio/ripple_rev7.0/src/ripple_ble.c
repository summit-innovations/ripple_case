#include "ripple_ble.h"

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

static const char *TAG = "ripple_ble";

#define RBLE_DEVICE_NAME   "Ripple"
#define RBLE_VERSION       0x01
#define RBLE_PAYLOAD_MAX   32
#define RBLE_CMD_QUEUE_LEN 8

// 35d5000X-4882-4464-bc0e-3bc4654aacb1, bytes reversed for NimBLE
#define RIPPLE_UUID(x) BLE_UUID128_INIT(0xb1, 0xac, 0x4a, 0x65, 0xc4, 0x3b, 0x0e, 0xbc, \
                                        0x64, 0x44, 0x82, 0x48, (x), 0x00, 0xd5, 0x35)

static const ble_uuid128_t s_svc_uuid = RIPPLE_UUID(0x01);
static const ble_uuid128_t s_status_uuid = RIPPLE_UUID(0x02);
static const ble_uuid128_t s_devices_uuid = RIPPLE_UUID(0x03);
static const ble_uuid128_t s_command_uuid = RIPPLE_UUID(0x04);
static const ble_uuid128_t s_result_uuid = RIPPLE_UUID(0x05);

typedef struct {
    uint8_t len;
    uint8_t data[RBLE_PAYLOAD_MAX];
} raw_cmd_t;

static uint16_t s_status_handle;
static uint16_t s_devices_handle;
static uint16_t s_command_handle;
static uint16_t s_result_handle;

static volatile bool s_synced;
static volatile uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static volatile bool s_sub_status, s_sub_devices, s_sub_result;
static uint8_t s_own_addr_type;

static QueueHandle_t s_cmd_q;
static portMUX_TYPE s_status_lock = portMUX_INITIALIZER_UNLOCKED;
static uint8_t s_status_buf[RBLE_PAYLOAD_MAX];
static uint8_t s_status_len;

static int gap_event(struct ble_gap_event *event, void *arg);

// ---------------------------------------------------------------- Encoding --
static uint8_t name_put(uint8_t *out, const char *name)
{
    size_t n = strnlen(name, RBLE_NAME_MAX);
    memcpy(out, name, n);
    return (uint8_t)n;
}

static uint8_t status_encode(const rble_status_t *st, uint8_t *b)
{
    b[0] = RBLE_VERSION;
    b[1] = st->link_state;
    memcpy(&b[2], st->addr, 6);
    b[8] = st->addr_type;
    b[9] = (uint8_t)st->rssi;
    b[10] = st->error_code;
    b[11] = name_put(&b[12], st->name);
    return (uint8_t)(12 + b[11]);
}

static void notify(uint16_t handle, bool subscribed, const uint8_t *data, uint8_t len)
{
    uint16_t conn = s_conn_handle;

    if (conn == BLE_HS_CONN_HANDLE_NONE || !subscribed) {
        return;
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, len);
    if (om == NULL) {
        ESP_LOGW(TAG, "No mbuf for notify");
        return;
    }
    int rc = ble_gatts_notify_custom(conn, handle, om);   // consumes om
    if (rc != 0) {
        ESP_LOGW(TAG, "Notify failed: %d", rc);
    }
}

// ------------------------------------------------------------------- GATT --
static int chr_access(uint16_t conn_handle, uint16_t attr_handle,
                      struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)arg;

    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR && attr_handle == s_status_handle) {
        uint8_t buf[RBLE_PAYLOAD_MAX];
        uint8_t len;

        taskENTER_CRITICAL(&s_status_lock);
        len = s_status_len;
        memcpy(buf, s_status_buf, len);
        taskEXIT_CRITICAL(&s_status_lock);

        return os_mbuf_append(ctxt->om, buf, len) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }

    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR && attr_handle == s_command_handle) {
        raw_cmd_t raw;
        uint16_t len = 0;
        uint16_t pkt = OS_MBUF_PKTLEN(ctxt->om);

        if (pkt < 3 || pkt > RBLE_PAYLOAD_MAX) {
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }
        if (ble_hs_mbuf_to_flat(ctxt->om, raw.data, sizeof(raw.data), &len) != 0) {
            return BLE_ATT_ERR_UNLIKELY;
        }
        raw.len = (uint8_t)len;
        if (xQueueSend(s_cmd_q, &raw, 0) != pdTRUE) {
            return BLE_ATT_ERR_INSUFFICIENT_RES;   // app is busy; phone retries
        }
        return 0;
    }

    // Notify-only characteristics (Devices, Result) and anything else
    return BLE_ATT_ERR_UNLIKELY;
}

static const struct ble_gatt_svc_def s_services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]){
            {
                .uuid = &s_status_uuid.u,
                .access_cb = chr_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_status_handle,
            },
            {
                .uuid = &s_devices_uuid.u,
                .access_cb = chr_access,
                .flags = BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_devices_handle,
            },
            {
                .uuid = &s_command_uuid.u,
                .access_cb = chr_access,
                .flags = BLE_GATT_CHR_F_WRITE,
                .val_handle = &s_command_handle,
            },
            {
                .uuid = &s_result_uuid.u,
                .access_cb = chr_access,
                .flags = BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_result_handle,
            },
            {0},
        },
    },
    {0},
};

// -------------------------------------------------------------------- GAP --
void ripple_ble_advertise(void)
{
    struct ble_hs_adv_fields fields;
    struct ble_gap_adv_params params;
    const char *name = ble_svc_gap_device_name();
    int rc;

    if (!s_synced || s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        return;
    }

    // Flags 3 + 128-bit UUID 18 + name 8 = 29 of 31 bytes
    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids128 = &s_svc_uuid;
    fields.num_uuids128 = 1;
    fields.uuids128_is_complete = 1;
    fields.name = (const uint8_t *)name;
    fields.name_len = (uint8_t)strlen(name);
    fields.name_is_complete = 1;

    rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "adv_set_fields: %d", rc);
        return;
    }

    memset(&params, 0, sizeof(params));
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;

    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &params, gap_event, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGE(TAG, "adv_start: %d", rc);
        return;
    }
    ESP_LOGI(TAG, "Advertising as \"%s\"", name);
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;

    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
            ESP_LOGI(TAG, "Phone connected");
        } else {
            s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
            ripple_ble_advertise();
        }
        break;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "Phone disconnected, reason 0x%x", event->disconnect.reason);
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_sub_status = s_sub_devices = s_sub_result = false;
        ripple_ble_advertise();
        break;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        ripple_ble_advertise();
        break;

    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == s_status_handle) {
            s_sub_status = event->subscribe.cur_notify;
        } else if (event->subscribe.attr_handle == s_devices_handle) {
            s_sub_devices = event->subscribe.cur_notify;
        } else if (event->subscribe.attr_handle == s_result_handle) {
            s_sub_result = event->subscribe.cur_notify;
        }
        break;

    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "MTU %d", event->mtu.value);
        break;

    default:
        break;
    }
    return 0;
}

static void on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc == 0) {
        rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "Address setup failed: %d", rc);
        return;
    }
    s_synced = true;
}

static void on_reset(int reason)
{
    s_synced = false;
    ESP_LOGW(TAG, "NimBLE reset, reason %d", reason);
}

static void host_task(void *param)
{
    (void)param;
    nimble_port_run();   // returns only after nimble_port_stop()
    nimble_port_freertos_deinit();
}

// ------------------------------------------------------------- Public API --
esp_err_t ripple_ble_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS init: %s", esp_err_to_name(err));
        return err;
    }

    s_cmd_q = xQueueCreate(RBLE_CMD_QUEUE_LEN, sizeof(raw_cmd_t));
    if (s_cmd_q == NULL) {
        return ESP_ERR_NO_MEM;
    }

    // Initial Status: idle, no device
    rble_status_t idle = {.link_state = 0, .rssi = 127};
    s_status_len = status_encode(&idle, s_status_buf);

    err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init: %s", esp_err_to_name(err));
        return err;
    }

    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;

    ble_svc_gap_init();
    ble_svc_gatt_init();

    int rc = ble_gatts_count_cfg(s_services);
    if (rc == 0) {
        rc = ble_gatts_add_svcs(s_services);
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "GATT table: %d", rc);
        return ESP_FAIL;
    }

    rc = ble_svc_gap_device_name_set(RBLE_DEVICE_NAME);
    if (rc != 0) {
        ESP_LOGE(TAG, "Device name: %d", rc);
        return ESP_FAIL;
    }

    nimble_port_freertos_init(host_task);
    ESP_LOGI(TAG, "Ripple Control service ready");
    return ESP_OK;
}

bool ripple_ble_is_synced(void)
{
    return s_synced;
}

bool ripple_ble_is_connected(void)
{
    return s_conn_handle != BLE_HS_CONN_HANDLE_NONE;
}

bool ripple_ble_take_command(rble_cmd_t *cmd)
{
    raw_cmd_t raw;

    if (xQueueReceive(s_cmd_q, &raw, 0) != pdTRUE) {
        return false;
    }

    memset(cmd, 0, sizeof(*cmd));
    cmd->seq = raw.data[1];
    cmd->opcode = raw.data[2];
    cmd->parse_result = RBLE_RES_OK;

    if (raw.data[0] != RBLE_VERSION) {
        cmd->parse_result = RBLE_RES_BAD_VERSION;
        return true;
    }

    switch (cmd->opcode) {
    case RBLE_OP_START_SCAN:
        cmd->duration_sec = (raw.len >= 4) ? raw.data[3] : 0;
        break;
    case RBLE_OP_CONNECT:
        if (raw.len < 3 + 6 + 1) {
            cmd->parse_result = RBLE_RES_BAD_ARGS;
            break;
        }
        memcpy(cmd->addr, &raw.data[3], 6);
        cmd->addr_type = raw.data[9];
        if (cmd->addr_type > 1) {
            cmd->parse_result = RBLE_RES_BAD_ARGS;
        }
        break;
    case RBLE_OP_STOP_SCAN:
    case RBLE_OP_DISCONNECT:
    case RBLE_OP_GET_STATUS:
        break;
    default:
        cmd->parse_result = RBLE_RES_UNKNOWN_OPCODE;
        break;
    }
    return true;
}

void ripple_ble_send_result(uint8_t seq, uint8_t opcode, uint8_t code)
{
    const uint8_t b[4] = {RBLE_VERSION, seq, opcode, code};
    notify(s_result_handle, s_sub_result, b, sizeof(b));
}

void ripple_ble_set_status(const rble_status_t *status)
{
    uint8_t b[RBLE_PAYLOAD_MAX];
    uint8_t len = status_encode(status, b);

    taskENTER_CRITICAL(&s_status_lock);
    memcpy(s_status_buf, b, len);
    s_status_len = len;
    taskEXIT_CRITICAL(&s_status_lock);

    notify(s_status_handle, s_sub_status, b, len);
}

void ripple_ble_send_device(const rble_device_t *dev, bool scan_done)
{
    uint8_t b[RBLE_PAYLOAD_MAX];

    memset(b, 0, sizeof(b));
    b[0] = RBLE_VERSION;
    b[1] = scan_done ? 0x01 : 0x00;
    if (dev != NULL) {
        memcpy(&b[2], dev->addr, 6);
        b[8] = dev->addr_type;
        b[9] = (uint8_t)dev->rssi;
        b[10] = name_put(&b[11], dev->name);
    } else {
        b[9] = 127;
    }
    notify(s_devices_handle, s_sub_devices, b, (uint8_t)(11 + b[10]));
}
