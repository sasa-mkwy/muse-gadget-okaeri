# Changes from the upstream Muse Gadget SDK

This repository modifies [facebookincubator/muse-gadget-sdk](https://github.com/facebookincubator/muse-gadget-sdk)
at commit `463bd2a05380fea4211b0099ad0f70933c108b20`. As the Apache License 2.0
(section 4) asks, here are the files changed or added. Inside the sources,
the changes are marked with `Local:` / `local` comments.

上流 SDK（コミット `463bd2a`）から変更・追加したファイルの一覧です。

## Added (追加)

| File | What |
|---|---|
| `README.md`, `README.ja.md` | This mod's README, in English and Japanese (the upstream one moved to `README.sdk.md`) |
| `CHANGES-okaeri.md` | This list |
| `docs/media/cover.png`, `talk.mp4`, `keypad.mp4` (+ `.jpg` thumbnails) | Cover and demo videos for the README |
| `esp32/avatar/okaeri/muse_pixel.c` | OKAERI's own character, a dog (`MUSE_AVATAR_OKAERI`) |
| `esp32/components/muse/muse_presence.c`, `.h` | "okaeri" (welcome back): BLE presence and the greeting |
| `esp32/components/muse/muse_presence_core.c`, `.h` | Presence logic without ESP-IDF (host-tested) |
| `esp32/components/muse/muse_hidkey.c`, `.h` | BLE HID keypad as buttons (F17 / F18 / F19) |
| `esp32/components/muse/fonts/muse_font_cjk_dotgothic_16.c` | DotGothic16 converted to a 16 px LVGL font |
| `esp32/components/muse/fonts/OFL-DotGothic16.txt` | DotGothic16's license (SIL OFL 1.1) |
| `esp32/tests/muse_presence_core_harness.c`, `test_muse_presence_core.py` | Host tests for the presence logic |
| `esp32/tests/test_muse_own_voice.py`, `test_muse_own_chat.py` | Host tests for Muse's own voice and the separate chat |

## Modified (変更)

| File | What |
|---|---|
| `README.md` → `README.sdk.md` | Upstream README, moved unchanged |
| `esp32/components/muse/CMakeLists.txt` | Builds the added sources, OKAERI's avatar and the DotGothic16 font |
| `esp32/components/muse/Kconfig` | `MUSE_MOD_VERSION`, `MUSE_AVATAR_OKAERI`, `MUSE_CJK_FONT_DOTGOTHIC`, `MUSE_OWN_VOICE`, `MUSE_GADGET_TTS`, `MUSE_GADGET_TTS_DIR`, `MUSE_GADGET_TTS_DEBUG`, `MUSE_PRESENCE_NAME`, `MUSE_PRESENCE_TZ`; live calls move static buffers to PSRAM (upstream #498) |
| `esp32/components/muse/muse_chat_session.cpp`, `muse_chat.h` | Replies spoken in Muse's own voice, or from MP3s prepared on the VM; a set chat that doesn't exist yet is started by the first message; spoken turns the gadget sends itself; whether a turn has speech yet; every turn goes to the set chat |
| `esp32/components/muse/muse_chat_priv.h` | Voice notes from this gadget are named `m5stack_voice_note.wav` and can ask for a voice reply |
| `esp32/components/muse/muse_chat_link.c` | `muse_hatch_turn_audible()` for builds without the voice session |
| `esp32/components/muse/muse_voice.c`, `.h` | Greeting turns; keypad stop / replay; keeping the last reply; telling a tap (call) from a hold (voice note) before recording |
| `esp32/components/muse/muse_voice_call.cpp`, `.h`, `muse_voice_call_core.c`, `.h` | Calls can go to a chosen chat (`chat.thread`, set on the device); buffers in PSRAM (upstream #383); no device class in call admissions (upstream #580) |
| `esp32/components/muse/muse_app.c` | Starting presence and the keypad |
| `esp32/components/muse/muse_ble.c`, `.h` | Commands for presence, the keypad, `spoken`, `chat.thread` and `chat.own` (over BLE, and over serial through the same handler) |
| `esp32/components/muse/muse_input.c`, `.h` | Keypad screen sleep / wake; `gtts.*` debug commands (`MUSE_GADGET_TTS_DEBUG` only) |
| `esp32/components/muse/muse_settings.c`, `.h` | `chat.thread`, separate chat, spoken replies and auto-sleep settings, kept in NVS |
| `esp32/components/muse/muse_settings_ui.c` | Auto-sleep, Separate chat and Voice from VM switches; this mod's version |
| `esp32/components/muse/muse_ui.c` | DotGothic16 captions with Unifont (and accented letters) behind it |
| `esp32/devices/sdkconfig.muse-m5stack-cores3` | Japanese captions, spoken replies, BLE observer / central for presence and the keypad, live calls, no OTA, OKAERI's avatar |
| `esp32/components/muse/muse_ui.c` (avatar clock) | The dog gets a clock that starts over every hour, so it stays smooth after days of uptime |
| `esp32/tests/*`, `esp32/simulator/tests/*` (other files listed by `git diff 463bd2a --stat`) | Test fakes and expectations updated for the above |
