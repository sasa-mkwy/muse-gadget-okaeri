/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * The Muse chat session: one HTTP-over-Noise connection to the VM (the transport
 * Home Link uses: TLS, WebSocket upgrade on /v1/noise, Noise handshake, then
 * multiplexed request streams), and the push-to-talk turns that run over it.
 *
 * A turn:
 *   1. POST /api/voice/dictation, request body left open; the mic is streamed
 *      up as 24 kHz PCM16 while the button is held, then half-closed. The VM
 *      answers with NDJSON transcripts (cumulative partials, then a final).
 *   2. POST /chat/stream with the transcript. The reply arrives as events on
 *      the connection's long-lived POST /chat/subscribe stream: one or more
 *      assistant messages, each delta.message_start / text_append / message_done.
 *   3. Each finished message is shown at reading pace (see start_tts to
 *      speak it with a TTS API of your own; Muse doesn't speak gadget replies).
 * A turn has no explicit end event; like Sidekick, it settles once every
 * message is done and nothing has arrived for a few seconds.
 *
 * Everything network-side runs on one task. The voice task talks to it through
 * a command queue, a stream buffer of mic audio, an event queue (captions) and
 * a stream buffer of reply audio. A generation number tags each turn so that
 * events and audio of a cancelled turn are dropped.
 *
 * A typed turn (muse_hatch_text_turn, from the serial console) skips steps 1
 * and 3: the text goes to /chat/stream and the reply streams back to the
 * console as "@chat" lines instead of to the voice task.
 *
 * A realtime voice call (CONFIG_MUSE_REALTIME_VOICE, muse_voice_call.cpp)
 * runs on the same connection and task, on streams of its own (K_CALL,
 * K_END_CALL); this file only hands it their frames and polls it.
 */

#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <strings.h>

#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

extern "C" {
#include "cJSON.h"
#include "minimp3.h"
#include "muse_account_api.h"
#include "muse_link.h"
#include "muse_settings.h"
#include "muse_wifi.h"
}
#include "muse_chat_priv.h"
#include "sdkconfig.h"
#if CONFIG_MUSE_REALTIME_VOICE
#include "muse_voice_call_priv.h"
#endif
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
#include "muse_review.h"
#endif

#include <xplat/noise/core/ClientSession.h>
#include <xplat/noise/core/PsaCryptoBackend.h>
#include <xplat/noise/core/ServiceCodec.h>

using namespace musegadgets::noise::core;

static const char *TAG = "muse_chat_session";

#define NOISE_PATH "/v1/noise"
#define NOISE_PORT 443
#define IO_TIMEOUT_US (15 * 1000000LL)

#define MIC_RATE 16000
#define DICT_RATE 24000
#define DICT_CHUNK_BYTES 8192              /* ~170 ms at 24 kHz, as hatch-test sends */
#define SCRATCH (64 * 1024)                /* inbound frames reassemble up to this */
#define NDJSON_LINE_MAX (16 * 1024)               /* one NDJSON line / the chat ack */
#define SUB_LINE_MAX (256 * 1024)          /* an event line grows its buffer up to this */
#define CHAT_PART (16 * 1024)              /* one body chunk of a long typed message */
#if CONFIG_MUSE_HATCH_COMPACT_BUFFERS       /* 2 MB of PSRAM: see its Kconfig help */
#define MP3_BUF (128 * 1024)
#define IN_BYTES (MIC_RATE * 2 * 2)        /* 2 s of mic backlog while connecting */
#define OUT_BYTES (MIC_RATE * 2 * 1)       /* 1 s of decoded reply */
#else
#define MP3_BUF (512 * 1024)
#define IN_BYTES (MIC_RATE * 2 * 8)        /* 8 s of mic backlog while connecting */
#define OUT_BYTES (MIC_RATE * 2 * 2)       /* 2 s of decoded reply */
#endif
#define MP3_HOLD (1441 + 4)               /* the largest MP3 frame and the next header */
#define MP3_POLL_ROOM (SCRATCH + 8192)     /* stop reading the socket below this much MP3 room */
static_assert(MP3_BUF > MP3_POLL_ROOM + MP3_HOLD, "reads would stall with the MP3 buffer empty");
#define EV_TEXT 72
#define CAPTION_TEXT 1024                  /* a message's text, for captions timed to its speech */
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
#define TEXT_MAX (32 * 1024)               /* the whole reply, kept for wheel review, in PSRAM */
#else
#define TEXT_MAX CAPTION_TEXT
#endif
/* The part of a message's kept text the automatic captions pace and show. */
#define CAPTION_LEN(text) strnlen((text), CAPTION_TEXT - 1)
#define SPEECH_CHARS_PER_S 14              /* until the speech's length is known */
#define TEXT_CHARS_PER_S 16                /* speaker off: reading pace, a little over speech */
#define TEXT_HOLD_S 2                      /* speaker off: how long a message's last lines stay up */

#define PING_US (20 * 1000000LL)
#define DEAD_US (60 * 1000000LL)           /* nothing from the server, pongs included */
#define IDLE_CLOSE_US (10 * 60 * 1000000LL)
#define AUTO_RETRY_MIN_US (5 * 1000000LL)  /* connecting without a turn, after a failure */
#define AUTO_RETRY_MAX_US (120 * 1000000LL)
#define FINAL_TIMEOUT_US (15 * 1000000LL)  /* release -> final transcript */
#define REPLY_TIMEOUT_US (60 * 1000000LL)  /* chat posted -> first assistant message */
#define TURN_CAP_US (180 * 1000000LL)
#define SETTLE_US (3 * 1000000LL)          /* quiet period that ends a turn */
#define BUSY_HOLD_US (20 * 1000000LL)      /* how long a busy agent keeps it open */
#define TEXT_REPLY_TIMEOUT_US (5 * 60 * 1000000LL)   /* typed turns: agents can work a while */
#define TEXT_TURN_CAP_US (15 * 60 * 1000000LL)
#define TEXT_BUSY_HOLD_US (5 * 60 * 1000000LL)
/*
 * The VM's streaming dictation has no ASR behind it right now, so each press
 * goes to the chat as a voice note, the way the phone app sends them, and the
 * server transcribes it. Set to 0 to stream to /api/voice/dictation instead.
 */
#define VOICE_NOTE 1
#define NOTE_MAX_BYTES (MIC_RATE * 2 * 20) /* 20 s of 16 kHz PCM; Muse stops at 15 */
#define NOTE_PART_BYTES (DICT_CHUNK_BYTES / 4 * 3)   /* staged PCM that base64s to one body chunk */

#define MAX_MSGS 8

/* ---- Voice task <-> session task ---- */

enum cmd_type_t : uint8_t { CMD_CONNECT, CMD_FORGET, CMD_BEGIN, CMD_END, CMD_CANCEL, CMD_TEXT, CMD_TEXT_CANCEL, CMD_WAKE,
                             CMD_SPOKEN /* local */ };

struct cmd_t {
    cmd_type_t type;
    uint32_t gen;
    char *text;              /* CMD_TEXT, CMD_SPOKEN: malloc'd, freed by the session task */
};

struct ev_t {
    muse_hatch_ev_t type;
    uint32_t gen;
    char text[EV_TEXT];
};

static QueueHandle_t s_cmds, s_events;
static StreamBufferHandle_t s_in, s_out;
static std::atomic<uint32_t> s_gen{0};
static std::atomic<bool> s_resting{false};

/* ---- Connection ---- */

struct conn_t {
    esp_tls_t *tls;
    PsaCryptoBackend *crypto;
    ClientSession *session;
    uint8_t *ws, *rx, *tf, *sr, *svc, *env;   /* PSRAM scratch */
    int64_t next_id;
    int64_t sub_id;
    int64_t last_rx_us, last_ping_us, last_use_us;
};

static conn_t s_conn;
static bool s_connected;
static muse_hatch_vm_t s_vm;       /* cached per-VM credentials */
static bool s_vm_direct;           /* s_vm.vm_token is the device token itself */
static char s_host[MUSE_HOST_MAX + 1];
/* When to connect without a turn asking: once Wi-Fi is up, again with backoff
 * if that fails or the connection drops, not after an idle close. */
static int64_t s_auto_next_us;
static int64_t s_auto_backoff_us = AUTO_RETRY_MIN_US;

/* ---- Streams on the connection ---- */

enum kind_t : uint8_t { K_NONE, K_SUB, K_DICT, K_CHAT, K_TTS, K_CALL, K_END_CALL };

struct stream_t {
    int64_t id;
    kind_t kind;
    int status;
    int msg;                 /* K_TTS: index into the turn's messages */
    char *line;              /* NDJSON line / buffered body */
    size_t cap;              /* line's size: NDJSON_LINE_MAX, grown for long event lines */
    size_t len;
    bool overflow;
};

#define MAX_STREAMS 6
static stream_t s_streams[MAX_STREAMS];

/* ---- The current turn ---- */

enum phase_t : uint8_t { P_IDLE, P_LISTEN, P_WAIT_FINAL, P_WAIT_REPLY };

enum tts_t : uint8_t { TTS_NONE, TTS_QUEUED, TTS_ACTIVE, TTS_FINISHED };

struct msg_t {
    char id[80];
    size_t len;              /* reply text length so far */
    char tail[128];          /* its last characters, for the caption */
    bool done;
    tts_t tts;
    uint32_t pcm_start;      /* where its speech starts in the reply audio */
    uint32_t pcm_frames;     /* how long it is; 0 until the MP3 has all arrived */
};

struct resampler_t {
    uint32_t step;           /* Q16 input samples per output sample */
    uint32_t pos;
    int16_t prev;
};

struct turn_t {
    phase_t phase;
    uint32_t gen;
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
    uint32_t review;         /* this turn's identity for reply review (typed turns all have gen 0) */
#endif
    bool text;               /* typed at the console: the reply goes there, unspoken */
    bool spoken;             /* local: the VM's voice was on as the turn began (muse_settings_gadget_tts) */
    bool voice;              /* local: asks for a voice reply, which Muse's own voice can speak (MUSE_OWN_VOICE) */
    bool end_requested, end_sent, chat_posted, acked;
    int64_t dict_id, chat_id;
    int64_t start_us, end_sent_us, chat_us, last_event_us, last_content_us;
    uint64_t sent24;         /* 24 kHz frames sent to dictation */
    resampler_t up;
    uint8_t *chunk;          /* DICT_CHUNK_BYTES, plus the note's tail */
    size_t chunk_len;
    uint8_t *note;           /* NOTE_PART_BYTES of 16 kHz PCM waiting for base64 */
    size_t note_len;
    size_t pcm_bytes;        /* the note so far */
    size_t body_sent;
    char *texts;             /* MAX_MSGS * TEXT_MAX: each message's text */
    uint32_t pcm_out;        /* reply audio frames handed to the voice task */
    char committed[512];     /* finals that arrived before the half-close */
    char partial[512];
    char user_ids[2][80];
    muse_chat_rejected_t rejected;
    msg_t msgs[MAX_MSGS];
    int nmsgs;
    bool agent_busy;
    /* TTS */
    int tts_msg;             /* message being fetched (or shown, speaker off), or -1 */
    bool silent;             /* speaker off: tts_msg is paced by silence, not fetched */
    uint8_t *mp3;            /* MP3_BUF */
    size_t mp3_len;
    bool mp3_ended;
    mp3dec_t dec;
    resampler_t down;
    int kbps;
    int down_rate;
};

/* 10 KB, most of it the MP3 decoder: in PSRAM on boards that let static data go
 * there (the AIPI), so Wi-Fi setup and TLS have the internal RAM. */
EXT_RAM_BSS_ATTR static turn_t s_turn;

/* Turn milestones, logged together when the turn ends. */
enum mark_t : uint8_t { M_RELEASE, M_SENT, M_ACK, M_TEXT, M_DONE, M_TTS, M_MP3, M_AUDIO, M_COUNT };
static const char *const MARK_NAMES[M_COUNT] = { "release", "sent", "ack", "text", "done", "tts", "mp3", "audio" };
static int64_t s_marks[M_COUNT];
static char s_reply_shown[EV_TEXT];   /* the pre-speech caption last sent */

static void mark(mark_t m);
static bool open_note(void);
static void log_marks(void);
#if CONFIG_MUSE_GADGET_TTS
/* Local: replies spoken from MP3s a bridge prepares on the VM (see the
 * "Gadget TTS" section before start_tts). */
static void gt_turn_reset(void);
static void gt_append(int i, const char *text);
static void gt_final(int i, const char *display_text, const char *content);
static bool gt_begin(int i);
static void gt_poll(void);
static void gt_cancel(void);
static bool gt_busy(void);
static void gt_send_notice(void);
#endif
#if CONFIG_MUSE_OWN_VOICE
/* Local: replies spoken in Muse's own voice (the section before start_tts). */
static bool ov_begin(int i);
static void ov_end(int i, bool ok, int status);
static void ov_poll(void);
#endif
static int16_t *s_pcm;       /* MINIMP3_MAX_SAMPLES_PER_FRAME */
static int16_t *s_pcm16;     /* resampled output */
static int64_t s_last_seq;

static int64_t now_us(void)
{
    return esp_timer_get_time();
}

static void mark(mark_t m)
{
    if (!s_marks[m]) {
        s_marks[m] = now_us();
    }
}

static void log_marks(void)
{
    char line[160];
    int n = 0;
    for (int i = M_SENT; i < M_COUNT && n < (int)sizeof(line); i++) {
        if (s_marks[M_RELEASE] && s_marks[i]) {
            n += snprintf(line + n, sizeof(line) - n, " %s +%d", MARK_NAMES[i],
                          (int)((s_marks[i] - s_marks[M_RELEASE]) / 1000));
        }
    }
    ESP_LOGI(TAG, "timing (ms after release):%s", n ? line : " none");
}

static std::atomic<bool> s_audible;   /* local: see muse_hatch_turn_audible() */

static void *psram_alloc(size_t n)
{
    return heap_caps_malloc_prefer(n, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
}

static void *json_alloc(size_t n)
{
    return psram_alloc(n);
}

/* ---- Events to the voice task ---- */

static void emit(muse_hatch_ev_t type, const char *text)
{
    if (s_turn.text) {
        return;   /* typed turns report to the console instead */
    }
    ev_t ev = {};
    ev.type = type;
    ev.gen = s_turn.gen;
    if (type == MUSE_HATCH_EV_HEARD) {
        muse_hatch_tail_words(text ? text : "", ev.text, sizeof(ev.text));
    } else if (text) {
        strlcpy(ev.text, text, sizeof(ev.text));
    }
    /* Captions are lossy; the end of a turn, and whether the note got there, must get through. */
    TickType_t wait = (type == MUSE_HATCH_EV_DONE || type == MUSE_HATCH_EV_ERROR || type == MUSE_HATCH_EV_SENT)
                          ? pdMS_TO_TICKS(200)
                          : 0;
    xQueueSend(s_events, &ev, wait);
}

/* ---- TLS / WebSocket (from hatch-link's noise_control.cpp) ---- */

static bool write_all(esp_tls_t *tls, const void *buf, size_t len)
{
    const uint8_t *p = static_cast<const uint8_t *>(buf);
    int64_t deadline = now_us() + IO_TIMEOUT_US;
    while (len) {
        if (now_us() >= deadline) {
            return false;
        }
        ssize_t n = esp_tls_conn_write(tls, p, len);
        if (n > 0) {
            p += n;
            len -= n;
        } else if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            vTaskDelay(1);
        } else {
            ESP_LOGW(TAG, "tls write: %d (errno %d)", (int)n, errno);
            return false;
        }
    }
    return true;
}

/* Reads exactly len bytes, waiting up to the I/O timeout. */
static bool read_all(esp_tls_t *tls, uint8_t *buf, size_t len)
{
    int64_t deadline = now_us() + IO_TIMEOUT_US;
    while (len) {
        if (now_us() >= deadline) {
            return false;
        }
        ssize_t n = esp_tls_conn_read(tls, buf, len);
        if (n > 0) {
            buf += n;
            len -= n;
        } else if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            vTaskDelay(1);
        } else {
            return false;
        }
    }
    return true;
}

static bool ws_send_binary(esp_tls_t *tls, const uint8_t *payload, size_t len)
{
    uint8_t hdr[14];
    size_t hl;
    hdr[0] = 0x82;   /* FIN | binary */
    if (len < 126) {
        hdr[1] = 0x80 | len;
        hl = 2;
    } else if (len <= 65535) {
        hdr[1] = 0x80 | 126;
        hdr[2] = len >> 8;
        hdr[3] = len & 0xff;
        hl = 4;
    } else {
        hdr[1] = 0x80 | 127;
        for (int i = 0; i < 8; i++) {
            hdr[2 + i] = (uint64_t)len >> (56 - 8 * i);
        }
        hl = 10;
    }
    uint32_t key = esp_random();
    memcpy(hdr + hl, &key, 4);
    hl += 4;
    if (!write_all(tls, hdr, hl)) {
        return false;
    }
    const uint8_t *mk = reinterpret_cast<const uint8_t *>(&key);
    uint8_t chunk[512];
    for (size_t off = 0; off < len;) {
        size_t n = len - off < sizeof(chunk) ? len - off : sizeof(chunk);
        for (size_t i = 0; i < n; i++) {
            chunk[i] = payload[off + i] ^ mk[(off + i) & 3];
        }
        if (!write_all(tls, chunk, n)) {
            return false;
        }
        off += n;
    }
    return true;
}

static bool ws_send_ping(esp_tls_t *tls)
{
    uint8_t frame[6] = { 0x89, 0x80 };
    uint32_t key = esp_random();
    memcpy(frame + 2, &key, 4);
    return write_all(tls, frame, sizeof(frame));
}

/*
 * Reads one WebSocket frame. With `wait` false, returns -2 at once if nothing
 * is pending. Returns the payload length, -3 for a ping/pong (answered here),
 * 0 when the peer closed, -1 on error.
 */
