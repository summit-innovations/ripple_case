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
#include "keys.h"         /* Zephyr host internal: struct bt_keys (see drop_stored_ltk) */

LOG_MODULE_REGISTER(ripple_sm, LOG_LEVEL_INF);

ZBUS_CHAN_DECLARE(le_audio_chan);

/* ------------------------------------------------------------- Settings -- */
#define RIPPLE_TICK_MS             50    /* state machine period when idle */
#define RIPPLE_SCAN_DEFAULT_S      10    /* SCAN 0 = this many seconds */
#define RIPPLE_SCAN_MAX_S          60
#define RIPPLE_CONNECT_TIMEOUT_MS  60000 /* both ears: ACL + pairing + discovery + streams */
#define RIPPLE_PARTNER_TRIES       3     /* connection attempts for the second ear */
#define RIPPLE_SET_SETTLE_MS       8000  /* all ears up + audio started this long: streaming */
#define RIPPLE_PAIRING_WAIT_MS     30000 /* keys out of sync: wait this long for pairing mode */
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
	RIPPLE_WAIT_PAIRING,  /* keys out of sync: scanning until the device shows up again */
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
	EVT_KEY_MISSING,      /* addr = peer that no longer has our bond */
	EVT_KEY_STALE,        /* addr = bonded peer whose encryption failed (keys out of sync) */
} ripple_evt_type_t;

