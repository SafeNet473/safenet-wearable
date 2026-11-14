/* Wearable voice link: see sn_call.h. The ISO and audio parts come from
 * LE_Audio's cis_duplex peripheral. */
#include <errno.h>
#include <string.h>
#include <lc3.h>
#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/iso.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/logging/log.h>

#include "safenet_proto.h"
#include "sn_call.h"
#include "voice_crypto.h"
#include "sn_txpower.h"

LOG_MODULE_REGISTER(sn_call, LOG_LEVEL_INF);

#define FRAME_US       10000
#define RATE_HZ        16000
#define PCM_N          160
#define SDU_LEN        SN_VOICE_FRAME_OCTETS
#define TX_SDUS_QUEUED 2
BUILD_ASSERT(SN_VOICE_LC3_OCTETS == CONFIG_CIS_OCTETS);
BUILD_ASSERT(VOICE_CRYPTO_OVERHEAD == SN_VOICE_CRYPTO_OVERHEAD);
BUILD_ASSERT(SDU_LEN <= CONFIG_BT_ISO_TX_MTU && SDU_LEN <= CONFIG_BT_ISO_RX_MTU);

NET_BUF_POOL_FIXED_DEFINE(tx_pool, TX_SDUS_QUEUED, BT_ISO_SDU_BUF_SIZE(CONFIG_BT_ISO_TX_MTU),
			  CONFIG_BT_CONN_TX_USER_DATA_SIZE, NULL);
static K_SEM_DEFINE(tx_slots, 0, TX_SDUS_QUEUED);

struct rx_item {
	void *fifo_reserved;
	struct net_buf *buf;
	bool valid;
};
K_MEM_SLAB_DEFINE_STATIC(rx_slab, sizeof(struct rx_item), CONFIG_BT_ISO_RX_BUF_COUNT, 4);
static K_FIFO_DEFINE(rx_fifo);

static const struct sn_call_io *io;
static sn_call_state_cb_t state_cb;
static struct bt_iso_chan iso_chan;
static struct bt_conn *volatile conn_ref;
static volatile bool cis_up;
static atomic_t live;
static bool audio_held; /* io->start() taken while live; audio_work only */

/* The audio path follows `live`, applied on the system work queue: starting or
 * stopping it blocks for a few ms (HF clock, I2S), and sn_call_reset() can be
 * called from the Bluetooth thread. */
static void audio_handler(struct k_work *w)
{
	bool want = atomic_get(&live);

	if (want && !audio_held) {
		int err = io->start(RATE_HZ);

		audio_held = (err == 0);
		if (err) {
			LOG_ERR("live without audio: %d", err);
		}
	} else if (!want && audio_held) {
		io->stop();
		audio_held = false;
	}
}
static K_WORK_DEFINE(audio_work, audio_handler);
static volatile enum sn_call_state state;
static uint16_t tx_seq, probe_counter;
static volatile uint16_t rx_ok, rx_missing;
static struct sn_call_stats stats;
static volatile int8_t link_dbm = 8;
static volatile int8_t sel_conn = SN_TXP_NONE;
static volatile bool test_drop;
static volatile int64_t last_valid_ms;

/* No valid SDU for SN_VOICE_SILENT_MS: drop the link ourselves and advertise
 * again at once, instead of waiting for the supervision timeout. */
