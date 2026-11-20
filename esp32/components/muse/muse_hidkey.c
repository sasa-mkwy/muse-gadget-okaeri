/* Local (2026-11-13): see muse_hidkey.h. A BLE HID host for one keypad:
 * scan, connect, pair (Just Works, the keypad has no display), find the HID
 * service (0x1812), subscribe to every input report, and turn F17/F18/F19
 * going down and up into the gadget's buttons (key_task).
 *
 * The phone link keeps its own pairing rules: they're switched to "no
 * input/output, no MITM" only while this connection pairs, then put back.
 *
 * Once paired, the keypad's address is kept in NVS and the gadget connects
 * again by itself: after a reboot, and whenever the keypad drops the link
 * (it advertises again when a key is pressed; that first press is lost). */

#include "muse_hidkey.h"

#include "sdkconfig.h"

#if CONFIG_BT_NIMBLE_ENABLED && CONFIG_BT_NIMBLE_ROLE_CENTRAL && CONFIG_BT_NIMBLE_GATT_CLIENT

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "nvs.h"

#include "muse_input.h"
#include "muse_presence.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_voice.h"

static const char *TAG = "keys";

#define UUID_HID        0x1812
#define UUID_REPORT_MAP 0x2A4B
#define UUID_CCCD       0x2902
#define UUID_REPORT_REF 0x2908
#define MAX_CHRS        20
#define SCAN_MS         10000
#define FIND_MS         15000
#define CONNECT_MS      10000
#define LOOK_MS         3000     /* own scan while the keypad is away */
#define HEAR_MS         5000     /* then let the presence rounds listen for it */
#define SLOW_AFTER_US   (10LL * 60 * 1000000)
#define SLOW_GAP_MS     30000    /* not heard for 10 min: look less often */
#define AWAY_POLL_MS    10000    /* away from home: only check whether we're back */
#define NVS_NS          "hidkey"

/* The keys (an MK321BT keypad, set up to send these) and what they do (key_task). */
#define KEY_MAIN 0x6C   /* F17: tap sleeps or wakes, hold talks */
#define KEY_A    0x6D   /* F18: tap stops the reply, hold says it again */
#define KEY_B    0x6E   /* F19: tap turns up, hold turns down */
#define TALK_HOLD_MS   300
#define REPLAY_HOLD_MS 600
#define VOL_HOLD_MS    500
#define VOL_REPEAT_MS  400
#define VOL_STEP       10
#define VOL_MIN        10   /* holding never goes silent */

#define EV_SCAN_DONE  BIT0
#define EV_FOUND      BIT1
#define EV_CONNECTED  BIT2
#define EV_CONN_FAIL  BIT3
#define EV_GONE       BIT4
#define EV_WANT       BIT5

typedef struct {
    uint16_t val;
    uint16_t uuid;
    uint8_t props;
    uint16_t cccd;
    uint16_t ref;
    bool subscribed;   /* its notifications turned on: input is taken from it */
} chr_t;

static EventGroupHandle_t s_ev;
static QueueHandle_t s_keys;        /* uint8_t: keycode, top bit = down */
static TaskHandle_t s_task;
static volatile bool s_want;        /* keep the keypad connected */
static volatile bool s_scan_only;
static volatile bool s_pairing;     /* first time: any HID device, log in detail */
static volatile bool s_have_target;
static volatile bool s_scanning;    /* link_task's own scan is running (not presence's) */
static volatile uint32_t s_gen;     /* bumped by every command that changes what's wanted */
static ble_addr_t s_target;         /* the saved keypad (only "ready" in pairing changes it) */
static ble_addr_t s_pair_addr;      /* pairing: the candidate, kept apart until it's ready */
static volatile bool s_pair_have;   /* pairing: s_pair_addr is set (pair=, or heard) */
static volatile uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;
static const char *s_where = "off";

/* Discovery, run from NimBLE's host task, one connection at a time. */
static uint16_t s_svc_start, s_svc_end;
static chr_t s_chrs[MAX_CHRS];
static int s_nchrs;
static int s_op;                    /* the next step in next_op() */
static uint8_t s_map[512];
static int s_map_len;
static uint8_t s_prev[8];           /* the last keyboard report, whichever handle sent it */
static volatile bool s_ready;       /* encrypted, bonded and subscribed: input is taken */
static atomic_bool s_lost;          /* a key edge didn't fit the queue: key_task lets go of all */

/* The phone link's pairing rules, while ours are in. */
static bool s_sm_swapped;
static uint8_t s_io_cap, s_mitm;

static int conn_event(struct ble_gap_event *ev, void *arg);
static void next_op(void);

static void addr_str(const ble_addr_t *a, char *out)
{
    sprintf(out, "%02X:%02X:%02X:%02X:%02X:%02X", a->val[5], a->val[4], a->val[3], a->val[2], a->val[1],
            a->val[0]);
}