typedef struct {
	ripple_evt_type_t type;
	uint8_t arg;
	bt_addr_le_t addr;
	bool has_addr2;       /* EVT_CMD_CONNECT: second ear of a pair given */
	bt_addr_le_t addr2;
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
	/* 7 is used by the phone link only (bad payload version). */
	/* The device lost our pairing keys and won't accept a connection until it is in
	 * pairing mode. With STATE 2: waiting for it now. With STATE 5: gave up waiting.
	 */
	CODE_PAIRING_NEEDED = 8,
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

/* Earbud / hearing-aid pairs: the laptop sends both ears' addresses in CONNECT, so the
 * second ear doesn't depend on nRF Audio's coordinated-set discovery (CSIP), which
 * sometimes fails on the Galaxy Buds. One address = old behaviour (CSIP finds the partner).
 */
static bool have_partner;          /* partner_addr below is valid */
static bt_addr_le_t partner_addr;
static bool partner_started;       /* first ear is up and the partner connect was issued */
static uint8_t partner_tries;
static uint8_t streams_expected;   /* 2 with a partner, else 1 */
static uint8_t streams_started;    /* streams running now (STREAMING - NOT_STREAMING) */
static int64_t first_stream_ms;    /* when the first stream of this attempt started */

/* Out-of-sync keys: both sides have a bond but different keys, so encryption fails and the
 * link dies (seen as "Security failed ... err 9" then reason 0x08). We delete our bond and
 * retry the CONNECT once, pairing from scratch. The device doesn't accept connections at
 * its public address again until it's in pairing mode, so the retry waits in
 * WAIT_PAIRING until a scan sees it there (or gives up with CODE_PAIRING_NEEDED).
 */
static bool stale_key_seen;        /* this attempt: a target ear's bond was dropped as stale */
static bool stale_retry_used;      /* this CONNECT command already retried once */
static int64_t pairing_deadline_ms; /* WAIT_PAIRING: give up at this time */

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

/* Devices being paired again on their current link (see on_security_changed). */
static struct {
	bool used;
	bt_addr_le_t addr;
} repairing[CONFIG_BT_MAX_CONN];
static struct k_spinlock repair_lock;

static void repair_mark(const bt_addr_le_t *addr, bool on)
{
	k_spinlock_key_t key = k_spin_lock(&repair_lock);
	int free_slot = -1;

	for (int i = 0; i < ARRAY_SIZE(repairing); i++) {
		if (repairing[i].used && bt_addr_le_eq(&repairing[i].addr, addr)) {
			repairing[i].used = on;
			k_spin_unlock(&repair_lock, key);
			return;
		}
		if (!repairing[i].used && free_slot < 0) {
			free_slot = i;
		}
	}
	if (on && free_slot >= 0) {
		repairing[free_slot].used = true;
		bt_addr_le_copy(&repairing[free_slot].addr, addr);
	}
	k_spin_unlock(&repair_lock, key);
}

bool ripple_sm_repairing(const bt_addr_le_t *addr)
{
	k_spinlock_key_t key = k_spin_lock(&repair_lock);
	bool found = false;

	for (int i = 0; i < ARRAY_SIZE(repairing); i++) {
		if (repairing[i].used && bt_addr_le_eq(&repairing[i].addr, addr)) {
			found = true;
			break;
		}
	}
	k_spin_unlock(&repair_lock, key);
	return found;
}

void ripple_sm_repair_done(const bt_addr_le_t *addr)
{
	repair_mark(addr, false);
}

/* Fresh pairing on every link. Stored keys are never used to encrypt, so the two sides'
 * keys can't disagree; each link makes new ones (Just Works, the same security as before;
 * CONFIG_BT_SMP_ALLOW_UNAUTH_OVERWRITE lets them replace the old bond). The buds accept
 * this without pairing mode, as they already do when they've dropped their bond.
 *
 * The link is marked as repairing first, so main.c holds service discovery back until
 * PAIRING_COMPLETE: discovery during key distribution stalls both (ATT timeout).
 */
int ripple_sm_secure_new_link(struct bt_conn *conn)
{
	const bt_addr_le_t *dst = bt_conn_get_dst(conn);
	int ret;

	repair_mark(dst, true);
	ret = bt_conn_set_security(conn, BT_SECURITY_L2 | BT_SECURITY_FORCE_PAIR);
	if (ret == -EBUSY) {
		/* The bud's own Security Request got there first. With no stored LTK
		 * (drop_stored_ltk) Zephyr answered it with a fresh pairing too.
		 */
		return 0;
	}
	if (ret) {
		repair_mark(dst, false);
	}
	return ret;
}

/* Pair once, then re-pair on every reconnect: forget the stored encryption key (LTK)
 * before each link, but keep the bond's identity key (IRK), which is what lets the
 * controller recognise the buds' private addresses. Without an LTK, Zephyr answers the
 * buds' Security Request (which can arrive before ripple_sm_secure_new_link runs) with
 * a fresh pairing instead of encrypting with a key the buds no longer accept.
 * Only the RAM copy changes; the new pairing stores its own keys.
 */
static void drop_stored_ltk(const bt_addr_le_t *addr)
{
	struct bt_keys *keys = bt_keys_find_addr(BT_ID_DEFAULT, addr);

	if (keys != NULL) {
		keys->keys &= ~(BT_KEYS_LTK | BT_KEYS_LTK_P256 | BT_KEYS_PERIPH_LTK);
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
	drop_stored_ltk(&evt.addr);   /* the next link to this ear pairs fresh */
	/* A re-pair cut short by the link ending: if the old bond is still there, the next
	 * link is a plain encrypted reconnect (no pairing), so main.c must not wait for one.
	 * Without a bond the next link pairs from scratch: keep the mark until it has.
	 */
	if (bt_le_bond_exists(BT_ID_DEFAULT, &evt.addr)) {
		repair_mark(&evt.addr, false);
	}
	evt_post(&evt);
}

static void on_security_changed(struct bt_conn *conn, bt_security_t level,
				enum bt_security_err err)
{
	ripple_evt_t evt = {.type = EVT_KEY_MISSING};
	int ret;

	ARG_UNUSED(level);
	if (err == BT_SECURITY_ERR_SUCCESS) {
		return;
	}
	if (err != BT_SECURITY_ERR_PIN_OR_KEY_MISSING) {
		/* Security failed. Either encryption with a stored key failed (the device
		 * holds a different key: it goes silent and the link times out), or the
		 * device refused the fresh pairing ripple_sm_secure_new_link() asked for.
		 * Both mean it won't take us until it's in pairing mode: treat both as
		 * stale keys (bond dropped; WAIT_PAIRING once every ear is down).
		 * bt_mgmt.c disconnects the link.
		 */
		const bt_addr_le_t *dst = bt_conn_get_dst(conn);

		if (bt_le_bond_exists(BT_ID_DEFAULT, dst) || ripple_sm_repairing(dst)) {
			evt.type = EVT_KEY_STALE;
			bt_addr_le_copy(&evt.addr, dst);
			evt_post(&evt);
		}
		return;
	}

	/* The bud no longer accepts our stored key. Pair again on this link instead
	 * of unpairing (bt_unpair() drops the link, and the bud then advertises only
	 * under a private address we can't connect to).
	 */
	/* Mark first: SECURITY_CHANGED for the new keys can arrive before this returns. */
	repair_mark(bt_conn_get_dst(conn), true);
	ret = bt_conn_set_security(conn, BT_SECURITY_L2 | BT_SECURITY_FORCE_PAIR);
	if (ret == 0) {
		LOG_WRN("Bond missing on the device; re-pairing on the same link");
		return;
	}

	repair_mark(bt_conn_get_dst(conn), false);
	LOG_WRN("Re-pair failed (%d); dropping the bond", ret);
	bt_addr_le_copy(&evt.addr, bt_conn_get_dst(conn));
	evt_post(&evt);            /* old path: bt_unpair() in ripple_tick() */
}

BT_CONN_CB_DEFINE(ripple_conn_callbacks) = {
	.connected = on_connected,
	.disconnected = on_disconnected,
	.security_changed = on_security_changed,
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
	case RIPPLE_WAIT_PAIRING:
		return LINK_CONNECTING;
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

static void partner_reset(void)
{
	have_partner = false;
	partner_started = false;
	partner_tries = 0;
	streams_expected = 1;
	streams_started = 0;
}

/* Connect the second ear. Called once the first ear's link is up (only one connection
 * can be created at a time) and again if the second ear fails or drops while connecting.
 */
static void partner_connect(void)
{
	struct bt_conn *conn;
	char addr[BT_ADDR_LE_STR_LEN];
	int ret;

	partner_started = true;
	bt_addr_le_to_str(&partner_addr, addr, sizeof(addr));

	conn = bt_conn_lookup_addr_le(BT_ID_DEFAULT, &partner_addr);
	if (conn != NULL) {
		/* nRF Audio's own set discovery got there first: nothing to do. */
		bt_conn_unref(conn);
		LOG_INF("Second ear %s already connected", addr);
		return;
	}
	if (partner_tries >= RIPPLE_PARTNER_TRIES) {
		LOG_WRN("Second ear %s: giving up after %d tries", addr, partner_tries);
		return;
	}
	partner_tries++;

	/* A connection can't be created while scanning (bt_mgmt may be scanning for the
	 * set member); nRF Audio's bt_mgmt_scan_for_conn.c stops the scan the same way.
	 */
	(void)bt_le_scan_stop();

	conn = NULL;
	drop_stored_ltk(&partner_addr);
	ret = bt_conn_le_create(&partner_addr, BT_CONN_LE_CREATE_CONN, RIPPLE_CONN_PARAM, &conn);
	if (ret) {
		LOG_WRN("Second ear %s: create connection failed: %d", addr, ret);
		return;
	}
	/* Reference released by Nordic's bt_mgmt callbacks, as for the first ear. */
	LOG_INF("Connecting second ear %s (try %d)", addr, partner_tries);
}

static bool is_partner(const bt_addr_le_t *addr)
{
	return have_partner && bt_addr_le_eq(addr, &partner_addr);
}

/* Mealy action for -> STREAM, shared by the normal path and the deadline fallback. */
static void stream_enter(void)
{
	paused = false;
	state = RIPPLE_STREAM;
	report_state(LINK_STREAMING, CODE_OK);
}

/* Mealy action for -> POLL: start polling for devices. */
static void poll_enter(void)
{
	int ret;

	have_target = false;
	acl_up = false;
	paused = false;
	partner_reset();

	ret = ripple_scan_start();
	scan_deadline_ms = now_ms() + (int64_t)scan_seconds * 1000;
	report_state(ret ? LINK_ERROR : LINK_SCANNING, ret ? CODE_NRF_ERROR : CODE_OK);
}

/* Mealy action for -> CONNECT. partner = second ear of a pair, or NULL.
 * Returns a code for the CONNECT reply.
 */
static ripple_code_t connect_enter(const bt_addr_le_t *addr, const bt_addr_le_t *partner)
{
	struct bt_conn *conn = NULL;
	int ret;

	stale_key_seen = false;
	(void)ripple_scan_stop();
	target_set(addr);
	partner_reset();
	if (partner != NULL && !bt_addr_le_eq(partner, addr)) {
		have_partner = true;
		bt_addr_le_copy(&partner_addr, partner);
		streams_expected = 2;
	}

	/* Nordic's bt_mgmt callbacks release this reference on failure or
	 * disconnect (same as in bt_mgmt_scan_for_conn.c), so don't keep it.
	 */
	drop_stored_ltk(addr);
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

/* Mealy action for CONNECT -> WAIT_PAIRING: every ear dropped on stale keys and our bonds
 * are gone. Scan (fresh table) until an ear shows up at its own address again.
 */
static void wait_pairing_enter(void)
{
	int ret;

	stale_retry_used = true;
	acl_up = false;
	ret = ripple_scan_start();
	if (ret) {
		/* Can't watch for it: give up now with the same advice. */
		fail_code = CODE_PAIRING_NEEDED;
		state = RIPPLE_CONNECT_FAILED;
		return;
	}
	pairing_deadline_ms = now_ms() + RIPPLE_PAIRING_WAIT_MS;
	state = RIPPLE_WAIT_PAIRING;
	LOG_WRN("Keys out of sync: waiting up to %d s for the device in pairing mode",
		RIPPLE_PAIRING_WAIT_MS / 1000);
	report_state(LINK_CONNECTING, CODE_PAIRING_NEEDED);
}

/* WAIT_PAIRING: has the scan seen the target or its partner at its own address? */
static bool pairing_target_seen(bt_addr_le_t *first, bt_addr_le_t *second, bool *has_second)
{
	struct ripple_dev dev;

	if (ripple_scan_lookup(&target_addr, &dev)) {
		bt_addr_le_copy(first, &target_addr);
		bt_addr_le_copy(second, &partner_addr);
		*has_second = have_partner;
		return true;
	}
	if (have_partner && ripple_scan_lookup(&partner_addr, &dev)) {
		/* The other ear came back first: connect it first, then the target. */
		bt_addr_le_copy(first, &partner_addr);
		bt_addr_le_copy(second, &target_addr);
		*has_second = true;
		return true;
	}
	return false;
}

/* A connection we didn't ask for (bonded device reconnecting via bt_mgmt). */
static void connect_adopt(const bt_addr_le_t *addr)
{
	(void)ripple_scan_stop();
	target_set(addr);
	partner_reset();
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
	char *arg3;
	char *arg4;

	if (cmd == NULL) {
		return false;
	}
	for (char *p = cmd; *p; p++) {
		*p = (char)toupper((unsigned char)*p);
	}
	arg1 = strtok_r(NULL, " ", &save);
	arg2 = strtok_r(NULL, " ", &save);
	arg3 = strtok_r(NULL, " ", &save);
	arg4 = strtok_r(NULL, " ", &save);

	memset(evt, 0, sizeof(*evt));

	if (strcmp(cmd, "PING") == 0) {
		ripple_link_printf("PONG");
		return false;
	}
	if (strcmp(cmd, "STATUS") == 0) {
		/* While waiting for pairing mode, keep telling the controller why. */
		report_state(current_link_state(),
			     state == RIPPLE_WAIT_PAIRING ? CODE_PAIRING_NEEDED : CODE_OK);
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
		/* Optional second ear: CONNECT <addr> <type> <addr2> <type2> */
		if (arg3 != NULL) {
			if (arg4 == NULL) {
				reply("CONNECT", CODE_BAD_ARGS);
				return false;
			}
			type = (arg4[0] == '1') ? "random" : "public";
			if (bt_addr_le_from_str(arg3, type, &evt->addr2) != 0) {
				reply("CONNECT", CODE_BAD_ARGS);
				return false;
			}
			evt->has_addr2 = true;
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
	if (evt->type == EVT_KEY_MISSING) {
		/* The device dropped its bond with us (re-paired elsewhere or reset).
		 * Forget ours too, so the next CONNECT pairs from scratch.
		 */
		int err = bt_unpair(BT_ID_DEFAULT, &evt->addr);

		/* The server_store entry is kept (main.c), so the next link's pairing must
		 * hold discovery back until it completes.
		 */
		repair_mark(&evt->addr, true);
		LOG_WRN("Bond missing on the device; removed ours (%d). Connect again.", err);
		return;
	}
	if (evt->type == EVT_KEY_STALE) {
		/* Our key and the device's differ. Drop ours so the next link pairs from
		 * scratch (the link itself is already ending).
		 */
		int err = bt_unpair(BT_ID_DEFAULT, &evt->addr);

		repair_mark(&evt->addr, true);
		LOG_WRN("Security failed (keys out of sync, or fresh pairing refused); removed "
			"our bond (%d)", err);
		if (state == RIPPLE_CONNECT && have_target &&
		    (bt_addr_le_eq(&evt->addr, &target_addr) || is_partner(&evt->addr))) {
			stale_key_seen = true;
		}
		return;
	}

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
			stale_retry_used = false; /* new command: one stale-key retry allowed */
			code = connect_enter(&evt->addr, evt->has_addr2 ? &evt->addr2 : NULL);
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
			stale_retry_used = false; /* new command: one stale-key retry allowed */
			code = connect_enter(&evt->addr, evt->has_addr2 ? &evt->addr2 : NULL);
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
			/* One stream (one ear) started. Streaming only once every ear
			 * plays, so a pair never ends up on one ear without anyone
			 * noticing. Mealy action on -> STREAM: Nordic's handler starts the
			 * I2S clocks on this event (Teensy build); the laptop starts the
			 * beamformer when it sees STATE 4.
			 */
			if (streams_started == 0) {
				first_stream_ms = now_ms();
			}
			streams_started++;
			LOG_INF("Stream %d of %d started, %d ears connected", streams_started,
				streams_expected, num_connected());
			if (streams_started >= streams_expected &&
			    num_connected() >= streams_expected) {
				stream_enter();
			}
		} else if (evt->type == EVT_NOT_STREAMING) {
			/* nRF Audio restarts the first ear's stream when the second ear joins
			 * the group: don't count it twice.
			 */
			if (streams_started > 0) {
				streams_started--;
			}
		} else if (evt->type == EVT_ACL_CONNECTED) {
			if (!acl_up) {
				acl_up = true; /* still pairing / discovering / configuring */
				report_state(LINK_CONNECTED, CODE_OK);
			}
			if (have_partner && !partner_started && !is_partner(&evt->addr)) {
				partner_connect(); /* first ear is up: now the second */
			}
		} else if ((evt->type == EVT_ACL_FAILED || evt->type == EVT_ACL_DISCONNECTED) &&
			   is_partner(&evt->addr) && num_connected() > 0) {
			/* Second ear failed (not answering, or dropped after its bond was
			 * removed): try again while the first ear stays up.
			 */
			LOG_WRN("Second ear failed (0x%02x); retrying", evt->arg);
			partner_connect();
		} else if (evt->type == EVT_ACL_DISCONNECTED && acl_up && num_connected() == 0 &&
			   stale_key_seen && !stale_retry_used) {
			/* Every ear dropped after an encryption failure on stale keys, and
			 * our bonds are gone now. The device only accepts a connection again
			 * once it's in pairing mode: wait for it to show up in a scan.
			 */
			disconnect_all();      /* stop bt_mgmt looking for the other ear */
			wait_pairing_enter();  /* sets state */
		} else if (evt->type == EVT_ACL_FAILED || evt->type == EVT_NO_VALID_CFG ||
			   (evt->type == EVT_ACL_DISCONNECTED && acl_up && num_connected() == 0)) {
			/* Unable to connect (create failed, pairing/security failed,
			 * or no codec configuration the device accepts).
			 */
			fail_code = CODE_NRF_ERROR;
			disconnect_all();
			state = RIPPLE_CONNECT_FAILED;
		} else if (streams_started > 0 && num_connected() >= streams_expected &&
			   now_ms() - first_stream_ms >= RIPPLE_SET_SETTLE_MS) {
			/* Every ear is connected and audio runs, but fewer stream events
			 * arrived than ears (nRF Audio may report a set as one stream).
			 */
			LOG_WRN("%d stream event(s) for %d ears, all connected: streaming",
				streams_started, streams_expected);
			stream_enter();
		} else if (now_ms() >= connect_deadline_ms) {
			if (streams_started > 0 && num_connected() >= streams_expected) {
				/* Every ear is connected and audio has started, but fewer
				 * stream events arrived than expected (nRF Audio may report
				 * a set as one). Accept it rather than fail.
				 */
				LOG_WRN("%d of %d stream events, %d ears connected: streaming",
					streams_started, streams_expected, num_connected());
				stream_enter();
			} else {
				if (streams_started > 0) {
					LOG_WRN("Only %d of %d ears connected: giving up",
						num_connected(), streams_expected);
				}
				fail_code = CODE_TIMEOUT;
				disconnect_all();
				state = RIPPLE_CONNECT_FAILED;
			}
		}
		/* Otherwise: while not connected, keep waiting. */
		break;

	case RIPPLE_WAIT_PAIRING: {
		bt_addr_le_t first;
		bt_addr_le_t second;
		bool has_second = false;

		if (evt->type == EVT_CMD_DISCONNECT) {
			/* User cancelled */
			reply("DISCONNECT", CODE_OK);
			(void)ripple_scan_stop();
			state = RIPPLE_POLL;
			poll_enter();
		} else if (evt->type == EVT_CMD_SCAN || evt->type == EVT_CMD_CONNECT) {
			reply(evt->type == EVT_CMD_SCAN ? "SCAN" : "CONNECT", CODE_BUSY);
		} else if (evt->type == EVT_CMD_SCAN_STOP) {
			reply("SCANSTOP", CODE_OK);
		} else if (pairing_target_seen(&first, &second, &has_second)) {
			/* It's back at its own address (pairing mode): connect, pairing
			 * from scratch. connect_enter() stops the scan and reports STATE 2.
			 */
			LOG_INF("Device is back; connecting with a fresh pairing");
			code = connect_enter(&first, has_second ? &second : NULL);
			if (code == CODE_OK) {
				state = RIPPLE_CONNECT;
			} else {
				fail_code = code;
				state = RIPPLE_CONNECT_FAILED;
			}
		} else if (now_ms() >= pairing_deadline_ms) {
			LOG_WRN("Device never showed up in pairing mode: giving up");
			(void)ripple_scan_stop();
			fail_code = CODE_PAIRING_NEEDED;
			state = RIPPLE_CONNECT_FAILED;
		}
		/* EVT_ACL_* / stream events: nothing is connected or being connected. */
		break;
	}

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
		} else if (evt->type == EVT_ACL_DISCONNECTED) {
			/* One ear of a pair dropped; the other keeps playing. */
			LOG_WRN("One ear disconnected (0x%02x); %d still connected", evt->arg,
				num_connected());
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
		/* EVT_ACL_CONNECTED / EVT_STREAMING here: a late second ear: ignore. */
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

	case RIPPLE_WAIT_PAIRING:
		/* Nothing: the scan table is checked on every tick above. Found devices
		 * aren't sent as DEV lines; the controller isn't polling.
		 */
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