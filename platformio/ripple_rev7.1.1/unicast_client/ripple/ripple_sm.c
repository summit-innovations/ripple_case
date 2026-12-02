#include "ripple_sm.h"

#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/zbus/zbus.h>
#include <zephyr/logging/log.h>

#include "bt_mgmt.h"
#include "zbus_common.h"
#include "ripple_link.h"
#include "ripple_scan.h"

LOG_MODULE_REGISTER(ripple_sm, LOG_LEVEL_INF);

ZBUS_CHAN_DECLARE(le_audio_chan);

/* ------------------------------------------------------------- Settings -- */
#define RIPPLE_TICK_MS             50    /* state machine period when idle */
#define RIPPLE_SCAN_DEFAULT_S      10    /* SCAN 0 = this many seconds */
#define RIPPLE_SCAN_MAX_S          60
#define RIPPLE_CONNECT_TIMEOUT_MS  30000 /* ACL + pairing + discovery + stream setup */
#define RIPPLE_REPORTS_PER_TICK    4     /* DEV lines sent per tick */
#define RIPPLE_STACK_SIZE          2048
#define RIPPLE_THREAD_PRIO         K_PRIO_PREEMPT(6)
#define RIPPLE_EVT_QUEUE_LEN       16

/* Same connection parameters as Nordic's bt_mgmt_scan_for_conn.c */
#define RIPPLE_CONN_PARAM                                                                          \
	BT_LE_CONN_PARAM(CONFIG_BLE_ACL_CONN_INTERVAL, CONFIG_BLE_ACL_CONN_INTERVAL,               \
			 CONFIG_BLE_ACL_SLAVE_LATENCY, CONFIG_BLE_ACL_SUP_TIMEOUT)

/* --------------------------------------------------------------- Types --- */
typedef enum {
	RIPPLE_INIT,
	RIPPLE_WAIT_ESP32,
	RIPPLE_POLL,
	RIPPLE_CONNECT,
	RIPPLE_CONNECT_FAILED,
	RIPPLE_STREAM,
} ripple_state_t;

typedef enum {
	EVT_TICK,             /* nothing happened this period */
	EVT_CMD_SCAN,         /* arg = seconds (0 = default) */
	EVT_CMD_SCAN_STOP,
	EVT_CMD_CONNECT,      /* addr = target */
	EVT_CMD_DISCONNECT,
	EVT_ACL_CONNECTED,    /* addr = peer */
	EVT_ACL_FAILED,       /* arg = HCI error */
	EVT_ACL_DISCONNECTED, /* arg = HCI reason */
	EVT_STREAMING,        /* LE Audio stream started */
	EVT_NOT_STREAMING,    /* LE Audio stream stopped, link still up */
	EVT_NO_VALID_CFG,     /* no codec config the device accepts */
} ripple_evt_type_t;

typedef struct {
	ripple_evt_type_t type;
	uint8_t arg;
	bt_addr_le_t addr;
} ripple_evt_t;

/* Result / error codes, shared with the ESP32 and the phone app. */
typedef enum {
	CODE_OK = 0,
	CODE_UNKNOWN = 1,
	CODE_BAD_ARGS = 2,
	CODE_BUSY = 3,
	CODE_TIMEOUT = 4,
	CODE_NRF_ERROR = 5,
	CODE_NOT_CONNECTED = 6,
} ripple_code_t;

/* link_state in STATE lines; same numbers as the app's Status.link_state. */
typedef enum {
	LINK_IDLE = 0,
	LINK_SCANNING = 1,
	LINK_CONNECTING = 2,
	LINK_CONNECTED = 3,
	LINK_STREAMING = 4,
	LINK_ERROR = 5,
} ripple_link_state_t;

/* -------------------------------------------------------- Private state -- */
static ripple_state_t state = RIPPLE_INIT;

static bool have_target;          /* target_* below are valid */
static bt_addr_le_t target_addr;
static int8_t target_rssi = 127;  /* 127 = unknown */
static char target_name[RIPPLE_NAME_MAX + 1];

static uint8_t scan_seconds = RIPPLE_SCAN_DEFAULT_S;
static int64_t scan_deadline_ms;
static int64_t connect_deadline_ms;
static bool acl_up;               /* CONNECT: ACL link established */
static bool paused;               /* STREAM: link up but stream stopped */
static ripple_code_t fail_code;   /* CONNECT_FAILED: why */

K_MSGQ_DEFINE(evt_q, sizeof(ripple_evt_t), RIPPLE_EVT_QUEUE_LEN, 4);
K_THREAD_STACK_DEFINE(ripple_stack, RIPPLE_STACK_SIZE);
static struct k_thread ripple_thread_data;

