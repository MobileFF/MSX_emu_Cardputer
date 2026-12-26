# MSX1 エミュレータ for M5Stack Cardputer

M5Stack Cardputer(ESP32-S3)で動作する MSX1 エミュレータです。

[MSX_emu_pico2](https://github.com/MobileFF/MSXemu_pico2)(Raspberry Pi Pico 2版)の
エミュレーションコアを移植し、Cardputerの240×135 LCD・内蔵物理キーボード・
microSD・内蔵スピーカーに対応させたものです。

## 概要

Z80 CPU・TMS9918A VDP・AY-3-8910 PSGを搭載した MSX1 をエミュレートします。
高速なC言語によるエミュレーションコアと、周辺機器処理のための柔軟な
MicroPython ロジックを組み合わせています。電源投入からBASIC起動・カートリッジ
実行・キーボード入力まで、PC接続無しに単体で自律動作します。

## 主な特徴

- **高性能エミュレーションコア**: Z80 CPU([superzazu/z80](https://github.com/superzazu/z80))・
  TMS9918A VDP([vrEmuTms9918](https://github.com/visrealm/vrEmuTms9918))・
  AY-3-8910 PSG([emu2149](https://github.com/digital-sound-antiques/emu2149))を
  いずれもC言語で実装。
- **フルスケールダウン表示**: MSXネイティブ 256×192 を Cardputer の 240×135 LCDへ
  ニアレストネイバー縮小。PSRAM非搭載のCardputerでも収まるよう、フレームバッファは
  4bppパレットインデックス形式(24KB)。
- **内蔵物理キーボード対応**: USBキーボード不要、Cardputer内蔵の74HC138マトリクス
  キーボードを直接スキャン。
- **カートリッジ対応**: PLAIN / ASCII-8 / ASCII-16 / KONAMIマッパーに対応(自動判定)。
  32KBを超えるバンク切替カートリッジ(メガロム)は、初回に内蔵フラッシュの
  専用領域(960KB)へ自動コピーし、そこから直接読み出すため、通常の
  カートリッジと同等の速度で動作します。
- **デュアルコア描画**: 画面の描画をもう一方のCPUコアで行い、エミュレーションを
  止めずに毎フレーム描画。
- **ストレージ**: SDカードからのBIOS/カートリッジROM読み込み、ステートセーブ/
  ロード(RAM・VRAM込み)をサポート。
- **起動時ROM選択UI**: `config.txt`にカートリッジ指定が無い場合、SDカード上の
  ROM一覧から選択して起動できます。
- **キーマップのカスタマイズ**: `/sd/msx/keymap.txt`でゲーム用に物理キー配置を
  自由に変更可能。実機上で直接キー割り当てを行う対話的な設定画面も搭載。
- **オーディオ**: 内蔵I2Sスピーカーで PSG のBGM/効果音を再生。`OPT`+`M`で
  ミュート切り替え、`OPT`+`;`/`.`で音量調整(11段階)が可能。
- **一時停止**: `OPT`+`P`で実機のPAUSEキーのように動作を凍結/再開可能。
  一時停止中は画面右上にバッテリー残量(概算)を表示。
- **ビルド不要のプラグアンドプレイ**: 配布済みファームウェア([firmware/](firmware/))
  はアプリケーションコードをフリーズドモジュールとして内蔵しており、書き込み後は
  SDカードを挿して電源を入れるだけで起動します(`mpremote`等の追加操作不要)。

## 制限事項

実機MSXと比較した際の制約です:

- **表示解像度は実機より低くなります**。MSXネイティブ 256×192 の映像を
  Cardputer の 240×135 LCDに合わせてニアレストネイバー縮小して表示するため、
  実機の表示に比べて縮小・間引きされた見た目になります。
- **MSX1のみに対応**しています。MSX2/2+/turboRのエミュレーションはできません。
- **カートリッジROMのみに対応**しています。カセットテープ(CMT)インター
  フェース・フロッピーディスクドライブ(Disk BASIC)・プリンタポート・
  RS-232Cはエミュレートしていません。
- **カートリッジROMは同時に1スロットのみ**利用可能です。
- **ゲーム実行中のカートリッジ交換メニューはありません**。起動時のROM選択の
  みに対応しており、別のゲームで遊ぶには再起動が必要です。
- **PSG(AY-3-8910)のみに対応**しています。MSX-MUSIC/MSX-AUDIO等のFM音源
  拡張はエミュレートしていません。
- **タイミングは実機と完全には一致しません**。本エミュレータは60fpsを目標に
  動作します(実測59.4〜60.0fps)が、実機のVDP(約59.94Hz)と厳密に同期しては
  おらず、処理の重い場面では遅くなる場合があります。
- **内蔵フラッシュの専用領域に置けるメガロムは1本だけ**です。別のメガロムを
  起動すると入れ替わり、そのたびに数秒程度のコピーが入ります。960KBを超える
  メガロムは従来のページキャッシュ方式で動作し、速度が落ちます
  (この方式での実測は約31〜33fps)。
- **KONAMI SCCには対応していません**(マッパー・音源とも)。
- **ジョイスティック等の外部入力デバイスには対応していません**。物理キーボード
  のみでの操作となります(実機のカーソルキー相当の位置にキーマップを
  カスタマイズすることは可能です)。
- **M5Stack Cardputer(無印、74HC138マトリクスキーボードモデル)専用**です。
  Cardputer ADV(TCA8418キーボード)には対応していません。

## クイックスタート

**ビルド不要で今すぐ試す場合**:

1. **ハードウェア**: M5Stack Cardputer実機、microSDカードを用意します。
2. **書き込み**: このリポジトリの [`firmware/firmware_cardputer.bin`](firmware/firmware_cardputer.bin)
   を `esptool` で書き込みます。詳細は [Build Guide](doc/build_guide.md) を
   参照してください。**他のファームウェアが入っていたCardputerでは、先に
   `erase_flash` でフラッシュ全体を消去してください**(内蔵フラッシュの内容は
   すべて消えます)。
3. **セットアップ**: MSX BIOS ROM と任意のカートリッジROMを SD カードの
   `/sd/msx/` に配置します。詳細は [Usage Guide](doc/usage_guide.md) を
   参照してください。
4. **実行**: SDカードを挿して電源投入するだけで自動的に起動します
   (`mpremote`等のツールは不要です)。

ソースからビルドする場合や、Cのコアを変更したい場合は
[Build Guide](doc/build_guide.md) の「ソースからビルドする場合」を
参照してください。

## ドキュメント・インデックス

- [Build Guide](doc/build_guide.md) - ビルド環境の構築とファームウェアのコンパイル方法
- [Usage Guide](doc/usage_guide.md) - SDカードの準備、キー操作、キーマップカスタマイズ
- [Cardputer実機の罠](doc/cardputer_gotchas.md) - 実機デバッグで判明したハードウェア/
  ビルド上の注意点(必読)
- [開発ログ](doc/development_log.md) - 移植過程の実機検証記録・設計判断の根拠

## プロジェクト構造

```text
msx_emu_cardputer/
├── src/msx/                     # C言語ソース(Z80/VDP/PSGコア & MicroPythonラッパー)
├── src/msx_display.c, modmsx_display.c  # 表示blit用Cモジュール(msxdisp)
├── mp/                          # MicroPython コード(起動フロー・メニュー・キーマップ)
├── mp/test/                     # 実機用の確認スクリプト(SDクロックの上限測定)
├── firmware/                    # 配布用ファームウェアイメージ
├── doc/                         # ドキュメント
├── esp32_board_backup/          # MicroPython ESP32ポート用ボード定義のバックアップ
└── README.md                    # 本ファイル
```

## ライセンス

MITライセンス([LICENSE](LICENSE))。同梱の `src/msx/z80/`・`src/msx/tms9918/`・
`src/msx/emu2149/` はそれぞれのディレクトリ内LICENSEファイル(z80・emu2149)
またはソースファイル冒頭のライセンス表記(tms9918)に記載の各ライセンス
(いずれもMIT)に従います。

MSX BIOS ROM等の著作権保護されたファイルは本リポジトリに含まれていません。
各自でご用意ください。

## 謝辞

- エミュレーションコアの実装には、以下の優れたオープンソースライブラリを
  利用させていただいています。ありがとうございます。
  - [superzazu/z80](https://github.com/superzazu/z80) — Z80 CPUコア (MIT License)
  - [visrealm/vrEmuTms9918](https://github.com/visrealm/vrEmuTms9918) — TMS9918A VDPコア (MIT License)
  - [digital-sound-antiques/emu2149](https://github.com/digital-sound-antiques/emu2149) — AY-3-8910 PSGコア (MIT License)
- 本プロジェクトは、同著者による [MSX_emu_pico2](https://github.com/MobileFF/MSXemu_pico2)
  (Raspberry Pi Pico 2版)のエミュレーションコアを移植・発展させたものです。
- MSXに関する情報を発信されているすべての皆様に感謝いたします。
- ソースコードの作成には主に以下のAIエージェントツールを利用しています。
  - Claude Code

以上
