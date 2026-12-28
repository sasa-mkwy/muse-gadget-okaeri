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

"""Replies spoken in Muse's own voice (CONFIG_MUSE_OWN_VOICE), with the real MP3 decoder."""

import json
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MP3 = ROOT / 'components/muse/test_reply.mp3'


def between(text, start, end):
    at = text.index(start)
    return text[at:text.index(end, at)]


STUBS = r'''
static turn_t s_turn;
static std::atomic<bool> s_audible;
static std::atomic<uint32_t> s_gen;
static int64_t clock_us = 1000000;
static int64_t now_us() { return clock_us; }
enum mark_t { M_MP3, M_AUDIO };
static void mark(mark_t) {}
static int16_t pcm_buf[MINIMP3_MAX_SAMPLES_PER_FRAME], pcm16_buf[MINIMP3_MAX_SAMPLES_PER_FRAME];
static int16_t *s_pcm = pcm_buf, *s_pcm16 = pcm16_buf;
static int s_out;
static size_t out_bytes, out_loud;
static size_t xStreamBufferSpacesAvailable(int) { return OUT_BYTES; }
static size_t xStreamBufferSend(int, const void *p, size_t n, int) {
    out_bytes += n;
    for (size_t k = 0; k < n / 2; k++) out_loud += abs(((const int16_t *)p)[k]) > 500;
    return n;
}
static void show_reply_start(const msg_t &) {}
static bool speaker = true;
static bool muse_settings_speaker_on() { return speaker; }
static int opened, resets;
static bool refuse_open;
static char last_path[512];
static stream_t *find_stream(int64_t id) {
    for (auto &s : s_streams) if (s.kind != K_NONE && s.id == id) return &s;
    return nullptr;
}
static void close_stream(stream_t *s) { if (s) s->kind = K_NONE; }
static bool send_reset(int64_t id) { resets++; close_stream(find_stream(id)); return true; }
static int64_t open_stream(kind_t kind, const char *verb, const char *path, const char *type, const char *accept,
                           const char *body, bool end_body) {
    if (refuse_open) return 0;
    assert(kind == K_TTS && !strcmp(verb, "GET") && !type && !strcmp(accept, "audio/mpeg") && !body && end_body);
    strlcpy(last_path, path, sizeof(last_path));
    s_streams[0] = stream_t{};
    s_streams[0].id = ++opened;
    s_streams[0].kind = kind;
    s_streams[0].msg = -1;
    return opened;
}
'''

CASES = r'''
static uint8_t mp3[MP3_BUF], file[64 * 1024];
static size_t file_len;
static void begin(const char *id = "msg_1") {
    s_turn = turn_t{};
    s_turn.mp3 = mp3;
    s_turn.phase = P_WAIT_REPLY;
    s_turn.voice = true;
    s_turn.tts_msg = -1;
    s_turn.nmsgs = 1;
    strlcpy(s_turn.msgs[0].id, id, sizeof(s_turn.msgs[0].id));
    s_turn.msgs[0].len = 160;
    s_turn.msgs[0].done = true;
    s_turn.msgs[0].tts = TTS_QUEUED;
}
static void step() { ov_poll(); decode(); }
static void feed(size_t from, size_t to) {
    for (size_t at = from; at < to; at += 700) {
        tts_data(file + at, to - at < 700 ? to - at : 700);
        step();
    }
}
static void end(bool ok, int status) {
    s_streams[0].status = status;
    tts_end(&s_streams[0], ok);
}
/* The reply is shown at reading pace, then the turn can end. */
static void shown_as_text() {
    const msg_t &m = s_turn.msgs[0];
    assert(s_turn.silent && s_turn.tts_msg == 0 && m.tts == TTS_ACTIVE);
    assert(m.pcm_frames == 160 * MIC_RATE / TEXT_CHARS_PER_S);
    decode();
    assert(m.tts == TTS_FINISHED && s_turn.tts_msg == -1);
}
int main(int argc, char **argv) {
    assert(argc == 3);
    FILE *f = fopen(argv[1], "rb");
    file_len = fread(file, 1, sizeof(file), f);
    fclose(f);
    const msg_t &m = s_turn.msgs[0];
    begin(!strcmp(argv[2], "escape") ? "reply 1&x/\xE3\x81\x82" : "msg_1");
    if (!strcmp(argv[2], "speaks")) {
        start_tts();
        assert(!strcmp(last_path, "/api/voice/tts-stream?message_id=msg_1"));
        assert(!s_turn.silent && m.tts == TTS_ACTIVE && s_streams[0].msg == 0);
        feed(0, file_len);
        assert(m.tts == TTS_ACTIVE);          /* not over until the stream is */
        end(true, 200);
        step();
        assert(m.tts == TTS_FINISHED && s_turn.tts_msg == -1 && opened == 1);
        assert(out_bytes > MIC_RATE && out_loud > 1000 && m.pcm_frames == out_bytes / 2);
    } else if (!strcmp(argv[2], "escape")) {
        start_tts();
        assert(!strcmp(last_path, "/api/voice/tts-stream?message_id=reply%201%26x%2F%E3%81%82"));
    } else if (!strcmp(argv[2], "older_vm")) {
        start_tts();
        end(false, 404);
        assert(opened == 2 && !strcmp(last_path, "/voice/tts-stream?message_id=msg_1"));
        step();
        assert(m.tts == TTS_ACTIVE && !s_turn.silent);
        feed(0, file_len);
        end(true, 200);
        step();
        assert(m.tts == TTS_FINISHED && out_loud > 1000);
    } else if (!strcmp(argv[2], "refused")) {
        start_tts();
        end(false, 403);
        assert(opened == 1);                  /* only a 404 tries the older route */
        step();
        shown_as_text();
        assert(!out_loud);
    } else if (!strcmp(argv[2], "missing")) {
        start_tts();
        end(false, 404);
        end(false, 404);
        assert(opened == 2);
        step();
        shown_as_text();
    } else if (!strcmp(argv[2], "not_mp3")) {
        start_tts();
        tts_data((const uint8_t *)"{\"error\":\"x\"}", 13);
        step();
        end(true, 200);
        step();
        shown_as_text();
    } else if (!strcmp(argv[2], "cut_off")) {
        start_tts();
        feed(0, file_len / 2);
        end(false, 200);
        step();
        assert(m.tts == TTS_FINISHED && !s_turn.silent && out_loud > 100);   /* what came was played */
    } else if (!strcmp(argv[2], "stalls")) {
        start_tts();
        clock_us += OV_QUIET_US;
        step();
        assert(!s_turn.silent && !resets);
        clock_us += 1000000;
        step();
        assert(resets == 1);
        shown_as_text();
    } else if (!strcmp(argv[2], "text_only")) {
        s_turn.voice = false;                 /* the speaker was off as the turn began */
        start_tts();
        shown_as_text();
        begin();
        speaker = false;                      /* turned off since */
        start_tts();
        shown_as_text();
        begin();
        speaker = refuse_open = true;         /* no connection */
        start_tts();
        shown_as_text();
        assert(!opened);
    } else {
        assert(!"unknown case");
    }
    return 0;
}
'''