/* -------------------------------------------------------- Event sources -- */
static void evt_post(const ripple_evt_t *evt)
{
	if (k_msgq_put(&evt_q, evt, K_NO_WAIT) != 0) {
		LOG_WRN("Event queue full, dropped event %d", evt->type);
	}
}

/* Bluetooth connection callbacks (run alongside Nordic's own in bt_mgmt.c). */
static void on_connected(struct bt_conn *conn, uint8_t err)
{
	ripple_evt_t evt = {.type = err ? EVT_ACL_FAILED : EVT_ACL_CONNECTED, .arg = err};

	bt_addr_le_copy(&evt.addr, bt_conn_get_dst(conn));
	evt_post(&evt);
}

static void on_disconnected(struct bt_conn *conn, uint8_t reason)
{
	ripple_evt_t evt = {.type = EVT_ACL_DISCONNECTED, .arg = reason};

	bt_addr_le_copy(&evt.addr, bt_conn_get_dst(conn));
	evt_post(&evt);
}

BT_CONN_CB_DEFINE(ripple_conn_callbacks) = {
	.connected = on_connected,
	.disconnected = on_disconnected,
};

/* LE Audio stream events from Nordic's unicast client (zbus listener). */
static void le_audio_listener_cb(const struct zbus_channel *chan)
{
	const struct le_audio_msg *msg = zbus_chan_const_msg(chan);
	ripple_evt_t evt = {0};

	switch (msg->event) {
	case LE_AUDIO_EVT_STREAMING:
		evt.type = EVT_STREAMING;
		break;
	case LE_AUDIO_EVT_NOT_STREAMING:
		evt.type = EVT_NOT_STREAMING;
		break;
	case LE_AUDIO_EVT_NO_VALID_CFG:
		evt.type = EVT_NO_VALID_CFG;
		break;
	default:
		return;
	}

	evt_post(&evt);
}

ZBUS_LISTENER_DEFINE(ripple_le_audio_listen, le_audio_listener_cb);

/* ------------------------------------------------------------- Helpers --- */
static int64_t now_ms(void)
{
	return k_uptime_get();
}

static void reply(const char *cmd, ripple_code_t code)
{
	if (code == CODE_OK) {
		ripple_link_printf("OK %s", cmd);
	} else {
		ripple_link_printf("ERR %s %d", cmd, code);
	}
}

static uint8_t addr_type_out(const bt_addr_le_t *addr)
{
	/* Resolved identity addresses (types 2, 3) are reported as public/random. */
	return addr->type & 0x01;
}

static ripple_link_state_t current_link_state(void)
{
	switch (state) {
	case RIPPLE_POLL:
		return ripple_scan_is_running() ? LINK_SCANNING : LINK_IDLE;
	case RIPPLE_CONNECT:
		return acl_up ? LINK_CONNECTED : LINK_CONNECTING;
	case RIPPLE_CONNECT_FAILED:
		return LINK_ERROR;
	case RIPPLE_STREAM:
		return paused ? LINK_CONNECTED : LINK_STREAMING;
	case RIPPLE_INIT:
	case RIPPLE_WAIT_ESP32:
	default:
		return LINK_IDLE;
	}
}

/* STATE <link_state> <error> <addr> <addr_type> <rssi> <name> */
static void report_state(ripple_link_state_t ls, ripple_code_t err)
{
	char addr[BT_ADDR_STR_LEN] = "00:00:00:00:00:00";
	uint8_t type = 0;

	if (have_target) {
		bt_addr_to_str(&target_addr.a, addr, sizeof(addr));
		type = addr_type_out(&target_addr);
	}

	ripple_link_printf("STATE %d %d %s %u %d %s", ls, err, addr, type,
			   have_target ? target_rssi : 127, have_target ? target_name : "");
}

/* DEV <addr> <addr_type> <rssi> <name> */
static void report_device(const struct ripple_dev *dev)
{
	char addr[BT_ADDR_STR_LEN];

	bt_addr_to_str(&dev->addr.a, addr, sizeof(addr));
	ripple_link_printf("DEV %s %u %d %s", addr, addr_type_out(&dev->addr), dev->rssi,
			   dev->name);
}

static void target_set(const bt_addr_le_t *addr)
{
	struct ripple_dev dev;

	have_target = true;
	bt_addr_le_copy(&target_addr, addr);
	if (ripple_scan_lookup(addr, &dev)) {
		target_rssi = dev.rssi;
		strcpy(target_name, dev.name);
	} else {
		target_rssi = 127;
		target_name[0] = '\0';
	}
}