static ssize_t ws_recv(esp_tls_t *tls, uint8_t *buf, size_t cap, bool wait)
{
    uint8_t hdr[2];
    int64_t deadline = now_us() + IO_TIMEOUT_US;
    for (;;) {
        ssize_t n = esp_tls_conn_read(tls, hdr, 1);
        if (n == 1) {
            break;
        }
        if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            if (!wait) {
                return -2;
            }
            if (now_us() >= deadline) {
                return -1;
            }
            vTaskDelay(1);
            continue;
        }
        return n == 0 ? 0 : -1;
    }
    if (!read_all(tls, hdr + 1, 1)) {
        return -1;
    }
    uint8_t opcode = hdr[0] & 0x0f;
    bool masked = hdr[1] & 0x80;
    uint64_t plen = hdr[1] & 0x7f;
    uint8_t ext[8];
    if (plen == 126) {
        if (!read_all(tls, ext, 2)) {
            return -1;
        }
        plen = (ext[0] << 8) | ext[1];
    } else if (plen == 127) {
        if (!read_all(tls, ext, 8)) {
            return -1;
        }
        plen = 0;
        for (int i = 0; i < 8; i++) {
            plen = (plen << 8) | ext[i];
        }
    }
    uint8_t mask[4] = { 0 };
    if (masked && !read_all(tls, mask, 4)) {
        return -1;
    }
    if (plen > cap) {
        ESP_LOGE(TAG, "WS frame too large: %llu", (unsigned long long)plen);
        return -1;
    }
    if (!read_all(tls, buf, plen)) {
        return -1;
    }
    if (masked) {
        for (size_t i = 0; i < plen; i++) {
            buf[i] ^= mask[i & 3];
        }
    }
    if (opcode == 0x8) {
        ESP_LOGW(TAG, "WS close frame");
        return -1;
    }
    if (opcode == 0x9) {
        uint8_t pong[6] = { 0x8A, (uint8_t)(0x80 | plen), 0, 0, 0, 0 };   /* mask key 0 */
        write_all(tls, pong, sizeof(pong));
        if (plen) {
            write_all(tls, buf, plen);
        }
        return -3;
    }
    if (opcode == 0xA) {
        return -3;
    }
    return (ssize_t)plen;
}

/* Query escaping as hatch-link's noise_upgrade.h: keeps RFC 3986 unreserved plus !~*'(). */
static void query_escape(const char *in, char *out, size_t cap)
{
    static const char *hex = "0123456789ABCDEF";
    size_t o = 0;
    for (; *in && o + 4 < cap; in++) {
        unsigned char c = *in;
        if (isalnum(c) || strchr("-_.!~*'()", c)) {
            out[o++] = c;
        } else {
            out[o++] = '%';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 15];
        }
    }
    out[o] = '\0';
}

/* Returns the HTTP status of the upgrade (101 on success), or 0. */
static int ws_upgrade(esp_tls_t *tls, const char *vm_id, const char *token)
{
    char id[3 * 128 + 1];
    query_escape(vm_id, id, sizeof(id));
    /* The VM takes the app identity of every request on this connection from
     * the upgrade's app_id (it drops a per-request x-app-id), and voice calls
     * need one. */
    char app[3 * 64 + 16] = "";
#if CONFIG_MUSE_REALTIME_VOICE
    if (CONFIG_MUSE_REALTIME_VOICE_APP_ID[0]) {
        strcpy(app, "&app_id=");
        query_escape(CONFIG_MUSE_REALTIME_VOICE_APP_ID, app + 8, sizeof(app) - 8);
    }
#endif
    size_t cap = 512 + strlen(id) + strlen(app) + strlen(token) + strlen(s_host);
    char *req = static_cast<char *>(malloc(cap));
    if (!req) {
        return 0;
    }
    int len = snprintf(req, cap,
                       "GET " NOISE_PATH "?vm_id=%s%s HTTP/1.1\r\n"
                       "Host: %s\r\n"
                       "Authorization: Bearer %s\r\n"
                       "Upgrade: websocket\r\n"
                       "Connection: Upgrade\r\n"
                       "Sec-WebSocket-Version: 13\r\n"
                       "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                       "\r\n",
                       id, app, s_host, token);
    bool sent = write_all(tls, req, len);
    free(req);
    if (!sent) {
        return 0;
    }
    /* Edge error responses carry a ~1.4 KB Proxy-Status header. */
    const size_t kCap = 4096;
    char *hdr = static_cast<char *>(malloc(kCap));
    if (!hdr) {
        return 0;
    }
    size_t have = 0;
    int status = 0;
    int64_t deadline = now_us() + IO_TIMEOUT_US;
    while (now_us() < deadline && have < kCap) {
        ssize_t n = esp_tls_conn_read(tls, hdr + have, kCap - have);
        if (n > 0) {
            size_t from = have >= 3 ? have - 3 : 0;
            have += n;
            bool end = false;
            for (size_t i = from; i + 3 < have; i++) {
                if (!memcmp(hdr + i, "\r\n\r\n", 4)) {
                    end = true;
                    break;
                }
            }
            if (end) {
                break;
            }
        } else if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            vTaskDelay(1);
        } else {
            break;
        }
    }
    if (have >= 12 && !memcmp(hdr, "HTTP/", 5)) {
        status = atoi(hdr + 9);
    }
    free(hdr);
    return status;
}

static bool noise_handshake(conn_t *c)
{
    ByteSpan out(c->ws, ClientSession::kMaxOutboundWebSocketPayloadSize);
    auto m1 = c->session->WriteHandshakeMessage1(out);
    if (!m1.ok() || !ws_send_binary(c->tls, c->ws, m1.size())) {
        ESP_LOGE(TAG, "handshake msg1 failed");
        return false;
    }
    ssize_t n = ws_recv(c->tls, c->rx, SCRATCH, true);
    if (n <= 0) {
        ESP_LOGE(TAG, "handshake msg2 not received (%d)", (int)n);
        return false;
    }
    uint8_t extra[256];
    size_t extra_len = 0;
    Status st = c->session->ReadHandshakeMessage2(ConstByteSpan(c->rx, n), ByteSpan(extra, sizeof(extra)), extra_len);
    if (!st.ok()) {
        ESP_LOGE(TAG, "handshake msg2: %s", st.str());
        return false;
    }
    /* The owner's msg3 payload is an empty protobuf; the bearer header authenticated us. */
    auto m3 = c->session->WriteHandshakeMessage3(ConstByteSpan(), out);
    if (!m3.ok() || !ws_send_binary(c->tls, c->ws, m3.size())) {
        ESP_LOGE(TAG, "handshake msg3 failed");
        return false;
    }
    return c->session->isEstablished();
}

static bool flush_outbound(conn_t *c)
{
    while (c->session->HasOutboundWebSocketPayload()) {
        auto r = c->session->WriteNextOutboundWebSocketPayload(
            ByteSpan(c->ws, ClientSession::kMaxOutboundWebSocketPayloadSize));
        if (!r.ok() || !ws_send_binary(c->tls, c->ws, r.size())) {
            ESP_LOGE(TAG, "send failed");
            return false;
        }
    }
    c->last_use_us = now_us();
    return true;
}

/* ---- Streams ---- */

static stream_t *find_stream(int64_t id)
{
    for (auto &s : s_streams) {
        if (s.kind != K_NONE && s.id == id) {
            return &s;
        }
    }
    return nullptr;
}

/* A handler may end a stream and a new one may take its slot. */
static bool alive(const stream_t *s, int64_t id)
{
    return s->kind != K_NONE && s->id == id;
}

static void close_stream(stream_t *s)
{
    if (s) {
        s->kind = K_NONE;
    }
}

static bool send_reset(int64_t id)
{
    if (!s_connected || id <= 0) {
        return true;
    }
    close_stream(find_stream(id));
    ResetView rv{ ResetCode::Cancelled, StringView("cancelled") };
    auto r = s_conn.session->StartOutboundReset(ServiceType::Daemon, id, rv, ByteSpan(s_conn.svc, SCRATCH),
                                                ByteSpan(s_conn.env, SCRATCH));
    return r.ok() && flush_outbound(&s_conn);
}

/* Opens a request stream. Returns its id, or 0 if the connection failed. */
static int64_t open_stream(kind_t kind, const char *verb, const char *path, const char *content_type,
                           const char *accept, const char *body, bool end_body)
{
    stream_t *slot = nullptr;
    for (auto &s : s_streams) {
        if (s.kind == K_NONE) {
            slot = &s;
            break;
        }
    }
    if (!slot) {
        ESP_LOGE(TAG, "no free stream slot");
        return 0;
    }
    char req_id[40];
    snprintf(req_id, sizeof(req_id), "muse-%08lx-%08lx", (unsigned long)esp_random(), (unsigned long)esp_random());
    HeaderView hdrs[4];
    size_t nh = 0;
    hdrs[nh++] = { StringView("x-request-id"), StringView(req_id) };
    hdrs[nh++] = { StringView("x-app-id"), StringView("hatch-web") };
    if (content_type) {
        hdrs[nh++] = { StringView("Content-Type"), StringView(content_type) };
    }
    if (accept) {
        hdrs[nh++] = { StringView("accept"), StringView(accept) };
    }
    int64_t id = s_conn.next_id++;
    ApplicationRequestView req;
    req.verb = StringView(verb);
    req.path = StringView(path);
    req.headers = Span<const HeaderView>(hdrs, nh);
    req.body = body ? ConstByteSpan(reinterpret_cast<const uint8_t *>(body), strlen(body)) : ConstByteSpan();
    req.end_body = end_body;
    auto r = s_conn.session->StartOutboundApplicationRequest(ServiceType::Daemon, id, req,
                                                             ByteSpan(s_conn.svc, SCRATCH),
                                                             ByteSpan(s_conn.env, SCRATCH));
    if (!r.ok()) {
        ESP_LOGE(TAG, "%s %s: %s", verb, path, r.status().str());
        return 0;
    }
    if (!flush_outbound(&s_conn)) {
        return 0;
    }
    slot->id = id;
    slot->kind = kind;
    slot->status = 0;
    slot->msg = -1;
    slot->len = 0;
    slot->overflow = false;
    ESP_LOGI(TAG, "stream %lld: %s %s", (long long)id, verb, path);
    return id;
}

static bool send_body(int64_t id, const uint8_t *data, size_t len, bool end_body)
{
    BodyChunkView chunk{ ConstByteSpan(data, len), end_body };
    auto r = s_conn.session->StartOutboundBodyChunk(ServiceType::Daemon, id, chunk, ByteSpan(s_conn.svc, SCRATCH),
                                                    ByteSpan(s_conn.env, SCRATCH));
    if (!r.ok()) {
        ESP_LOGE(TAG, "body chunk: %s", r.status().str());
        return false;
    }
    return flush_outbound(&s_conn);
}

/* ---- Connect / disconnect ---- */

static void disconnect(const char *why)
{
    if (s_conn.tls) {
        ESP_LOGI(TAG, "disconnect: %s", why);
        esp_tls_conn_destroy(s_conn.tls);
    }
    if (s_conn.session) {
        s_conn.session->~ClientSession();
        heap_caps_free(s_conn.session);
    }
    if (s_conn.crypto) {
        s_conn.crypto->~PsaCryptoBackend();
        heap_caps_free(s_conn.crypto);
    }
    uint8_t *bufs[] = { s_conn.ws, s_conn.rx, s_conn.tf, s_conn.sr, s_conn.svc, s_conn.env };
    for (uint8_t *b : bufs) {
        heap_caps_free(b);
    }
    s_conn = conn_t{};
    for (auto &s : s_streams) {
        s.kind = K_NONE;
    }
    s_connected = false;
#if CONFIG_MUSE_REALTIME_VOICE
    muse_voice_call_disconnected();
#endif
}

static void forget_vm(void)
{
    free(s_vm.vm_token);
    s_vm = muse_hatch_vm_t{};
    s_vm_direct = false;
}

/* Fills s_vm from the account API (or the token itself). */
static bool resolve_vm(char *err, size_t err_cap)
{
    if (s_vm.vm_token) {
        return true;
    }
    char want[MUSE_VM_MAX + 1];
    muse_settings_hatch_vm(want);
    if (!muse_settings_hatch_token_len()) {
        /* No token of our own: use Link's Hatch account. */
        if (muse_link_hatch_vm(want, s_vm.vm_id, sizeof(s_vm.vm_id), s_vm.vm_name, sizeof(s_vm.vm_name),
                               &s_vm.vm_token)) {
            ESP_LOGI(TAG, "VM %s (%s) via Link", s_vm.vm_id, s_vm.vm_name);
            return true;
        }
        strlcpy(err, muse_link_hatch_linked() ? "Can't reach Muse's server" : "Not paired", err_cap);
        return false;
    }
    char *token = static_cast<char *>(malloc(MUSE_TOKEN_MAX + 1));
    if (!token) {
        strlcpy(err, "Out of memory", err_cap);
        return false;
    }
    muse_settings_hatch_token(token);
    int rc = muse_hatch_api_find_vm(token, want, &s_vm);
    if (rc == 0) {
        ESP_LOGI(TAG, "VM %s (%s)", s_vm.vm_id, s_vm.vm_name);
        free(token);
        return true;
    }
    if (want[0]) {
        /* Not a device token (or the API is down): try it as the VM's own token. */
        ESP_LOGW(TAG, "account API %s; using the token for VM %s directly",
                 rc == MUSE_HATCH_API_AUTH ? "rejected the token" : "failed", want);
        strlcpy(s_vm.vm_id, want, sizeof(s_vm.vm_id));
        s_vm.vm_token = token;
        s_vm_direct = true;
        return true;
    }
    free(token);
    strlcpy(err, rc == MUSE_HATCH_API_AUTH ? "Token rejected" : "Can't reach Muse's server", err_cap);
    return false;
}

/* Local: the chat every gadget turn goes to (notes, typed and spoken text,
 * calls): the "call.thread"/"chat.thread" setting, "" for the main chat.
 * Read at connect; changing it reconnects (MUSE_SETTING_HATCH). */
static char s_chat_thread[MUSE_THREAD_MAX + 1];

static bool open_subscription(void)
{
    s_last_seq = 0;
    muse_settings_call_thread(s_chat_thread);
    /* Subscribe to that chat only, so its replies come and other chats' don't. */
    char body[sizeof("{\"session_id\":\"\"}") + MUSE_THREAD_MAX];
    if (s_chat_thread[0]) {
        snprintf(body, sizeof(body), "{\"session_id\":\"%s\"}", s_chat_thread);
    } else {
        strlcpy(body, "{}", sizeof(body));
    }
    ESP_LOGI(TAG, "chat: %s", s_chat_thread[0] ? "a set chat" : "the main chat");
    s_conn.sub_id = open_stream(K_SUB, "POST", "/chat/subscribe", "application/json", "application/x-ndjson", body,
                                true);
    return s_conn.sub_id != 0;
}

/* Local: Muse answers 404 for a chat it doesn't have: one this gadget has just
 * made up an id for (Settings > Separate chat), or one deleted in the app. The
 * first message to it creates it. So stay connected without a subscription, and
 * subscribe once a message has gone through. */
#define SUB_RETRY_US (400 * 1000LL)
static int64_t s_sub_next_us;

/* The subscription ended. False: the connection has to go. */
static bool sub_ended(stream_t *s)
{
    if (s->status != 404 || !s_chat_thread[0]) {
        ESP_LOGW(TAG, "subscription ended");
        return false;
    }
    ESP_LOGI(TAG, "the set chat isn't there yet; a message will start it");
    close_stream(s);
    s_conn.sub_id = 0;
    s_sub_next_us = now_us() + SUB_RETRY_US;
    return true;
}

/* False: the connection failed. */
static bool sub_poll(void)
{
    if (s_conn.sub_id || s_turn.phase != P_WAIT_REPLY || !s_turn.acked || now_us() < s_sub_next_us) {
        return true;
    }
    return open_subscription();
}

static bool connect_once(char *err, size_t err_cap, int *http_status)
{
    *http_status = 0;
    conn_t &c = s_conn;
    c.tls = esp_tls_init();
    if (!c.tls) {
        strlcpy(err, "Out of memory", err_cap);
        return false;
    }
    esp_tls_cfg_t cfg = {};
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.timeout_ms = 15000;
    int64_t t0 = now_us();
    if (esp_tls_conn_new_sync(s_host, strlen(s_host), NOISE_PORT, &cfg, c.tls) != 1) {
        snprintf(err, err_cap, "Can't reach %s", s_host);
        return false;
    }
    int status = ws_upgrade(c.tls, s_vm.vm_id, s_vm.vm_token);
    *http_status = status;
    if (status != 101) {
        ESP_LOGW(TAG, "upgrade rejected: HTTP %d", status);
        if (status == 401 || status == 403) {
            strlcpy(err, "VM refused the token", err_cap);
        } else {
            snprintf(err, err_cap, "VM connect failed (HTTP %d)", status);
        }
        return false;
    }
    void *mem = psram_alloc(sizeof(PsaCryptoBackend));
    c.crypto = mem ? new (mem) PsaCryptoBackend() : nullptr;
    mem = c.crypto ? psram_alloc(sizeof(ClientSession)) : nullptr;
    c.session = mem ? new (mem) ClientSession(*c.crypto) : nullptr;
    c.ws = static_cast<uint8_t *>(psram_alloc(ClientSession::kMaxOutboundWebSocketPayloadSize));
    c.rx = static_cast<uint8_t *>(psram_alloc(SCRATCH));
    c.tf = static_cast<uint8_t *>(psram_alloc(SCRATCH));
    c.sr = static_cast<uint8_t *>(psram_alloc(SCRATCH));
    c.svc = static_cast<uint8_t *>(psram_alloc(SCRATCH));
    c.env = static_cast<uint8_t *>(psram_alloc(SCRATCH));
    if (!c.session || !c.ws || !c.rx || !c.tf || !c.sr || !c.svc || !c.env) {
        strlcpy(err, "Out of memory", err_cap);
        return false;
    }
    if (!noise_handshake(&c)) {
        strlcpy(err, "Noise handshake failed", err_cap);
        return false;
    }
    int fd = -1;
    if (esp_tls_get_conn_sockfd(c.tls, &fd) != ESP_OK || fd < 0) {
        strlcpy(err, "Socket error", err_cap);
        return false;
    }
    lwip_fcntl(fd, F_SETFL, lwip_fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    c.next_id = 1;
    c.last_rx_us = c.last_ping_us = c.last_use_us = now_us();
    s_connected = true;
    if (!open_subscription()) {
        strlcpy(err, "Subscribe failed", err_cap);
        return false;
    }
    ESP_LOGI(TAG, "connected to VM %s in %d ms", s_vm.vm_id, (int)((now_us() - t0) / 1000));
    return true;
}

static bool ensure_connected(void)
{
    if (s_connected) {
        return true;
    }
    if (!muse_hatch_configured() || !muse_wifi_connected()) {
        return false;
    }
    muse_hatch_report(MUSE_HATCH_TESTING, "Connecting...");
    muse_settings_hatch_host(s_host);
    if (!s_host[0]) {
        strlcpy(s_host, "hatch.metaaivm.com", sizeof(s_host));
    }
    char err[48] = "";
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!resolve_vm(err, sizeof(err))) {
            break;
        }
        int status;
        if (connect_once(err, sizeof(err), &status)) {
            /* The settings page shows the VM in its VM ID row. */
            muse_hatch_report_vm(s_vm.vm_id);
            muse_hatch_report(MUSE_HATCH_REACHABLE, "");
            return true;
        }
        disconnect(err);
        /* A refused VM token may just be stale: fetch a fresh one once. */
        if ((status == 401 || status == 403) && !s_vm_direct) {
            forget_vm();
            continue;
        }
        break;
    }
    ESP_LOGW(TAG, "connect failed: %s", err);
    muse_hatch_report(MUSE_HATCH_UNREACHABLE, err);
    return false;
}

