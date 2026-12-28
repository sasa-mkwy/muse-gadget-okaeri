/* Local (2026-11-10): see muse_presence.h. Listening is BLE scanning in 5 s
 * rounds, half the air time, only while on the home Wi-Fi and only
 * between turns. What counts is an Android phone's advertisement (Google's
 * service data 0xFCF1 from a non-resolvable random address, as e.g. a Xiaomi
 * 15 sends): the address changes every minute or so, so the strongest one
 * heard is what each round reports. Those addresses identify nobody and are
 * never kept or logged: presence.log shows only signal strengths and counts. */

#include "muse_presence.h"

#include "sdkconfig.h"

#if CONFIG_BT_NIMBLE_ENABLED && CONFIG_BT_NIMBLE_ROLE_OBSERVER

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "nvs.h"

#include "muse_hidkey.h"
#include "muse_presence_core.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_wifi.h"

static const char *TAG = "presence";

#define ROUND_MS    5000
#define SCAN_ITVL   160   /* 100 ms, in 0.625 ms units */
#define SCAN_WIN    80    /* 50 ms, as measured: half the air time stays with Wi-Fi */
#define AWAY_POLL_MS 10000
#define UUID_FCF1   0xFCF1
#define NVS_NS      "presence"
#define GREET_TRIES 3
#define GREET_RETRY_US  (60LL * 1000000)
#define GREET_EXPIRE_US (15LL * 60 * 1000000)

/* What Muse is told (UTF-8 source). %s: presence.name, CONFIG_MUSE_PRESENCE_NAME, or
 * "持ち主" (the owner) when both are empty. */
#define GREET_FMT "【M5Stack】在室センサー：%sが部屋に戻ってきました（約%d時間ぶり）"
#define GREET_NAME_DEFAULT "持ち主"
#ifndef CONFIG_MUSE_PRESENCE_TZ
#define CONFIG_MUSE_PRESENCE_TZ "JST-9"
#endif
#ifndef CONFIG_MUSE_PRESENCE_NAME
#define CONFIG_MUSE_PRESENCE_NAME ""
#endif

/* Settings (the task reads them; commands write them under s_lock). */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_on;
static char s_home[MUSE_SSID_MAX + 1];
static char s_name[61];           /* "" = CONFIG_MUSE_PRESENCE_NAME */
static char s_tz[48];             /* "" = CONFIG_MUSE_PRESENCE_TZ */
static volatile bool s_log;
static volatile bool s_paused;   /* local experiment: the keypad wants the scanner */

/* The pending greeting, under s_lock. */
static char s_greet[200];
static bool s_greet_ready;
static int s_greet_tries;
static int64_t s_greet_at_us;     /* not before */
static int64_t s_greet_since_us;  /* queued at */

/* One round, written by the NimBLE host task while it runs. */
static int s_best;
static uint32_t s_reports, s_phones;
static SemaphoreHandle_t s_done;
static TaskHandle_t s_task;
static muse_pc_t s_pc;
static const char *s_where = "off";

static bool fcf1_from_hidden_address(const struct ble_gap_disc_desc *d)
{
    /* Non-resolvable random address: top two bits 00 (val[5] is the top byte). */
    if (d->addr.type != BLE_ADDR_RANDOM || (d->addr.val[5] >> 6) != 0) {
        return false;
    }
    /* AD structures: [len][type][payload]; 0x16 = service data, 16-bit UUID. */
    for (int i = 0; i + 1 < d->length_data;) {
        uint8_t l = d->data[i];
        if (l == 0 || i + 1 + l > d->length_data) {
            break;
        }
        if (d->data[i + 1] == 0x16 && l >= 3 && (d->data[i + 2] | d->data[i + 3] << 8) == UUID_FCF1) {
            return true;
        }
        i += 1 + l;
    }
    return false;
}

static int gap_event(struct ble_gap_event *ev, void *arg)
{
    if (ev->type == BLE_GAP_EVENT_DISC) {
        s_reports++;
        muse_hidkey_heard(ev->disc.addr.type, ev->disc.addr.val);   /* local: the keypad waking */
        if (ev->disc.rssi != 127 && fcf1_from_hidden_address(&ev->disc)) {
            s_phones++;
            if (ev->disc.rssi > s_best) {
                s_best = ev->disc.rssi;
            }
        }
    } else if (ev->type == BLE_GAP_EVENT_DISC_COMPLETE) {
        xSemaphoreGive(s_done);
    }
    return 0;
}