static void disconnect_one(struct bt_conn *conn, void *data)
{
	ARG_UNUSED(data);
	/* Also cancels a connection that is still being created. */
	(void)bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
}

static void disconnect_all(void)
{
	bt_conn_foreach(BT_CONN_TYPE_LE, disconnect_one, NULL);
	bt_mgmt_scan_sirk_set(NULL); /* stop looking for the other ear */
}

static uint8_t num_connected(void)
{
	uint8_t n = 0;

	bt_mgmt_num_conn_get(&n);
	return n;
}

/* Mealy action for -> POLL: start polling for devices. */
static void poll_enter(void)
{
	int ret;

	have_target = false;
	acl_up = false;
	paused = false;

	ret = ripple_scan_start();
	scan_deadline_ms = now_ms() + (int64_t)scan_seconds * 1000;
	report_state(ret ? LINK_ERROR : LINK_SCANNING, ret ? CODE_NRF_ERROR : CODE_OK);
}

/* Mealy action for -> CONNECT. Returns a code for the CONNECT reply. */
static ripple_code_t connect_enter(const bt_addr_le_t *addr)
{
	struct bt_conn *conn = NULL;
	int ret;

	(void)ripple_scan_stop();
	target_set(addr);

	/* Nordic's bt_mgmt callbacks release this reference on failure or
	 * disconnect (same as in bt_mgmt_scan_for_conn.c), so don't keep it.
	 */
	ret = bt_conn_le_create(addr, BT_CONN_LE_CREATE_CONN, RIPPLE_CONN_PARAM, &conn);
	if (ret) {
		LOG_ERR("Create connection failed: %d", ret);
		return CODE_NRF_ERROR;
	}

	acl_up = false;
	connect_deadline_ms = now_ms() + RIPPLE_CONNECT_TIMEOUT_MS;
	report_state(LINK_CONNECTING, CODE_OK);
	return CODE_OK;
}

/* A connection we didn't ask for (bonded device reconnecting via bt_mgmt). */
static void connect_adopt(const bt_addr_le_t *addr)
{
	(void)ripple_scan_stop();
	target_set(addr);
	acl_up = true;
	connect_deadline_ms = now_ms() + RIPPLE_CONNECT_TIMEOUT_MS;
	report_state(LINK_CONNECTED, CODE_OK);
}

/* --------------------------------------------------- Command parsing ----- */
/* Turns one line from the ESP32 into an event. PING and STATUS are answered
 * here because they never change state. Returns false if there is no event.
 */
static bool command_parse(char *line, ripple_evt_t *evt)
{
	char *save = NULL;
	char *cmd = strtok_r(line, " ", &save);
	char *arg1;
	char *arg2;

	if (cmd == NULL) {
		return false;
	}
	for (char *p = cmd; *p; p++) {
		*p = (char)toupper((unsigned char)*p);
	}
	arg1 = strtok_r(NULL, " ", &save);
	arg2 = strtok_r(NULL, " ", &save);

	memset(evt, 0, sizeof(*evt));

	if (strcmp(cmd, "PING") == 0) {
		ripple_link_printf("PONG");
		return false;
	}
	if (strcmp(cmd, "STATUS") == 0) {
		report_state(current_link_state(), CODE_OK);
		return false;
	}
	if (strcmp(cmd, "SCAN") == 0) {
		long sec = arg1 ? strtol(arg1, NULL, 10) : 0;

		if (sec < 0 || sec > 255) {
			reply("SCAN", CODE_BAD_ARGS);
			return false;
		}
		evt->type = EVT_CMD_SCAN;
		evt->arg = (uint8_t)sec;
		return true;
	}
	if (strcmp(cmd, "SCANSTOP") == 0) {
		evt->type = EVT_CMD_SCAN_STOP;
		return true;
	}
	if (strcmp(cmd, "CONNECT") == 0) {
		const char *type;

		if (arg1 == NULL || arg2 == NULL) {
			reply("CONNECT", CODE_BAD_ARGS);
			return false;
		}
		type = (arg2[0] == '1') ? "random" : "public";
		if (bt_addr_le_from_str(arg1, type, &evt->addr) != 0) {
			reply("CONNECT", CODE_BAD_ARGS);
			return false;
		}
		evt->type = EVT_CMD_CONNECT;
		return true;
	}
	if (strcmp(cmd, "DISCONNECT") == 0) {
		evt->type = EVT_CMD_DISCONNECT;
		return true;
	}

	ripple_link_printf("ERR %s %d", cmd, CODE_UNKNOWN);
	return false;
}