@unittest.skipUnless(shutil.which('g++') and shutil.which('gcc'), 'needs a host compiler')
class OwnVoiceTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        src = (ROOT / 'components/muse/muse_chat_session.cpp').read_text(encoding='utf-8')
        code = ''.join((
            '#include <atomic>\n#include <cassert>\n#include <cstdint>\n#include <cstdio>\n#include <cstdlib>\n'
            '#include <cstring>\n#include "host_compat.h"\n#include "cJSON.h"\n#include "minimp3.h"\n'
            '#include "muse_chat_priv.h"\n#define ESP_LOGI(...) ((void)0)\n#define ESP_LOGW(...) ((void)0)\n',
            between(src, '#define MIC_RATE', '/* ---- Voice task'),
            between(src, 'enum kind_t', '/* ---- The current turn'),
            between(src, 'enum phase_t', '/* 10 KB'),
            STUBS,
            between(src, 'static void resampler_init(', '/* ---- Turn: dictation'),
            between(src, '#if CONFIG_MUSE_GADGET_TTS || CONFIG_MUSE_OWN_VOICE\n/* Local: message i', '/* ---- Gadget TTS'),
            between(src, '#if CONFIG_MUSE_OWN_VOICE\n/* ---- Muse\'s own voice', '/* Ends the turn once'),
            CASES))
        (out / 't.cpp').write_text(code, encoding='utf-8')
        inc = ['-I', str(ROOT / 'tests'), '-I', str(ROOT / 'components/muse'),
               '-I', str(ROOT / 'components/minimp3/include'),
               '-I', str(ROOT / 'managed_components/espressif__cjson/cJSON')]
        sources = sorted((ROOT / 'components/minimp3/src').glob('*.c'))
        subprocess.run(['gcc', '-c', '-O1', *inc, str(sources[0]), '-o', str(out / 'mp3.o')], check=True)
        cls.exe = out / 't'
        subprocess.run(['g++', '-std=c++17', '-g', '-O1', '-Wall', '-Wno-unused-function', '-Wno-unused-const-variable',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-DCONFIG_MUSE_OWN_VOICE=1',
                        *inc, str(out / 't.cpp'), str(out / 'mp3.o'), '-o', str(cls.exe)], check=True)

    def test_cases(self):
        for case in ('speaks', 'escape', 'older_vm', 'refused', 'missing', 'not_mp3', 'cut_off', 'stalls',
                     'text_only'):
            with self.subTest(case=case):
                r = subprocess.run([str(self.exe), str(MP3), case], capture_output=True, text=True, timeout=30)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_voice_note_asks_for_a_voice_reply(self):
        with tempfile.TemporaryDirectory() as tmp:
            c = Path(tmp) / 'n.c'
            c.write_text('#include <stdio.h>\n#include "muse_chat_priv.h"\nint main(void) {\n'
                         'puts(MUSE_HATCH_NOTE_HEAD MUSE_HATCH_NOTE_TAIL);\n'
                         'puts(MUSE_HATCH_NOTE_HEAD_AS("voice") MUSE_HATCH_NOTE_TAIL); return 0; }\n')
            subprocess.run(['gcc', '-I', str(ROOT / 'components/muse'),
                            '-I', str(ROOT / 'managed_components/espressif__cjson/cJSON'), str(c), '-o', tmp + '/n'],
                           check=True)
            text, voice = map(json.loads, subprocess.run([tmp + '/n'], capture_output=True, text=True,
                                                         check=True).stdout.splitlines())
        self.assertEqual((text.pop('output_modality'), voice.pop('output_modality')), ('text', 'voice'))
        self.assertEqual(text, voice)

    def test_every_spoken_turn_picks_its_modality(self):
        src = (ROOT / 'components/muse/muse_chat_session.cpp').read_text(encoding='utf-8')
        calls = re.findall(r'\n    send_chat\((.*)\);', src)
        self.assertEqual(sorted(calls), ['text, "text", false'] + 2 * ['text, s_turn.voice ? "voice" : "text", true'])


if __name__ == '__main__':
    unittest.main()
