# Muse-Gadget "OKAERI"

**English** | [日本語](README.ja.md)

![OKAERI cover: a pixel-art dog](docs/media/cover.png)

An **unofficial** mod of Meta's [Muse Gadget SDK](https://github.com/facebookincubator/muse-gadget-sdk)
for the **M5Stack CoreS3 SE**: spoken replies, an "okaeri" (welcome back)
greeting when you come back to your room, and a BLE keypad as extra buttons.
It is not made or endorsed by Meta and has no affiliation with Meta.
*Okaeri* (おかえり) is what you say in Japanese to someone who has just come home.
The upstream SDK's README is in [`README.sdk.md`](README.sdk.md).

## Demo

Leaving voice notes and getting replies in speech and captions (in Japanese, about 1.5 min, with sound)

https://github.com/user-attachments/assets/c36842de-3989-4567-801e-72b4c6d8fc24

The character on screen is the author's avatar; it isn't in this repository. Out of the box you get the dog in the picture above, and you can [swap it for your own Muse's avatar](#use-your-own-muses-avatar).
A video of the keypad in use is in [3. BLE keypad](#3-ble-keypad-extra).

## Target

- Tested on the **M5Stack CoreS3 SE** (`tools/muse/board.sh build cores3`).
- On other boards, use it at your own risk.
- Based on upstream SDK commit [`463bd2a`](https://github.com/facebookincubator/muse-gadget-sdk/commit/463bd2a05380fea4211b0099ad0f70933c108b20) (November 2026).
- **To go back**: if something stops working, flash the official firmware again (with the [web flasher](web-flasher/README.md), for example).

## What it adds (differences from the upstream SDK)

### 1. Spoken replies

Replies to voice notes, and the greeting below, are spoken in **Muse's own voice**, with nothing to prepare (`CONFIG_MUSE_OWN_VOICE`).
If Muse gives no speech, or the speaker is off, replies are shown as captions.

#### A voice of your own (optional, needs a helper on the VM)

Replies can be played from MP3s prepared on the VM instead (`CONFIG_MUSE_GADGET_TTS`, built in on the CoreS3).
**It's off until you turn it on**: Settings > Sound > Voice from VM, or `>spoken=1` (`>spoken=0` turns it off).
While on, the board looks for your MP3s first, and uses Muse's own voice when there are none.
**No audio is included.** Prepare the MP3s on the VM in the shape the recipe below describes, then turn it on.
If you used an earlier build of this mod, turn it on once after updating.

#### Recipe (what the VM side provides)

The folder is `workspace/gadget-tts/`, relative to the VM user's home (change it with `CONFIG_MUSE_GADGET_TTS_DIR`).

| File | Contents |
|---|---|
| `<key>.json` | The manifest: `{"chunks": N, "files": ["<key>-0.mp3", "<key>-1.mp3", ...]}`. Put it there first |
| `<key>-<n>.mp3` | The reply's audio, split (by sentence, for example). Put each one there as it's ready |

- `<key>` is the first 16 hex digits (lowercase) of the SHA-256 of the reply's text (UTF-8), after normalizing it:
  CRLF becomes LF, and surrounding whitespace (ASCII whitespace and the ideographic space U+3000) is trimmed.
- Write every file under a temporary name, then rename it into place, so a half-written file is never read.
- Any MP3 sample rate works (the board resamples). Up to 48 parts.
- When a reply to a spoken turn arrives, the board waits up to 30 seconds for the manifest, then speaks in Muse's own voice.
  If that fails too, it shows the reply as captions and tells Muse 「【M5Stack】声が届きませんでした：…」 ("no voice reached the gadget: <reply start>").
- The board reads the files with Home Link's `GET /fs/raw/<path>`. Gadget credentials can't write to the VM, so the producer is a program on the VM.
- Any TTS engine will do. The author uses Irodori-TTS.
- Voice notes from this firmware are named `m5stack_voice_note.wav` (upstream: `voice_note.wav`), so the VM can tell them from the phone's.
- For development, `gtts.*` serial commands can read files on the VM. They are built only with `CONFIG_MUSE_GADGET_TTS_DEBUG` (off by default). Leave it off in firmware you give to others.

### 2. "Okaeri" (presence)

While the gadget is on the home Wi-Fi, it listens to the BLE signal strength of nearby Android phones (Google's service data `0xFCF1`).
When you come back to the room after being away for 2 hours or more, it sends Muse a short note and speaks Muse's reply.

- No device IDs or addresses are kept (the addresses change about every minute and identify nobody).
- At most 3 greetings in any 24 hours, and none between 2:00 and 7:00.
  - The hours are counted in `CONFIG_MUSE_PRESENCE_TZ` (default: Japan time, `JST-9`), or in the zone set with `>presence.tz=` (a POSIX TZ string such as `PST8PDT,M3.2.0,M11.1.0`, used after a restart). Until NTP sets the clock, they aren't checked.
- The note sent to Muse (in Japanese): 「【M5Stack】在室センサー：<name>が部屋に戻ってきました（約N時間ぶり）」 ("presence sensor: <name> is back in the room, after about N hours").
  - Set `<name>` with `>presence.name=`, or in the build with `CONFIG_MUSE_PRESENCE_NAME`. Empty means 「持ち主」 ("the owner").
- **The signal thresholds are tuned for the author's room.**
  Measure your own room and adjust `MUSE_PC_STRONG_DBM` (-72) and `MUSE_PC_NEAR_DBM` (-80) in `esp32/components/muse/muse_presence_core.h`.
  `>presence.log=1` logs the strength of every round.

#### Setup (over the serial console, each line starting with `>`)

```
>presence.home=YOUR_HOME_WIFI_SSID
>presence.name=YOUR_NAME
>presence=1
>presence
```

- These are stored in the board's NVS, not in the firmware.
- `>presence.greet` tries a greeting right away (sent only with `presence=1` and on the home Wi-Fi).
- `presence=0` also cancels a greeting not yet sent.

### 3. BLE keypad (extra)

An off-the-shelf BLE keypad can stand in for the board's buttons. Tested with the MK321BT (3 keys).
Set the keypad's three keys to F17, F18 and F19.

Talking with the keypad, hearing the reply, changing the volume and playing the reply again (about 2 min; click the image to open the video):

https://github.com/user-attachments/assets/5f7716c6-fa13-41d1-8219-3440c059f591

| Key | Tap | Hold |
|---|---|---|
| F17 | Screen off / on | About half a second: call Muse, or hang up. Longer (about 1 s): a voice note while held |
| F18 | Stop the reply | Play the last reply again |
| F19 | Volume +10 | Volume -10 repeatedly while held (down to 10) |

- With the screen off, an F18 / F19 tap only turns it on; held, it turns the screen on and does its hold action.
- On the MK321BT, set the output mode in its configuration tool to 「継続」 (continuous). With 「一次」 (one-shot), holds don't work.
- Pairing: put the keypad in pairing mode and send `>keys.pair`. `>keys.forget` removes it; `>keys` shows its state.
- It reconnects only while the board is on the home Wi-Fi (`presence.home`).
- **Safety rules**: only keypads that keep a bond (stored keys) can be used.
  Pairing is accepted only during `>keys.pair`; a request to pair again at any other time is refused.
  If the keypad lost its keys and can't connect, send `>keys.forget`, then `>keys.pair`.
  - Why: holding F17 records and sends to Muse, so another device using the keypad's address must not be able to take its place.
  - The keypad pairs with "Just Works" (no passkey check). That can't stop an eavesdropper at the moment of pairing, so pair at home.
- During `>keys.scan` and pairing, the addresses and names of nearby keyboards heard are written to the serial log (never sent anywhere).

### 4. Japanese captions

Japanese in captions is drawn with Fontworks' [DotGothic16](https://github.com/fontworks-fonts/DotGothic16) (`CONFIG_MUSE_CJK_FONT_DOTGOTHIC`).
Characters DotGothic16 lacks fall back to the upstream SDK's Unifont.

### 5. Live calls, and one chat for the gadget

Live calls (the upstream SDK's experimental `CONFIG_MUSE_REALTIME_VOICE`) are **on**.

- Tap the talk button to call Muse, and press again to hang up. Holding it still records a voice note.
- Whether calls work depends on your account and country. They have worked in Japan since December 2026.

Everything you say to the gadget (voice notes, typed text, calls) can go to a chat of its own instead of the account's main chat.
Turn on **Separate chat** in Settings: the gadget starts a new chat the next time you talk to it. Turn it off to go back to the main chat; turning it on again returns to the same chat (`>chat.own=1` / `>chat.own=0` do the same).
To use a chat you already have, send `>chat.thread=<chat UUID>` over serial, which stores it in the board's NVS; empty goes back to the main chat.
If the chat is deleted, the next message starts it again.
(`call.thread`, the name in earlier builds, still works.) The UUID is never in the firmware.

The keypad during calls:
- An F18 tap stops a reply mid-way.
- An F18 hold (play again) works during a call only in push-to-talk calls (the M5Stack StopWatch upstream).
  CoreS3 calls are hands-free, so it doesn't work during them.

### 6. Auto-sleep switch

A switch at the top of Settings keeps the screen on, or lets it turn off by itself again.

### 7. No over-the-air updates

Updates over the air are off (`CONFIG_HOMEHUB_OTA_ENABLED=n`), so an official image never replaces this mod. Update over USB.

### 8. Your own Muse's avatar on screen

You start with the dog. Your Muse can draw itself to take the dog's place (a feature of the upstream SDK; it needs a build on your computer).
See [Use your own Muse's avatar](#use-your-own-muses-avatar).

## Avatar

OKAERI has a character of its own: a little dog with a house-shaped tag on its collar, waiting at home for you.
It's drawn by [`esp32/avatar/okaeri/muse_pixel.c`](esp32/avatar/okaeri/muse_pixel.c) and is under the Apache License 2.0, like the rest of this mod.
After 2 minutes with nothing happening it dozes off (if the screen stays on).

- **The upstream SDK's default avatar**: build with `CONFIG_MUSE_AVATAR_OKAERI=n` in `esp32/devices/sdkconfig.muse-m5stack-cores3`
  (delete `esp32/build-muse-m5stack-cores3/sdkconfig` first if you have built before). That character is Meta's and isn't covered by the Apache License, so it isn't in the ready-made firmware.

### Use your own Muse's avatar

You don't swap an image file: Muse writes the code that draws the avatar (`muse_pixel.c`), and you flash a firmware built with it.
So you need this repository's source and a build setup, even if you installed from M5Burner.

What you need:

- The source (`git clone https://github.com/sasa-mkwy/muse-gadget-okaeri.git`)
- ESP-IDF, a C compiler, and Python 3 with `pyserial` and `pillow`
- macOS or Linux (`avatar.py` doesn't run on Windows as is; with WSL, the board's USB has to be attached to WSL)

Steps:

1. Have the board on Wi-Fi and added in the Muse app.
2. Connect it to your computer over USB, and close any other serial terminal.
3. In a terminal with ESP-IDF set up, run:

   ```
   cd esp32
   python3 tools/muse/avatar.py
   ```

   It asks your Muse for the avatar, checks what comes back, then builds and flashes the firmware. Wi-Fi and pairing are kept.
4. To change something, say what:

   ```
   python3 tools/muse/avatar.py --edit "make the ears bigger and the eyes green"
   ```

- The avatar is saved as `esp32/components/muse/avatar/muse_pixel.c` and used before the dog. Git ignores it.
- **To go back to the dog**: delete that file (or move it elsewhere to keep it), then [build and flash](#build-and-flash).
- More detail, and how to do it by hand: [`esp32/tools/muse/AVATAR_RECIPE.md`](esp32/tools/muse/AVATAR_RECIPE.md)

## Install from M5Burner

1. Open [OKAERI on M5Burner](https://burner.m5stack.com/RDG5P6), or find OKAERI in the app, and burn it to the CoreS3 SE. **This erases the board's settings** (Wi-Fi, pairing), as the file covers the whole start of the flash.
2. Get your own SDK token at [gadgets.muse.ai](https://gadgets.muse.ai/settings/sdk-tokens) (read the [terms](https://gadgets.muse.ai/sdk-terms)).
3. Open the board's USB serial port at 115200 baud in any serial terminal and send `>sdk_token=mgst_...` once, ending the line with LF or CR+LF (CR alone isn't accepted). It answers `@sdk_token ok` and restarts.
4. In the Muse app, turn on Developer mode, then add the gadget (`MuseGadget-XXXXXX`) in Settings > Devices. When the board says **Press button**, give its power button a short press within 60 seconds; then the app lets you go on.

**To go back** to the official firmware, burn M5Stack's "Muse-Gadget For CoreS3" from M5Burner.

## Build and flash

As in the upstream SDK ([`esp32/README.md`](esp32/README.md)):

```
cd esp32
tools/muse/board.sh build cores3
tools/muse/board.sh flash cores3
```

- Get your own SDK token at [gadgets.muse.ai](https://gadgets.muse.ai/settings/sdk-tokens), and read the [Gadget SDK terms](https://gadgets.muse.ai/sdk-terms). None is in this repository or in the ready-made firmware.
- A build without a token takes it over USB serial (115200 baud): send `>sdk_token=mgst_...` once. The board answers `@sdk_token ok` and restarts. Then add it in the Muse app: Settings > Devices (turn on Developer mode first).
- Flashing keeps NVS (Wi-Fi and pairing). `erase-flash` clears it.

## Changed files

The files changed or added from the upstream SDK are listed in [`CHANGES-okaeri.md`](CHANGES-okaeri.md).
In the sources, the changes carry `Local:` / `local` comments.

## License

- [Apache License 2.0](LICENSE), as the upstream SDK. Upstream copyright notices are kept.
- Third-party files in the upstream SDK keep their licenses, as listed in [`README.sdk.md`](README.sdk.md#license).
- Added font: DotGothic16 (Copyright 2020 The DotGothic16 Project Authors), SIL Open Font License 1.1.
  The full text is in [`esp32/components/muse/fonts/OFL-DotGothic16.txt`](esp32/components/muse/fonts/OFL-DotGothic16.txt).
  A 16 px bitmap converted with `lv_font_conv` is included.
- "Muse" is Meta's name. This repository has no affiliation with Meta.