/* One scan round; the strongest phone heard, MUSE_PC_NO_SIGNAL if none, or
 * false when no scan could run. */
static bool scan_round(int *best)
{
    uint8_t own;
    if (ble_hs_id_infer_auto(0, &own) != 0) {
        own = BLE_OWN_ADDR_PUBLIC;
    }
    struct ble_gap_disc_params p = {
        .itvl = SCAN_ITVL,
        .window = SCAN_WIN,
        .passive = 0,   /* active, as measured */
        .filter_duplicates = 0,
    };
    s_best = MUSE_PC_NO_SIGNAL;
    s_reports = s_phones = 0;
    xSemaphoreTake(s_done, 0);
    int rc = ble_gap_disc(own, ROUND_MS, &p, gap_event, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "scan start rc=%d", rc);
        return false;
    }
    if (xSemaphoreTake(s_done, pdMS_TO_TICKS(ROUND_MS + 2000)) != pdTRUE) {
        ble_gap_disc_cancel();
        ESP_LOGW(TAG, "round did not finish");
        return false;
    }
    *best = s_best;
    return true;
}

static bool at_home(void)
{
    char home[sizeof(s_home)];
    portENTER_CRITICAL(&s_lock);
    strlcpy(home, s_home, sizeof(home));
    portEXIT_CRITICAL(&s_lock);
    if (!home[0]) {
        return false;
    }
    muse_wifi_status_t w;
    muse_wifi_status(&w);
    return w.state == MUSE_WIFI_CONNECTED && !strcmp(w.ssid, home);
}

static void queue_greeting(int64_t away_s)
{
    int hours = (int)((away_s + 1800) / 3600);
    char text[sizeof(s_greet)];   /* formatted outside the critical section */
    char name[sizeof(s_name)];
    portENTER_CRITICAL(&s_lock);
    memcpy(name, s_name, sizeof(name));
    portEXIT_CRITICAL(&s_lock);
    snprintf(text, sizeof(text), GREET_FMT,
             name[0] ? name : CONFIG_MUSE_PRESENCE_NAME[0] ? CONFIG_MUSE_PRESENCE_NAME : GREET_NAME_DEFAULT,
             hours < 1 ? 1 : hours);
    portENTER_CRITICAL(&s_lock);
    memcpy(s_greet, text, sizeof(s_greet));
    s_greet_ready = true;
    s_greet_tries = 0;
    s_greet_at_us = 0;
    s_greet_since_us = esp_timer_get_time();
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGI(TAG, "back after %llds: greeting queued", (long long)away_s);
    muse_state_nudge();   /* the voice task may be resting */
}

/* The local hour (presence.tz), or -1 while the clock isn't set. */
static int local_hour(void)
{
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    return tm.tm_year + 1900 >= 2025 ? tm.tm_hour : -1;
}

/* The quiet hours need the time of day: set the clock once from NTP. */
static void start_clock(void)
{
    static bool started;
    if (started) {
        return;
    }
    started = true;
    char tz[sizeof(s_tz)];
    portENTER_CRITICAL(&s_lock);
    strlcpy(tz, s_tz, sizeof(tz));
    portEXIT_CRITICAL(&s_lock);
    setenv("TZ", tz[0] ? tz : CONFIG_MUSE_PRESENCE_TZ, 1);
    tzset();
    esp_sntp_config_t c = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    if (esp_netif_sntp_init(&c) != ESP_OK) {
        ESP_LOGW(TAG, "no NTP: quiet hours unchecked");
    }
}

/* Once started it stays, idling while off, so turning it off and on again
 * can't race its exit (code review). Off to on starts the judging afresh. */
