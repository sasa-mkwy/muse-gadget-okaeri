# Muse-Gadget "OKAERI"

[English](README.md) | **日本語**

![OKAERI の表紙。ドット絵の犬](docs/media/cover.png)

Meta の [Muse Gadget SDK](https://github.com/facebookincubator/muse-gadget-sdk) を改造した、**非公式の自作ファーム**です（M5Stack CoreS3 SE 用）。Meta 公式のものではなく、Meta とは関係がありません。
「おかえり」は、部屋に戻ってきたときに Muse が声をかけてくれる機能の名前から取りました。
上流 SDK の README は [`README.sdk.md`](README.sdk.md) にあります。

## デモ

ボイスメモで話しかけて、声と字幕で返事をもらうところ（約1分半、音が出ます。画像を押すと動画が開きます）

<a href="docs/media/talk.mp4"><img src="docs/media/talk.jpg" width="300" alt="ボイスメモで話しかけて、返事をもらう動画"></a>

表示されているキャラクターは作者のアバターで、このリポジトリには含まれていません。最初の状態では、上の画像の犬が表示されます。
キーパッドで操作する動画は、[3. BLE キーパッド](#3-ble-キーパッドオマケ) にあります。

## 対象

- **M5Stack CoreS3 SE** で動作を確かめています（`tools/muse/board.sh build cores3`）。
- ほかの機種で使う場合は、自己責任でお願いします。
- 土台は上流 SDK のコミット [`463bd2a`](https://github.com/facebookincubator/muse-gadget-sdk/commit/463bd2a05380fea4211b0099ad0f70933c108b20)（2026-11 時点）です。
- **元に戻すには**: 動かなくなったら、公式のファームを焼き直せば戻ります（[web flasher](web-flasher/README.md) など）。

## できること（上流 SDK との違い）

### 1. 返事を声で読み上げる

ボイスメモの返事と、下の「おかえり」を、**Muse の公式の声**で読み上げます。準備はいりません（`CONFIG_MUSE_OWN_VOICE`）。
Muse から声が届かないときや、スピーカーをオフにしているときは、字幕で表示します。

#### 好きな声にする（任意。VM 側の準備が必要）

代わりに、VM 側で作った MP3 で再生することもできます（`CONFIG_MUSE_GADGET_TTS`、CoreS3 のビルドに入っています）。
**最初はオフです。** 設定画面の Sound > Voice from VM か、`>spoken=1` でオンにします（`>spoken=0` でオフ）。
オンの間は、まず用意した MP3 を探し、なければ公式の声で読み上げます。
**音声ファイルは同梱していません。** VM 側で、次の「レシピ」の形に合わせて MP3 を用意してください。
用意ができたらオンにしてください。以前のこのファームから更新した場合も、一度オンにする必要があります。

#### レシピ（VM 側で用意するもの）

置き場所は、VM のユーザーのホームから見た `workspace/gadget-tts/` です（`CONFIG_MUSE_GADGET_TTS_DIR` で変更できます）。

| ファイル | 中身 |
|---|---|
| `<key>.json` | マニフェスト。`{"chunks": N, "files": ["<key>-0.mp3", "<key>-1.mp3", ...]}`。最初に置く |
| `<key>-<n>.mp3` | 返事の音声を、文ごとなどに分けたもの。できたものから置く |

- `<key>` は、返事の本文（UTF-8）を整えてから SHA-256 を取り、その先頭 16 桁（16 進、小文字）にします。
  - 整え方: CRLF を LF にし、前後の空白（ASCII の空白と全角スペース U+3000）を取り除く。
- どのファイルも、一時ファイルに書いてから名前を変えて置いてください（書きかけを読まれないように）。
- MP3 のサンプリングレートは問いません（本体で変換します）。最大 48 個まで。
- 本体は、声で話しかけたターンの返事が来ると、マニフェストを最大 30 秒待ち、見つからなければ公式の声で読み上げます。
  それもできなければ字幕だけにして、Muse に「【M5Stack】声が届きませんでした：（返事の書き出し）」と送ります。
- 本体は Home Link の `GET /fs/raw/<path>` で読みます（ガジェットの権限では VM に書き込めないため、作る側は VM 上のプログラムになります）。
- 音声合成エンジンは自由です。作者は Irodori-TTS を使っています。
- このファームが送るボイスメモは、ファイル名が `m5stack_voice_note.wav` になります（上流は `voice_note.wav`）。VM 側で、スマホからのボイスメモと見分けるのに使えます。
- 開発用に、シリアルから VM のファイルを読む `gtts.*` コマンドがあります。`CONFIG_MUSE_GADGET_TTS_DEBUG` を有効にしたときだけ入ります（既定はオフ）。人に渡すファームでは、オフのままにしてください。

### 2. 「おかえり」（在室センサー）

家の Wi-Fi につながっている間、近くの Android スマホが出す BLE の信号（Google のサービスデータ `0xFCF1`）の強さを見ます。
2 時間以上いなかったあとで部屋に戻ってくると、Muse に一言送り、Muse の返事を声で読み上げます。

- 端末の ID やアドレスは保存しません（アドレスは 1 分ほどで変わる、誰とも結びつかないものです）。
- 声をかけるのは直近 24 時間で 3 回まで、2 時から 7 時までは声をかけません。
  - 時刻は `CONFIG_MUSE_PRESENCE_TZ`（既定は日本時間 `JST-9`）で数えます。`>presence.tz=`（`JST-9` のような POSIX の TZ 文字列）でも変えられます（再起動後に反映）。NTP で時計が合うまでは、この時間帯の確認はしません。
- Muse に送る文面: 「【M5Stack】在室センサー：<名前>が部屋に戻ってきました（約N時間ぶり）」
  - `<名前>` は `>presence.name=` か、ビルド時の `CONFIG_MUSE_PRESENCE_NAME` で変えられます。空なら「持ち主」。
- **電波の強さのしきい値は、作者の部屋に合わせた値です。**
  `esp32/components/muse/muse_presence_core.h` の `MUSE_PC_STRONG_DBM`（-72）と `MUSE_PC_NEAR_DBM`（-80）を、自分の部屋で測って調整してください。
  `>presence.log=1` で、毎回の強さがログに出ます。

#### 設定（シリアルコンソールから、行頭に `>` を付けて送る）

```
>presence.home=自分の家のWi-FiのSSID
>presence.name=呼んでほしい名前
>presence=1
>presence
```

- どれも本体の NVS に保存されます。ファームには入りません。
- `>presence.greet` で、すぐに挨拶を試せます（`presence=1` で、家の Wi-Fi につながっているときだけ送られます）。
- `presence=0` にすると、送る前の挨拶も取り消されます。

### 3. BLE キーパッド（オマケ）

市販の BLE キーパッドを、本体のボタンの代わりに使えます。MK321BT（3 キー）で確かめています。
キーパッド側で、3 つのキーに F17・F18・F19 を割り当ててください。

キーパッドで話しかけ、返事を声で聞き、音量を変え、もう一度再生するところ（約2分。画像を押すと動画が開きます）:

https://github.com/user-attachments/assets/2b0448a3-6dd3-4478-82d0-0e627804ad2d

| キー | 短く押す | 長押し |
|---|---|---|
| F17 | 画面を消す／点ける | 0.5 秒くらい: 通話をかける／切る。もっと長く（1 秒くらい〜）: 押している間ボイスメモ |
| F18 | 返事を止める | 最後の返事をもう一度再生 |
| F19 | 音量 +10 | 押している間、音量 -10 ずつ（10 まで） |

- 画面が消えているとき、F18・F19 を短く押すと画面が点くだけ、長押しすると点いてそのまま長押しの動作をします。
- MK321BT の場合、設定ツールの出力モードは「継続」にしてください（「一次」だと長押しが効きません）。
- ペアリング: キーパッドをペアリングモードにして `>keys.pair`。解除は `>keys.forget`、状態は `>keys`。
- 再接続は、家の Wi-Fi（`presence.home`）につながっている間だけ行います。
- **安全のための決まり**: キーパッドは、ボンド（鍵の保存）に対応したものだけ使えます。
  ペアリングは `>keys.pair` の間だけ受け付け、それ以外のときに来た再ペアリングの要求は断ります。
  キーパッドの鍵が消えてつながらなくなったら、`>keys.forget` のあと `>keys.pair` でやり直してください。
  - 理由: F17 の長押しは録音して Muse に送る操作なので、同じアドレスを名乗る別の機器が、キーパッドの代わりに入り込めないようにしています。
  - キーパッドは暗号の鍵の確認（パスキー）をしない「Just Works」でペアリングします。ペアリングの瞬間に近くで盗み見る攻撃までは防げないので、ペアリングは自宅で行ってください。
- `>keys.scan` とペアリング中は、近くで聞こえたキーボード類のアドレスと名前をシリアルログに出します（外へは送りません）。

### 4. 日本語の字幕

字幕の日本語を、Fontworks の [DotGothic16](https://github.com/fontworks-fonts/DotGothic16) で表示します（`CONFIG_MUSE_CJK_FONT_DOTGOTHIC`）。
DotGothic16 にない字は、上流 SDK の Unifont で表示します。

### 5. リアルタイム通話と、ガジェット用のチャット

リアルタイム通話（上流 SDK の試験機能 `CONFIG_MUSE_REALTIME_VOICE`）を**オン**にしています。

- 話すボタンを短く押すと Muse と通話、もう一度押すと終了です。長押しは、これまでどおりボイスメモです。
- 通話が使えるかどうかは、アカウントと国によります。日本では 2026 年 12 月から使えています。

本体から話したこと（ボイスメモ、文字、通話）を、アカウントのメインのチャットではなく、決めたチャットにまとめられます。
設定画面の **Separate chat** をオンにすると、次に話しかけたときに、このガジェット専用の新しいチャットができます。オフにするとメインのチャットに戻り、もう一度オンにすると同じチャットに戻ります（`>chat.own=1` / `>chat.own=0` でも切り替えられます）。
すでにあるチャットを使いたいときは、シリアルから `>chat.thread=<チャットのUUID>` を送ると、本体の NVS に保存します。空にすると、メインのチャットに戻ります
（以前の名前 `call.thread` でも設定できます）。UUID はファームに入りません。
チャットを削除した場合は、次に話しかけたときに作り直されます。

通話中のキーパッド:
- F18 の短押しで、話している途中の返事を止められます。
- F18 の長押し（もう一度再生）が通話中に効くのは、押している間だけ話す形の通話（上流では M5Stack StopWatch）だけです。
  CoreS3 の通話はハンズフリーなので、通話中は効きません。

### 6. 画面の自動オフの切り替え

設定画面のいちばん上のスイッチで、画面をつけたままにするか、自動で消すかを選べます。

### 7. 無線での自動更新はしない

無線での更新を切っています（`CONFIG_HOMEHUB_OTA_ENABLED=n`）。公式のファームで上書きされないようにするためです。更新は USB で行ってください。

## アバター

OKAERI にはオリジナルのキャラクターがいます。首輪におうちの形の札をつけて、家で帰りを待っている犬です。
[`esp32/avatar/okaeri/muse_pixel.c`](esp32/avatar/okaeri/muse_pixel.c) が描いていて、この改造版のほかの部分と同じ Apache License 2.0 です。
2 分間なにもしないと、居眠りします（画面がついたままの場合）。

- **上流 SDK の標準アバターに戻す**: `esp32/devices/sdkconfig.muse-m5stack-cores3` で `CONFIG_MUSE_AVATAR_OKAERI=n` にしてビルドします
  （前にビルドしたことがあれば、先に `esp32/build-muse-m5stack-cores3/sdkconfig` を消してください）。このキャラクターは Meta のもので、Apache License の対象外のため、配布用の完成品ファームには入れていません。
- **自分のアバターにする**: 上流 SDK の手順（[`esp32/tools/muse/AVATAR_RECIPE.md`](esp32/tools/muse/AVATAR_RECIPE.md)、`tools/muse/avatar.py`）で、
  `esp32/components/muse/avatar/` に入れてください。犬より優先して使われます。

## M5Burner から入れる

1. M5Burner で OKAERI を探してダウンロードし、CoreS3 SE に書き込みます。**本体の設定（Wi-Fi やペアリング）は消えます**。ファイルがフラッシュの先頭からまるごと上書きするためです。
2. [gadgets.muse.ai](https://gadgets.muse.ai/settings/sdk-tokens) で、自分の SDK トークンを取得します（[規約](https://gadgets.muse.ai/sdk-terms)も読んでください）。
3. シリアルターミナルで本体の USB シリアルを 115200 baud で開き、`>sdk_token=mgst_...` を一度だけ送ります。行末の改行は LF か CR+LF にしてください（CR だけでは受け付けません）。`@sdk_token ok` と返事が来て再起動します。
4. Muse アプリで Developer mode をオンにしてから、Settings > Devices でガジェット（`MuseGadget-XXXXXX`）を追加します。本体に **Press button** と出たら、60 秒以内に電源ボタンを短く押してください。アプリで次に進めるようになります。

**公式のファームに戻すには**、M5Burner で M5Stack の「Muse-Gadget For CoreS3」を書き込んでください。

## ビルドと書き込み

上流 SDK と同じです（[`esp32/README.md`](esp32/README.md)）。

```
cd esp32
tools/muse/board.sh build cores3
tools/muse/board.sh flash cores3
```

- SDK トークンは、各自で [gadgets.muse.ai](https://gadgets.muse.ai/settings/sdk-tokens) から取得し、[Gadget SDK の規約](https://gadgets.muse.ai/sdk-terms)も読んでください。このリポジトリにも、配布用の完成品ファームにも入っていません。
- トークンを入れずに作ったファームには、USB シリアル（115200 baud）から `>sdk_token=mgst_...` を一度だけ送ります。`@sdk_token ok` と返事が来て再起動したら、Muse アプリの Settings > Devices（先に Developer mode をオン）から追加してください。
- 書き込みで NVS（Wi-Fi やペアリングの情報）は消えません。`erase-flash` をすると消えます。

## 変更したファイル

上流 SDK から変えたファイルと、加えたファイルの一覧は [`CHANGES-okaeri.md`](CHANGES-okaeri.md) にあります。
変更した箇所には、ソース中に `Local:` / `local` と書いたコメントを付けています。

## ライセンス

- 上流 SDK と同じく、[Apache License 2.0](LICENSE) です。著作権表示は上流のものを残しています。
- 上流 SDK に含まれる他者のファイルのライセンスは、[`README.sdk.md`](README.sdk.md#license) のとおりです。
- 加えたフォント: DotGothic16（Copyright 2020 The DotGothic16 Project Authors）は SIL Open Font License 1.1 です。
  全文は [`esp32/components/muse/fonts/OFL-DotGothic16.txt`](esp32/components/muse/fonts/OFL-DotGothic16.txt) にあります。
  `lv_font_conv` で 16 px のビットマップに変換したものを同梱しています。
- 「Muse」は Meta の名称です。このリポジトリは Meta とは関係がありません。
