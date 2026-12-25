# Build Guide

## 配布済みファームウェアを使う場合(ビルド不要・推奨)

このリポジトリの [`firmware/firmware_cardputer.bin`](../firmware/firmware_cardputer.bin)
は、このプロジェクトのMicroPythonアプリケーションコード(`mp/`以下)を
フリーズドモジュールとして焼き込み済みの、単体で完結したファームウェア
イメージです。**ビルド環境の構築は不要**で、`esptool` だけで書き込めます。

1. `esptool` をインストールします(`pip install esptool`)。
2. Cardputerをブートローダーモードにします: USBケーブルを一旦抜き、
   **BOOT(G0)ボタンを押しながら再接続**(約2秒)してから離してください。
3. **初めて書き込む場合や、他のファームウェア(M5Stack純正、PB-1000
   エミュレータ等)が入っていた場合**は、先にフラッシュ全体を消去します。
   **内蔵フラッシュの内容はすべて消えます**(SDカードには影響しません)。
   必要なら先に `read_flash` でバックアップしてください:

```bash
python -m esptool --port /dev/ttyACM0 --chip esp32s3 erase_flash
```

   以前のデータが残っていると、内蔵ファイル領域を読み込めず、
   `The filesystem appears to be corrupted.` を繰り返して起動しません。
   このエミュレータの以前の版から更新する場合、消去は不要です。

4. 書き込みます(パーティションテーブル・ブートローダー込みの単一イメージ
   なので、オフセット `0x0` に書き込むだけで完結します):

```bash
python -m esptool --port /dev/ttyACM0 --chip esp32s3 -b 460800 \
  --before default_reset --after hard_reset write_flash \
  0x0 firmware/firmware_cardputer.bin
```

5. 書き込み完了後は**手動での再起動が必要**です。USBを一旦抜き、通常起動
   (BOOTボタンは押さない)で再接続してください。
6. microSDカードにBIOS・カートリッジROMを配置します([Usage Guide](usage_guide.md)
   参照)。**これで完了です** — 次回以降は電源投入だけでエミュレータが
   自動的に起動します(`mpremote`等のツールは不要)。

## ソースからビルドする場合(開発者向け)

Cのコア(`src/`)を変更する場合や、最新のMicroPython/ESP-IDFでビルドし
直したい場合はこちらの手順に従ってください。

### 1. 事前準備

```bash
# MicroPython 本体をチェックアウト
# (配布イメージは v1.28.0 でビルド)
git clone --branch v1.28.0 https://github.com/micropython/micropython.git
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

### 2. ボード定義の配置

`ports/esp32/boards/M5STACK_CARDPUTER/` が MicroPython チェックアウト内に
必要です。このリポジトリの [`esp32_board_backup/M5STACK_CARDPUTER/`](../esp32_board_backup/M5STACK_CARDPUTER/)
をコピーしてください:

```bash
cp -r esp32_board_backup/M5STACK_CARDPUTER micropython/ports/esp32/boards/
```

このボード定義には、Cardputer実機での起動ハング調査で判明した設定
(Bluetooth無効化・コールドPOR時のブートローダー検証スキップ・CPU 240MHz化)
に加え、`mp/`以下のアプリケーションコードをフリーズドモジュールとして
焼き込む設定(`manifest.py`)が反映済みです。詳細は
[cardputer_gotchas.md](cardputer_gotchas.md) と
[development_log.md](development_log.md) を参照してください。

**`manifest.py`内の`_MSX_CARDPUTER_MP`は、このリポジトリをクローンした
実際のパスに書き換えてください**(コミットされている値はビルド時の環境の
パスです)。

### 3. ビルド

```bash
cd micropython/ports/esp32
make BOARD=M5STACK_CARDPUTER \
  USER_C_MODULES="<このリポジトリの絶対パス>/src/msx/micropython_esp32.cmake"
```

兄弟プロジェクトのPB-1000エミュレータも同じボード名`M5STACK_CARDPUTER`を
使いますが、ボード定義の内容は異なります。両方をビルドする場合は、
MicroPythonのチェックアウトを分けてください。

`src/*.c` を編集してもインクリメンタルビルドが変更を拾わないことがあります
(GoogleDrive等のFUSEマウント上で作業している場合のmtime粒度問題)。`mp/*.py`
を編集した場合も、フリーズドモジュールに反映するには再ビルドが必要です。
疑わしい場合はビルドディレクトリを削除してクリーンビルドしてください:

```bash
rm -rf build-M5STACK_CARDPUTER
```

### 4. 書き込み

Cardputerをブートローダーモードにします(前述と同じ手順)。

```bash
cd build-M5STACK_CARDPUTER
python -m esptool --port /dev/ttyACM0 --chip esp32s3 -b 460800 \
  --before default_reset --after hard_reset write_flash "@flash_args"
```

書き込み完了後は手動での再起動が必要です(前述と同じ)。`partitions.csv`を
変更した場合は、`micropython.bin`だけでなくパーティション表も書き込んで
ください。`msxcart`のない古い表のままだと、Mega ROMは低速なページ
キャッシュ方式で動作します。

`machine.bootloader()` をPythonから呼び出してのリブートは避けてください
(実機で正常に戻らなくなり、フルサイクル電源断が必要になった実績があります)。

配布用の単一マージイメージ(`firmware/firmware_cardputer.bin`)を自分で
生成する場合:

```bash
python -m esptool --chip esp32s3 merge_bin \
  --flash_mode dio --flash_freq 80m --flash_size 4MB \
  -o firmware_cardputer.bin \
  0x0 bootloader/bootloader.bin \
  0x8000 partition_table/partition-table.bin \
  0x10000 micropython.bin
```

### 5. 開発中の個別ファイル上書き

`mp/*.py` を1ファイルだけ試したい場合、毎回フルビルドし直さなくても
`mpremote fs cp` でファイルシステムに直接コピーすれば即座に反映されます
(MicroPythonはフリーズドモジュールより実ファイルシステム上のファイルを
優先して読み込むため、これがフリーズド版より優先されます):

```bash
mpremote connect /dev/ttyACM0 fs cp mp/main_cardputer.py :main_cardputer.py
mpremote connect /dev/ttyACM0 run mp/main_cardputer.py
```

**注意**: この方法で上書きしたファイルは、フリーズドモジュールを内蔵した
新しいファームウェアを焼き直しても消えずに残り、優先され続けます。配布用の
クリーンな状態に戻すには、ファイルシステム上のコピーを削除してください:

```bash
mpremote connect /dev/ttyACM0 exec "import uos; uos.remove('main_cardputer.py')"
```

### 6. 動作確認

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