/* ---- Resampling ---- */

static void resampler_init(resampler_t *r, int in_rate, int out_rate)
{
    r->step = (uint32_t)(((uint64_t)in_rate << 16) / out_rate);
    r->pos = 0;
    r->prev = 0;
}

/* Linear interpolation; state carries across calls. out must hold n*out/in + 2. */
static size_t resample(resampler_t *r, const int16_t *in, size_t n, int16_t *out)
{
    size_t o = 0;
    if (!n) {
        return 0;
    }
    /* Position 0 is the previous call's last sample, k is in[k-1]. */
    while ((r->pos >> 16) < n) {
        size_t i = r->pos >> 16;
        int32_t a = i ? in[i - 1] : r->prev;
        int32_t b = in[i];
        /* (b - a) spans 17 bits and the fraction 16, so the product needs 64. */
        out[o++] = (int16_t)(a + (int32_t)(((int64_t)(b - a) * (int64_t)(r->pos & 0xffff)) >> 16));
        r->pos += r->step;
    }
    r->pos -= n << 16;
    r->prev = in[n - 1];
    return o;
}

/* ---- Turn: dictation ---- */

static void turn_reset_streams(void)
{
    send_reset(s_turn.dict_id);
    send_reset(s_turn.chat_id);
    for (auto &s : s_streams) {
        if (s.kind == K_TTS) {
            send_reset(s.id);
        }
    }
}

static void turn_finish(void)
{
    turn_reset_streams();
#if CONFIG_MUSE_GADGET_TTS
    gt_cancel();
#endif
    s_turn.phase = P_IDLE;
    s_turn.dict_id = s_turn.chat_id = 0;
    s_turn.tts_msg = -1;
    s_turn.silent = false;
    s_turn.mp3_len = 0;
}

static void turn_fail(const char *why)
{
    ESP_LOGW(TAG, "turn failed: %s", why);
    if (s_turn.text) {
        muse_hatch_console("error", why, nullptr);
    }
    emit(MUSE_HATCH_EV_ERROR, why);
    turn_finish();
}

/* Ends the turn once its reply is in; `complete` is false when it was cut off. */
static void turn_done(bool complete)
{
    if (s_turn.text) {
        muse_hatch_console("done", nullptr, "\"messages\":%d,\"complete\":%s", s_turn.nmsgs,
                           complete ? "true" : "false");
    }
    emit(MUSE_HATCH_EV_DONE, complete ? nullptr : "REPLY INCOMPLETE");
    turn_finish();
}

/* Ends any turn in progress and starts a fresh one. False if Hatch can't be reached. */
static bool turn_start(uint32_t gen, bool text)
{
    if (s_turn.phase != P_IDLE) {
        if (s_turn.text) {
            turn_fail("INTERRUPTED");
        } else {
            turn_finish();
        }
    }
    uint8_t *chunk = s_turn.chunk, *mp3 = s_turn.mp3, *note = s_turn.note;
    char *texts = s_turn.texts;
    s_turn = turn_t{};
    s_turn.chunk = chunk;
    s_turn.mp3 = mp3;
    s_turn.note = note;
    s_turn.texts = texts;
    s_turn.gen = gen;
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
    s_turn.review = muse_review_turn();
#endif
    s_turn.text = text;
    s_turn.tts_msg = -1;
#if CONFIG_MUSE_GADGET_TTS
    s_turn.spoken = muse_settings_gadget_tts();   /* turning it on counts from the next turn */
    gt_turn_reset();
#endif
#if CONFIG_MUSE_OWN_VOICE
    s_turn.voice = !text && muse_settings_speaker_on();
#endif
    memset(s_marks, 0, sizeof(s_marks));
    s_reply_shown[0] = '\0';
    s_turn.start_us = now_us();
    s_audible = false;
    resampler_init(&s_turn.up, MIC_RATE, DICT_RATE);
    if (!ensure_connected()) {
        turn_fail(muse_hatch_configured() ? "CAN'T REACH MUSE" : "MUSE NOT SET UP");
        return false;
    }
    return true;
}

static void turn_begin(uint32_t gen)
{
    if (!turn_start(gen, false)) {
        return;
    }
    if (VOICE_NOTE) {
        if (!open_note()) {
            disconnect("chat open failed");
            turn_fail("CAN'T REACH MUSE");
            return;
        }
        s_turn.phase = P_LISTEN;
        return;
    }
    char path[64];
    snprintf(path, sizeof(path), "/api/voice/dictation?sample_rate_hz=%d", DICT_RATE);
    s_turn.dict_id = open_stream(K_DICT, "POST", path, nullptr, "application/x-ndjson", nullptr, false);
    if (!s_turn.dict_id) {
        disconnect("dictation open failed");
        turn_fail("CAN'T REACH MUSE");
        return;
    }
    s_turn.phase = P_LISTEN;
}

/* Moves mic audio to the dictation stream, paced like a live mic. */
static bool pump_mic(void)
{
    static int16_t in[MIC_RATE / 50];
    static int16_t up[MIC_RATE / 50 * DICT_RATE / MIC_RATE + 4];
    bool did = false;
    for (;;) {
        /* Never run more than a second ahead of real time: the ASR upstream drops floods. */
        double elapsed = (now_us() - s_turn.start_us) / 1e6;
        if ((s_turn.sent24 + DICT_CHUNK_BYTES / 2) / (double)DICT_RATE > 1.0 + 1.5 * elapsed) {
            return did;
        }
        size_t got = xStreamBufferReceive(s_in, in, sizeof(in), 0) / sizeof(int16_t);
        if (!got) {
            break;
        }
        did = true;
        size_t n = resample(&s_turn.up, in, got, up);
        const uint8_t *p = reinterpret_cast<const uint8_t *>(up);
        size_t bytes = n * sizeof(int16_t);
        while (bytes) {
            size_t take = DICT_CHUNK_BYTES - s_turn.chunk_len < bytes ? DICT_CHUNK_BYTES - s_turn.chunk_len : bytes;
            memcpy(s_turn.chunk + s_turn.chunk_len, p, take);
            s_turn.chunk_len += take;
            p += take;
            bytes -= take;
            if (s_turn.chunk_len == DICT_CHUNK_BYTES) {
                if (!send_body(s_turn.dict_id, s_turn.chunk, DICT_CHUNK_BYTES, false)) {
                    return false;
                }
                s_turn.sent24 += DICT_CHUNK_BYTES / 2;
                s_turn.chunk_len = 0;
            }
        }
    }
    if (s_turn.end_requested && !s_turn.end_sent) {
        if (s_turn.chunk_len && !send_body(s_turn.dict_id, s_turn.chunk, s_turn.chunk_len, false)) {
            return false;
        }
        s_turn.sent24 += s_turn.chunk_len / 2;
        s_turn.chunk_len = 0;
        if (!send_body(s_turn.dict_id, nullptr, 0, true)) {
            return false;
        }
        s_turn.end_sent = true;
        s_turn.end_sent_us = now_us();
        s_turn.phase = P_WAIT_FINAL;
        ESP_LOGI(TAG, "sent %.2fs of speech", (double)s_turn.sent24 / DICT_RATE);
    }
    return true;
}

/* ---- Turn: voice note ---- */

/* Base64-encodes the staged PCM into one body chunk; `last` pads and closes the request. */
static bool send_note_part(bool last)
{
    char *o = reinterpret_cast<char *>(s_turn.chunk);
    o += muse_hatch_base64(s_turn.note, s_turn.note_len, o);
    if (last) {
        memcpy(o, MUSE_HATCH_NOTE_TAIL, sizeof(MUSE_HATCH_NOTE_TAIL) - 1);
        o += sizeof(MUSE_HATCH_NOTE_TAIL) - 1;
    }
    size_t n = o - reinterpret_cast<char *>(s_turn.chunk);
    s_turn.body_sent += n;
    s_turn.note_len = 0;
    return send_body(s_turn.chat_id, s_turn.chunk, n, last);
}

/*
 * Opens the chat request at the press and streams the note while it's
 * recorded, so only the last chunk goes out after the release. The length
 * isn't known until the end, so the WAV header gives the streaming "unknown"
 * size and the server reads to the end of the data.
 */
static bool open_note(void)
{
    s_turn.chat_id = open_stream(K_CHAT, "POST", "/chat/stream", "application/json", nullptr, nullptr, false);
    if (!s_turn.chat_id) {
        return false;
    }
    /* Local: {"session_id":"<chat>", then NOTE_HEAD without its "{". */
    const char *note_head = s_turn.voice ? MUSE_HATCH_NOTE_HEAD_AS("voice") : MUSE_HATCH_NOTE_HEAD;
    char head[sizeof("{\"session_id\":\"\",") + MUSE_THREAD_MAX + sizeof(MUSE_HATCH_NOTE_HEAD_AS("voice"))];
    int n = s_chat_thread[0]
        ? snprintf(head, sizeof(head), "{\"session_id\":\"%s\",%s", s_chat_thread, note_head + 1)
        : snprintf(head, sizeof(head), "%s", note_head);
    if (n <= 0 || (size_t)n >= sizeof(head)) {
        return false;
    }
    s_turn.body_sent = (size_t)n;
    if (!send_body(s_turn.chat_id, reinterpret_cast<const uint8_t *>(head), (size_t)n, false)) {
        return false;
    }
    muse_hatch_wav_header(s_turn.note, MIC_RATE);
    s_turn.note_len = MUSE_HATCH_WAV_HEADER;
    return true;
}

/* Moves the mic into the note request; on release, sends the rest and waits for the reply. */
static bool record_note(void)
{
    for (;;) {
        size_t room = NOTE_PART_BYTES - s_turn.note_len;
        size_t left = NOTE_MAX_BYTES - s_turn.pcm_bytes;
        room = (room < left ? room : left) & ~(size_t)1;
        size_t got = room ? xStreamBufferReceive(s_in, s_turn.note + s_turn.note_len, room, 0) : 0;
        if (!got) {
            break;
        }
        s_turn.note_len += got;
        s_turn.pcm_bytes += got;
        if (s_turn.note_len == NOTE_PART_BYTES && !send_note_part(false)) {
            return false;
        }
    }
    if (!s_turn.end_requested && s_turn.pcm_bytes < NOTE_MAX_BYTES) {
        return true;
    }
    mark(M_RELEASE);
    double secs = (double)s_turn.pcm_bytes / (MIC_RATE * 2);
    if (secs < 0.3) {
        turn_fail("DIDN'T CATCH THAT");   /* resets the half-sent request */
        return true;
    }
    if (!send_note_part(true)) {
        return false;
    }
    ESP_LOGI(TAG, "voice note: %.2fs, %u byte request", secs, (unsigned)s_turn.body_sent);
    mark(M_SENT);
    s_turn.chat_posted = true;
    s_turn.chat_us = s_turn.last_event_us = now_us();
    s_turn.phase = P_WAIT_REPLY;
    return true;
}

/*
 * Posts `text` to the chat and waits for the reply. A long message goes up in
 * parts, since each frame has to fit SCRATCH. A spoken turn names the device
 * (MUSE_CHAT_SPOKEN_DEVICE); a typed one doesn't.
 */
static void send_chat(const char *text, const char *modality, bool spoken)
{
    s_turn.chat_posted = true;
    cJSON *body = cJSON_CreateObject();
    if (s_chat_thread[0]) {
        cJSON_AddStringToObject(body, "session_id", s_chat_thread);   /* local: the gadget chat */
    }
    cJSON_AddStringToObject(body, "message", text);
    cJSON_AddStringToObject(body, "output_modality", modality);
    if (spoken) {
        cJSON_AddStringToObject(body, "device", MUSE_CHAT_SPOKEN_DEVICE);
    }
    char *json = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    size_t len = json ? strlen(json) : 0;
    bool whole = len <= CHAT_PART;
    s_turn.chat_id = json ? open_stream(K_CHAT, "POST", "/chat/stream", "application/json", nullptr,
                                        whole ? json : nullptr, whole) : 0;
    bool ok = s_turn.chat_id != 0;
    for (size_t off = 0; ok && !whole && off < len; off += CHAT_PART) {
        size_t n = len - off < CHAT_PART ? len - off : CHAT_PART;
        ok = send_body(s_turn.chat_id, reinterpret_cast<const uint8_t *>(json) + off, n, off + n == len);
    }
    cJSON_free(json);
    if (!ok) {
        disconnect("chat/stream failed");
        turn_fail("CAN'T REACH MUSE");
        return;
    }
    s_turn.body_sent = len;
    s_turn.chat_us = s_turn.last_event_us = now_us();
    s_turn.phase = P_WAIT_REPLY;
}

static void post_chat(const char *text)
{
    if (s_turn.chat_posted) {
        return;
    }
    s_turn.chat_posted = true;
    send_reset(s_turn.dict_id);
    s_turn.dict_id = 0;
    while (*text == ' ') {
        text++;
    }
    if (!*text) {
        turn_fail("DIDN'T CATCH THAT");
        return;
    }
    ESP_LOGI(TAG, "heard: \"%s\"", text);
    emit(MUSE_HATCH_EV_HEARD, text);
    send_chat(text, s_turn.voice ? "voice" : "text", true);
}

/* A typed turn: the text goes straight to the chat. */
static void text_begin(const char *text)
{
    if (!turn_start(0, true)) {
        return;
    }
    ESP_LOGI(TAG, "typed turn: %u bytes", (unsigned)strlen(text));
    send_chat(text, "text", false);
    if (s_turn.phase == P_WAIT_REPLY) {
        mark(M_SENT);
        muse_hatch_console("sent", nullptr, "\"bytes\":%u", (unsigned)strlen(text));
    }
}

static void on_dictation_line(cJSON *line)
{
    const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(line, "type"));
    const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(line, "text"));
    if (!type) {
        return;
    }
    char heard[1024];
    if (!strcmp(type, "partial") && text) {
        strlcpy(s_turn.partial, text, sizeof(s_turn.partial));
        snprintf(heard, sizeof(heard), "%s%s%s", s_turn.committed, s_turn.committed[0] ? " " : "", text);
        emit(MUSE_HATCH_EV_HEARD, heard);
    } else if (!strcmp(type, "final")) {
        snprintf(heard, sizeof(heard), "%s%s%s", s_turn.committed, s_turn.committed[0] && text ? " " : "",
                 text ? text : "");
        s_turn.partial[0] = '\0';
        if (s_turn.end_sent) {
            post_chat(heard);
        } else {
            /* A mid-utterance segment; the rest follows. */
            strlcpy(s_turn.committed, heard, sizeof(s_turn.committed));
            emit(MUSE_HATCH_EV_HEARD, heard);
        }
    } else if (!strcmp(type, "error")) {
        char *s = cJSON_PrintUnformatted(line);
        ESP_LOGW(TAG, "dictation: %s", s ? s : "error");
        cJSON_free(s);
    }
}

static void on_dictation_end(bool ok)
{
    s_turn.dict_id = 0;
    if (s_turn.chat_posted || s_turn.phase == P_IDLE) {
        return;
    }
    if (!s_turn.end_sent) {
        turn_fail(ok ? "MUSE STOPPED LISTENING" : "MUSE COULDN'T LISTEN");
        return;
    }
    char heard[1024];
    snprintf(heard, sizeof(heard), "%s%s%s", s_turn.committed, s_turn.committed[0] ? " " : "", s_turn.partial);
    post_chat(heard);
}

/* ---- Turn: reply ---- */

static int find_msg(const char *id)
{
    for (int i = 0; i < s_turn.nmsgs; i++) {
        if (!strcmp(s_turn.msgs[i].id, id)) {
            return i;
        }
    }
    return -1;
}

static bool is_user_id(const char *id)
{
    return id && id[0] && (!strcmp(id, s_turn.user_ids[0]) || !strcmp(id, s_turn.user_ids[1]));
}

/* The message `id` if it belongs to this turn, binding it on first sight; else -1. */
static int bind_msg(const char *id, cJSON *payload)
{
    if (muse_chat_is_rejected(&s_turn.rejected, id)) {
        return -1;
    }
    int i = find_msg(id);
    if (i >= 0 || s_turn.phase != P_WAIT_REPLY) {
        return i;
    }
    const char *parent = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "reply_to_message_id"));
    if (!parent) {
        parent = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "parent_message_id"));
    }
    /* Once the ack names our message, replies to anything else are someone else's. */
    if (parent && parent[0] && s_turn.acked && !is_user_id(parent) && find_msg(parent) < 0) {
        muse_chat_reject(&s_turn.rejected, id);
        return -1;
    }
    if ((!parent || !parent[0]) && s_turn.rejected.overflow) {
        return -1;
    }
    if (s_turn.nmsgs == MAX_MSGS) {
        return -1;
    }
    msg_t &m = s_turn.msgs[s_turn.nmsgs];
    m = msg_t{};
    strlcpy(m.id, id, sizeof(m.id));
    return s_turn.nmsgs++;
}

/* The first n bytes of s without a UTF-8 character cut short at their end. */
static size_t whole_chars(const char *s, size_t n)
{
    size_t lead = n;
    while (lead && n - lead < 3 && ((unsigned char)s[lead - 1] & 0xc0) == 0x80) {
        lead--;
    }
    if (!lead) {
        return n;
    }
    unsigned char c = (unsigned char)s[lead - 1];
    size_t need = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc0 ? 2 : 1;
    return c >= 0xc0 && n - (lead - 1) < need ? lead - 1 : n;
}

static void append_text(msg_t &m, const char *text)
{
    size_t add = strlen(text);
    if (s_turn.texts) {
        char *full = s_turn.texts + (&m - s_turn.msgs) * TEXT_MAX;
        if (!m.len) {
            full[0] = '\0';
        }
        /* What fits, ending on a whole character (a cut one shows as a box).
         * Once some is left out nothing more is added, or the rest of the
         * reply would join on after the gap. */
        size_t used = strlen(full);
        if (used == m.len) {
            size_t take = add < TEXT_MAX - 1 - used ? add : TEXT_MAX - 1 - used;
            memcpy(full + used, text, take);
            full[take < add ? whole_chars(full, used + take) : used + take] = '\0';
        }
    }
    m.len += add;
    size_t have = strlen(m.tail);
    if (add >= sizeof(m.tail) - 1) {
        strlcpy(m.tail, text + add - (sizeof(m.tail) - 1), sizeof(m.tail));
        return;
    }
    if (have + add >= sizeof(m.tail)) {
        size_t drop = have + add - (sizeof(m.tail) - 1);
        memmove(m.tail, m.tail + drop, have - drop + 1);
    }
    strlcat(m.tail, text, sizeof(m.tail));
}

