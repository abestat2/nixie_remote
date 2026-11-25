/* ESP-NOW client side of the link to the Nixie clock.
 *
 * The Atom drives everything: it sends NP_HELLO about once a second and the clock
 * answers with NP_STATUS. If nothing answers the Atom hops Wi-Fi channels (the
 * clock sits on whatever channel its router uses), so the clock never has to tell
 * anyone where it is. See nixie_proto.h for the frames and comms.c in the clock
 * firmware for the other end.
 *
 * Everything that touches ESP-NOW runs on the link task. The receive callback only
 * queues, and the public functions only set flags or queue commands.
 */
#include "link.h"

#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_now.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"

static const char *TAG = "link";

#define HELLO_PERIOD_UP_MS      1000
#define HELLO_PERIOD_HUNT_MS    400
#define HOP_DWELL_MS            700
#define FIRST_DWELL_MS          2000    /* extra time on the last known channel */
#define STATUS_TIMEOUT_MS       3500    /* no STATUS for this long => link is down */
#define OFFER_STALE_MS          3000    /* no beacon for this long => offer is gone */
#define PAIR_TIMEOUT_MS         2500
#define MAX_CHANNEL             13
#define CONSOLE_BYTES           2048

typedef struct {
    uint8_t src[6];
    int8_t  rssi;
    uint8_t len;
    uint8_t data[NP_MAX_FRAME];
} rx_item_t;

typedef struct {
    uint8_t mac[6];
    uint8_t lmk[NP_LMK_LEN];
    uint8_t channel;
} clock_blob_t;

typedef struct {
    uint8_t cmd;
    uint8_t len;
    uint8_t arg[NP_TZ_LEN];
} cmd_item_t;


static QueueHandle_t rx_q;
static QueueHandle_t cmd_q;
static StreamBufferHandle_t console_sb;
static SemaphoreHandle_t lock;          /* guards snap */
static link_snapshot_t snap;

/* link task state */
static link_state_t state = LINK_SEARCHING;
static clock_blob_t clk;                /* the paired clock */
static bool have_clock;
static uint8_t cur_ch = 1;
static uint8_t tx_seq;
static int64_t last_status_ms;
static int64_t last_hello_ms;
static int64_t last_hop_ms;
static int64_t dwell_ms = HOP_DWELL_MS;
static int64_t pair_deadline_ms;
static uint8_t offer_mac[6];
static int8_t offer_rssi;
static int64_t offer_seen_ms;
static char offer_name[NP_NAME_LEN];

/* set from other tasks */
static volatile bool want_pair;
static volatile bool want_unpair;
static volatile bool want_console;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

/* ---------- NVS ---------- */

