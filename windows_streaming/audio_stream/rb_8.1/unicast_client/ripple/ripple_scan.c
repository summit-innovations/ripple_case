#include "ripple_scan.h"

#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(ripple_scan, LOG_LEVEL_INF);

#define RIPPLE_SCAN_MAX_DEVS 16

struct dev_slot {
	struct ripple_dev dev;
	bool used;
	bool dirty; /* new or renamed, not yet reported */
};

struct adv_info {
	bool le_audio;
	bool has_name;
	char name[RIPPLE_NAME_MAX + 1];
};

static struct dev_slot devs[RIPPLE_SCAN_MAX_DEVS];
static struct k_spinlock devs_lock;
static struct bt_le_scan_cb scan_cb;
static bool cb_registered;
static volatile bool scanning;

static bool is_le_audio_uuid(uint16_t uuid)
{
	return uuid == BT_UUID_ASCS_VAL || uuid == BT_UUID_PACS_VAL ||
	       uuid == BT_UUID_CAS_VAL || uuid == BT_UUID_HAS_VAL;
}

static bool ad_parse_cb(struct bt_data *data, void *user_data)
{
	struct adv_info *info = user_data;

	switch (data->type) {
	case BT_DATA_NAME_COMPLETE:
	case BT_DATA_NAME_SHORTENED: {
		size_t n = MIN(data->data_len, RIPPLE_NAME_MAX);

		memcpy(info->name, data->data, n);
		info->name[n] = '\0';
		/* The name goes out on a text line: keep it on one line. */
		for (size_t i = 0; i < n; i++) {
			if (info->name[i] == '\n' || info->name[i] == '\r') {
				info->name[i] = ' ';
			}
		}
		info->has_name = true;
		break;
	}
	case BT_DATA_SVC_DATA16:
		if (data->data_len >= 2 && is_le_audio_uuid(sys_get_le16(data->data))) {
			info->le_audio = true;
		}
		break;
	case BT_DATA_UUID16_SOME:
	case BT_DATA_UUID16_ALL:
		for (size_t i = 0; i + 1 < data->data_len; i += 2) {
			if (is_le_audio_uuid(sys_get_le16(&data->data[i]))) {
				info->le_audio = true;
			}
		}
		break;
	default:
		break;
	}

	return true; /* keep parsing */
}

static struct dev_slot *slot_find(const bt_addr_le_t *addr)
{
	for (int i = 0; i < RIPPLE_SCAN_MAX_DEVS; i++) {
		if (devs[i].used && bt_addr_le_eq(&devs[i].dev.addr, addr)) {
			return &devs[i];
		}
	}
	return NULL;
}

static struct dev_slot *slot_alloc(void)
{
	for (int i = 0; i < RIPPLE_SCAN_MAX_DEVS; i++) {
		if (!devs[i].used) {
			return &devs[i];
		}
	}
	return NULL; /* table full: later devices are ignored until the next scan */
}

/* Bluetooth RX context: copy what we need and return quickly. */
static void scan_recv(const struct bt_le_scan_recv_info *recv, struct net_buf_simple *ad)
{
	struct adv_info info = {0};
	struct dev_slot *slot;
	k_spinlock_key_t key;
	const bool is_rsp = (recv->adv_props & BT_GAP_ADV_PROP_SCAN_RESPONSE) != 0;
	const bool connectable = (recv->adv_props & BT_GAP_ADV_PROP_CONNECTABLE) != 0;

	if (!scanning) {
		return;
	}
	if (!connectable && !is_rsp) {
		return;
	}

	bt_data_parse(ad, ad_parse_cb, &info);

	key = k_spin_lock(&devs_lock);
	slot = slot_find(recv->addr);
	if (slot != NULL) {
		/* Known device: the scan response usually carries the name. */
		slot->dev.rssi = recv->rssi;
		if (info.has_name && strcmp(slot->dev.name, info.name) != 0) {
			strcpy(slot->dev.name, info.name);
			slot->dirty = true;
		}
	} else if (!is_rsp && connectable && info.le_audio) {
		slot = slot_alloc();
		if (slot != NULL) {
			slot->used = true;
			slot->dirty = true;
			bt_addr_le_copy(&slot->dev.addr, recv->addr);
			slot->dev.rssi = recv->rssi;
			strcpy(slot->dev.name, info.has_name ? info.name : "");
		}
	}
	k_spin_unlock(&devs_lock, key);
}

int ripple_scan_start(void)
{
	int ret;
	k_spinlock_key_t key;

	if (!cb_registered) {
		scan_cb.recv = scan_recv;
		(void)bt_le_scan_cb_register(&scan_cb);
		cb_registered = true;
	}

	key = k_spin_lock(&devs_lock);
	memset(devs, 0, sizeof(devs));
	k_spin_unlock(&devs_lock, key);

	scanning = true;

	/* Active scan so hearing aids answer with their scan response (name). */
	ret = bt_le_scan_start(BT_LE_SCAN_PARAM(BT_LE_SCAN_TYPE_ACTIVE,
						BT_LE_SCAN_OPT_FILTER_DUPLICATE,
						BT_GAP_SCAN_FAST_INTERVAL,
						BT_GAP_SCAN_FAST_WINDOW),
			       NULL);
	if (ret == -EALREADY) {
		/* Another scan is running (e.g. bt_mgmt): restart with our settings. */
		(void)bt_le_scan_stop();
		ret = bt_le_scan_start(BT_LE_SCAN_PARAM(BT_LE_SCAN_TYPE_ACTIVE,
							BT_LE_SCAN_OPT_FILTER_DUPLICATE,
							BT_GAP_SCAN_FAST_INTERVAL,
							BT_GAP_SCAN_FAST_WINDOW),
				       NULL);
	}

	if (ret) {
		scanning = false;
		LOG_ERR("Scan start failed: %d", ret);
		return ret;
	}

	LOG_INF("Scanning for LE Audio devices");
	return 0;
}

int ripple_scan_stop(void)
{
	int ret;

	if (!scanning) {
		return 0;
	}

	scanning = false;
	ret = bt_le_scan_stop();
	if (ret == -EALREADY) {
		ret = 0;
	}
	if (ret) {
		LOG_WRN("Scan stop failed: %d", ret);
	}
	return ret;
}

bool ripple_scan_is_running(void)
{
	return scanning;
}

bool ripple_scan_take_report(struct ripple_dev *out)
{
	bool found = false;
	k_spinlock_key_t key = k_spin_lock(&devs_lock);

	for (int i = 0; i < RIPPLE_SCAN_MAX_DEVS; i++) {
		if (devs[i].used && devs[i].dirty) {
			devs[i].dirty = false;
			*out = devs[i].dev;
			found = true;
			break;
		}
	}

	k_spin_unlock(&devs_lock, key);
	return found;
}

bool ripple_scan_lookup(const bt_addr_le_t *addr, struct ripple_dev *out)
{
	struct dev_slot *slot;
	k_spinlock_key_t key = k_spin_lock(&devs_lock);

	slot = slot_find(addr);
	if (slot != NULL) {
		*out = slot->dev;
	}

	k_spin_unlock(&devs_lock, key);
	return slot != NULL;
}