/*
 * Shows a reply that hasn't started speaking: its opening lines, which the
 * speech starts with, so they can be read while the audio is on its way.
 * The spoken captions carry on from there.
 */
static void show_reply_start(const msg_t &m)
{
    char line[EV_TEXT];
    if (s_turn.texts) {
        if (!muse_hatch_caption_at(s_turn.texts + (&m - s_turn.msgs) * TEXT_MAX, 0, line, sizeof(line))) {
            return;
        }
    } else {
        muse_hatch_tail_words(m.tail, line, sizeof(line));
    }
    if (strcmp(line, s_reply_shown) != 0) {
        strlcpy(s_reply_shown, line, sizeof(s_reply_shown));
        emit(MUSE_HATCH_EV_REPLY, line);
    }
}

static void message_done(int i, const char *final_text)
{
    msg_t &m = s_turn.msgs[i];
    if (m.done) {
        return;
    }
    m.done = true;
    mark(M_DONE);
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
    /* Keep complete final text, rather than the 1 KB automatic-caption copy. */
    const char *review = final_text && final_text[0] ? final_text
        : m.len && s_turn.texts ? s_turn.texts + i * TEXT_MAX : nullptr;
    muse_review_store(s_turn.review, review);
#endif
    if (s_turn.text) {
        /* The whole text if the pieces didn't add up to it (a line skipped, say): the reader uses it instead. */
        size_t n = m.len;
        if (final_text && final_text[0] && strlen(final_text) != m.len) {
            n = strlen(final_text);
            muse_hatch_console("final", final_text, "\"msg\":%d", i);
        }
        muse_hatch_console("message_done", nullptr, "\"msg\":%d,\"bytes\":%u", i, (unsigned)n);
        ESP_LOGI(TAG, "message %s done (%u chars)", m.id, (unsigned)n);
        return;
    }
    if (!m.len && final_text && final_text[0]) {
        append_text(m, final_text);
    }
    if (m.len && m.tts == TTS_NONE) {
        m.tts = TTS_QUEUED;
    }
    ESP_LOGI(TAG, "message %s done (%u chars)", m.id, (unsigned)m.len);
}

static const char *msg_id(cJSON *payload, cJSON *event)
{
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "message_id"));
    if (!id || !id[0]) {
        id = cJSON_GetStringValue(cJSON_GetObjectItem(event, "message_id"));
    }
    if (!id || !id[0]) {
        id = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "id"));
    }
    return id && id[0] ? id : nullptr;
}

static void on_event(cJSON *line)
{
    if (strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(line, "type")) ?: "", "event") != 0) {
        return;   /* the subscription ack */
    }
    cJSON *seq = cJSON_GetObjectItem(line, "seq");
    if (cJSON_IsNumber(seq)) {
        int64_t v = (int64_t)seq->valuedouble;
        if (v > 0 && v <= s_last_seq) {
            return;
        }
        s_last_seq = v > s_last_seq ? v : s_last_seq;
    }
    if (s_turn.phase != P_WAIT_REPLY) {
        return;
    }
    const char *event = cJSON_GetStringValue(cJSON_GetObjectItem(line, "event")) ?: "";
    cJSON *payload = cJSON_GetObjectItem(line, "payload");

    if (!strcmp(event, "agent.status") || !strcmp(event, "task.status")) {
        const char *code = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "activity_code"));
        const char *status = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "status"));
        bool was = s_turn.agent_busy;
        if (code) {
            s_turn.agent_busy = code[0] && strcmp(code, "online") && strcmp(code, "idle");
        } else if (status) {
            s_turn.agent_busy = status[0] && strcmp(status, "completed") && strcmp(status, "failed");
        }
        if (s_turn.text && s_turn.agent_busy != was) {
            muse_hatch_console("busy", nullptr, "\"on\":%s", s_turn.agent_busy ? "true" : "false");
        }
        s_turn.last_event_us = now_us();
        return;
    }
    bool start = !strcmp(event, "delta.message_start");
    bool append = !strcmp(event, "delta.text_append");
    bool done = !strcmp(event, "delta.message_done");
    bool full = !strcmp(event, "message.assistant");
    if (!start && !append && !done && !full) {
        return;
    }
    const char *id = msg_id(payload, line);
    int i = id ? bind_msg(id, payload) : -1;
    if (i < 0) {
        return;
    }
    s_turn.last_event_us = s_turn.last_content_us = now_us();
    msg_t &m = s_turn.msgs[i];
    if (append) {
        const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "text"));
        if (text && text[0] && s_turn.text) {
            mark(M_TEXT);
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
            append_text(m, text);
#else
            m.len += strlen(text);
#endif
            muse_hatch_console("text", text, "\"msg\":%d", i);
        } else if (text && text[0]) {
            mark(M_TEXT);
            append_text(m, text);
#if CONFIG_MUSE_GADGET_TTS
            if (s_turn.spoken) {
                gt_append(i, text);
            }
#endif
            show_reply_start(m);   /* ignored once the speech starts */
        }
    } else if (done || full) {
        const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "display_text"));
        if (!text) {
            text = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "content"));
        }
        cJSON *ready = cJSON_GetObjectItem(payload, "display_text_ready");
#if CONFIG_MUSE_GADGET_TTS
        {
            const char *dt = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "display_text"));
            const char *ct = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "content"));
            ESP_LOGI(TAG, "gadget tts: %s msg %d: display_text %d, content %d, streamed %u bytes, ready %s",
                     event, i, dt ? (int)strlen(dt) : -1, ct ? (int)strlen(ct) : -1, (unsigned)m.len,
                     ready ? (cJSON_IsTrue(ready) ? "true" : "false") : "absent");
        }
#endif
        if (done || !cJSON_IsFalse(ready)) {
#if CONFIG_MUSE_GADGET_TTS
            if (!m.done && !s_turn.text && s_turn.spoken) {
                gt_final(i, cJSON_GetStringValue(cJSON_GetObjectItem(payload, "display_text")),
                         cJSON_GetStringValue(cJSON_GetObjectItem(payload, "content")));
            }
#endif
            message_done(i, text);
        }
    }
}

static void on_chat_ack(stream_t *s)
{
    s->line[s->len] = '\0';
    cJSON *root = cJSON_Parse(s->line);
    cJSON *result = cJSON_GetObjectItem(root, "result");
    cJSON *obj = cJSON_IsObject(result) ? result : root;
    const char *keys[] = { "message_id", "reply_to_message_id" };
    for (int k = 0; k < 2; k++) {
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(obj, keys[k]));
        if (id) {
            strlcpy(s_turn.user_ids[k], id, sizeof(s_turn.user_ids[k]));
        }
    }
    s_turn.acked = true;
    mark(M_ACK);
    ESP_LOGI(TAG, "chat/stream ack: user message %s", s_turn.user_ids[0]);
    cJSON_Delete(root);
    emit(MUSE_HATCH_EV_SENT, nullptr);
}

#if CONFIG_MUSE_GADGET_TTS || CONFIG_MUSE_OWN_VOICE
/* Local: message i is about to be spoken; its MP3 goes to tts_data(). */
static void speech_begin(int i)
{
    msg_t &m = s_turn.msgs[i];
    m.tts = TTS_ACTIVE;
    m.pcm_start = s_turn.pcm_out;
    m.pcm_frames = 0;
    s_turn.tts_msg = i;
    s_turn.silent = false;
    s_turn.mp3_len = 0;
    s_turn.mp3_ended = false;
    s_turn.kbps = 0;
    s_turn.down_rate = 0;
    mp3dec_init(&s_turn.dec);
}

static void tts_data(const uint8_t *data, size_t len);

/* Local: message i is shown at reading pace, in silence, after speech failed. */
static void pace_begin(int i)
{
    msg_t &m = s_turn.msgs[i];
    size_t shown = s_turn.texts ? CAPTION_LEN(s_turn.texts + i * TEXT_MAX) : m.len;
    m.pcm_start = s_turn.pcm_out;
    m.pcm_frames = (uint32_t)(shown * MIC_RATE / TEXT_CHARS_PER_S);
    s_turn.silent = true;
}
#endif

/* ---- Gadget TTS (local addition, CONFIG_MUSE_GADGET_TTS) ----
 *
 * A bridge on the VM watches Muse's replies, synthesises each one a sentence
 * at a time and leaves, under CONFIG_MUSE_GADGET_TTS_DIR in the user's home:
 *   <key>.json      {"chunks": N, "files": ["<key>-0.mp3", ...]}, written first
 *   <key>-<n>.mp3   each part, as it's ready (written whole, then renamed in)
 * key: the first 16 hex digits of the SHA-256 of the reply's UTF-8 text, CRLF
 * turned into LF and surrounding whitespace (ASCII and U+3000) trimmed.
 *
 * This board reads them over Home Link's own session with GET /fs/raw/<path>
 * and a Range of GT_READ_LEN (the route display.draw_file uses; POST /fs/read
 * is refused to gadget credentials) and feeds the MP3 to tts_data(). Link's callback runs on Link's task: it only
 * copies the response into s_gt_rx under a lock; everything else runs here,
 * on hatch_task. No manifest in GT_MANIFEST_WAIT_US: Muse's own voice speaks
 * the reply (CONFIG_MUSE_OWN_VOICE), or it's shown as text at reading pace, as
 * without this option.
 */
#if CONFIG_MUSE_GADGET_TTS
#include "freertos/semphr.h"
#include "psa/crypto.h"

#define GT_KEYS 3                                /* display_text, content, the streamed text */
#define GT_TEXT_MAX (16 * 1024)                  /* streamed text kept per message for its key */
#define GT_READ_LEN (8 * 1024)                   /* one Range of an MP3 part */
#define GT_MANIFEST_LEN (8 * 1024)
#define GT_RX_MAX (12 * 1024)
#define GT_MAX_PARTS 48
#if CONFIG_MUSE_OWN_VOICE
#define GT_MANIFEST_WAIT_US (30 * 1000000LL)     /* it's written before the parts; then Muse's own voice */
#else
#define GT_MANIFEST_WAIT_US (180 * 1000000LL)
#endif
#define GT_PART_WAIT_US (60 * 1000000LL)
#define GT_RETRY_US (1000 * 1000LL)              /* not there yet: ask again after this */
#define GT_REQ_TIMEOUT_US (15 * 1000000LL)
#define GT_MAX_ERRORS 5                          /* failed reads in a row inside a part */
/* One history entry repeats the text three times (display_text, content and
 * payload.display_text) plus ~2 KB of fields; a response frame over the
 * session's 12 KB inbound buffer ends the whole session, so longer replies
 * aren't fetched. */
#define GT_HIST_MAX_TEXT 2400
#define GT_HIST_TRIES 3
#define GT_HIST_RETRY_US (8 * 1000000LL)

struct gt_rx_t {             /* shared with Link's task, under s_gt_mux */
    uint32_t token;
    int status;
    bool done, failed;
    size_t len;
    bool overflow;
    uint8_t *body;           /* GT_RX_MAX */
};

enum gt_phase_t : uint8_t { GT_IDLE, GT_MANIFEST, GT_PART };

struct gt_t {
    gt_phase_t phase;
    int msg;
    int key;                 /* the key whose manifest was found; polled in turn until then */
    int64_t deadline_us, next_us, req_us;
    int64_t req_id;
    bool in_flight;
    uint32_t token;
    char files[GT_MAX_PARTS][40];
    int nparts, part;
    size_t offset;           /* within the part */
    size_t want;             /* the Range in flight's length */
    size_t skip;             /* ID3v2 tag bytes still to drop */
    int errors;
    bool any_audio;
    uint32_t bytes;
    bool logged_miss;
    /* delta.message_done carries no display_text or content, so on a spoken
     * turn the key comes only from the streamed pieces: one piece lost and it
     * never matches. The reply's whole text is fetched from GET /chat/history
     * (readable with gadget credentials) and keyed too. */
    bool hist_req;           /* the request in flight is the history one */
    bool hist_done;          /* found it, or gave up */
    int hist_tries;
    int64_t hist_next_us;
};

static SemaphoreHandle_t s_gt_mux;
static gt_rx_t s_gt_rx;
static gt_t s_gt;
static char *s_gt_text;      /* MAX_MSGS * GT_TEXT_MAX: streamed text per message */
static size_t s_gt_text_len[MAX_MSGS];
static bool s_gt_text_cut[MAX_MSGS];
static char s_gt_keys[MAX_MSGS][GT_KEYS][17];
static int s_gt_nkeys[MAX_MSGS];
static char *s_gt_norm;      /* GT_TEXT_MAX scratch for normalising */
static uint8_t *s_gt_data;   /* the last read's bytes */
/* No speech for a reply: once the turn is over, this goes to Muse as a typed
 * message (its answer goes to the console, not the screen or speaker). */
#define GT_NOTICE_HEAD "\xE3\x80\x90M5Stack\xE3\x80\x91\xE5\xA3\xB0\xE3\x81\x8C\xE5\xB1\x8A\xE3\x81\x8D\xE3\x81\xBE\xE3\x81\x9B\xE3\x82\x93\xE3\x81\xA7\xE3\x81\x97\xE3\x81\x9F\xEF\xBC\x9A"   /* 【M5Stack】声が届きませんでした： */
#define GT_NOTICE_TEXT_BYTES 90  /* the reply's first ~30 characters */
static char s_gt_notice[sizeof(GT_NOTICE_HEAD) + GT_NOTICE_TEXT_BYTES + 8];

static bool gt_init(void)
{
    static bool failed;   /* tried once and couldn't: replies stay text only */
    if (s_gt_mux) {
        return true;
    }
    if (failed) {
        return false;
    }
    /* PSRAM only (no fallback to internal RAM), and nothing is published
     * until everything is there: a failure frees what it got. */
    const uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    char *text = static_cast<char *>(heap_caps_malloc(MAX_MSGS * GT_TEXT_MAX, caps));
    char *norm = static_cast<char *>(heap_caps_malloc(GT_TEXT_MAX, caps));
    uint8_t *body = static_cast<uint8_t *>(heap_caps_malloc(GT_RX_MAX + 1, caps));
    uint8_t *data = static_cast<uint8_t *>(heap_caps_malloc(GT_RX_MAX, caps));
    SemaphoreHandle_t mux = text && norm && body && data ? xSemaphoreCreateMutex() : nullptr;
    if (!mux) {
        heap_caps_free(text);
        heap_caps_free(norm);
        heap_caps_free(body);
        heap_caps_free(data);
        failed = true;
        ESP_LOGE(TAG, "gadget tts: out of memory; replies stay text only");
        return false;
    }
    s_gt_text = text;
    s_gt_norm = norm;
    s_gt_rx.body = body;
    s_gt_data = data;
    s_gt_mux = mux;
    return true;
}

static void gt_turn_reset(void)
{
    memset(s_gt_text_len, 0, sizeof(s_gt_text_len));
    memset(s_gt_text_cut, 0, sizeof(s_gt_text_cut));
    memset(s_gt_nkeys, 0, sizeof(s_gt_nkeys));
}

static void gt_append(int i, const char *text)
{
    if (i < 0 || i >= MAX_MSGS || !gt_init()) {
        return;
    }
    size_t add = strlen(text), used = s_gt_text_len[i];
    if (used + add >= GT_TEXT_MAX) {
        s_gt_text_cut[i] = true;   /* too long to key from the pieces */
        return;
    }
    memcpy(s_gt_text + i * GT_TEXT_MAX + used, text, add);
    s_gt_text_len[i] = used + add;
}

static bool gt_space(const unsigned char *p, size_t left, size_t *n)
{
    if (left && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == '\v' || *p == '\f')) {
        *n = 1;
        return true;
    }
    if (left >= 3 && p[0] == 0xe3 && p[1] == 0x80 && p[2] == 0x80) {   /* U+3000 */
        *n = 3;
        return true;
    }
    return false;
}

/* Normalises text into s_gt_norm and keys it. False if it's empty or too long. */
static bool gt_key(const char *text, size_t len, char out[17])
{
    if (!text || len >= GT_TEXT_MAX) {
        return false;
    }
    size_t n = 0;
    for (size_t k = 0; k < len; k++) {
        if (text[k] == '\r' && k + 1 < len && text[k + 1] == '\n') {
            continue;
        }
        s_gt_norm[n++] = text[k];
    }
    const unsigned char *p = reinterpret_cast<const unsigned char *>(s_gt_norm);
    size_t start = 0, end = n, w;
    while (start < end && gt_space(p + start, end - start, &w)) {
        start += w;
    }
    for (;;) {
        if (end > start && gt_space(p + end - 1, 1, &w)) {
            end -= 1;
        } else if (end >= start + 3 && gt_space(p + end - 3, 3, &w) && w == 3) {
            end -= 3;
        } else {
            break;
        }
    }
    if (end <= start) {
        return false;
    }
    uint8_t hash[32];
    size_t hash_len = 0;
    if (psa_crypto_init() != PSA_SUCCESS ||
        psa_hash_compute(PSA_ALG_SHA_256, p + start, end - start, hash, sizeof(hash), &hash_len) != PSA_SUCCESS) {
        return false;
    }
    static const char hex[] = "0123456789abcdef";
    for (int k = 0; k < 8; k++) {
        out[2 * k] = hex[hash[k] >> 4];
        out[2 * k + 1] = hex[hash[k] & 15];
    }
    out[16] = '\0';
    return true;
}

static void gt_add_key(int i, const char *text, size_t len, const char *what)
{
    char key[17];
    if (s_gt_nkeys[i] >= GT_KEYS || !gt_key(text, len, key)) {
        return;
    }
    for (int k = 0; k < s_gt_nkeys[i]; k++) {
        if (!strcmp(s_gt_keys[i][k], key)) {
            return;
        }
    }
    strlcpy(s_gt_keys[i][s_gt_nkeys[i]++], key, 17);
    ESP_LOGI(TAG, "gadget tts: message %d key %s from %s (%u bytes)", i, key, what, (unsigned)len);
}

static void gt_final(int i, const char *display_text, const char *content)
{
    if (i < 0 || i >= MAX_MSGS || !gt_init()) {
        return;
    }
    if (display_text && display_text[0]) {
        gt_add_key(i, display_text, strlen(display_text), "display_text");
    }
    if (content && content[0]) {
        gt_add_key(i, content, strlen(content), "content");
    }
    if (s_gt_text_len[i] && !s_gt_text_cut[i]) {
        gt_add_key(i, s_gt_text + i * GT_TEXT_MAX, s_gt_text_len[i], "streamed text");
    }
}

