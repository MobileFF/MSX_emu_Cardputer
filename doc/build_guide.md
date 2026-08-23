# Build Guide

M5Stack Cardputer(ESP32-S3)向けカスタム MicroPython ファームウェアのビルド・
書き込み手順です。このプロジェクトは MicroPython 本体のポート
(`ports/esp32`)にカスタムCモジュール(`msx`)を追加する形でビルドします。

## 1. 事前準備

```bash
# MicroPython 本体をチェックアウト
git clone https://github.com/micropython/micropython.git
git -C micropython submodule update --init lib/berkeley-db-1.xx lib/micropython-lib

# ESP-IDF v5.5.2 をチェックアウト・インストール
git clone --depth 1 --branch v5.5.2 https://github.com/espressif/esp-idf.git
git -C esp-idf submodule update --init --recursive --filter=tree:0
./esp-idf/install.sh esp32s3

# mpy-cross(MicroPythonのクロスコンパイラ)をビルド
make -C micropython/mpy-cross
```

作業セッションごとに ESP-IDF の環境変数を読み込みます:

```bash
source esp-idf/export.sh
```

## 2. ボード定義の配置

`ports/esp32/boards/M5STACK_CARDPUTER/` が MicroPython チェックアウト内に
必要です。このリポジトリの [`esp32_board_backup/M5STACK_CARDPUTER/`](../esp32_board_backup/M5STACK_CARDPUTER/)
をコピーしてください:

```bash
cp -r esp32_board_backup/M5STACK_CARDPUTER micropython/ports/esp32/boards/
```

このボード定義には、Cardputer実機での起動ハング調査で判明した設定
(Bluetooth無効化・コールドPOR時のブートローダー検証スキップ・CPU 240MHz化)が
反映済みです。詳細は [cardputer_gotchas.md](cardputer_gotchas.md) と
[development_log.md](development_log.md) を参照してください。

## 3. ビルド

```bash
cd micropython/ports/esp32
make BOARD=M5STACK_CARDPUTER \
  USER_C_MODULES="<このリポジトリの絶対パス>/src/msx/micropython_esp32.cmake"
```

`src/*.c` を編集してもインクリメンタルビルドが変更を拾わないことがあります
(GoogleDrive等のFUSEマウント上で作業している場合のmtime粒度問題)。疑わしい
場合はビルドディレクトリを削除してクリーンビルドしてください:

```bash
rm -rf build-M5STACK_CARDPUTER
```

## 4. 書き込み

Cardputerをブートローダーモードにします: **USBケーブルを一旦抜き、BOOT(G0)
ボタンを押しながら再接続(約2秒)**してから離してください。

```bash
cd build-M5STACK_CARDPUTER
python -m esptool --port /dev/ttyACM0 --chip esp32s3 -b 460800 \
  --before default_reset --after hard_reset write_flash "@flash_args"
```

書き込み完了後は**手動での再起動が必要**です。USBを一旦抜き、通常起動
(BOOTボタンは押さない)で再接続してください。

`machine.bootloader()` をPythonから呼び出してのリブートは避けてください
(実機で正常に戻らなくなり、フルサイクル電源断が必要になった実績があります)。

## 5. アプリケーションファイルの配置

`mp/` 以下の `.py` ファイルを `mpremote` でデバイスのファイルシステムに
コピーします(このプロジェクトはフリーズドモジュールを使わない設計です):

```bash
cd mp
for f in *.py; do mpremote connect /dev/ttyACM0 fs cp "$f" ":$f"; done
```

`main_cardputer.py` を起動するには:

```bash
mpremote connect /dev/ttyACM0 run main_cardputer.py
```

MicroPythonの`_boot.py`が自動的にファイルシステムをマウント・フォーマットする
ため、初回起動時に特別な準備は不要です。

## 6. 動作確認

```bash
mpremote connect /dev/ttyACM0 exec "print('hello')"
```

BIOS・カートリッジROMをSDカードの `/sd/msx/` に配置した上で(
[usage_guide.md](usage_guide.md) 参照)、BASIC起動またはカートリッジの
タイトル画面が表示されることを確認してください。

## トラブルシューティング

実機特有の罠(SPIバス競合、起動ハング、ヒープ確保の落とし穴など)は
[cardputer_gotchas.md](cardputer_gotchas.md) にまとめてあります。ビルドや
書き込みで原因不明の症状に遭遇したら、まずこのファイルを確認してください。

`mpremote` の接続が不安定な場合(`OSError: [Errno 5] Input/output error`
等)、USBケーブルを一旦抜き差ししてから再試行してください。ChromeOS
Crostini環境等のUSBパススルー越しでは特に発生しやすいことを確認しています。