static void silence_handler(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(silence_work, silence_handler);

/* An anchor that connects and never opens a CIS holds our only connection
 * slot, so we couldn't be reached or advertise connectable (review F-29, and
 * the leftover link of F-10). Drop such a link after this long. */
#define CIS_WAIT_MS 3000

static void cis_wait_handler(struct k_work *w)
{
	if (conn_ref && !cis_up) {
		LOG_WRN("anchor connected but no CIS in %d ms: dropping the link", CIS_WAIT_MS);
		(void)bt_conn_disconnect(conn_ref, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}
static K_WORK_DELAYABLE_DEFINE(cis_wait_work, cis_wait_handler);

/* Power changes send HCI commands, which can't wait in a BT callback. */
static void txp_handler(struct k_work *w)
{
	int8_t sel;

	if (conn_ref && sn_txp_conn(conn_ref, link_dbm, &sel) == 0) {
		sel_conn = sel;
	}
}
static K_WORK_DEFINE(txp_work, txp_handler);

static void set_state(enum sn_call_state st)
{
	if (state == st) {
		return;
	}
	state = st;
	LOG_INF("call state %d", st);
	if (state_cb) {
		state_cb(st);
	}
}

/* ---- ISO ---------------------------------------------------------------- */

static void iso_recv(struct bt_iso_chan *chan, const struct bt_iso_recv_info *info,
		     struct net_buf *buf)
{
	struct rx_item *item;

	if (k_mem_slab_alloc(&rx_slab, (void **)&item, K_NO_WAIT) != 0) {
		return;
	}
	item->buf = net_buf_ref(buf);
	item->valid = (info->flags & BT_ISO_FLAGS_VALID) && buf->len == SDU_LEN;
	k_fifo_put(&rx_fifo, item);
}

static void iso_sent(struct bt_iso_chan *chan)
{
	k_sem_give(&tx_slots);
}

static void iso_connected(struct bt_iso_chan *chan)
{
	const struct bt_iso_chan_path path = {
		.pid = BT_ISO_DATA_PATH_HCI,
		.format = BT_HCI_CODING_FORMAT_TRANSPARENT,
	};

	if (bt_iso_setup_data_path(chan, BT_HCI_DATAPATH_DIR_HOST_TO_CTLR, &path) ||
	    bt_iso_setup_data_path(chan, BT_HCI_DATAPATH_DIR_CTLR_TO_HOST, &path)) {
		LOG_ERR("CIS data path failed");
	}
	tx_seq = 0;
	cis_up = true;
	k_work_cancel_delayable(&cis_wait_work);
	k_sem_reset(&tx_slots);
	for (int i = 0; i < TX_SDUS_QUEUED; i++) {
		k_sem_give(&tx_slots);
	}
	set_state(atomic_get(&live) ? SN_CALL_LIVE : SN_CALL_PROBING);
	k_work_submit(&txp_work);
	last_valid_ms = k_uptime_get();
	k_work_reschedule(&silence_work, K_MSEC(100));
}

static void iso_disconnected(struct bt_iso_chan *chan, uint8_t reason)
{
	cis_up = false;
	(void)bt_iso_remove_data_path(chan, BT_HCI_DATAPATH_DIR_HOST_TO_CTLR);
	(void)bt_iso_remove_data_path(chan, BT_HCI_DATAPATH_DIR_CTLR_TO_HOST);
}

static struct bt_iso_chan_ops iso_ops = {
	.recv = iso_recv,
	.sent = iso_sent,
	.connected = iso_connected,
	.disconnected = iso_disconnected,
};

static struct bt_iso_chan_io_qos tx_qos = {.sdu = SDU_LEN, .phy = BT_GAP_LE_PHY_2M};
static struct bt_iso_chan_io_qos rx_qos = {.sdu = SDU_LEN, .phy = BT_GAP_LE_PHY_2M};
static struct bt_iso_chan_qos qos = {.tx = &tx_qos, .rx = &rx_qos};

static int iso_accept(const struct bt_iso_accept_info *info, struct bt_iso_chan **chan)
{
	*chan = &iso_chan;
	return 0;
}

static struct bt_iso_server iso_server = {.accept = iso_accept};

/* ---- Frames ------------------------------------------------------------- */

static void encoder_thread(void *a, void *b, void *c)
{
	static lc3_encoder_mem_16k_t mem;
	static int16_t pcm[PCM_N];
	static uint8_t lc3[SN_VOICE_LC3_OCTETS];
	static uint8_t sdu[SDU_LEN];
	lc3_encoder_t enc = lc3_setup_encoder(FRAME_US, RATE_HZ, 0, &mem);

	while (1) {
		k_sem_take(&tx_slots, K_FOREVER);
		if (!cis_up) {
			continue;
		}

		int err = 0;

		if (atomic_get(&live)) {
			size_t got = io->capture(pcm, PCM_N);

			if (got < PCM_N) {
				memset(pcm + got, 0, (PCM_N - got) * sizeof(pcm[0]));
			}
			lc3_encode(enc, LC3_PCM_FORMAT_S16, pcm, 1, sizeof(lc3), lc3);
			err = voice_crypto_seal(lc3, sizeof(lc3), sdu);
		} else {
			/* Mic stays off: say what we received instead. */
			sn_voice_probe_t p = {
				.session = SN_VOICE_SESSION_PROBE,
				.counter = probe_counter++,
				.rx_ok = rx_ok,
				.rx_missing = rx_missing,
			};

			memset(sdu, 0, sizeof(sdu));
			memcpy(sdu, &p, sizeof(p));
		}

		struct net_buf *buf = err ? NULL : net_buf_alloc(&tx_pool, K_NO_WAIT);

		if (buf) {
			net_buf_reserve(buf, BT_ISO_CHAN_SEND_RESERVE);
			net_buf_add_mem(buf, sdu, sizeof(sdu));
			if (bt_iso_chan_send(&iso_chan, buf, tx_seq++) >= 0) {
				stats.tx_frames++;
				continue;
			}
			net_buf_unref(buf);
		}
		stats.tx_dropped++;
		k_sleep(K_USEC(FRAME_US));
		k_sem_give(&tx_slots);
	}
}
K_THREAD_DEFINE(call_enc, 16384, encoder_thread, NULL, NULL, NULL, 5, 0, 100);

static void decoder_thread(void *a, void *b, void *c)
{
	static lc3_decoder_mem_16k_t mem;
	static int16_t pcm[PCM_N];
	static uint8_t lc3[SN_VOICE_LC3_OCTETS];
	lc3_decoder_t dec = lc3_setup_decoder(FRAME_US, RATE_HZ, 0, &mem);

	while (1) {
		struct rx_item *it = k_fifo_get(&rx_fifo, K_FOREVER);
		bool play = atomic_get(&live);
		bool good = false;

		if (!it->valid) {
			rx_missing++;
		} else {
			rx_ok++;
			last_valid_ms = k_uptime_get();
			if (sys_get_le32(it->buf->data) == SN_VOICE_SESSION_PROBE) {
				play = false; /* the root isn't live yet: silence */
				if (atomic_get(&live)) {
					memset(pcm, 0, sizeof(pcm));
					io->play(pcm, PCM_N);
				}
			} else if (voice_crypto_open(it->buf->data, it->buf->len, lc3) == 0) {
				good = true;
				play = true;
			}
		}
		if (play) {
			lc3_decode(dec, good ? lc3 : NULL, sizeof(lc3), LC3_PCM_FORMAT_S16, pcm, 1);
			io->play(pcm, PCM_N);
			if (good) {
				stats.rx_frames++;
			} else {
				stats.rx_plc++;
			}
		}
		net_buf_unref(it->buf);
		k_mem_slab_free(&rx_slab, it);
	}
}
K_THREAD_DEFINE(call_dec, 6144, decoder_thread, NULL, NULL, NULL, 5, 0, 100);

/* ---- ACL ---------------------------------------------------------------- */

static void connected(struct bt_conn *conn, uint8_t err)
{
	if (err || conn_ref) {
		return;
	}
	conn_ref = bt_conn_ref(conn);
	sel_conn = SN_TXP_NONE;
	LOG_INF("anchor connected");
	k_work_submit(&txp_work);
	k_work_reschedule(&cis_wait_work, K_MSEC(CIS_WAIT_MS));
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	if (conn != conn_ref) {
		return;
	}
	bt_conn_unref(conn_ref);
	conn_ref = NULL;
	cis_up = false;
	k_work_cancel_delayable(&cis_wait_work);
	LOG_INF("anchor disconnected: 0x%02x", reason);
	if (test_drop) {
		test_drop = false;
		set_state(SN_CALL_LOST); /* the 'x' test: act as if the radio dropped */
	} else if (reason == SN_VOICE_DISC_ENDED) {
		set_state(SN_CALL_ENDED);
	} else if (reason == SN_VOICE_DISC_MOVING) {
		set_state(SN_CALL_MOVING);
	} else if (reason == BT_HCI_ERR_LOCALHOST_TERM_CONN) {
		set_state(SN_CALL_IDLE); /* we hung up: sn_call_reset() */
	} else {
		set_state(SN_CALL_LOST);
	}
}

BT_CONN_CB_DEFINE(call_conn_cbs) = {
	.connected = connected,
	.disconnected = disconnected,
};

/* ---- API ---------------------------------------------------------------- */

int sn_call_init(const struct sn_call_io *call_io, sn_call_state_cb_t cb)
{
	int err;

	io = call_io;
	state_cb = cb;
	iso_chan.ops = &iso_ops;
	iso_chan.qos = &qos;
	err = voice_crypto_init();
	if (err) {
		LOG_ERR("voice crypto: %d", err);
		return err; /* never fall back to calls in the clear */
	}
	/* No audio yet: probe frames need neither mic nor speaker. The path is
	 * started when the call goes live and stopped on reset. */
	return bt_iso_server_register(&iso_server);
}

void sn_call_go_live(void)
{
	if (atomic_set(&live, 1) == 0) {
		k_work_submit(&audio_work);
		LOG_WRN("going live: mic on");
		if (cis_up) {
			set_state(SN_CALL_LIVE);
		}
	}
}

void sn_call_reset(void)
{
	atomic_set(&live, 0);
	k_work_submit(&audio_work);
	if (conn_ref) {
		(void)bt_conn_disconnect(conn_ref, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
	(void)voice_crypto_new_call();
	probe_counter = 0;
	rx_ok = rx_missing = 0;
	stats.relinks = 0;
	set_state(SN_CALL_IDLE);
}

void sn_call_set_tx_power(int8_t dbm)
{
	link_dbm = dbm;
	k_work_submit(&txp_work);
}

int sn_call_link_info(int8_t *rssi, int8_t *conn_dbm, struct sn_iso_quality *q)
{
	struct bt_conn *c = conn_ref ? bt_conn_ref(conn_ref) : NULL;
	int err = -ENOTCONN;

	*rssi = 0;
	if (c) {
		err = sn_txp_rssi(c, rssi);
		bt_conn_unref(c);
	}
	*conn_dbm = sel_conn;
	memset(q, 0, sizeof(*q));
	if (cis_up) {
		(void)sn_txp_iso_quality(&iso_chan, q);
	}
	return err;
}

static void silence_handler(struct k_work *w)
{
	if (!cis_up || !conn_ref) {
		return;
	}
	if (k_uptime_get() - last_valid_ms > SN_VOICE_SILENT_MS) {
		LOG_WRN("link silent for %d ms, dropping it", SN_VOICE_SILENT_MS);
		test_drop = true; /* reported as LOST: keep answering */
		(void)bt_conn_disconnect(conn_ref, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		return;
	}
	k_work_reschedule(&silence_work, K_MSEC(100));
}

void sn_call_test_drop(void)
{
	if (conn_ref) {
		test_drop = true;
		(void)bt_conn_disconnect(conn_ref, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}

enum sn_call_state sn_call_state(void)
{
	return state;
}

void sn_call_stats(struct sn_call_stats *out)
{
	*out = stats;
}