static void gt_on_frame(void *ctx, int status, const uint8_t *data, size_t len, bool end)
{
    uint32_t token = (uint32_t)(uintptr_t)ctx;
    xSemaphoreTake(s_gt_mux, portMAX_DELAY);
    if (token == s_gt_rx.token && !s_gt_rx.done) {
        if (status < 0) {
            s_gt_rx.failed = true;
            s_gt_rx.done = true;
        } else {
            if (status > 0) {
                s_gt_rx.status = status;
            }
            if (len) {
                size_t take = len <= GT_RX_MAX - s_gt_rx.len ? len : GT_RX_MAX - s_gt_rx.len;
                memcpy(s_gt_rx.body + s_gt_rx.len, data, take);
                s_gt_rx.len += take;
                s_gt_rx.overflow |= take < len;
            }
            if (end) {
                s_gt_rx.done = true;
            }
        }
    }
    xSemaphoreGive(s_gt_mux);
}

static void gt_drop_request(void)
{
    if (s_gt.in_flight) {
        xSemaphoreTake(s_gt_mux, portMAX_DELAY);
        s_gt_rx.token = 0;   /* late frames for it are ignored */
        xSemaphoreGive(s_gt_mux);
        muse_link_req_cancel(s_gt.req_id);
        s_gt.in_flight = false;
    }
}

static bool gt_read(const char *name, size_t offset, size_t want)
{
    if (!muse_link_req_ready()) {
        return false;
    }
    /* GET /fs/raw/<dir>/<name> with a Range, as display.draw_file reads: the
     * reply is the bytes themselves (206), the whole file (200), 416 past the
     * end or 404 while it isn't there. Names are checked to [0-9a-z.-]. */
    char url[160], range[48];
    int n = snprintf(url, sizeof(url), "/fs/raw/%s/%s", CONFIG_MUSE_GADGET_TTS_DIR, name);
    if (n <= 0 || n >= (int)sizeof(url)) {
        return false;
    }
    snprintf(range, sizeof(range), "bytes=%u-%u", (unsigned)offset, (unsigned)(offset + want - 1));
    uint32_t token = ++s_gt.token ? s_gt.token : ++s_gt.token;
    xSemaphoreTake(s_gt_mux, portMAX_DELAY);
    s_gt_rx.token = token;
    s_gt_rx.status = 0;
    s_gt_rx.done = s_gt_rx.failed = s_gt_rx.overflow = false;
    s_gt_rx.len = 0;
    xSemaphoreGive(s_gt_mux);
    const char *headers[] = { "Range", range, nullptr };
    int64_t id = muse_link_req_open("GET", url, headers, true, gt_on_frame, (void *)(uintptr_t)token);
    if (!id) {
        return false;
    }
    s_gt.req_id = id;
    s_gt.in_flight = true;
    s_gt.req_us = now_us();
    s_gt.want = want;
    return true;
}

/* GET /chat/history?limit=1 for the reply's whole text (see hist_req). */
static bool gt_history_read(void)
{
    if (!muse_link_req_ready()) {
        return false;
    }
    uint32_t token = ++s_gt.token ? s_gt.token : ++s_gt.token;
    xSemaphoreTake(s_gt_mux, portMAX_DELAY);
    s_gt_rx.token = token;
    s_gt_rx.status = 0;
    s_gt_rx.done = s_gt_rx.failed = s_gt_rx.overflow = false;
    s_gt_rx.len = 0;
    xSemaphoreGive(s_gt_mux);
    int64_t id = muse_link_req_open("GET", "/chat/history?limit=1", nullptr, true, gt_on_frame,
                                    (void *)(uintptr_t)token);
    if (!id) {
        return false;
    }
    s_gt.req_id = id;
    s_gt.in_flight = true;
    s_gt.hist_req = true;
    s_gt.req_us = now_us();
    s_gt.want = GT_RX_MAX;
    return true;
}

/* Looks for message i in the history response in s_gt_data and keys its
 * display_text and content. True once it was found. */
static bool gt_history_take(int i, size_t len)
{
    if (len >= GT_RX_MAX) {
        return false;
    }
    s_gt_data[len] = '\0';
    cJSON *root = cJSON_Parse(reinterpret_cast<char *>(s_gt_data));
    cJSON *events = cJSON_GetObjectItem(cJSON_GetObjectItem(root, "result"), "chat_events");
    bool found = false;
    cJSON *ev;
    cJSON_ArrayForEach(ev, events) {
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(ev, "message_id"));
        if (!id || strcmp(id, s_turn.msgs[i].id) != 0) {
            continue;
        }
        cJSON *payload = cJSON_GetObjectItem(ev, "payload");
        const char *dt = cJSON_GetStringValue(cJSON_GetObjectItem(ev, "display_text"));
        if (!dt) {
            dt = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "display_text"));
        }
        const char *ct = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "content"));
        if (!ct) {
            ct = cJSON_GetStringValue(cJSON_GetObjectItem(ev, "content"));
        }
        int before = s_gt_nkeys[i];
        if (dt && dt[0]) {
            gt_add_key(i, dt, strlen(dt), "history display_text");
        }
        if (ct && ct[0]) {
            gt_add_key(i, ct, strlen(ct), "history content");
        }
        const char *whole = dt && dt[0] ? dt : ct;
        size_t streamed = s_gt_text_len[i];
        if (whole && (strlen(whole) != streamed ||
                      memcmp(whole, s_gt_text + i * GT_TEXT_MAX, streamed) != 0)) {
            ESP_LOGW(TAG, "gadget tts: message %d: the streamed text (%u bytes) differs from the whole reply "
                     "(%u bytes); %d new key(s)", i, (unsigned)streamed, (unsigned)strlen(whole),
                     s_gt_nkeys[i] - before);
            /* Show and report the whole text too, not the pieces that arrived. */
            if (s_turn.texts && strlen(whole) < TEXT_MAX) {
                strlcpy(s_turn.texts + i * TEXT_MAX, whole, TEXT_MAX);
                s_turn.msgs[i].len = strlen(whole);
            }
        } else {
            ESP_LOGI(TAG, "gadget tts: message %d: /chat/history matches the streamed text", i);
        }
        found = true;
        break;
    }
    cJSON_Delete(root);
    return found;
}

/* The finished read, its bytes in s_gt_data: false if it failed or the file
 * isn't there (yet). */
static bool gt_take(size_t offset, size_t *len, bool *eof, char *why, size_t why_len)
{
    xSemaphoreTake(s_gt_mux, portMAX_DELAY);
    int status = s_gt_rx.status;
    bool failed = s_gt_rx.failed, overflow = s_gt_rx.overflow;
    size_t rx_len = s_gt_rx.len;
    s_gt_rx.token = 0;
    bool ok = !failed && !overflow &&
              (status == 206 || status == 416 || (status == 200 && offset == 0));
    if (ok) {
        *len = status == 416 ? 0 : rx_len;
        memcpy(s_gt_data, s_gt_rx.body, *len);
        *eof = status != 206 || rx_len < s_gt.want;
    } else {
        size_t shown = rx_len < 120 ? rx_len : 120;
        s_gt_rx.body[shown] = '\0';
        for (size_t k = 0; k < shown; k++) {
            if (s_gt_rx.body[k] < 0x20 || s_gt_rx.body[k] >= 0x7f) {
                s_gt_rx.body[k] = '.';
            }
        }
        snprintf(why, why_len, "status %d, %u bytes%s%s: %s", status, (unsigned)rx_len,
                 failed ? ", stream failed" : "", overflow ? ", too large" : "",
                 reinterpret_cast<char *>(s_gt_rx.body));
    }
    xSemaphoreGive(s_gt_mux);
    return ok;
}

/* Queues the "no speech" notice for message i, sent once the turn is over. */
static void gt_queue_notice(int i)
{
    const char *text = s_turn.texts ? s_turn.texts + i * TEXT_MAX : "";
    while (*text == ' ' || *text == '\n' || *text == '\r' || *text == '\t') {
        text++;
    }
    size_t n = strlen(text);
    bool cut = n > GT_NOTICE_TEXT_BYTES;
    if (cut) {
        n = whole_chars(text, GT_NOTICE_TEXT_BYTES);
    }
    strlcpy(s_gt_notice, GT_NOTICE_HEAD, sizeof(s_gt_notice));
    size_t at = strlen(s_gt_notice);
    for (size_t k = 0; k < n && at + 1 < sizeof(s_gt_notice); k++) {
        char c = text[k];
        s_gt_notice[at++] = c == '\n' || c == '\r' || c == '\t' ? ' ' : c;
    }
    s_gt_notice[at] = '\0';
    if (cut) {
        strlcat(s_gt_notice, "\xE2\x80\xA6", sizeof(s_gt_notice));   /* … */
    }
}

/* Sends a queued notice once nothing else is going on. On hatch_task. */
static void gt_send_notice(void)
{
    if (!s_gt_notice[0] || s_turn.phase != P_IDLE || !s_connected) {
        return;
    }
    char notice[sizeof(s_gt_notice)];
    strlcpy(notice, s_gt_notice, sizeof(notice));
    s_gt_notice[0] = '\0';
    ESP_LOGI(TAG, "gadget tts: telling Muse the reply wasn't spoken");
    text_begin(notice);
}

/* Gives up on the VM's MP3s: Muse's own voice speaks the message, or it's
 * shown at reading pace, as without this. */
static void gt_to_silent(const char *why)
{
    int i = s_gt.msg;
    s_gt.phase = GT_IDLE;
    gt_drop_request();
    if (i < 0 || i != s_turn.tts_msg) {
        return;
    }
    if (s_gt.any_audio) {
        ESP_LOGW(TAG, "gadget tts: %s; ending the speech here", why);
        s_turn.mp3_ended = true;
        return;
    }
#if CONFIG_MUSE_OWN_VOICE
    if (ov_begin(i)) {
        ESP_LOGW(TAG, "gadget tts: %s; using Muse's own voice", why);
        return;
    }
#endif
    ESP_LOGW(TAG, "gadget tts: %s; showing the reply as text", why);
    if (muse_settings_gadget_tts()) {   /* turned off while waiting: nothing to report */
        gt_queue_notice(i);
    }
    pace_begin(i);
}

static bool gt_begin(int i)
{
    if (!s_turn.spoken || !muse_settings_gadget_tts() || s_turn.text || i < 0 || i >= MAX_MSGS || !s_gt_nkeys[i] || !muse_settings_speaker_on() ||
        !gt_init() || !muse_link_req_ready()) {
        return false;
    }
    gt_drop_request();
    s_gt.phase = GT_MANIFEST;
    s_gt.msg = i;
    s_gt.key = 0;
    s_gt.deadline_us = now_us() + GT_MANIFEST_WAIT_US;
    s_gt.next_us = 0;
    s_gt.nparts = s_gt.part = 0;
    s_gt.offset = s_gt.skip = 0;
    s_gt.errors = 0;
    s_gt.any_audio = false;
    s_gt.bytes = 0;
    s_gt.logged_miss = false;
    s_gt.hist_req = false;
    s_gt.hist_done = s_turn.msgs[i].len > GT_HIST_MAX_TEXT;   /* its history entry could overrun a frame */
    s_gt.hist_tries = 0;
    s_gt.hist_next_us = 0;
    ESP_LOGI(TAG, "gadget tts: message %d, waiting for %s/%s.json", i, CONFIG_MUSE_GADGET_TTS_DIR,
             s_gt_keys[i][0]);
    return true;
}

static bool gt_manifest(size_t len)
{
    if (len >= GT_RX_MAX) {
        return false;
    }
    s_gt_data[len] = '\0';
    cJSON *root = cJSON_Parse(reinterpret_cast<char *>(s_gt_data));
    cJSON *files = cJSON_GetObjectItem(root, "files");
    int n = cJSON_IsArray(files) ? cJSON_GetArraySize(files) : 0;
    cJSON *chunks = cJSON_GetObjectItem(root, "chunks");
    if (cJSON_IsNumber(chunks) && chunks->valueint > 0 && chunks->valueint < n) {
        n = chunks->valueint;
    }
    if (n <= 0 || n > GT_MAX_PARTS) {
        cJSON_Delete(root);
        return false;
    }
    const char *key = s_gt_keys[s_gt.msg][s_gt.key];
    for (int k = 0; k < n; k++) {
        const char *name = cJSON_GetStringValue(cJSON_GetArrayItem(files, k));
        /* Only this reply's own parts, by the expected name: nothing outside the folder. */
        bool ok = name && !strncmp(name, key, 16) && name[16] == '-' && strlen(name) < sizeof(s_gt.files[0]);
        for (const char *c = name ? name + 17 : nullptr; ok && *c; c++) {
            ok = (*c >= '0' && *c <= '9') || *c == '.' || (*c >= 'a' && *c <= 'z');
        }
        ok = ok && !strstr(name, "..") && strlen(name) > 21 && !strcmp(name + strlen(name) - 4, ".mp3");
        if (!ok) {
            ESP_LOGW(TAG, "gadget tts: manifest part %d has an unexpected name", k);
            cJSON_Delete(root);
            return false;
        }
        strlcpy(s_gt.files[k], name, sizeof(s_gt.files[0]));
    }
    s_gt.nparts = n;
    cJSON_Delete(root);
    return true;
}

static void gt_feed(const uint8_t *data, size_t len)
{
    if (s_gt.offset == 0 && len >= 10 && !memcmp(data, "ID3", 3)) {
        size_t tag = 10 + ((size_t)(data[6] & 0x7f) << 21 | (size_t)(data[7] & 0x7f) << 14 |
                           (size_t)(data[8] & 0x7f) << 7 | (size_t)(data[9] & 0x7f));
        if (data[5] & 0x10) {
            tag += 10;
        }
        s_gt.skip = tag;
    }
    size_t drop = s_gt.skip < len ? s_gt.skip : len;
    s_gt.skip -= drop;
    if (len > drop) {
        tts_data(data + drop, len - drop);
        s_gt.any_audio = true;
        s_gt.bytes += len - drop;
    }
}

static void gt_poll(void)
{
    if (s_gt.phase == GT_IDLE) {
        return;
    }
    if (s_gt.msg != s_turn.tts_msg) {
        gt_cancel();
        return;
    }
    if (!muse_settings_gadget_tts()) {
        gt_to_silent("turned off");
        return;
    }
    int64_t t = now_us();
    if (s_gt.in_flight) {
        xSemaphoreTake(s_gt_mux, portMAX_DELAY);
        bool done = s_gt_rx.done;
        xSemaphoreGive(s_gt_mux);
        if (!done) {
            if (t - s_gt.req_us > GT_REQ_TIMEOUT_US) {
                ESP_LOGW(TAG, "gadget tts: a read timed out");
                gt_drop_request();
                if (s_gt.hist_req) {
                    s_gt.hist_req = false;
                    s_gt.hist_done = ++s_gt.hist_tries >= GT_HIST_TRIES;
                    s_gt.hist_next_us = t + GT_HIST_RETRY_US;
                } else {
                    s_gt.errors++;
                }
                s_gt.next_us = t + GT_RETRY_US;
            }
            return;
        }
        s_gt.in_flight = false;
        size_t len = 0;
        bool eof = false;
        char why[200];
        bool ok = gt_take(s_gt.hist_req || s_gt.phase == GT_MANIFEST ? 0 : s_gt.offset, &len, &eof, why, sizeof(why));
        if (s_gt.hist_req) {
            s_gt.hist_req = false;
            if (ok && gt_history_take(s_gt.msg, len)) {
                s_gt.hist_done = true;
            } else if (++s_gt.hist_tries >= GT_HIST_TRIES) {
                s_gt.hist_done = true;
                ESP_LOGW(TAG, "gadget tts: message %d not found in /chat/history%s%s", s_gt.msg,
                         ok ? "" : ": ", ok ? "" : why);
            } else {
                s_gt.hist_next_us = t + GT_HIST_RETRY_US;
            }
            s_gt.next_us = 0;
        } else if (s_gt.phase == GT_MANIFEST) {
            if (ok && gt_manifest(len)) {
                ESP_LOGI(TAG, "gadget tts: manifest %s.json, %d part(s), %.1fs after the reply",
                         s_gt_keys[s_gt.msg][s_gt.key], s_gt.nparts,
                         (GT_MANIFEST_WAIT_US - (s_gt.deadline_us - t)) / 1e6);
                s_gt.phase = GT_PART;
                s_gt.part = 0;
                s_gt.offset = 0;
                s_gt.errors = 0;
                s_gt.deadline_us = t + GT_PART_WAIT_US;
                s_gt.next_us = 0;
            } else {
                if (!s_gt.logged_miss) {
                    s_gt.logged_miss = true;
                    ESP_LOGI(TAG, "gadget tts: no manifest yet (%s)", ok ? "unreadable manifest" : why);
                }
                s_gt.key = (s_gt.key + 1) % s_gt_nkeys[s_gt.msg];
                s_gt.next_us = t + GT_RETRY_US / s_gt_nkeys[s_gt.msg];
            }
        } else if (ok) {
            gt_feed(s_gt_data, len);
            s_gt.offset += len;
            s_gt.errors = 0;
            if (eof || len == 0) {
                ESP_LOGI(TAG, "gadget tts: part %d/%d, %u bytes", s_gt.part + 1, s_gt.nparts, (unsigned)s_gt.offset);
                s_gt.part++;
                s_gt.offset = 0;
                s_gt.skip = 0;
                s_gt.deadline_us = t + GT_PART_WAIT_US;
                if (s_gt.part >= s_gt.nparts) {
                    ESP_LOGI(TAG, "gadget tts: all %d part(s), %u bytes of MP3", s_gt.nparts, (unsigned)s_gt.bytes);
                    s_gt.phase = GT_IDLE;
                    s_turn.mp3_ended = true;   /* decode() drains it and finishes the message */
                    return;
                }
            }
            s_gt.next_us = 0;
        } else if (s_gt.offset == 0) {
            s_gt.next_us = t + GT_RETRY_US;   /* this part isn't there yet */
        } else if (++s_gt.errors >= GT_MAX_ERRORS) {
            ESP_LOGW(TAG, "gadget tts: part %d: %s", s_gt.part + 1, why);
            gt_to_silent("reading a part kept failing");
            return;
        } else {
            s_gt.next_us = t + GT_RETRY_US;
        }
    }
    if (t >= s_gt.deadline_us) {
        gt_to_silent(s_gt.phase == GT_MANIFEST ? "no manifest in time" : "a part didn't arrive in time");
        return;
    }
    if (t < s_gt.next_us) {
        return;
    }
    /* Room for a whole response: a server that ignores the Range may send up to GT_RX_MAX. */
    if (s_gt.phase == GT_PART && MP3_BUF - s_turn.mp3_len < GT_RX_MAX + MP3_HOLD) {
        return;   /* decode() makes room as it plays */
    }
    if (s_gt.phase == GT_MANIFEST && !s_gt.hist_done && t >= s_gt.hist_next_us) {
        if (!gt_history_read()) {
            s_gt.next_us = t + GT_RETRY_US;   /* Link is down or busy */
        }
        return;
    }
    char name[40];
    if (s_gt.phase == GT_MANIFEST) {
        snprintf(name, sizeof(name), "%s.json", s_gt_keys[s_gt.msg][s_gt.key]);
    } else {
        strlcpy(name, s_gt.files[s_gt.part], sizeof(name));
    }
    if (!gt_read(name, s_gt.phase == GT_MANIFEST ? 0 : s_gt.offset,
                 s_gt.phase == GT_MANIFEST ? GT_MANIFEST_LEN : GT_READ_LEN)) {
        s_gt.next_us = t + GT_RETRY_US;   /* Link is down or busy */
    }
}