static bool parse_addr(const char *s, ble_addr_t *a)
{
    unsigned b[6];
    char tail;
    memset(a, 0, sizeof(*a));
    if (sscanf(s, "%x:%x:%x:%x:%x:%x%c", &b[5], &b[4], &b[3], &b[2], &b[1], &b[0], &tail) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        if (b[i] > 0xFF) {
            return false;
        }
        a->val[i] = (uint8_t)b[i];
    }
    return true;
}

static const char *key_name(uint8_t k, char *buf)
{
    if (k >= 0x04 && k <= 0x1D) {
        sprintf(buf, "%c", 'A' + k - 0x04);
    } else if (k >= 0x1E && k <= 0x27) {
        sprintf(buf, "%c", k == 0x27 ? '0' : '1' + k - 0x1E);
    } else if (k >= 0x3A && k <= 0x45) {
        sprintf(buf, "F%d", k - 0x3A + 1);
    } else if (k >= 0x68 && k <= 0x73) {
        sprintf(buf, "F%d", k - 0x68 + 13);
    } else {
        sprintf(buf, "0x%02X", k);
    }
    return buf;
}

static void log_hex(const char *what, uint16_t handle, const uint8_t *d, int n)
{
    char line[3 * 32 + 1];
    for (int off = 0; off < n; off += 32) {
        int m = n - off < 32 ? n - off : 32;
        for (int i = 0; i < m; i++) {
            sprintf(line + 3 * i, "%02X ", d[off + i]);
        }
        line[3 * m - 1] = '\0';
        ESP_LOGI(TAG, "%s h=%u +%d: %s", what, handle, off, line);
    }
}

/* ---- the saved keypad */

static void save(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "can't save");
        return;
    }
    if (s_have_target) {
        uint8_t b[7] = {s_target.type};
        memcpy(b + 1, s_target.val, 6);
        nvs_set_blob(h, "addr", b, sizeof(b));
    } else {
        nvs_erase_key(h, "addr");
    }
    nvs_set_u8(h, "on", s_want);
    nvs_commit(h);
    nvs_close(h);
}

static bool load(bool *on)
{
    nvs_handle_t h;
    uint8_t b[7], u = 0;
    size_t len = sizeof(b);
    *on = false;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    bool ok = nvs_get_blob(h, "addr", b, &len) == ESP_OK && len == sizeof(b);
    nvs_get_u8(h, "on", &u);
    nvs_close(h);
    if (ok) {
        s_target.type = b[0];
        memcpy(s_target.val, b + 1, 6);
        *on = u;
    }
    return ok;
}

/* ---- advertisements */

static bool adv_hid(const uint8_t *d, int len, char *name, size_t cap)
{
    bool hid = false;
    name[0] = '\0';
    for (int i = 0; i + 1 < len;) {
        int l = d[i];
        if (l == 0 || i + 1 + l > len) {
            break;
        }
        uint8_t t = d[i + 1];
        const uint8_t *p = d + i + 2;
        int pl = l - 1;
        if (t == 0x02 || t == 0x03) {   /* 16-bit service UUIDs */
            for (int j = 0; j + 1 < pl; j += 2) {
                if ((p[j] | p[j + 1] << 8) == UUID_HID) {
                    hid = true;
                }
            }
        } else if (t == 0x19 && pl >= 2) {   /* appearance: 0x03C0-0x03C4 HID */
            int a = p[0] | p[1] << 8;
            if (a >= 0x03C0 && a <= 0x03C4) {
                hid = true;
            }
        } else if ((t == 0x08 || t == 0x09) && !name[0]) {
            int n = pl < (int)cap - 1 ? pl : (int)cap - 1;
            memcpy(name, p, n);
            name[n] = '\0';
        }
        i += 1 + l;
    }
    return hid;
}

static bool is_target(const ble_addr_t *a)
{
    return s_have_target && a->type == s_target.type && !memcmp(a->val, s_target.val, 6);
}

void muse_hidkey_heard(uint8_t type, const uint8_t val[6])
{
    ble_addr_t a = {.type = type};
    memcpy(a.val, val, 6);
    if (s_ev && s_want && !s_pairing && s_conn == BLE_HS_CONN_HANDLE_NONE && is_target(&a)) {
        xEventGroupSetBits(s_ev, EV_FOUND);
    }
}

static int scan_event(struct ble_gap_event *ev, void *arg)
{
    if (ev->type == BLE_GAP_EVENT_DISC) {
        char name[32];
        bool hid = adv_hid(ev->disc.data, ev->disc.length_data, name, sizeof(name));
        bool match;
        if (s_scan_only) {
            match = hid;
        } else if (s_pairing) {   /* a pair= address doesn't say its type */
            match = s_pair_have ? !memcmp(ev->disc.addr.val, s_pair_addr.val, 6) : hid;
        } else {
            match = is_target(&ev->disc.addr);
        }
        if (!match) {
            return 0;
        }
        if (s_scan_only || s_pairing) {
            char a[18];
            addr_str(&ev->disc.addr, a);
            ESP_LOGI(TAG, "heard %s (type %d) rssi=%d evt=%d hid=%d name=\"%s\"", a, ev->disc.addr.type,
                     ev->disc.rssi, ev->disc.event_type, hid, name);
        }
        if (!s_scan_only && !(xEventGroupGetBits(s_ev) & EV_FOUND)) {
            if (s_pairing) {
                s_pair_addr = ev->disc.addr;   /* the saved keypad stays as it is */
                s_pair_have = true;
            } else {
                s_target = ev->disc.addr;      /* the saved keypad, its address type as heard */
            }
            xEventGroupSetBits(s_ev, EV_FOUND | EV_SCAN_DONE);
            ble_gap_disc_cancel();
        }
    } else if (ev->type == BLE_GAP_EVENT_DISC_COMPLETE) {
        xEventGroupSetBits(s_ev, EV_SCAN_DONE);
    }
    return 0;
}