static void load_clock(void)
{
    nvs_handle_t h;
    if (nvs_open("link", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = sizeof(clk);
    clock_blob_t tmp;
    if (nvs_get_blob(h, "clock", &tmp, &len) == ESP_OK && len == sizeof(tmp)) {
        clk = tmp;
        have_clock = true;
    }
    nvs_close(h);
}

static void save_clock(void)
{
    nvs_handle_t h;
    if (nvs_open("link", NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (have_clock) {
        nvs_set_blob(h, "clock", &clk, sizeof(clk));
    } else {
        nvs_erase_key(h, "clock");
    }
    nvs_commit(h);
    nvs_close(h);
}

/* ---------- radio helpers ---------- */

static void set_channel(uint8_t ch)
{
    cur_ch = ch;
    esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE);
}

static void hop_next(void)
{
    set_channel(cur_ch >= MAX_CHANNEL ? 1 : cur_ch + 1);
    last_hop_ms = now_ms();
    dwell_ms = HOP_DWELL_MS;
}

static esp_err_t set_peer(const uint8_t *mac, bool encrypt, const uint8_t *lmk)
{
    esp_now_peer_info_t pi = {0};
    memcpy(pi.peer_addr, mac, 6);
    pi.channel = 0;                 /* whatever channel the radio is on */
    pi.ifidx = WIFI_IF_STA;
    pi.encrypt = encrypt;
    if (encrypt) {
        memcpy(pi.lmk, lmk, NP_LMK_LEN);
    }
    return esp_now_is_peer_exist(mac) ? esp_now_mod_peer(&pi) : esp_now_add_peer(&pi);
}

static esp_err_t send_frame(const uint8_t *mac, np_type_t type, const void *p1, size_t l1,
                            const void *p2, size_t l2)
{
    uint8_t buf[NP_MAX_FRAME];
    const np_hdr_t h = {.magic = NP_MAGIC, .ver = NP_VERSION, .type = type, .seq = tx_seq++};
    size_t n = sizeof(h);
    if (l1 + l2 > sizeof(buf) - n) {
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(buf, &h, n);
    if (l1) {
        memcpy(buf + n, p1, l1);
        n += l1;
    }
    if (l2) {
        memcpy(buf + n, p2, l2);
        n += l2;
    }
    return esp_now_send(mac, buf, n);
}

static void on_recv(const esp_now_recv_info_t *info, const uint8_t *data, int len)
{
    if (len < (int)sizeof(np_hdr_t) || len > NP_MAX_FRAME) {
        return;
    }
    const np_hdr_t *h = (const np_hdr_t *)data;
    if (h->magic != NP_MAGIC || h->ver != NP_VERSION) {
        return;
    }
    rx_item_t it;
    memcpy(it.src, info->src_addr, 6);
    it.rssi = info->rx_ctrl ? info->rx_ctrl->rssi : 0;
    it.len = (uint8_t)len;
    memcpy(it.data, data, len);
    xQueueSend(rx_q, &it, 0);
}

/* ---------- receive handling ---------- */

static bool from_clock(const uint8_t *src)
{
    return have_clock && memcmp(clk.mac, src, 6) == 0;
}

static void handle_rx(const rx_item_t *it)
{
    np_hdr_t h;
    memcpy(&h, it->data, sizeof(h));
    const uint8_t *p = it->data + sizeof(h);
    const size_t plen = it->len - sizeof(h);

    switch (h.type) {
    case NP_PAIR_BEACON:
        if ((state == LINK_SEARCHING || state == LINK_OFFER) && plen >= sizeof(np_beacon_t)) {
            const int64_t now = now_ms();
            const bool same = memcmp(offer_mac, it->src, 6) == 0;
            const bool stale = now - offer_seen_ms > OFFER_STALE_MS;
            /* With several clocks in range, offer the loudest one (the one nearby). */
            if (same || stale || it->rssi > offer_rssi + 6) {
                memcpy(offer_mac, it->src, 6);
                np_beacon_t b;
                memcpy(&b, p, sizeof(b));
                memcpy(offer_name, b.name, sizeof(offer_name));
                offer_name[sizeof(offer_name) - 1] = '\0';
                offer_rssi = it->rssi;
                offer_seen_ms = now;
            }
        }
        break;

    case NP_PAIR_ACCEPT:
        if (state == LINK_PAIRING && memcmp(offer_mac, it->src, 6) == 0 && plen >= sizeof(np_accept_t)) {
            np_accept_t acc;
            memcpy(&acc, p, sizeof(acc));
            memcpy(clk.mac, offer_mac, 6);
            memcpy(clk.lmk, acc.lmk, NP_LMK_LEN);
            clk.channel = cur_ch;
            if (set_peer(clk.mac, true, clk.lmk) == ESP_OK) {
                have_clock = true;
                save_clock();
                state = LINK_WAITING;
                last_status_ms = 0;
                last_hop_ms = now_ms();
                dwell_ms = FIRST_DWELL_MS;
                ESP_LOGI(TAG, "paired with %s", offer_name);
            } else {
                ESP_LOGE(TAG, "could not enable encryption for the new peer");
                state = LINK_SEARCHING;
            }
        }
        break;

    case NP_STATUS:
        if (from_clock(it->src) && plen >= sizeof(np_status_t)) {
            np_status_t s;
            memcpy(&s, p, sizeof(s));
            size_t qr_len = s.qr_len;
            if (qr_len > plen - sizeof(s) || qr_len >= NP_MAX_QR_LEN) {
                qr_len = 0;
            }
            s.tz[NP_TZ_LEN - 1] = '\0';

            xSemaphoreTake(lock, portMAX_DELAY);
            snap.status = s;
            snap.have_status = true;
            memcpy(snap.qr, p + sizeof(s), qr_len);
            snap.qr[qr_len] = '\0';
            snap.epoch_at_rx = s.epoch;
            snap.rx_us = esp_timer_get_time();
            xSemaphoreGive(lock);

            last_status_ms = now_ms();
            if (state != LINK_UP) {
                ESP_LOGI(TAG, "clock found on channel %u", cur_ch);
            }
            state = LINK_UP;
            if (clk.channel != cur_ch) {
                clk.channel = cur_ch;       /* try this channel first next boot */
                save_clock();
            }
        }
        break;

    case NP_ACK:
        if (from_clock(it->src) && plen >= sizeof(np_ack_t)) {
            np_ack_t a;
            memcpy(&a, p, sizeof(a));
            xSemaphoreTake(lock, portMAX_DELAY);
            snap.ack_cmd = a.cmd;
            snap.ack_result = a.result;
            snap.ack_count++;
            xSemaphoreGive(lock);
        }
        break;

    case NP_CONSOLE:
        if (from_clock(it->src) && plen) {
            xStreamBufferSend(console_sb, p, plen, 0);
        }
        break;

    default:
        break;
    }
}

/* ---------- state machine ---------- */

static void do_unpair(void)
{
    if (have_clock) {
        esp_now_del_peer(clk.mac);
    }
    have_clock = false;
    save_clock();
    xSemaphoreTake(lock, portMAX_DELAY);
    snap.have_status = false;
    snap.qr[0] = '\0';
    xSemaphoreGive(lock);
    state = LINK_SEARCHING;
    offer_seen_ms = 0;
    last_hop_ms = now_ms();
    dwell_ms = HOP_DWELL_MS;
    ESP_LOGI(TAG, "forgot the clock");
}

static void tick(void)
{
    const int64_t now = now_ms();

    if (want_unpair) {
        want_unpair = false;
        do_unpair();
    }

    switch (state) {
    case LINK_SEARCHING:
        want_pair = false;
        if (now - offer_seen_ms <= OFFER_STALE_MS && offer_seen_ms != 0) {
            state = LINK_OFFER;
        } else if (now - last_hop_ms >= dwell_ms) {
            hop_next();
        }
        break;

    case LINK_OFFER:
        if (now - offer_seen_ms > OFFER_STALE_MS) {
            want_pair = false;
            state = LINK_SEARCHING;
        } else if (want_pair) {
            want_pair = false;
            if (set_peer(offer_mac, false, NULL) == ESP_OK &&
                send_frame(offer_mac, NP_PAIR_REQUEST, NULL, 0, NULL, 0) == ESP_OK) {
                pair_deadline_ms = now + PAIR_TIMEOUT_MS;
                state = LINK_PAIRING;
            }
        }
        break;

    case LINK_PAIRING:
        if (now > pair_deadline_ms) {
            ESP_LOGW(TAG, "pairing timed out");
            esp_now_del_peer(offer_mac);
            state = LINK_OFFER;
        }
        break;

    case LINK_WAITING:
    case LINK_UP: {
        if (state == LINK_UP && now - last_status_ms > STATUS_TIMEOUT_MS) {
            ESP_LOGW(TAG, "lost the clock, searching channels");
            state = LINK_WAITING;
            last_hop_ms = now;
            dwell_ms = FIRST_DWELL_MS;
        }
        if (state == LINK_WAITING && now - last_hop_ms >= dwell_ms) {
            hop_next();
        }
        const int64_t period = state == LINK_UP ? HELLO_PERIOD_UP_MS : HELLO_PERIOD_HUNT_MS;
        if (now - last_hello_ms >= period) {
            last_hello_ms = now;
            const np_hello_t hello = {.flags = want_console ? NP_HELLO_CONSOLE : 0};
            send_frame(clk.mac, NP_HELLO, &hello, sizeof(hello), NULL, 0);
        }
        cmd_item_t c;
        while (state == LINK_UP && xQueueReceive(cmd_q, &c, 0) == pdTRUE) {
            const np_cmd_t hdr = {.cmd = c.cmd, .arg_len = c.len};
            send_frame(clk.mac, NP_CMD, &hdr, sizeof(hdr), c.arg, c.len);
        }
        break;
    }
    }

    xSemaphoreTake(lock, portMAX_DELAY);
    snap.state = state;
    snap.channel = cur_ch;
    memcpy(snap.offer_name, offer_name, sizeof(snap.offer_name));
    xSemaphoreGive(lock);
}

static void link_task(void *arg)
{
    for (;;) {
        rx_item_t it;
        if (xQueueReceive(rx_q, &it, pdMS_TO_TICKS(50)) == pdTRUE) {
            handle_rx(&it);
        }
        tick();
    }
}

/* ---------- public API ---------- */

void link_init(void)
{
    lock = xSemaphoreCreateMutex();
    rx_q = xQueueCreate(8, sizeof(rx_item_t));
    cmd_q = xQueueCreate(4, sizeof(cmd_item_t));
    console_sb = xStreamBufferCreate(CONSOLE_BYTES, 1);
    configASSERT(lock && rx_q && cmd_q && console_sb);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));     /* never miss a frame */

    ESP_ERROR_CHECK(esp_now_init());
    ESP_ERROR_CHECK(esp_now_set_pmk((const uint8_t *)NP_PMK));
    ESP_ERROR_CHECK(esp_now_register_recv_cb(on_recv));

    load_clock();
    if (have_clock && set_peer(clk.mac, true, clk.lmk) == ESP_OK) {
        state = LINK_WAITING;
        set_channel(clk.channel >= 1 && clk.channel <= MAX_CHANNEL ? clk.channel : 1);
        dwell_ms = FIRST_DWELL_MS;
        ESP_LOGI(TAG, "paired clock found in NVS, trying channel %u", cur_ch);
    } else {
        have_clock = false;
        state = LINK_SEARCHING;
        set_channel(1);
    }
    last_hop_ms = now_ms();

    xTaskCreate(link_task, "link", 4096, NULL, 5, NULL);
}

void link_get(link_snapshot_t *out)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    *out = snap;
    xSemaphoreGive(lock);
}

void link_pair(void)
{
    want_pair = true;
}

void link_unpair(void)
{
    want_unpair = true;
}

void link_send_cmd(np_cmd_id_t cmd, const void *arg, uint8_t arg_len)
{
    cmd_item_t c = {.cmd = cmd, .len = arg_len};
    if (arg_len > sizeof(c.arg)) {
        return;
    }
    if (arg_len) {
        memcpy(c.arg, arg, arg_len);
    }
    xQueueSend(cmd_q, &c, 0);
}

void link_set_console(bool on)
{
    want_console = on;
}

size_t link_console_read(char *out, size_t max)
{
    return xStreamBufferReceive(console_sb, out, max, 0);
}