static void presence_task(void *arg)
{
    int64_t now_s;
    bool was_on = false;
    start_clock();
    for (;;) {
        if (!s_on) {
            if (was_on) {
                was_on = false;
                s_where = "off";
                ESP_LOGI(TAG, "off");
            }
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        now_s = esp_timer_get_time() / 1000000;
        if (!was_on) {
            was_on = true;
            portENTER_CRITICAL(&s_lock);
            muse_pc_init(&s_pc, now_s);
            portEXIT_CRITICAL(&s_lock);
            ESP_LOGI(TAG, "on");
        }
        bool home = at_home();
        if (!home) {
            s_where = "away from home Wi-Fi";
            portENTER_CRITICAL(&s_lock);
            muse_pc_round(&s_pc, now_s, false, MUSE_PC_NO_SIGNAL);
            portEXIT_CRITICAL(&s_lock);
            vTaskDelay(pdMS_TO_TICKS(AWAY_POLL_MS));
            continue;
        }
        if (!ble_hs_synced() || s_paused || muse_state_mode(NULL) != MUSE_MODE_IDLE) {
            /* No BLE yet, or a turn: let it have the air. The round isn't counted. */
            s_where = "waiting";
            vTaskDelay(pdMS_TO_TICKS(ROUND_MS));
            continue;
        }
        int best;
        if (!scan_round(&best)) {
            s_where = "scan failed";
            vTaskDelay(pdMS_TO_TICKS(ROUND_MS));
            continue;
        }
        s_where = "listening";
        now_s = esp_timer_get_time() / 1000000;
        if (s_log) {
            ESP_LOGI(TAG, "t=%lld best=%d phones=%u reports=%u", (long long)now_s, best, (unsigned)s_phones,
                     (unsigned)s_reports);
        }
        portENTER_CRITICAL(&s_lock);
        int64_t away = muse_pc_round(&s_pc, now_s, true, best);
        portEXIT_CRITICAL(&s_lock);
        if (away > 0) {
            int hour = local_hour();
            portENTER_CRITICAL(&s_lock);
            bool may = muse_pc_may_greet(&s_pc, now_s, hour);
            portEXIT_CRITICAL(&s_lock);
            if (may) {
                queue_greeting(away);
            } else {
                ESP_LOGI(TAG, "back after %llds: no greeting (hour %d, or 3 today already)", (long long)away, hour);
            }
        }
    }
}

static void start_task(void)
{
    if (!s_task && xTaskCreate(presence_task, "presence", 4096, NULL, 3, &s_task) != pdPASS) {
        s_task = NULL;
        ESP_LOGE(TAG, "no task");
    }
}

static void save(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "can't save settings");
        return;
    }
    char home[sizeof(s_home)], name[sizeof(s_name)], tz[sizeof(s_tz)];
    portENTER_CRITICAL(&s_lock);
    memcpy(home, s_home, sizeof(home));   /* a command may be changing it */
    memcpy(name, s_name, sizeof(name));
    memcpy(tz, s_tz, sizeof(tz));
    portEXIT_CRITICAL(&s_lock);
    nvs_set_u8(h, "on", s_on);
    nvs_set_str(h, "home", home);
    nvs_set_str(h, "name", name);
    nvs_set_str(h, "tz", tz);
    nvs_commit(h);
    nvs_close(h);
}

void muse_presence_pause(bool paused)
{
    s_paused = paused;
}

bool muse_presence_at_home(void)
{
    return at_home();
}

void muse_presence_init(void)
{
    s_done = xSemaphoreCreateBinary();
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t on = 0;
        size_t len = sizeof(s_home);
        nvs_get_u8(h, "on", &on);
        if (nvs_get_str(h, "home", s_home, &len) != ESP_OK) {
            s_home[0] = '\0';
        }
        len = sizeof(s_name);
        if (nvs_get_str(h, "name", s_name, &len) != ESP_OK) {
            s_name[0] = '\0';
        }
        len = sizeof(s_tz);
        if (nvs_get_str(h, "tz", s_tz, &len) != ESP_OK) {
            s_tz[0] = '\0';
        }
        nvs_close(h);
        s_on = on;
    }
    ESP_LOGI(TAG, "%s, home Wi-Fi %s", s_on ? "on" : "off", s_home[0] ? "set" : "not set");
    if (s_on && s_done) {
        start_task();
    }
}