/* Scans with the presence rounds paused; true if the keypad (or, pairing,
 * any keyboard) was heard. */
static bool scan(int ms)
{
    uint8_t own;
    if (ble_hs_id_infer_auto(0, &own) != 0) {
        own = BLE_OWN_ADDR_PUBLIC;
    }
    struct ble_gap_disc_params p = {
        .itvl = 160,
        .window = 80,
        .passive = 0,
        .filter_duplicates = 1,
    };
    muse_presence_pause(true);
    xEventGroupClearBits(s_ev, EV_SCAN_DONE | EV_FOUND);
    int rc;
    for (int tries = 0;; tries++) {
        rc = ble_gap_disc(own, ms, &p, scan_event, NULL);
        if (rc != BLE_HS_EALREADY || tries >= 30) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(500));   /* the presence round ends within 5 s */
    }
    if (rc != 0) {
        ESP_LOGW(TAG, "scan start rc=%d", rc);
    } else {
        s_scanning = true;
        xEventGroupWaitBits(s_ev, EV_SCAN_DONE, pdTRUE, pdFALSE, pdMS_TO_TICKS(ms + 2000));
        ble_gap_disc_cancel();
        s_scanning = false;
    }
    muse_presence_pause(false);
    return (xEventGroupGetBits(s_ev) & EV_FOUND) != 0;
}

/* ---- pairing rules */

/* A bond (keys from an earlier pairing) for the peer on this link. */
static bool have_bond(uint16_t conn)
{
    struct ble_gap_conn_desc d;
    if (ble_gap_conn_find(conn, &d) != 0) {
        return false;
    }
    struct ble_store_key_sec k;
    struct ble_store_value_sec v;
    memset(&k, 0, sizeof(k));
    k.peer_addr = d.peer_id_addr;
    return ble_store_read_peer_sec(&k, &v) == 0;
}

static void sm_ours(void)
{
    if (!s_sm_swapped) {
        s_io_cap = ble_hs_cfg.sm_io_cap;
        s_mitm = ble_hs_cfg.sm_mitm;
        ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;
        ble_hs_cfg.sm_mitm = 0;
        s_sm_swapped = true;
    }
}

static void sm_restore(void)
{
    if (s_sm_swapped) {
        ble_hs_cfg.sm_io_cap = s_io_cap;
        ble_hs_cfg.sm_mitm = s_mitm;
        s_sm_swapped = false;
    }
}

/* ---- GATT discovery and subscription (host task) */

static int on_write(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *attr, void *arg)
{
    chr_t *c = arg;
    if (err->status != 0 || s_pairing) {
        ESP_LOGI(TAG, "subscribe h=%u -> status %d", c->val, err->status);
    }
    c->subscribed = err->status == 0;
    next_op();
    return 0;
}

static int on_read_ref(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *attr, void *arg)
{
    chr_t *c = arg;
    if (err->status == 0 && attr && OS_MBUF_PKTLEN(attr->om) >= 2) {
        uint8_t b[2];
        os_mbuf_copydata(attr->om, 0, 2, b);
        ESP_LOGI(TAG, "report h=%u: id %u, %s", c->val, b[0],
                 b[1] == 1 ? "input" : b[1] == 2 ? "output" : b[1] == 3 ? "feature" : "?");
    } else {
        ESP_LOGI(TAG, "report h=%u: reference not readable (status %d)", c->val, err->status);
    }
    next_op();
    return 0;
}

static int on_read_map(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *attr, void *arg)
{
    if (err->status == 0 && attr) {
        int n = OS_MBUF_PKTLEN(attr->om);
        if (s_map_len + n > (int)sizeof(s_map)) {
            n = sizeof(s_map) - s_map_len;
        }
        os_mbuf_copydata(attr->om, 0, n, s_map + s_map_len);
        s_map_len += n;
        return 0;
    }
    if (err->status == BLE_HS_EDONE) {
        ESP_LOGI(TAG, "report map: %d bytes", s_map_len);
        log_hex("map", 0, s_map, s_map_len);
    } else {
        ESP_LOGI(TAG, "report map not readable (status %d)", err->status);
    }
    next_op();
    return 0;
}

/* Steps after discovery: pairing, read every Report Reference and the Report
 * Map for the log; then subscribe to every characteristic that notifies. */