/* ------------------------------------------------------- State machine --- */
static void ripple_tick(const ripple_evt_t *evt)
{
	ripple_code_t code;

	/* Transitions (Mealy actions happen on the arrow) */
	switch (state) {
	case RIPPLE_INIT:
		/* Drivers and pins were set up in ripple_sm_init(). */
		state = RIPPLE_WAIT_ESP32;
		ripple_link_printf("READY");
		break;

	case RIPPLE_WAIT_ESP32:
		/* Self-loop until the ESP32 asks for polling (no phone yet). */
		if (evt->type == EVT_CMD_SCAN) {
			scan_seconds = evt->arg ? MIN(evt->arg, RIPPLE_SCAN_MAX_S) : RIPPLE_SCAN_DEFAULT_S;
			reply("SCAN", CODE_OK);
			state = RIPPLE_POLL;
			poll_enter();
		} else if (evt->type == EVT_CMD_CONNECT) {
			/* Reconnect to a remembered device without scanning first. */
			code = connect_enter(&evt->addr);
			reply("CONNECT", code);
			if (code == CODE_OK) {
				state = RIPPLE_CONNECT;
			}
		} else if (evt->type == EVT_ACL_CONNECTED) {
			connect_adopt(&evt->addr);
			state = RIPPLE_CONNECT;
		} else if (evt->type == EVT_CMD_SCAN_STOP) {
			reply("SCANSTOP", CODE_OK);
		} else if (evt->type == EVT_CMD_DISCONNECT) {
			reply("DISCONNECT", CODE_NOT_CONNECTED);
		}
		break;

	case RIPPLE_POLL:
		if (evt->type == EVT_CMD_CONNECT) {
			/* Device selected */
			code = connect_enter(&evt->addr);
			reply("CONNECT", code);
			if (code == CODE_OK) {
				state = RIPPLE_CONNECT;
			}
		} else if (evt->type == EVT_ACL_CONNECTED) {
			connect_adopt(&evt->addr);
			state = RIPPLE_CONNECT;
		} else if (evt->type == EVT_CMD_SCAN) {
			scan_seconds = evt->arg ? MIN(evt->arg, RIPPLE_SCAN_MAX_S) : RIPPLE_SCAN_DEFAULT_S;
			reply("SCAN", CODE_OK);
			poll_enter(); /* restart with a fresh list */
		} else if (evt->type == EVT_CMD_SCAN_STOP) {
			reply("SCANSTOP", CODE_OK);
			if (ripple_scan_is_running()) {
				(void)ripple_scan_stop();
				ripple_link_printf("SCANDONE");
				report_state(LINK_IDLE, CODE_OK);
			}
		} else if (evt->type == EVT_CMD_DISCONNECT) {
			reply("DISCONNECT", CODE_NOT_CONNECTED);
		} else if (ripple_scan_is_running() && now_ms() >= scan_deadline_ms) {
			/* No device selected: stop the radio, keep waiting for a choice. */
			(void)ripple_scan_stop();
			ripple_link_printf("SCANDONE");
			report_state(LINK_IDLE, CODE_OK);
		}
		break;

	case RIPPLE_CONNECT:
		if (evt->type == EVT_CMD_DISCONNECT) {
			/* User cancelled */
			reply("DISCONNECT", CODE_OK);
			disconnect_all();
			state = RIPPLE_POLL;
			poll_enter();
		} else if (evt->type == EVT_CMD_SCAN || evt->type == EVT_CMD_CONNECT) {
			reply(evt->type == EVT_CMD_SCAN ? "SCAN" : "CONNECT", CODE_BUSY);
		} else if (evt->type == EVT_CMD_SCAN_STOP) {
			reply("SCANSTOP", CODE_OK);
		} else if (evt->type == EVT_STREAMING) {
			/* Connected. Mealy action: Nordic's handler starts the I2S clocks
			 * on this same event, which starts the Teensy's capture; tell the
			 * ESP32 so it turns the Teensy's beamformer output on.
			 */
			paused = false;
			state = RIPPLE_STREAM;
			report_state(LINK_STREAMING, CODE_OK);
		} else if (evt->type == EVT_ACL_CONNECTED && !acl_up) {
			acl_up = true; /* still pairing / discovering / configuring */
			report_state(LINK_CONNECTED, CODE_OK);
		} else if (evt->type == EVT_ACL_FAILED || evt->type == EVT_NO_VALID_CFG ||
			   (evt->type == EVT_ACL_DISCONNECTED && acl_up && num_connected() == 0)) {
			/* Unable to connect (create failed, pairing/security failed,
			 * or no codec configuration the device accepts).
			 */
			fail_code = CODE_NRF_ERROR;
			disconnect_all();
			state = RIPPLE_CONNECT_FAILED;
		} else if (now_ms() >= connect_deadline_ms) {
			fail_code = CODE_TIMEOUT;
			disconnect_all();
			state = RIPPLE_CONNECT_FAILED;
		}
		/* Otherwise: while not connected, keep waiting. */
		break;

	case RIPPLE_CONNECT_FAILED:
		/* The failure message went out last tick; back to polling. */
		state = RIPPLE_POLL;
		poll_enter();
		break;

	case RIPPLE_STREAM:
		if (evt->type == EVT_CMD_DISCONNECT) {
			/* Stop connection: the nRF Audio app stops the I2S clocks when
			 * the stream ends, which stops the Teensy's capture.
			 */
			reply("DISCONNECT", CODE_OK);
			disconnect_all();
			report_state(LINK_IDLE, CODE_OK);
			state = RIPPLE_POLL;
			poll_enter();
		} else if (evt->type == EVT_ACL_DISCONNECTED && num_connected() == 0) {
			/* Interrupted: every hearing device dropped the link. */
			report_state(LINK_ERROR, CODE_NOT_CONNECTED);
			bt_mgmt_scan_sirk_set(NULL);
			state = RIPPLE_POLL;
			poll_enter();
		} else if (evt->type == EVT_NOT_STREAMING && !paused) {
			paused = true;
			report_state(LINK_CONNECTED, CODE_OK);
		} else if (evt->type == EVT_STREAMING && paused) {
			paused = false;
			report_state(LINK_STREAMING, CODE_OK);
		} else if (evt->type == EVT_CMD_SCAN || evt->type == EVT_CMD_CONNECT) {
			reply(evt->type == EVT_CMD_SCAN ? "SCAN" : "CONNECT", CODE_BUSY);
		} else if (evt->type == EVT_CMD_SCAN_STOP) {
			reply("SCANSTOP", CODE_OK);
		}
		/* EVT_ACL_CONNECTED here is the second ear (coordinated set): ignore. */
		break;

	default:
		state = RIPPLE_WAIT_ESP32;
		break;
	}

	/* State actions (Moore) */
	switch (state) {
	case RIPPLE_INIT:
	case RIPPLE_WAIT_ESP32:
	case RIPPLE_CONNECT:
	case RIPPLE_STREAM:
		/* Nothing: the nRF Audio app moves the audio (I2S -> LC3 -> ISO). */
		break;

	case RIPPLE_POLL: {
		/* Collect data into a buffer, send the buffer over UART */
		struct ripple_dev dev;

		for (int i = 0; i < RIPPLE_REPORTS_PER_TICK && ripple_scan_take_report(&dev); i++) {
			report_device(&dev);
		}
		break;
	}

	case RIPPLE_CONNECT_FAILED:
		/* Send message about being unable to connect */
		report_state(LINK_ERROR, fail_code);
		break;

	default:
		break;
	}
}