static void gt_cancel(void)
{
    gt_drop_request();
    s_gt.phase = GT_IDLE;
}

static bool gt_busy(void)
{
    return s_gt.phase != GT_IDLE;
}

#if CONFIG_MUSE_GADGET_TTS_DEBUG
/* Debug only (CONFIG_MUSE_GADGET_TTS_DEBUG, off by default): these let the
 * serial console read any path over Home Link, so release builds leave them out. */

/* Serial ">gtts.probe=NAME": one read of CONFIG_MUSE_GADGET_TTS_DIR/NAME,
 * printed as "@gtts.probe {...}", to check the route and the folder. */
struct gt_probe_t {
    SemaphoreHandle_t done;
    int status;
    bool failed;
    size_t len;
    char body[GT_RX_MAX + 1];
};

static void gt_probe_frame(void *ctx, int status, const uint8_t *data, size_t len, bool end)
{
    gt_probe_t *p = static_cast<gt_probe_t *>(ctx);
    if (status < 0) {
        p->failed = true;
        xSemaphoreGive(p->done);
        return;
    }
    if (status > 0) {
        p->status = status;
    }
    size_t take = len < sizeof(p->body) - 1 - p->len ? len : sizeof(p->body) - 1 - p->len;
    memcpy(p->body + p->len, data, take);
    p->len += take;
    if (end) {
        xSemaphoreGive(p->done);
    }
}

EXT_RAM_BSS_ATTR static gt_probe_t s_probe;   /* static: a late callback after a timeout still writes somewhere valid */
static int64_t s_probe_last_id;