static void next_op(void)
{
    uint16_t conn = s_conn;
    if (conn == BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    for (;;) {
        int op = s_op++;
        if (op < s_nchrs) {
            chr_t *c = &s_chrs[op];
            if (s_pairing && c->ref && ble_gattc_read(conn, c->ref, on_read_ref, c) == 0) {
                return;
            }
        } else if (op == s_nchrs) {
            for (int i = 0; s_pairing && i < s_nchrs; i++) {
                if (s_chrs[i].uuid == UUID_REPORT_MAP) {
                    s_map_len = 0;
                    if (ble_gattc_read_long(conn, s_chrs[i].val, 0, on_read_map, NULL) == 0) {
                        return;
                    }
                }
            }
        } else if (op <= 2 * s_nchrs) {
            chr_t *c = &s_chrs[op - s_nchrs - 1];
            if ((c->props & BLE_GATT_CHR_PROP_NOTIFY) && c->cccd) {
                static const uint8_t on[2] = {1, 0};
                if (ble_gattc_write_flat(conn, c->cccd, on, sizeof(on), on_write, c) == 0) {
                    return;
                }
            }
        } else {
            int subs = 0;
            for (int i = 0; i < s_nchrs; i++) {
                subs += s_chrs[i].subscribed;
            }
            if (!subs) {
                ESP_LOGW(TAG, "no input could be subscribed: disconnecting");
                s_where = "no input";
                ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
                return;
            }
            s_ready = true;
            s_where = "connected";
            ESP_LOGI(TAG, "ready");
            if (s_pairing) {
                /* The new keypad replaces the saved one (and its bond). */
                if (s_have_target && memcmp(&s_target, &s_pair_addr, sizeof(s_target)) != 0) {
                    ble_store_util_delete_peer(&s_target);
                }
                s_target = s_pair_addr;
                s_have_target = true;
                s_pairing = false;
                save();   /* from now on it connects by itself */
                ESP_LOGI(TAG, "keypad saved");
            }
            return;
        }
    }
}

static int on_dsc(uint16_t conn, const struct ble_gatt_error *err, uint16_t chr_val, const struct ble_gatt_dsc *dsc,
                  void *arg)
{
    if (err->status == 0 && dsc) {
        uint16_t u = dsc->uuid.u.type == BLE_UUID_TYPE_16 ? dsc->uuid.u16.value : 0;
        if (u != UUID_CCCD && u != UUID_REPORT_REF) {
            return 0;
        }
        chr_t *owner = NULL;   /* the characteristic whose value comes last before it */
        for (int i = 0; i < s_nchrs; i++) {
            if (s_chrs[i].val < dsc->handle && (!owner || s_chrs[i].val > owner->val)) {
                owner = &s_chrs[i];
            }
        }
        if (owner) {
            if (u == UUID_CCCD) {
                owner->cccd = dsc->handle;
            } else {
                owner->ref = dsc->handle;
            }
        }
        return 0;
    }
    if (err->status != BLE_HS_EDONE) {
        ESP_LOGW(TAG, "descriptor discovery status %d", err->status);
    }
    s_op = 0;
    next_op();
    return 0;
}

static int on_chr(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_chr *chr, void *arg)
{
    if (err->status == 0 && chr) {
        if (s_nchrs < MAX_CHRS) {
            chr_t *c = &s_chrs[s_nchrs++];
            memset(c, 0, sizeof(*c));
            c->val = chr->val_handle;
            c->props = chr->properties;
            c->uuid = chr->uuid.u.type == BLE_UUID_TYPE_16 ? chr->uuid.u16.value : 0;
            if (s_pairing) {
                ESP_LOGI(TAG, "chr 0x%04X h=%u props=0x%02X", c->uuid, c->val, c->props);
            }
        }
        return 0;
    }
    if (err->status != BLE_HS_EDONE) {
        ESP_LOGW(TAG, "characteristic discovery status %d", err->status);
    }
    int rc = ble_gattc_disc_all_dscs(conn, s_svc_start, s_svc_end, on_dsc, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "descriptor discovery rc=%d: disconnecting", rc);
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
    }
    return 0;
}

static int on_svc(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_svc *svc, void *arg)
{
    if (err->status == 0 && svc) {
        if (!s_svc_start) {
            s_svc_start = svc->start_handle;
            s_svc_end = svc->end_handle;
        }
        return 0;
    }
    if (!s_svc_start) {
        ESP_LOGW(TAG, "no HID service (status %d): disconnecting", err->status);
        s_where = "no HID service";
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
        return 0;
    }
    s_nchrs = 0;
    int rc = ble_gattc_disc_all_chrs(conn, s_svc_start, s_svc_end, on_chr, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "characteristic discovery rc=%d: disconnecting", rc);
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
    }
    return 0;
}

static void discover(uint16_t conn)
{
    s_svc_start = s_svc_end = 0;
    s_where = "subscribing";
    ble_uuid16_t hid = BLE_UUID16_INIT(UUID_HID);
    int rc = ble_gattc_disc_svc_by_uuid(conn, &hid.u, on_svc, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "service discovery rc=%d: disconnecting", rc);
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
    }
}