static void ripple_thread(void *p1, void *p2, void *p3)
{
	char line[RIPPLE_LINK_LINE_MAX];
	ripple_evt_t evt;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (1) {
		evt.type = EVT_TICK;

		if (ripple_link_get_line(line, sizeof(line), K_NO_WAIT)) {
			LOG_DBG("<- %s", line);
			if (!command_parse(line, &evt)) {
				evt.type = EVT_TICK;
			}
		} else if (k_msgq_get(&evt_q, &evt, K_MSEC(RIPPLE_TICK_MS)) != 0) {
			evt.type = EVT_TICK;
		}

		ripple_tick(&evt);
	}
}

int ripple_sm_init(void)
{
	int ret;

	/* Init: start drivers, configure pins */
	ret = ripple_link_init();
	if (ret) {
		return ret;
	}

	ret = zbus_chan_add_obs(&le_audio_chan, &ripple_le_audio_listen, ZBUS_ADD_OBS_TIMEOUT_MS);
	if (ret) {
		LOG_ERR("Failed to listen to LE Audio events: %d", ret);
		return ret;
	}

	state = RIPPLE_INIT;
	k_thread_create(&ripple_thread_data, ripple_stack, K_THREAD_STACK_SIZEOF(ripple_stack),
			ripple_thread, NULL, NULL, NULL, RIPPLE_THREAD_PRIO, 0, K_NO_WAIT);
	k_thread_name_set(&ripple_thread_data, "ripple_sm");

	return 0;
}