const char *muse_presence_command(const char *sub, const char *v)
{
    static char res[96];
    if (!s_done) {
        return "error: not started";
    }
    if (!*sub) {
        if (!strcmp(v, "1") || !strcmp(v, "0")) {
            s_on = v[0] == '1';
            if (!s_on) {
                portENTER_CRITICAL(&s_lock);
                s_greet_ready = false;   /* turned off: nothing waiting is said */
                portEXIT_CRITICAL(&s_lock);
            }
            save();
            if (s_on) {
                start_task();
            }
            return "ok";
        }
        if (*v) {
            return "error: presence=1 or presence=0";
        }
        portENTER_CRITICAL(&s_lock);
        int64_t last_near = s_pc.last_near_s;
        portEXIT_CRITICAL(&s_lock);
        int ago = (int)(esp_timer_get_time() / 1000000 - last_near);
        snprintf(res, sizeof(res), "%s, %s, home %s, last near %ds ago, hour %d", s_on ? "on" : "off", s_where,
                 s_home[0] ? "set" : "not set", s_on ? ago : -1, local_hour());
        return res;
    }
    if (!strcmp(sub, ".home")) {
        if (strlen(v) > MUSE_SSID_MAX) {
            return "error: too long";
        }
        portENTER_CRITICAL(&s_lock);
        strlcpy(s_home, v, sizeof(s_home));
        portEXIT_CRITICAL(&s_lock);
        save();
        return "ok";
    }
    if (!strcmp(sub, ".name") || !strcmp(sub, ".tz")) {
        bool tz = sub[1] == 't';
        if (strlen(v) >= (tz ? sizeof(s_tz) : sizeof(s_name))) {
            return "error: too long";
        }
        if (tz && strchr(v, '/')) {   /* newlib would take "Asia/Tokyo" as UTC, silently */
            return "error: use a POSIX TZ string, e.g. JST-9";
        }
        portENTER_CRITICAL(&s_lock);
        strlcpy(tz ? s_tz : s_name, v, tz ? sizeof(s_tz) : sizeof(s_name));
        portEXIT_CRITICAL(&s_lock);
        save();
        return tz ? "ok (after a restart)" : "ok";
    }
    if (!strcmp(sub, ".log")) {
        s_log = v[0] == '1';
        return "ok";
    }
    if (!strcmp(sub, ".greet")) {
        if (!s_on) {
            return "error: presence is off (presence=1)";
        }
        if (!at_home()) {
            return "error: not on the home Wi-Fi (presence.home)";
        }
        queue_greeting(3 * 3600);
        return "ok";
    }
    return "error: unknown presence command";
}

bool muse_presence_take_greeting(char *out, size_t cap)
{
    bool got = false;
    int64_t now = esp_timer_get_time();
    /* Said only while presence is on and the gadget is on the home Wi-Fi,
     * checked again now, as it goes. */
    bool may = s_on && muse_presence_at_home();
    portENTER_CRITICAL(&s_lock);
    if (s_greet_ready && (!may || now - s_greet_since_us > GREET_EXPIRE_US)) {
        s_greet_ready = false;   /* off, away, or too late to say it */
    }
    if (s_greet_ready && now >= s_greet_at_us) {
        strlcpy(out, s_greet, cap);
        s_greet_ready = false;
        got = true;
    }
    portEXIT_CRITICAL(&s_lock);
    return got;
}

void muse_presence_greeting_done(bool delivered)
{
    bool retry;
    portENTER_CRITICAL(&s_lock);
    retry = !delivered && s_on && ++s_greet_tries < GREET_TRIES;
    if (retry) {
        s_greet_ready = true;
        s_greet_at_us = esp_timer_get_time() + GREET_RETRY_US;
    }
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGI(TAG, "greeting %s", delivered ? "delivered" : retry ? "not delivered; will try again" : "not delivered");
}

#else

void muse_presence_init(void)
{
}

const char *muse_presence_command(const char *sub, const char *v)
{
    (void)sub;
    (void)v;
    return "error: BLE observer role is off in this build";
}

bool muse_presence_take_greeting(char *out, size_t cap)
{
    (void)out;
    (void)cap;
    return false;
}

void muse_presence_greeting_done(bool delivered)
{
    (void)delivered;
}

void muse_presence_pause(bool paused)
{
    (void)paused;
}

bool muse_presence_at_home(void)
{
    return false;
}

#endif