/* ---- input reports (host task): key edges go to key_task */

static void post_key(uint8_t k, bool down)
{
    if (k != KEY_MAIN && k != KEY_A && k != KEY_B) {
        return;   /* only our three keys go to key_task */
    }
    uint8_t e = (k & 0x7F) | (down ? 0x80 : 0);
    if (xQueueSend(s_keys, &e, 0) != pdTRUE) {
        ESP_LOGW(TAG, "key queue full: letting go of every key");
        atomic_store(&s_lost, true);   /* a lost release would leave talk held on */
    }
}

static void on_report(uint16_t handle, const uint8_t *d, int n)
{
    if (s_pairing) {
        log_hex("report", handle, d, n);
    }
    if (n != 8) {
        return;   /* not a keyboard report (consumer or mouse) */
    }
    /* The same keys may come on the boot and the report characteristic:
     * compared with the last report from either, a repeat changes nothing. */
    char name[8];
    for (int i = 2; i < 8; i++) {
        if (d[i] && !memchr(s_prev + 2, d[i], 6)) {
            ESP_LOGI(TAG, "%s down", key_name(d[i], name));
            post_key(d[i], true);
        }
        if (s_prev[i] && !memchr(d + 2, s_prev[i], 6)) {
            ESP_LOGI(TAG, "%s up", key_name(s_prev[i], name));
            post_key(s_prev[i], false);
        }
    }
    memcpy(s_prev, d, 8);
}

/* A link that drops lets go of every key it held. */
static void release_all(void)
{
    for (int i = 2; i < 8; i++) {
        if (s_prev[i]) {
            post_key(s_prev[i], false);
        }
    }
    memset(s_prev, 0, sizeof(s_prev));
}

/* ---- the connection */

