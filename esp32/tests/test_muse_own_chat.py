# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""The gadget's own chat: its setting, and a set chat that Muse doesn't have yet."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def between(text, start, end):
    at = text.index(start)
    return text[at:text.index(end, at)]


SETTINGS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "host_compat.h"
#define MUSE_THREAD_MAX 36
#define ESP_LOGI(...) ((void)0)
#define LOCKED(body) do { body; } while (0)
#define ESP_OK 0
#define ESP_ERR_INVALID_ARG 1
typedef int esp_err_t;
static struct { char call_thread[MUSE_THREAD_MAX + 1]; } s;
static int s_nvs, notified, seed;
enum { MUSE_SETTING_HATCH };
static void notify(int w) { (void)w; notified++; }
static char nv[2][40];   /* call_thread, own_chat */
static char *slot(const char *k) { return nv[!strcmp(k, "own_chat")]; }
static void save_str(const char *k, const char *v) { strlcpy(slot(k), v, 40); }
static void load_str(const char *k, char *out, size_t n) { if (slot(k)[0]) strlcpy(out, slot(k), n); }
static void nvs_erase_key(int h, const char *k) { (void)h; slot(k)[0] = 0; }
static void nvs_commit(int h) { (void)h; }
static void esp_fill_random(void *p, size_t n) { memset(p, 0xff - seed++, n); }
BODY
int main(void) {
    char first[37];
    assert(!muse_settings_own_chat());
    muse_settings_set_own_chat(true);
    strcpy(first, s.call_thread);
    assert(!strcmp(first, "ffffffff-ffff-4fff-bfff-ffffffffffff") && !strcmp(nv[0], first) && notified == 1);
    muse_settings_set_own_chat(true);
    assert(notified == 1);
    muse_settings_set_own_chat(false);
    assert(!s.call_thread[0] && !nv[0][0] && notified == 2);
    muse_settings_set_own_chat(true);
    assert(!strcmp(s.call_thread, first) && seed == 1);          /* the same chat again */
    const char *picked = "00000000-0000-4000-8000-000000000001";
    assert(muse_settings_set_call_thread(picked) == ESP_OK);     /* >chat.thread= */
    muse_settings_set_own_chat(false);
    muse_settings_set_own_chat(true);
    assert(!strcmp(s.call_thread, picked));
    muse_settings_set_own_chat(false);
    strcpy(nv[1], "junk");
    muse_settings_set_own_chat(true);
    assert(muse_settings_thread_id_valid(s.call_thread) && seed == 2);
    return 0;
}
'''

SESSION = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "host_compat.h"
#define MUSE_THREAD_MAX 36
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
enum kind_t { K_NONE, K_SUB };
struct stream_t { kind_t kind; int status; };
enum phase_t { P_IDLE, P_LISTEN, P_WAIT_REPLY };
static struct { phase_t phase; bool acked; } s_turn;
static struct { int64_t sub_id; } s_conn;
static int64_t s_last_seq, clock_us;
static int64_t now_us() { return clock_us; }
static char setting[37], body_sent[80];
static int opens;
static void muse_settings_call_thread(char *out) { strcpy(out, setting); }
static void close_stream(stream_t *s) { s->kind = K_NONE; }
static int64_t open_stream(kind_t, const char *, const char *path, const char *, const char *, const char *body, bool) {
    assert(!strcmp(path, "/chat/subscribe"));
    strlcpy(body_sent, body, sizeof(body_sent));
    return ++opens;
}
BODY
int main() {
    stream_t s = { K_SUB, 404 };
    assert(open_subscription() && !strcmp(body_sent, "{}"));
    assert(!sub_ended(&s));                       /* the main chat: as before */
    strcpy(setting, "00000000-0000-4000-8000-000000000001");
    assert(open_subscription() && strstr(body_sent, "\"session_id\":\"00000000-"));
    s = { K_SUB, 200 };
    assert(!sub_ended(&s));                       /* dropped: reconnect, as before */
    s = { K_SUB, 403 };
    assert(!sub_ended(&s));
    s = { K_SUB, 404 };
    assert(sub_ended(&s) && s.kind == K_NONE && !s_conn.sub_id);
    int n = opens;
    clock_us += 10000000;
    assert(sub_poll() && opens == n);             /* nothing said yet: nothing to subscribe to */
    s_turn = { P_LISTEN, false };
    assert(sub_poll() && opens == n);
    s_turn = { P_WAIT_REPLY, false };
    assert(sub_poll() && opens == n);
    s_turn.acked = true;
    assert(sub_poll() && opens == n + 1 && s_conn.sub_id);
    assert(sub_poll() && opens == n + 1);
    s = { K_SUB, 404 };                           /* asked a little too soon */
    assert(sub_ended(&s) && sub_poll() && opens == n + 1);
    clock_us += SUB_RETRY_US;
    assert(sub_poll() && opens == n + 2 && s_conn.sub_id);
    return 0;
}
'''


@unittest.skipUnless(shutil.which('g++') and shutil.which('gcc'), 'needs a host compiler')
class OwnChatTest(unittest.TestCase):
    def build_and_run(self, compiler, suffix, template, body):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / ('t' + suffix)
            src.write_text(template.replace('BODY', body), encoding='utf-8')
            r = subprocess.run([*compiler, '-g', '-Wall', '-fsanitize=address,undefined', '-I', str(ROOT / 'tests'),
                                str(src), '-o', tmp + '/t'], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            r = subprocess.run([tmp + '/t'], capture_output=True, text=True, timeout=30)
            self.assertEqual(r.returncode, 0, r.stderr)

    def test_setting(self):
        src = (ROOT / 'components/muse/muse_settings.c').read_text(encoding='utf-8')
        self.build_and_run(['gcc', '-std=gnu11'], '.c', SETTINGS,
                           between(src, 'bool muse_settings_thread_id_valid(', '/* muse_voice_call.h: RAM only'))

    def test_a_chat_that_is_not_there_yet(self):
        src = (ROOT / 'components/muse/muse_chat_session.cpp').read_text(encoding='utf-8')
        self.build_and_run(['g++', '-std=gnu++17'], '.cpp', SESSION,
                           between(src, 'static char s_chat_thread[', 'static bool connect_once('))


if __name__ == '__main__':
    unittest.main()