/* One blocking read; false on a timeout or a dropped stream. */
static bool gt_probe_read(const char *name, size_t offset, size_t want, int64_t *ms)
{
    gt_probe_t &p = s_probe;
    if (!p.done) {
        p.done = xSemaphoreCreateBinary();
    }
    if (s_probe_last_id) {
        muse_link_req_cancel(s_probe_last_id);
        s_probe_last_id = 0;
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    xSemaphoreTake(p.done, 0);
    p.status = 0;
    p.failed = false;
    p.len = 0;
    p.body[0] = '\0';
    char url[160], range[48];
    snprintf(url, sizeof(url), "/fs/raw/%s/%s", CONFIG_MUSE_GADGET_TTS_DIR, name);
    snprintf(range, sizeof(range), "bytes=%u-%u", (unsigned)offset, (unsigned)(offset + want - 1));
    const char *headers[] = { "Range", range, nullptr };
    int64_t id = muse_link_req_ready() ? muse_link_req_open("GET", url, headers, true, gt_probe_frame, &p) : 0;
    if (!id) {
        return false;
    }
    s_probe_last_id = id;
    int64_t t0 = now_us();
    bool got = xSemaphoreTake(p.done, pdMS_TO_TICKS(15000)) == pdTRUE;
    *ms = (now_us() - t0) / 1000;
    if (got) {
        s_probe_last_id = 0;
    }
    p.body[p.len] = '\0';
    return got && !p.failed;
}

/* Serial ">gtts.readall=NAME": reads the whole file in GT_READ_LEN ranges, as playback does. */
extern "C" void muse_gadget_tts_readall(const char *name)
{
    size_t offset = 0;
    int reads = 0;
    int64_t total_ms = 0, ms = 0, worst = 0;
    EXT_RAM_BSS_ATTR static uint8_t data[GT_READ_LEN + 64];
    for (;;) {
        if (!gt_probe_read(name, offset, GT_READ_LEN, &ms)) {
            printf("@gtts.readall {\"name\":\"%s\",\"error\":\"read failed\",\"offset\":%u,\"status\":%d}\n", name,
                   (unsigned)offset, s_probe.status);
            break;
        }
        reads++;
        total_ms += ms;
        worst = ms > worst ? ms : worst;
        int st = s_probe.status;
        if (st != 206 && st != 416 && !(st == 200 && offset == 0)) {
            printf("@gtts.readall {\"name\":\"%s\",\"error\":\"bad response\",\"offset\":%u,\"status\":%d} %.200s\n",
                   name, (unsigned)offset, st, s_probe.body);
            break;
        }
        size_t got = st == 416 ? 0 : s_probe.len;
        memcpy(data, s_probe.body, got < sizeof(data) ? got : sizeof(data));
        bool eof = st != 206 || got < GT_READ_LEN;
        if (offset == 0) {
            printf("@gtts.readall first bytes: %02x %02x %02x %02x\n", got > 0 ? data[0] : 0, got > 1 ? data[1] : 0,
                   got > 2 ? data[2] : 0, got > 3 ? data[3] : 0);
        }
        offset += got;
        if (eof || got == 0 || reads > 4000) {
            printf("@gtts.readall {\"name\":\"%s\",\"bytes\":%u,\"reads\":%d,\"eof\":%s,\"ms\":%d,\"avg_ms\":%d,\"worst_ms\":%d}\n",
                   name, (unsigned)offset, reads, eof ? "true" : "false", (int)total_ms,
                   (int)(total_ms / reads), (int)worst);
            break;
        }
    }
    fflush(stdout);
}

/* Serial ">gtts.raw=PATH": GET /fs/raw/PATH (as display.draw_file sends it,
 * PATH as given) with Range bytes=0-1023; prints the status and the start. */
extern "C" void muse_gadget_tts_raw(const char *path)
{
    gt_probe_t &p = s_probe;
    if (!p.done) {
        p.done = xSemaphoreCreateBinary();
    }
    if (s_probe_last_id) {
        muse_link_req_cancel(s_probe_last_id);
        s_probe_last_id = 0;
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    xSemaphoreTake(p.done, 0);
    p.status = 0;
    p.failed = false;
    p.len = 0;
    char url[256] = "/fs/raw/";
    size_t u = strlen(url);
    while (*path == '/') {
        path++;
    }
    for (const unsigned char *c = (const unsigned char *)path; *c && u + 4 < sizeof(url); c++) {
        if (isalnum(*c) || strchr("-._~/", *c)) {
            url[u++] = (char)*c;
        } else {
            u += snprintf(url + u, sizeof(url) - u, "%%%02X", *c);
        }
    }
    url[u] = '\0';
    static const char *const headers[] = { "Range", "bytes=0-1023", nullptr };
    int64_t id = muse_link_req_ready() ? muse_link_req_open("GET", url, headers, true, gt_probe_frame, &p) : 0;
    if (!id) {
        printf("@gtts.raw {\"error\":\"Home Link session not ready\"}\n");
        fflush(stdout);
        return;
    }
    s_probe_last_id = id;
    int64_t t0 = now_us();
    bool got = xSemaphoreTake(p.done, pdMS_TO_TICKS(15000)) == pdTRUE;
    if (got) {
        s_probe_last_id = 0;
    }
    char shown[201];
    size_t n = p.len < 200 ? p.len : 200;
    for (size_t k = 0; k < n; k++) {
        unsigned char c = (unsigned char)p.body[k];
        shown[k] = c >= 0x20 && c < 0x7f ? (char)c : '.';
    }
    shown[n] = '\0';
    printf("@gtts.raw {\"url\":\"%s\",\"status\":%d,\"failed\":%s,\"timeout\":%s,\"ms\":%d,\"bytes\":%u,"
           "\"hex\":\"%02x %02x %02x %02x\"} %s\n",
           url, p.status, p.failed ? "true" : "false", got ? "false" : "true", (int)((now_us() - t0) / 1000),
           (unsigned)p.len, p.len > 0 ? (unsigned char)p.body[0] : 0, p.len > 1 ? (unsigned char)p.body[1] : 0,
           p.len > 2 ? (unsigned char)p.body[2] : 0, p.len > 3 ? (unsigned char)p.body[3] : 0, shown);
    fflush(stdout);
}

/* Serial ">gtts.get=PATH": one plain GET of PATH (e.g. /chat/history?limit=1),
 * no Range; prints the status, the size and the start of the body. */
extern "C" void muse_gadget_tts_get(const char *path)
{
    gt_probe_t &p = s_probe;
    if (!p.done) {
        p.done = xSemaphoreCreateBinary();
    }
    if (s_probe_last_id) {
        muse_link_req_cancel(s_probe_last_id);
        s_probe_last_id = 0;
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    xSemaphoreTake(p.done, 0);
    p.status = 0;
    p.failed = false;
    p.len = 0;
    p.body[0] = '\0';
    int64_t id = muse_link_req_ready() ? muse_link_req_open("GET", path, nullptr, true, gt_probe_frame, &p) : 0;
    if (!id) {
        printf("@gtts.get {\"error\":\"Home Link session not ready\"}\n");
        fflush(stdout);
        return;
    }
    s_probe_last_id = id;
    int64_t t0 = now_us();
    bool got = xSemaphoreTake(p.done, pdMS_TO_TICKS(15000)) == pdTRUE;
    if (got) {
        s_probe_last_id = 0;
    }
    p.body[p.len] = '\0';
    for (size_t k = 0; k < p.len; k++) {
        if (p.body[k] == '\n' || p.body[k] == '\r') {
            p.body[k] = ' ';
        }
    }
    printf("@gtts.get {\"path\":\"%s\",\"status\":%d,\"failed\":%s,\"timeout\":%s,\"ms\":%d,\"bytes\":%u} %.1500s\n",
           path, p.status, p.failed ? "true" : "false", got ? "false" : "true",
           (int)((now_us() - t0) / 1000), (unsigned)p.len, p.body);
    fflush(stdout);
}

/* Serial ">gtts.write=MODE" (fswrite | put | post): writes a short test file,
 * CONFIG_MUSE_GADGET_TTS_DIR/write-probe-MODE.txt, by one route, and prints
 * the status and reply. Read it back with ">gtts.raw=...". */
extern "C" void muse_gadget_tts_write(const char *mode)
{
    gt_probe_t &p = s_probe;
    if (!p.done) {
        p.done = xSemaphoreCreateBinary();
    }
    if (s_probe_last_id) {
        muse_link_req_cancel(s_probe_last_id);
        s_probe_last_id = 0;
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    xSemaphoreTake(p.done, 0);
    p.status = 0;
    p.failed = false;
    p.len = 0;
    char path[128], url[192], body[256];
    snprintf(path, sizeof(path), "%s/write-probe-%s.txt", CONFIG_MUSE_GADGET_TTS_DIR, mode);
    const char *verb;
    int n;
    if (!strcmp(mode, "fswrite")) {
        verb = "POST";
        strlcpy(url, "/fs/write", sizeof(url));
        n = snprintf(body, sizeof(body),
                     "{\"path\":\"%s\",\"text\":\"probe %s\\n\",\"overwrite\":true,\"append\":false,\"create_parent\":true}",
                     path, mode);
    } else if (!strcmp(mode, "put") || !strcmp(mode, "post")) {
        verb = !strcmp(mode, "put") ? "PUT" : "POST";
        snprintf(url, sizeof(url), "/fs/raw/%s", path);
        n = snprintf(body, sizeof(body), "probe %s\n", mode);
    } else {
        printf("@gtts.write {\"error\":\"mode is fswrite, put or post\"}\n");
        fflush(stdout);
        return;
    }
    static const char *const json[] = { "content-type", "application/json", nullptr };
    static const char *const text[] = { "content-type", "text/plain; charset=utf-8", nullptr };
    int64_t id = muse_link_req_ready()
                     ? muse_link_req_open(verb, url, !strcmp(mode, "fswrite") ? json : text, false, gt_probe_frame, &p)
                     : 0;
    if (!id || n < 0 || n >= (int)sizeof(body) || !muse_link_req_send(id, body, n, true, 500)) {
        if (id) {
            muse_link_req_cancel(id);
        }
        printf("@gtts.write {\"mode\":\"%s\",\"error\":\"not sent\"}\n", mode);
        fflush(stdout);
        return;
    }
    s_probe_last_id = id;
    int64_t t0 = now_us();
    bool got = xSemaphoreTake(p.done, pdMS_TO_TICKS(15000)) == pdTRUE;
    if (got) {
        s_probe_last_id = 0;
    }
    size_t shown = p.len < 300 ? p.len : 300;
    p.body[shown] = '\0';
    for (size_t k = 0; k < shown; k++) {
        if (p.body[k] == '\n' || p.body[k] == '\r') {
            p.body[k] = ' ';
        }
    }
    printf("@gtts.write {\"mode\":\"%s\",\"verb\":\"%s\",\"url\":\"%s\",\"status\":%d,\"failed\":%s,\"timeout\":%s,\"ms\":%d} %s\n",
           mode, verb, url, p.status, p.failed ? "true" : "false", got ? "false" : "true",
           (int)((now_us() - t0) / 1000), p.body);
    fflush(stdout);
}

extern "C" void muse_gadget_tts_probe(const char *name)
{
    gt_probe_t &p = s_probe;
    if (!p.done) {
        p.done = xSemaphoreCreateBinary();
    }
    if (s_probe_last_id) {
        muse_link_req_cancel(s_probe_last_id);
        s_probe_last_id = 0;
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    xSemaphoreTake(p.done, 0);
    p.status = 0;
    p.failed = false;
    p.len = 0;
    p.body[0] = '\0';
    char body[192];
    int n = snprintf(body, sizeof(body), "{\"path\":\"%s/%s\",\"offset\":0,\"len\":256}",
                     CONFIG_MUSE_GADGET_TTS_DIR, name);
    if (n < 0 || n >= (int)sizeof(body)) {
        printf("@gtts.probe {\"error\":\"name too long\"}\n");
        fflush(stdout);
        return;
    }
    static const char *const headers[] = { "content-type", "application/json", nullptr };
    int64_t id = muse_link_req_ready() ? muse_link_req_open("POST", "/fs/read", headers, false, gt_probe_frame, &p) : 0;
    if (!id || !muse_link_req_send(id, body, n, true, 500)) {
        if (id) {
            muse_link_req_cancel(id);
        }
        printf("@gtts.probe {\"error\":\"Home Link session not ready\"}\n");
        fflush(stdout);
        return;
    }
    s_probe_last_id = id;
    int64_t t0 = now_us();
    bool got = xSemaphoreTake(p.done, pdMS_TO_TICKS(15000)) == pdTRUE;
    if (got) {
        s_probe_last_id = 0;
    }
    p.body[p.len] = '\0';
    for (size_t k = 0; k < p.len; k++) {
        if (p.body[k] == '\n' || p.body[k] == '\r') {
            p.body[k] = ' ';
        }
    }
    printf("@gtts.probe {\"path\":\"%s/%s\",\"status\":%d,\"failed\":%s,\"timeout\":%s,\"ms\":%d,\"bytes\":%u} %s\n",
           CONFIG_MUSE_GADGET_TTS_DIR, name, p.status, p.failed ? "true" : "false", got ? "false" : "true",
           (int)((now_us() - t0) / 1000), (unsigned)p.len, p.body);
    fflush(stdout);
}
#endif /* CONFIG_MUSE_GADGET_TTS_DEBUG */
#endif /* CONFIG_MUSE_GADGET_TTS */

#if CONFIG_MUSE_OWN_VOICE
/* ---- Muse's own voice (local addition, CONFIG_MUSE_OWN_VOICE) ----
 *
 * GET /api/voice/tts-stream?message_id=ID gives a reply's speech as MP3, as
 * in linux/src/musegadget/link_client.py (stream_tts); an older VM has it at
 * /voice/tts-stream. Only a reply asked for with "output_modality":"voice"
 * has any. The MP3 comes in on the session's own stream (K_TTS) into
 * tts_data(). Nothing usable: the reply is shown as text at reading pace.
 */
#define OV_QUIET_US (20 * 1000000LL)   /* nothing arriving with nothing left to play: give up */

static const char *const OV_PATHS[] = { "/api/voice/tts-stream", "/voice/tts-stream" };
static int s_ov_path;                  /* the one being asked */
static int64_t s_ov_id;                /* its stream, 0 = none */
static int64_t s_ov_rx_us;             /* it last had something to play, or was opened */

static bool ov_open(int i)
{
    static const char HEX[] = "0123456789ABCDEF";
    char path[48 + 3 * sizeof(s_turn.msgs[0].id)];
    size_t n = (size_t)snprintf(path, sizeof(path), "%s?message_id=", OV_PATHS[s_ov_path]);
    for (const char *c = s_turn.msgs[i].id; *c && n + 4 < sizeof(path); c++) {
        unsigned char u = (unsigned char)*c;
        if ((u >= '0' && u <= '9') || (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') || strchr("-_.~", u)) {
            path[n++] = (char)u;
        } else {
            path[n++] = '%';
            path[n++] = HEX[u >> 4];
            path[n++] = HEX[u & 15];
        }
    }
    path[n] = '\0';
    s_ov_rx_us = now_us();
    s_ov_id = open_stream(K_TTS, "GET", path, nullptr, "audio/mpeg", nullptr, true);
    stream_t *s = s_ov_id ? find_stream(s_ov_id) : nullptr;
    if (!s) {
        s_ov_id = 0;
        return false;
    }
    s->msg = i;
    return true;
}

/* Asks for message i's speech. False: it can't be spoken this way. */
static bool ov_begin(int i)
{
    if (!s_turn.voice || s_turn.text || i < 0 || i >= s_turn.nmsgs || !s_turn.msgs[i].id[0] ||
        !muse_settings_speaker_on()) {
        return false;
    }
    s_ov_path = 0;
    if (!ov_open(i)) {
        return false;
    }
    speech_begin(i);
    return true;
}

/* No speech after all: message i is shown at reading pace. */
static void ov_to_silent(int i)
{
#if CONFIG_MUSE_GADGET_TTS
    if (s_turn.spoken && muse_settings_gadget_tts()) {
        gt_queue_notice(i);
    }
#endif
    s_turn.mp3_len = 0;
    s_turn.mp3_ended = false;
    pace_begin(i);
}

/* The stream for message i closed. */
static void ov_end(int i, bool ok, int status)
{
    s_ov_id = 0;
    if (!ok && status == 404 && s_ov_path == 0) {
        s_ov_path = 1;
        if (ov_open(i)) {
            return;
        }
    }
    if (!ok) {
        ESP_LOGW(TAG, "own voice: message %d ended early (HTTP %d)", i, status);
    }
    s_turn.mp3_ended = true;   /* decode() plays what came, or finds there's nothing to play */
}

static void ov_poll(void)
{
    if (!s_ov_id) {
        return;
    }
    stream_t *s = find_stream(s_ov_id);
    if (!s || s->msg != s_turn.tts_msg) {
        s_ov_id = 0;   /* the turn ended, which reset the stream */
        return;
    }
    if (s_turn.mp3_len > MP3_HOLD) {
        s_ov_rx_us = now_us();
    } else if (now_us() - s_ov_rx_us > OV_QUIET_US) {
        ESP_LOGW(TAG, "own voice: message %d stalled", s_turn.tts_msg);
        send_reset(s_ov_id);
        s_ov_id = 0;
        s_turn.mp3_ended = true;
    }
}
#endif /* CONFIG_MUSE_OWN_VOICE */

/* ---- Turn: speech ---- */

static void start_tts(void)
{
    if (s_turn.tts_msg >= 0) {
        return;
    }
    for (int i = 0; i < s_turn.nmsgs; i++) {
        msg_t &m = s_turn.msgs[i];
        if (m.tts != TTS_QUEUED) {
            continue;
        }
#if CONFIG_MUSE_GADGET_TTS
        if (gt_begin(i)) {
            speech_begin(i);
            show_reply_start(m);
            return;
        }
#endif
#if CONFIG_MUSE_OWN_VOICE
        if (ov_begin(i)) {
            ESP_LOGI(TAG, "speaking message %s (%u chars)", m.id, (unsigned)m.len);
            show_reply_start(m);
            return;
        }
#endif
        /*
         * Replies are text, shown at reading pace: silence in place of speech
         * paces the captions and ends the turn. To speak them instead, send
         * the message's text (s_turn.texts + i * TEXT_MAX, if texts was
         * allocated; up to TEXT_MAX - 1 bytes) to a TTS API of your choice and
         * play the MP3 it returns. In place of the silence below: keep
         * m.tts = TTS_ACTIVE and s_turn.tts_msg = i, set s_turn.silent = false,
         * m.pcm_start = s_turn.pcm_out, m.pcm_frames = 0, s_turn.mp3_len = 0,
         * s_turn.mp3_ended = false, s_turn.kbps = 0, s_turn.down_rate = 0 and
         * mp3dec_init(&s_turn.dec). Then, on this task, pass the MP3 to
         * tts_data() as it arrives (it buffers up to MP3_BUF and drops the
         * rest, so hold off while it's full) and set s_turn.mp3_ended at the
         * end. decode() plays it at the speaker's volume, captions following,
         * and finishes the message once it's drained.
         */
        m.pcm_start = s_turn.pcm_out;
        /* Paced to the text kept: a reply longer than CAPTION_TEXT shows what
         * was kept at reading pace, not stretched over the whole reply's time
         * (the Watcher keeps the rest for review). */
        size_t shown = s_turn.texts ? CAPTION_LEN(s_turn.texts + i * TEXT_MAX) : m.len;
        m.pcm_frames = (uint32_t)(shown * MIC_RATE / TEXT_CHARS_PER_S);
        m.tts = TTS_ACTIVE;
        s_turn.tts_msg = i;
        s_turn.silent = true;
        ESP_LOGI(TAG, "showing message %s (%u chars)", m.id, (unsigned)m.len);
        show_reply_start(m);
        return;
    }
}

static void tts_data(const uint8_t *data, size_t len)
{
    if (s_turn.mp3_len + len > MP3_BUF) {
        ESP_LOGW(TAG, "MP3 buffer full, dropping %u bytes", (unsigned)len);
        len = MP3_BUF - s_turn.mp3_len;
    }
    mark(M_MP3);
    memcpy(s_turn.mp3 + s_turn.mp3_len, data, len);
    s_turn.mp3_len += len;
}

static void tts_end(stream_t *s, bool ok)
{
    int i = s->msg;
#if CONFIG_MUSE_OWN_VOICE
    int status = s->status;
#endif
    close_stream(s);
    if (i < 0 || i != s_turn.tts_msg) {
        return;
    }
#if CONFIG_MUSE_OWN_VOICE
    ov_end(i, ok, status);
#else
    if (ok) {
        s_turn.mp3_ended = true;   /* decode() drains the rest, then finishes */
    } else {
        s_turn.msgs[i].tts = TTS_FINISHED;
        s_turn.tts_msg = -1;
    }
#endif
}

/* Speaker off: queues the shown message's silence while the reply buffer has room. */
static void pace_silently(void)
{
    static const int16_t zeros[256] = {};
    msg_t &m = s_turn.msgs[s_turn.tts_msg];
    uint32_t end = m.pcm_start + m.pcm_frames + TEXT_HOLD_S * MIC_RATE;
    while (s_turn.pcm_out < end && xStreamBufferSpacesAvailable(s_out) >= sizeof(zeros)) {
        uint32_t n = end - s_turn.pcm_out < 256 ? end - s_turn.pcm_out : 256;
        xStreamBufferSend(s_out, zeros, n * sizeof(int16_t), 0);
        s_turn.pcm_out += n;
    }
    if (s_turn.pcm_out >= end) {
        m.tts = TTS_FINISHED;
        s_turn.tts_msg = -1;
        s_turn.silent = false;
    }
}

/* Decodes buffered MP3 while the reply buffer has room. */
static void decode(void)
{
    if (s_turn.tts_msg < 0) {
        return;
    }
    if (s_turn.silent) {
        pace_silently();
        return;
    }
    /*
     * minimp3 only takes a frame once it can see the next one's header. Given
     * less, it resets and says to skip all of it, which drops speech and clicks.
     * So until the stream ends, leave the last MP3_HOLD bytes for more to arrive.
     */
    size_t hold = s_turn.mp3_ended ? 0 : MP3_HOLD;
    size_t off = 0;
    while (s_turn.mp3_len - off > hold &&
           xStreamBufferSpacesAvailable(s_out) >= (MINIMP3_MAX_SAMPLES_PER_FRAME / 2 + 8) * sizeof(int16_t)) {
        mp3dec_frame_info_t info;
        int samples = mp3dec_decode_frame(&s_turn.dec, s_turn.mp3 + off, s_turn.mp3_len - off, s_pcm, &info);
        if (!info.frame_bytes) {
            if (s_turn.mp3_ended) {
                off = s_turn.mp3_len;   /* trailing junk */
            }
            break;
        }
        off += info.frame_bytes;
        if (!samples) {
            continue;
        }
        if (info.channels == 2) {
            for (int k = 0; k < samples; k++) {
                s_pcm[k] = (s_pcm[2 * k] + s_pcm[2 * k + 1]) / 2;
            }
        }
        if (s_turn.down_rate != info.hz) {
            ESP_LOGI(TAG, "reply audio: %d Hz, %d ch, %d kbps", info.hz, info.channels, info.bitrate_kbps);
            s_turn.down_rate = info.hz;
            resampler_init(&s_turn.down, info.hz, MIC_RATE);
        }
        size_t n = resample(&s_turn.down, s_pcm, samples, s_pcm16);
        if (s_turn.gen == s_gen.load()) {
            mark(M_AUDIO);
            s_audible = true;   /* before the send: the voice task may run at once */
            xStreamBufferSend(s_out, s_pcm16, n * sizeof(int16_t), 0);
        }
        s_turn.pcm_out += n;
        s_turn.kbps = info.bitrate_kbps;
    }
    if (off) {
        memmove(s_turn.mp3, s_turn.mp3 + off, s_turn.mp3_len - off);
        s_turn.mp3_len -= off;
    }
    msg_t &m = s_turn.msgs[s_turn.tts_msg];
    if (s_turn.mp3_ended && s_turn.kbps > 0) {
        /* All of it is here: what's decoded plus what the bitrate says the rest holds. */
        uint32_t rest = (uint32_t)((uint64_t)s_turn.mp3_len * 8 * MIC_RATE / (s_turn.kbps * 1000));
        m.pcm_frames = s_turn.pcm_out - m.pcm_start + rest;
    }
    if (s_turn.mp3_ended && !s_turn.mp3_len) {
#if CONFIG_MUSE_OWN_VOICE
        if (s_turn.pcm_out == m.pcm_start) {   /* not one sample: still show the reply */
            ESP_LOGW(TAG, "no speech for message %d; showing it as text", s_turn.tts_msg);
            ov_to_silent(s_turn.tts_msg);
            return;
        }
#endif
        m.pcm_frames = s_turn.pcm_out - m.pcm_start;
        m.tts = TTS_FINISHED;
        s_turn.tts_msg = -1;
    }
}

/* Ends the turn once the reply is complete and spoken, or on timeouts. */
static void check_turn(void)
{
    int64_t t = now_us();
    if (s_turn.phase == P_WAIT_FINAL && t - s_turn.end_sent_us > FINAL_TIMEOUT_US) {
        on_dictation_end(true);
        return;
    }
    if (s_turn.phase != P_WAIT_REPLY) {
        return;
    }
    bool text = s_turn.text;
    bool complete = s_turn.nmsgs > 0;
    for (int i = 0; i < s_turn.nmsgs; i++) {
        if (!s_turn.msgs[i].done || s_turn.msgs[i].tts == TTS_QUEUED || s_turn.msgs[i].tts == TTS_ACTIVE) {
            complete = false;
            break;
        }
    }
    int64_t cap_us = text ? TEXT_TURN_CAP_US : TURN_CAP_US;
#if CONFIG_MUSE_GADGET_TTS || CONFIG_MUSE_OWN_VOICE
    /* Spoken replies are synthesised a sentence at a time on the VM: allow for
     * it. Once given, the extra time stays for the rest of the turn (keyed by
     * its start), so a manifest that never came still leaves time to show the
     * reply as text afterwards. */
    static int64_t extended_turn_us;
    bool waiting = false;
#if CONFIG_MUSE_GADGET_TTS
    waiting = gt_busy();
#endif
    if (waiting || (s_turn.tts_msg >= 0 && !s_turn.silent)) {
        extended_turn_us = s_turn.start_us;
    }
    if (extended_turn_us && extended_turn_us == s_turn.start_us) {
        cap_us += 300 * 1000000LL;
    }
#endif
    if (t - s_turn.start_us > cap_us) {
        ESP_LOGW(TAG, "turn hit the time cap");
        /* A voice turn that waited out the cap on a busy agent got no reply at all. */
        if (!text && !s_turn.nmsgs) {
            turn_fail("NO REPLY FROM MUSE");
            return;
        }
        /* Finished only if every message is, and the agent isn't still working. */
        turn_done(complete && !s_turn.agent_busy);
        return;
    }
    if (!s_turn.nmsgs) {
        /* Wait as long as the agent says it's working; the turn cap still applies. */
        if (t - s_turn.chat_us > (text ? TEXT_REPLY_TIMEOUT_US : REPLY_TIMEOUT_US) && !s_turn.agent_busy) {
            turn_fail("NO REPLY FROM MUSE");
        }
        return;
    }
    if (!complete) {
        return;
    }
    if (t - s_turn.last_event_us < SETTLE_US) {
        return;
    }
    if (s_turn.agent_busy && t - s_turn.last_content_us < (text ? TEXT_BUSY_HOLD_US : BUSY_HOLD_US)) {
        return;
    }
    ESP_LOGI(TAG, "turn done: %d message(s) in %.1fs", s_turn.nmsgs, (t - s_turn.start_us) / 1e6);
    log_marks();
    turn_done(true);
}

/* ---- Inbound dispatch ---- */

/* Splits NDJSON; calls fn for each complete line. */
static void feed_lines(stream_t *s, const uint8_t *data, size_t len, void (*fn)(cJSON *))
{
    int64_t id = s->id;
    for (size_t i = 0; i < len; i++) {
        char ch = data[i];
        if (ch != '\n') {
            if (s->len == s->cap - 1 && !s->overflow && s->cap < SUB_LINE_MAX) {
                /* A long reply's done event carries its whole text. */
                char *grown = static_cast<char *>(heap_caps_realloc(s->line, s->cap * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                if (grown) {
                    s->line = grown;
                    s->cap *= 2;
                }
            }
            if (s->len < s->cap - 1) {
                s->line[s->len++] = ch;
            } else {
                s->overflow = true;
            }
            continue;
        }
        if (s->overflow) {
            ESP_LOGW(TAG, "stream %lld: skipped a line over %u bytes", (long long)s->id, (unsigned)s->cap);
        } else if (s->len) {
            cJSON *j = cJSON_ParseWithLength(s->line, s->len);
            if (j) {
                fn(j);
                cJSON_Delete(j);
            }
        }
        if (!alive(s, id)) {
            return;   /* fn ended the stream */
        }
        s->len = 0;
        s->overflow = false;
    }
}

static void stream_data(stream_t *s, ConstByteSpan data)
{
    if (data.empty()) {
        return;
    }
    switch (s->kind) {
    case K_SUB:
        feed_lines(s, data.data(), data.size(), on_event);
        break;
    case K_DICT:
        feed_lines(s, data.data(), data.size(), on_dictation_line);
        break;
    case K_CHAT: {
        size_t take = data.size() < s->cap - 1 - s->len ? data.size() : s->cap - 1 - s->len;
        memcpy(s->line + s->len, data.data(), take);
        s->len += take;
        break;
    }
    case K_TTS:
        if (s->msg == s_turn.tts_msg) {
            tts_data(data.data(), data.size());
        }
        break;
#if CONFIG_MUSE_REALTIME_VOICE
    case K_CALL:
    case K_END_CALL:
        muse_voice_call_data(s->id, data.data(), data.size());
        break;
#endif
    default:
        break;
    }
}

/* Returns false when the connection has to go. */
static bool stream_end(stream_t *s, bool ok)
{
    switch (s->kind) {
    case K_SUB:
        return sub_ended(s);
    case K_DICT:
        close_stream(s);
        on_dictation_end(ok);
        break;
    case K_CHAT:
        if (ok) {
            on_chat_ack(s);
        }
        close_stream(s);
        s_turn.chat_id = 0;
        if (!ok) {
            turn_fail("MUSE DIDN'T TAKE IT");
        }
        break;
    case K_TTS:
        tts_end(s, ok);
        break;
#if CONFIG_MUSE_REALTIME_VOICE
    case K_CALL:
    case K_END_CALL: {
        int64_t id = s->id;
        int status = s->status;
        close_stream(s);
        muse_voice_call_stream_end(id, ok, status);
        break;
    }
#endif
    default:
        break;
    }
    return true;
}

static bool on_http_error(stream_t *s, const ApplicationResponseView &resp)
{
    char body[160];
    size_t n = resp.body.size() < sizeof(body) - 1 ? resp.body.size() : sizeof(body) - 1;
    memcpy(body, resp.body.data(), n);
    body[n] = '\0';
    ESP_LOGW(TAG, "stream %lld: HTTP %d %s", (long long)s->id, (int)resp.status, body);
    return stream_end(s, false);
}

static bool on_frame(const DecodedServiceFrame &f)
{
    stream_t *s = find_stream(f.stream_id);
    if (!s) {
        return true;
    }
    switch (f.kind) {
    case ServiceFrameKind::Response:
        s->status = f.response.status;
        if (f.response.status >= 400) {
            return on_http_error(s, f.response);
        }
#if CONFIG_MUSE_REALTIME_VOICE
        if (s->kind == K_CALL) {
            const char *date = nullptr;
            size_t date_len = 0;
            for (size_t i = 0; i < f.response.headers.size(); i++) {
                const HeaderView &h = f.response.headers[i];
                if (h.key.size() == 4 && !strncasecmp(h.key.data(), "date", 4)) {
                    date = h.value.data();
                    date_len = h.value.size();
                }
            }
            muse_voice_call_head(s->id, f.response.status, date, date_len);
        }
#endif
        stream_data(s, f.response.body);
        if (f.response.end_body && alive(s, f.stream_id)) {
            return stream_end(s, true);
        }
        break;
    case ServiceFrameKind::BodyChunk:
        stream_data(s, f.body_chunk.data);
        if (f.body_chunk.end_body && alive(s, f.stream_id)) {
            return stream_end(s, true);
        }
        break;
    case ServiceFrameKind::Reset:
        ESP_LOGW(TAG, "stream %lld reset: %.*s", (long long)f.stream_id, (int)f.reset.reason.size(),
                 f.reset.reason.data());
        return stream_end(s, false);
    default:
        break;
    }
    return true;
}

/* Handles whatever the server sent. Returns false if the connection failed. */
static bool poll_socket(void)
{
    static HeaderView hdrs[16];
    for (int budget = 0; budget < 8; budget++) {
        /* Hold off while the MP3 buffer is nearly full: TCP pushes back on the VM. */
        if (s_turn.tts_msg >= 0 && MP3_BUF - s_turn.mp3_len < MP3_POLL_ROOM) {
            return true;
        }
#if CONFIG_MUSE_REALTIME_VOICE
        if (muse_voice_call_rx_full()) {
            return true;   /* the voice task is behind on the call's audio */
        }
#endif
        ssize_t n = ws_recv(s_conn.tls, s_conn.rx, SCRATCH, false);
        if (n == -2) {
            return true;
        }
        if (n == 0 || n == -1) {
            ESP_LOGW(TAG, "%s", n ? "receive error" : "server closed the connection");
            return false;
        }
        s_conn.last_rx_us = now_us();
        if (n == -3) {
            continue;
        }
        auto in = s_conn.session->ProcessInboundWebSocketPayload(ConstByteSpan(s_conn.rx, n),
                                                                 ByteSpan(s_conn.tf, SCRATCH),
                                                                 ByteSpan(s_conn.sr, SCRATCH),
                                                                 Span<HeaderView>(hdrs, 16));
        if (!in.ok()) {
            ESP_LOGW(TAG, "inbound frame: %s", in.status.str());
            return false;
        }
        if (in.frame_status == InboundFrameStatus::Complete && !on_frame(in.frame)) {
            return false;
        }
        if (!s_connected) {
            return false;   /* a handler hit a send failure */
        }
    }
    return true;
}

/* ---- Task ---- */

static void drop_connection(const char *why)
{
    bool in_turn = s_turn.phase != P_IDLE;
    disconnect(why);
    s_auto_next_us = now_us() + s_auto_backoff_us;
    if (in_turn) {
        turn_fail("LOST CONNECTION TO MUSE");
    }
    muse_hatch_report(MUSE_HATCH_UNTESTED, "");
}

/* A realtime call is starting, running or ending. */
static bool call_busy(void)
{
#if CONFIG_MUSE_REALTIME_VOICE
    return muse_voice_call_busy();
#else
    return false;
#endif
}

/* Local (2026-11-10): text the gadget says itself (muse_hatch_spoken_turn):
 * posted like a dictated turn, so the reply is spoken. Kept out of the
 * stretches tests/test_muse_chat_session.py cuts out. */
static void spoken_begin(uint32_t gen, const char *text)
{
    if (!turn_start(gen, false)) {
        return;
    }
    ESP_LOGI(TAG, "gadget's own spoken turn: %u bytes", (unsigned)strlen(text));
    mark(M_RELEASE);   /* the timing log counts from here, as from a release */
    send_chat(text, s_turn.voice ? "voice" : "text", true);
    if (s_turn.phase == P_WAIT_REPLY) {
        mark(M_SENT);
    }
}

static void handle(const cmd_t &cmd)
{
    switch (cmd.type) {
    case CMD_CONNECT:
        if (s_turn.phase == P_IDLE && !call_busy()) {
            disconnect("reconnect requested");
            ensure_connected();
        }
        break;
    case CMD_FORGET:
        if (s_turn.phase != P_IDLE) {
            turn_fail("SETTINGS CHANGED");
        }
        disconnect("settings changed");
        forget_vm();
        s_auto_next_us = 0;
        s_auto_backoff_us = AUTO_RETRY_MIN_US;
        break;
    case CMD_BEGIN:
        if (cmd.gen == s_gen.load()) {
            turn_begin(cmd.gen);
        }
        break;
    case CMD_END:
        if (cmd.gen == s_turn.gen && !s_turn.text && s_turn.phase == P_LISTEN) {
            s_turn.end_requested = true;
        }
        break;
    case CMD_CANCEL:
        if (cmd.gen == s_turn.gen && !s_turn.text && s_turn.phase != P_IDLE) {
            ESP_LOGI(TAG, "turn cancelled");
            turn_finish();
        }
        break;
    case CMD_TEXT:
        if (s_turn.phase != P_IDLE && !s_turn.text) {
            muse_hatch_console("error", "BUSY WITH A VOICE TURN", nullptr);
        } else {
            text_begin(cmd.text);
        }
        free(cmd.text);
        break;
    case CMD_TEXT_CANCEL:
        if (s_turn.text && s_turn.phase != P_IDLE) {
            turn_fail("CANCELLED");
        }
        break;
    case CMD_SPOKEN:
        if (cmd.gen == s_gen.load()) {
            spoken_begin(cmd.gen, cmd.text);
        }
        free(cmd.text);
        break;
    case CMD_WAKE:   /* only ends hatch_task's resting wait */
        break;
    }
}

static void hatch_task(void *arg)
{
    (void)arg;
    for (;;) {
        cmd_t cmd;
        /* Resting, the socket's keepalive (PING_US) needs no quicker polls.
         * Resting unconnected, Wi-Fi may nap (muse_wifi_nap): wait for a
         * turn or for waking (CMD_WAKE) instead of watching it. A call
         * wakes it too. */
        int wait_ms = call_busy() ? 2
                      : !s_connected ? (s_resting ? -1 : 200)
                      : s_turn.phase != P_IDLE ? 2
                      : s_resting ? 500 : 20;
        TickType_t wait = wait_ms < 0 ? portMAX_DELAY : pdMS_TO_TICKS(wait_ms);
        if (xQueueReceive(s_cmds, &cmd, wait) == pdTRUE) {
            handle(cmd);
            while (xQueueReceive(s_cmds, &cmd, 0) == pdTRUE) {
                handle(cmd);
            }
        }
#if CONFIG_MUSE_REALTIME_VOICE
        if (!muse_voice_call_poll()) {
            drop_connection("call send failed");
            continue;
        }
#endif
        if (!s_connected) {
            if (!muse_wifi_connected()) {
                s_auto_next_us = 0;
                s_auto_backoff_us = AUTO_RETRY_MIN_US;
            } else if (muse_hatch_configured() && now_us() >= s_auto_next_us) {
                if (ensure_connected()) {
                    s_auto_next_us = INT64_MAX;   /* until it drops */
                    s_auto_backoff_us = AUTO_RETRY_MIN_US;
                } else {
                    s_auto_next_us = now_us() + s_auto_backoff_us;
                    s_auto_backoff_us = s_auto_backoff_us * 2 < AUTO_RETRY_MAX_US ? s_auto_backoff_us * 2
                                                                                   : AUTO_RETRY_MAX_US;
                }
            }
            continue;
        }

        /* Resting, Wi-Fi may nap; don't wait for the server to go quiet. */
        if (s_resting && !muse_wifi_connected()) {
            drop_connection("Wi-Fi down");
            continue;
        }
        if (!poll_socket()) {
            drop_connection("receive failed");
            continue;
        }
        if (!sub_poll()) {
            drop_connection("subscribe failed");
            continue;
        }
        bool sent = true;
        if (s_turn.phase == P_LISTEN) {
            sent = VOICE_NOTE ? record_note() : pump_mic();
        }
        if (!sent) {
            drop_connection("send failed");
            continue;
        }
        if (s_turn.phase == P_WAIT_REPLY) {
            start_tts();
#if CONFIG_MUSE_GADGET_TTS
            gt_poll();
#endif
#if CONFIG_MUSE_OWN_VOICE
            ov_poll();
#endif
            decode();
        }
        if (!s_connected) {
            continue;
        }
        check_turn();
#if CONFIG_MUSE_GADGET_TTS
        gt_send_notice();
#endif

        int64_t t = now_us();
        if (t - s_conn.last_rx_us > DEAD_US) {
            drop_connection("server went quiet");
        } else if (s_turn.phase == P_IDLE && !call_busy() && t - s_conn.last_use_us > IDLE_CLOSE_US) {
            disconnect("idle");
            muse_hatch_report(MUSE_HATCH_UNTESTED, "");
            s_auto_next_us = INT64_MAX;   /* the next turn connects */
        } else if (t - s_conn.last_ping_us > PING_US) {
            s_conn.last_ping_us = t;
            if (!ws_send_ping(s_conn.tls)) {
                drop_connection("ping failed");
            }
        }
    }
}

/* ---- Public API ---- */

static void post(cmd_type_t type, uint32_t gen)
{
    if (s_cmds) {
        cmd_t cmd{ type, gen, nullptr };
        xQueueSend(s_cmds, &cmd, pdMS_TO_TICKS(100));
    }
}

static void drain_out(void)
{
    static int16_t junk[256];
    while (xStreamBufferReceive(s_out, junk, sizeof(junk), 0)) {
    }
}

extern "C" void muse_hatch_start(void)
{
    if (s_cmds) {
        return;
    }
    cJSON_Hooks hooks = { json_alloc, heap_caps_free };
    cJSON_InitHooks(&hooks);
    /* Keep the command/event queues out of internal DRAM, which Wi-Fi, BLE and
     * mbedTLS can exhaust: when the allocation failed here hatch_task never
     * started and every turn was silently dropped. Fall back to internal RAM
     * on parts without usable PSRAM. */
    s_cmds = xQueueCreateWithCaps(16, sizeof(cmd_t), MALLOC_CAP_SPIRAM);
    if (!s_cmds) {
        s_cmds = xQueueCreate(16, sizeof(cmd_t));
    }
    s_events = xQueueCreateWithCaps(16, sizeof(ev_t), MALLOC_CAP_SPIRAM);
    if (!s_events) {
        s_events = xQueueCreate(16, sizeof(ev_t));
    }
    /* A byte over: a stream buffer made with caps keeps one back (FreeRTOS's
     * static buffers do), and with an odd room left, a send that fills it stops
     * halfway through a sample. */
    s_in = xStreamBufferCreateWithCaps(IN_BYTES + 1, 1, MALLOC_CAP_SPIRAM);
    s_out = xStreamBufferCreateWithCaps(OUT_BYTES, 1, MALLOC_CAP_SPIRAM);
    s_turn.chunk = static_cast<uint8_t *>(psram_alloc(DICT_CHUNK_BYTES + sizeof(MUSE_HATCH_NOTE_TAIL)));
    s_turn.mp3 = static_cast<uint8_t *>(psram_alloc(MP3_BUF));
    s_turn.note = VOICE_NOTE ? static_cast<uint8_t *>(psram_alloc(NOTE_PART_BYTES)) : nullptr;
    s_turn.texts = static_cast<char *>(psram_alloc(MAX_MSGS * TEXT_MAX));   /* captions just stay untimed without it */
    s_pcm = static_cast<int16_t *>(psram_alloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t)));
    s_pcm16 = static_cast<int16_t *>(psram_alloc((MINIMP3_MAX_SAMPLES_PER_FRAME + 8) * sizeof(int16_t)));
    for (auto &s : s_streams) {
        s.line = static_cast<char *>(psram_alloc(NDJSON_LINE_MAX));
        s.cap = NDJSON_LINE_MAX;
    }
    s_turn.tts_msg = -1;
#if CONFIG_MUSE_REALTIME_VOICE
    muse_voice_call_init();   /* calls stay unavailable if it fails; notes still work */
#endif
    /* Stack in PSRAM: TLS, Noise and the MP3 decoder (~16 KB of scratch) all run here. */
    if (!s_cmds || !s_events || !s_in || !s_out || !s_turn.chunk || !s_turn.mp3 || (VOICE_NOTE && !s_turn.note) || !s_pcm || !s_pcm16 ||
        xTaskCreatePinnedToCoreWithCaps(hatch_task, "muse_chat", 48 * 1024, nullptr, 5, nullptr, 0,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "start failed");
    }
}

extern "C" void muse_hatch_chat_connect(void)
{
    post(CMD_CONNECT, 0);
}

extern "C" void muse_hatch_chat_forget(void)
{
    post(CMD_FORGET, 0);
}

extern "C" bool muse_hatch_ready(void)
{
    return s_cmds && muse_hatch_configured() && muse_wifi_connected();
}

extern "C" void muse_hatch_turn_begin(void)
{
    uint32_t gen = ++s_gen;
    xStreamBufferReset(s_in);
    drain_out();
    post(CMD_BEGIN, gen);
}

extern "C" void muse_hatch_spoken_turn(char *text)
{
    uint32_t gen = ++s_gen;
    xStreamBufferReset(s_in);
    drain_out();
    cmd_t cmd{ CMD_SPOKEN, gen, text };
    if (!s_cmds || xQueueSend(s_cmds, &cmd, pdMS_TO_TICKS(1000)) != pdTRUE) {
        free(text);
        /* The voice task waits on this turn's events: end it for them. */
        ev_t ev = {};
        ev.type = MUSE_HATCH_EV_ERROR;
        ev.gen = gen;
        strlcpy(ev.text, "BUSY", sizeof(ev.text));
        if (s_events) {
            xQueueSend(s_events, &ev, pdMS_TO_TICKS(100));
        }
    }
}

extern "C" void muse_hatch_turn_audio(const int16_t *pcm, size_t frames)
{
    size_t bytes = frames * sizeof(int16_t);
    if (xStreamBufferSend(s_in, pcm, bytes, 0) != bytes) {
        ESP_LOGW(TAG, "mic backlog full, dropped audio");
    }
}

/* Both ends move whole frames, and the buffer holds a whole number of them (see
 * its creation), so a send that fills it never splits one. */
extern "C" size_t muse_hatch_turn_audio_wait(const int16_t *pcm, size_t frames, int wait_ms)
{
    return xStreamBufferSend(s_in, pcm, frames * sizeof(int16_t), pdMS_TO_TICKS(wait_ms)) / sizeof(int16_t);
}

extern "C" void muse_hatch_turn_end(void)
{
    post(CMD_END, s_gen.load());
}

extern "C" void muse_hatch_turn_cancel(void)
{
    uint32_t gen = s_gen.load();
    ++s_gen;
    post(CMD_CANCEL, gen);
    drain_out();
}

extern "C" void muse_hatch_set_resting(bool resting)
{
    if (s_resting.exchange(resting) && !resting) {
        post(CMD_WAKE, 0);
    }
}

#if CONFIG_MUSE_REALTIME_VOICE
/* ---- For the realtime call (muse_voice_call_priv.h), on this task ---- */

/* The call sizes its reply-buffer headroom by the largest frame body. */
static_assert(SCRATCH <= MUSE_SESSION_FRAME_MAX, "inbound frames outgrew the call's reply headroom");

extern "C" int64_t muse_session_call_open(bool media, const char *path, const char *content_type, const char *body,
                                          bool end_body)
{
    if (!s_connected) {
        return 0;
    }
    return open_stream(media ? K_CALL : K_END_CALL, "POST", path, content_type,
                       media ? "application/x-ndjson" : "application/json", body, end_body);
}

extern "C" bool muse_session_call_send(int64_t id, const uint8_t *data, size_t len, bool end_body)
{
    if (!s_connected) {
        return false;
    }
    if (!find_stream(id)) {
        return true;   /* the stream already ended: nothing to send it */
    }
    return send_body(id, data, len, end_body);
}

extern "C" void muse_session_call_reset(int64_t id)
{
    send_reset(id);
}

extern "C" bool muse_session_call_connect(void)
{
    return ensure_connected();
}

extern "C" void muse_session_call_wake(void)
{
    post(CMD_WAKE, 0);
}
#endif

extern "C" void muse_hatch_text_turn(char *text)
{
    cmd_t cmd{ CMD_TEXT, 0, text };
    if (!s_cmds || !muse_hatch_configured()) {
        muse_hatch_console("error", "MUSE NOT SET UP", nullptr);
        free(text);
    } else if (xQueueSend(s_cmds, &cmd, pdMS_TO_TICKS(1000)) != pdTRUE) {
        muse_hatch_console("error", "BUSY", nullptr);
        free(text);
    }
}

extern "C" void muse_hatch_text_cancel(void)
{
    post(CMD_TEXT_CANCEL, 0);
}

extern "C" muse_hatch_ev_t muse_hatch_turn_event(char *text, size_t cap)
{
    ev_t ev;
    while (xQueueReceive(s_events, &ev, 0) == pdTRUE) {
        if (ev.gen == s_gen.load()) {
            strlcpy(text, ev.text, cap);
            return ev.type;
        }
    }
    return MUSE_HATCH_EV_NONE;
}

extern "C" bool muse_hatch_turn_caption(size_t played, char *out, size_t cap)
{
    /* The message being spoken: the last one whose speech has started. */
    const msg_t *m = nullptr;
    const char *text = nullptr;
    for (int i = 0; i < s_turn.nmsgs && s_turn.texts; i++) {
        const msg_t &c = s_turn.msgs[i];
        if (c.tts >= TTS_ACTIVE && c.len && c.pcm_start <= played) {
            m = &c;
            text = s_turn.texts + i * TEXT_MAX;
        }
    }
    if (!m) {
        /* Nothing said yet: the reply's opening page, to read while the speech is on its way. */
        for (int i = 0; i < s_turn.nmsgs && s_turn.texts; i++) {
            if (s_turn.msgs[i].len) {
                return muse_hatch_caption_at(s_turn.texts + i * TEXT_MAX, 0, out, cap);
            }
        }
        return false;
    }
    size_t len = CAPTION_LEN(text);
    uint32_t frames = m->pcm_frames ? m->pcm_frames : (uint32_t)(len * MIC_RATE / SPEECH_CHARS_PER_S);
    size_t at = frames ? (size_t)((uint64_t)(played - m->pcm_start) * len / frames) : 0;
    if (at >= len) {
        at = len ? len - 1 : 0;
    }

    return muse_hatch_caption_at(text, at, out, cap);
}

/* Local: whether this turn has decoded any speech yet (silence paced for a
 * caption-only reply doesn't count), so the keypad's replay keeps only that. */
extern "C" bool muse_hatch_turn_audible(void)
{
    return s_audible.load();
}

extern "C" size_t muse_hatch_turn_read(int16_t *pcm, size_t frames, int wait_ms)
{
    return xStreamBufferReceive(s_out, pcm, frames * sizeof(int16_t), pdMS_TO_TICKS(wait_ms)) / sizeof(int16_t);
}

/* Bench test: decodes the embedded test_reply.mp3 exactly as a reply is decoded. */
static size_t mp3_selftest(int16_t **pcm_out)
{
    extern const uint8_t mp3_start[] asm("_binary_test_reply_mp3_start");
    extern const uint8_t mp3_end[] asm("_binary_test_reply_mp3_end");
    size_t len = mp3_end - mp3_start;
    mp3dec_t *dec = (mp3dec_t *)psram_alloc(sizeof(mp3dec_t));
    int16_t *pcm = (int16_t *)psram_alloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t));
    size_t cap = MIC_RATE * 10;
    int16_t *out = (int16_t *)psram_alloc(cap * sizeof(int16_t));
    if (!dec || !pcm || !out) {
        free(dec);
        free(pcm);
        free(out);
        return 0;
    }
    mp3dec_init(dec);
    resampler_t rs;
    int rate = 0, frames = 0;
    size_t off = 0, n = 0;
    int64_t t0 = now_us();
    while (off < len) {
        mp3dec_frame_info_t info;
        int samples = mp3dec_decode_frame(dec, mp3_start + off, len - off, pcm, &info);
        if (!info.frame_bytes) {
            break;
        }
        off += info.frame_bytes;
        if (!samples) {
            continue;
        }
        frames++;
        if (info.channels == 2) {
            for (int k = 0; k < samples; k++) {
                pcm[k] = (pcm[2 * k] + pcm[2 * k + 1]) / 2;
            }
        }
        if (rate != info.hz) {
            rate = info.hz;
            resampler_init(&rs, info.hz, MIC_RATE);
        }
        if (n + (size_t)samples * MIC_RATE / rate + 2 > cap) {
            break;
        }
        n += resample(&rs, pcm, samples, out + n);
    }
    ESP_LOGI(TAG, "mp3 selftest: %u bytes, %d frames at %d Hz -> %u samples (%.2f s) in %lld ms",
             (unsigned)len, frames, rate, (unsigned)n, n / (double)MIC_RATE, (now_us() - t0) / 1000);
    free(dec);
    free(pcm);
    *pcm_out = out;
    return n;
}

struct selftest_t {
    TaskHandle_t caller;
    int16_t *pcm;
    size_t n;
};

/* minimp3 wants ~16 KB of stack, more than the voice task has. */
extern "C" size_t muse_hatch_mp3_selftest(int16_t **pcm_out)
{
    selftest_t st = { xTaskGetCurrentTaskHandle(), nullptr, 0 };
    auto body = [](void *arg) {
        auto *st = (selftest_t *)arg;
        st->n = mp3_selftest(&st->pcm);
        xTaskNotifyGive(st->caller);
        vTaskSuspend(NULL);   /* the caller deletes it, which frees the PSRAM stack */
    };
    TaskHandle_t task;
    if (xTaskCreatePinnedToCoreWithCaps(body, "mp3_selftest", 32 * 1024, &st, 5, &task, 0,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        return 0;
    }
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    vTaskDeleteWithCaps(task);
    *pcm_out = st.pcm;
    return st.n;
}