static int conn_event(struct ble_gap_event *ev, void *arg)
{
    switch (ev->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (ev->connect.status == 0) {
            s_conn = ev->connect.conn_handle;
            s_ready = false;
            s_where = "securing";
            ESP_LOGI(TAG, "connected (conn %u)", s_conn);
            xEventGroupSetBits(s_ev, EV_CONNECTED);
            /* Pairing only in pairing mode (keys.pair). Otherwise the keypad
             * must already be bonded: no new pairing from whoever answers at
             * its address. Our pairing rules only for that pairing: the phone
             * link keeps its own the rest of the time (the window is the SMP
             * exchange). */
            if (s_pairing) {
                sm_ours();
            } else if (!have_bond(s_conn)) {
                ESP_LOGW(TAG, "no bond for this keypad: disconnecting (keys.forget, then keys.pair)");
                ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
                return 0;
            }
            int rc = ble_gap_security_initiate(s_conn);
            if (rc != 0 && rc != BLE_HS_EALREADY) {
                ESP_LOGW(TAG, "security rc=%d; disconnecting", rc);
                sm_restore();
                ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
            }
        } else {
            if (s_pairing) {
                ESP_LOGI(TAG, "connect failed status=%d", ev->connect.status);
            }
            sm_restore();
            xEventGroupSetBits(s_ev, EV_CONN_FAIL);
        }
        return 0;
    case BLE_GAP_EVENT_ENC_CHANGE: {
        struct ble_gap_conn_desc d;
        bool bonded = ble_gap_conn_find(ev->enc_change.conn_handle, &d) == 0 && d.sec_state.encrypted &&
                      d.sec_state.bonded;
        ESP_LOGI(TAG, "encryption status=%d bonded=%d", ev->enc_change.status, bonded);
        sm_restore();
        if (ev->enc_change.status == 0 && !bonded) {
            /* Encrypted but not bonded: nothing would tell this keypad from
             * another at the same address next time. Not used. */
            ESP_LOGW(TAG, "not bonded (the keypad must keep a bond): disconnecting");
            ble_gap_terminate(ev->enc_change.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        } else if (ev->enc_change.status == 0) {
            discover(ev->enc_change.conn_handle);
        } else {
            /* HID needs the link encrypted: nothing is subscribed or saved
             * without it. If the keypad lost its keys, keys.forget + keys.pair. */
            ESP_LOGW(TAG, "not encrypted: disconnecting");
            ble_gap_terminate(ev->enc_change.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        return 0;
    }
    case BLE_GAP_EVENT_PASSKEY_ACTION:
        ESP_LOGW(TAG, "the keypad asks for a passkey (action %d): not supported, disconnecting",
                 ev->passkey.params.action);
        ble_gap_terminate(ev->passkey.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        return 0;
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        /* Something at the bonded keypad's address wants to pair afresh.
         * Only in pairing mode are the old keys dropped for it; otherwise it
         * could be another device taking the keypad's place. */
        if (!s_pairing) {
            ESP_LOGW(TAG, "asked to pair again outside pairing mode: refused (keys.forget, then keys.pair)");
            ble_gap_terminate(ev->repeat_pairing.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            return BLE_GAP_REPEAT_PAIRING_IGNORE;
        }
        struct ble_gap_conn_desc d;
        if (ble_gap_conn_find(ev->repeat_pairing.conn_handle, &d) == 0) {
            ble_store_util_delete_peer(&d.peer_id_addr);
        }
        ESP_LOGI(TAG, "pairing again (old keys dropped)");
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    case BLE_GAP_EVENT_NOTIFY_RX: {
        /* Input only once the link is encrypted, bonded and subscribed, and
         * only from a characteristic we subscribed to on this link. */
        bool ours = false;
        if (s_ready && ev->notify_rx.conn_handle == s_conn) {
            for (int i = 0; i < s_nchrs; i++) {
                if (s_chrs[i].val == ev->notify_rx.attr_handle && s_chrs[i].subscribed) {
                    ours = true;
                    break;
                }
            }
        }
        if (!ours) {
            return 0;
        }
        uint8_t b[64];
        int n = OS_MBUF_PKTLEN(ev->notify_rx.om);
        if (n > (int)sizeof(b)) {
            n = sizeof(b);
        }
        os_mbuf_copydata(ev->notify_rx.om, 0, n, b);
        on_report(ev->notify_rx.attr_handle, b, n);
        return 0;
    }
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "disconnected reason=0x%03X", ev->disconnect.reason);
        s_conn = BLE_HS_CONN_HANDLE_NONE;
        s_ready = false;
        s_nchrs = 0;
        release_all();
        sm_restore();
        s_where = s_want ? "waiting for the keypad" : "off";
        xEventGroupSetBits(s_ev, EV_GONE);
        return 0;
    default:
        return 0;
    }
}

static bool connect_to(const ble_addr_t *addr)
{
    char a[18];
    addr_str(addr, a);
    ESP_LOGI(TAG, "connecting to %s", a);
    s_where = "connecting";
    xEventGroupClearBits(s_ev, EV_CONNECTED | EV_CONN_FAIL | EV_GONE);
    muse_presence_pause(true);
    int rc;
    for (int tries = 0;; tries++) {
        rc = ble_gap_connect(BLE_OWN_ADDR_PUBLIC, addr, CONNECT_MS, NULL, conn_event, NULL);
        if ((rc != BLE_HS_EBUSY && rc != BLE_HS_EALREADY) || tries >= 30) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(500));   /* the presence round ends within 5 s */
    }
    EventBits_t b = 0;
    if (rc != 0) {
        ESP_LOGW(TAG, "connect rc=%d", rc);
    } else {
        b = xEventGroupWaitBits(s_ev, EV_CONNECTED | EV_CONN_FAIL, pdFALSE, pdFALSE, pdMS_TO_TICKS(CONNECT_MS + 3000));
    }
    muse_presence_pause(false);
    return (b & EV_CONNECTED) != 0;
}

/* Keeps the keypad connected while it's wanted: looks for it (own scans, and
 * the presence rounds' ears in between), connects, waits for it to drop. */
/* A pairing that didn't finish kept nothing new: back to the saved keypad
 * (and its on/off), if there is one. */
static void back_to_saved(const char *where)
{
    bool on;
    s_have_target = load(&on);   /* the saved keypad, untouched by the pairing */
    s_want = s_have_target && on;
    s_pairing = false;
    s_where = where;
}

static void link_task(void *arg)
{
    while (!ble_hs_synced()) {
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    for (;;) {
        if (s_scan_only) {
            s_where = "scanning";
            ESP_LOGI(TAG, "scanning %d s for keyboards", SCAN_MS / 1000);
            scan(SCAN_MS);
            ESP_LOGI(TAG, "scan done");
            s_scan_only = false;
            s_where = s_conn != BLE_HS_CONN_HANDLE_NONE ? "connected" : s_want ? "waiting for the keypad" : "off";
        }
        if (!s_want) {
            xEventGroupWaitBits(s_ev, EV_WANT, pdTRUE, pdFALSE, portMAX_DELAY);
            continue;
        }
        if (s_pairing) {
            uint32_t gen = s_gen;
            s_where = "looking for a keypad";
            ESP_LOGI(TAG, "looking for %s (put the keypad in pairing mode)",
                     s_pair_have ? "that address" : "a keyboard");
            if (!scan(FIND_MS)) {
                if (gen == s_gen) {   /* not stopped or restarted meanwhile */
                    ESP_LOGW(TAG, "not heard");
                    back_to_saved("not found");
                }
                continue;
            }
            if (gen != s_gen || !s_want || !connect_to(&s_pair_addr)) {
                if (gen == s_gen) {
                    back_to_saved("couldn't connect");
                }
                continue;
            }
            xEventGroupWaitBits(s_ev, EV_GONE, pdTRUE, pdFALSE, portMAX_DELAY);
            if (s_pairing && gen == s_gen) {
                /* Gone before "ready" (next_op saves only then). */
                ESP_LOGW(TAG, "pairing didn't finish; keys.pair to try again");
                back_to_saved("pairing didn't finish");
            }
            continue;
        }
        /* Reconnecting to the saved keypad: only at home (the keypad is
         * meant for home use), so away the radio and battery are left alone. */
        static int64_t heard_us;
        if (!muse_presence_at_home()) {
            s_where = "away from home Wi-Fi";
            heard_us = 0;
            xEventGroupWaitBits(s_ev, EV_WANT, pdTRUE, pdFALSE, pdMS_TO_TICKS(AWAY_POLL_MS));
            continue;
        }
        if (!heard_us) {
            heard_us = esp_timer_get_time();
        }
        s_where = "waiting for the keypad";
        bool found = scan(LOOK_MS);
        if (!found && s_want) {
            bool slow = esp_timer_get_time() - heard_us > SLOW_AFTER_US;
            xEventGroupClearBits(s_ev, EV_FOUND);
            found = xEventGroupWaitBits(s_ev, EV_FOUND | EV_WANT, pdFALSE, pdFALSE,
                                        pdMS_TO_TICKS(slow ? SLOW_GAP_MS : HEAR_MS)) & EV_FOUND;
            xEventGroupClearBits(s_ev, EV_WANT);
        }
        if (found && s_want) {
            heard_us = esp_timer_get_time();
            if (s_pairing || !s_want) {
                continue;   /* keys.pair or keys=0 came meanwhile */
            }
            if (connect_to(&s_target)) {
                xEventGroupWaitBits(s_ev, EV_GONE, pdTRUE, pdFALSE, portMAX_DELAY);
                heard_us = esp_timer_get_time();
            } else {
                vTaskDelay(pdMS_TO_TICKS(2000));
            }
        }
    }
}

/* ---- what the keys do */

static void set_volume(int delta)
{
    int v = muse_settings_volume() + delta;
    int lo = delta < 0 ? VOL_MIN : 0;
    v = v < lo ? lo : v > 100 ? 100 : v;
    if (delta < 0 && muse_settings_volume() < VOL_MIN) {
        v = muse_settings_volume();   /* already below the floor: leave it */
    }
    muse_settings_set_volume(v);
    char hint[24];
    snprintf(hint, sizeof(hint), "VOLUME %d", v);
    muse_state_set_hint(hint);
    muse_state_poke();
    ESP_LOGI(TAG, "volume %d", v);
}

static void key_task(void *arg)
{
    struct {
        bool down, swallow, acted;
        int64_t at_us, next_us;
    } k[3] = {0};
    static const uint8_t codes[3] = {KEY_MAIN, KEY_A, KEY_B};
    for (;;) {
        if (atomic_exchange(&s_lost, false)) {
            /* Edges were lost (queue full): forget what's queued and every
             * key held, firing no tap; only a talk already going is ended. */
            xQueueReset(s_keys);
            if (k[0].down && k[0].acted && !k[0].swallow) {
                muse_input_touch_talk(false);
            }
            for (int i = 0; i < 3; i++) {
                k[i].down = false;
            }
        }
        uint8_t e;
        bool got = xQueueReceive(s_keys, &e, pdMS_TO_TICKS(20)) == pdTRUE;
        int64_t now = esp_timer_get_time();
        if (got) {
            int i = 0;
            while (i < 3 && codes[i] != (e & 0x7F)) {
                i++;
            }
            if (i == 3) {
                continue;   /* not one of ours */
            }
            bool down = e & 0x80;
            if (down && !k[i].down) {
                k[i].down = true;
                k[i].acted = false;
                k[i].at_us = now;
                /* Asleep, a side key's tap only wakes (its tap action is
                 * swallowed); held on, its hold action still comes. The main
                 * key works as ever. */
                bool asleep = muse_state_asleep();
                k[i].swallow = i != 0 && asleep;
                if (k[i].swallow) {
                    muse_input_keypad_sleep(true);
                } else if (i == 0 && asleep) {
                    /* As the talk button asleep: the press wakes at once and
                     * the voice task records only if it's held on (a tap
                     * only wakes). No extra 0.3 s before waking. */
                    k[i].acted = true;
                    muse_input_touch_talk(true);
                }
            } else if (!down && k[i].down) {
                k[i].down = false;
                if (!k[i].swallow) {
                    if (i == 0) {
                        if (k[i].acted) {
                            muse_input_touch_talk(false);
                        } else {
                            muse_input_keypad_sleep(false);
                        }
                    } else if (i == 1 && !k[i].acted) {
                        ESP_LOGI(TAG, "stop the reply");
                        muse_voice_request_stop_reply();
                    } else if (i == 2 && !k[i].acted) {
                        set_volume(VOL_STEP);
                    }
                }
            }
        }
        /* Holds. */
        if (k[0].down && !k[0].swallow && !k[0].acted && now - k[0].at_us >= TALK_HOLD_MS * 1000LL) {
            k[0].acted = true;
            muse_input_touch_talk(true);
        }
        if (k[1].down && !k[1].acted && now - k[1].at_us >= REPLAY_HOLD_MS * 1000LL) {
            k[1].acted = true;
            ESP_LOGI(TAG, "say it again");
            muse_voice_request_replay();
        }
        if (k[2].down) {
            if (!k[2].acted && now - k[2].at_us >= VOL_HOLD_MS * 1000LL) {
                k[2].acted = true;
                k[2].next_us = now;
            }
            if (k[2].acted && now >= k[2].next_us) {
                set_volume(-VOL_STEP);
                k[2].next_us = now + VOL_REPEAT_MS * 1000LL;
            }
        }
    }
}

/* ---- commands */

/* Whatever link_task is waiting on ends now (its own scan, a connect). */
static void stop_link(void)
{
    s_gen++;
    s_want = false;
    s_pairing = false;
    if (s_conn != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
    } else {
        ble_gap_conn_cancel();   /* a connect in progress, if any */
    }
    if (s_scanning) {
        ble_gap_disc_cancel();   /* only ours: presence's own round is left alone */
    }
    if (s_ev) {
        xEventGroupSetBits(s_ev, EV_SCAN_DONE | EV_CONN_FAIL);
    }
}

static bool start(void)
{
    static bool failed;   /* tried once and couldn't: no keypad this boot */
    if (failed) {
        return false;
    }
    if (s_ev) {
        return true;
    }
    /* Both tasks use s_ev and s_keys: made first, and s_ev (what says it's
     * started) published only once the tasks are there too. */
    EventGroupHandle_t ev = xEventGroupCreate();
    QueueHandle_t keys = xQueueCreate(16, sizeof(uint8_t));
    if (!ev || !keys) {
        if (ev) {
            vEventGroupDelete(ev);
        }
        if (keys) {
            vQueueDelete(keys);
        }
        failed = true;
        ESP_LOGE(TAG, "no memory: the keypad stays off this boot");
        return false;
    }
    s_keys = keys;
    s_ev = ev;
    if (xTaskCreate(key_task, "keypad", 3072, NULL, 5, NULL) != pdPASS ||
        xTaskCreate(link_task, "keys", 4096, NULL, 3, &s_task) != pdPASS) {
        /* A task that did start keeps using s_ev and s_keys: left as they are. */
        failed = true;
        ESP_LOGE(TAG, "no task: the keypad stays off this boot");
        return false;
    }
    return true;
}

void muse_hidkey_init(void)
{
    bool on;
    if (load(&on)) {
        s_have_target = true;
        char a[18];
        addr_str(&s_target, a);
        ESP_LOGI(TAG, "keypad %s, %s", a, on ? "on" : "off");
        if (on) {
            s_want = true;
            start();
        }
    }
}

const char *muse_hidkey_command(const char *sub, const char *v)
{
    static char res[96];
    if (!strcmp(sub, ".scan")) {
        if (!start()) {
            return "error: no memory";
        }
        if (s_pairing || s_scan_only) {
            return "error: busy";
        }
        s_scan_only = true;
        xEventGroupSetBits(s_ev, EV_WANT);
        return "ok: scanning 10 s";
    }
    if (!strcmp(sub, ".pair")) {
        if (s_pairing || s_scan_only || s_conn != BLE_HS_CONN_HANDLE_NONE) {
            return "error: busy (keys=0 first)";
        }
        ble_addr_t a;
        if (v[0] && !parse_addr(v, &a)) {
            return "error: address as AA:BB:CC:DD:EE:FF";
        }
        if (!start()) {
            return "error: no memory";
        }
        stop_link();   /* a reconnect's own scan or connect ends first */
        s_pair_have = false;
        if (v[0]) {
            s_pair_addr = a;   /* its type comes from the advertisement it's heard in */
            s_pair_have = true;
        }
        s_pairing = true;
        s_want = true;
        xEventGroupSetBits(s_ev, EV_WANT);
        return "ok: looking";
    }
    if (!strcmp(sub, ".forget")) {
        stop_link();
        if (s_have_target) {
            ble_store_util_delete_peer(&s_target);
        }
        s_have_target = false;
        save();
        return "ok: forgotten";
    }
    if (!sub[0] && v[0]) {
        if (v[0] == '0' && !v[1]) {
            stop_link();
            save();
            s_where = "off";
            return "ok: off";
        }
        if (v[0] == '1' && !v[1]) {
            if (!s_have_target) {
                return "error: no keypad yet (keys.pair)";
            }
            if (!start()) {
                return "error: no memory";
            }
            s_gen++;
            s_want = true;
            save();
            xEventGroupSetBits(s_ev, EV_WANT);
            return "ok: on";
        }
        return "error: keys=0 or keys=1";
    }
    if (!sub[0]) {
        char a[18] = "-";
        if (s_have_target) {
            addr_str(&s_target, a);
        }
        snprintf(res, sizeof(res), "%s, keypad %s", s_where, a);
        return res;
    }
    return "error: unknown keys command";
}

#else

void muse_hidkey_init(void)
{
}

void muse_hidkey_heard(uint8_t type, const uint8_t val[6])
{
    (void)type;
    (void)val;
}

const char *muse_hidkey_command(const char *sub, const char *v)
{
    (void)sub;
    (void)v;
    return "error: needs the BLE central role";
}

#endif
