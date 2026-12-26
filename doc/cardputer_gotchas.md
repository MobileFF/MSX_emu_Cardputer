# Cardputer移植: 既知の落とし穴(PB-1000_emu_cardputerの実機デバッグ知見)

このプロジェクトは兄弟プロジェクト `M5Stack/PB-1000_emu_cardputer`(同じ Cardputer 実機、
同じ MicroPython+Cモジュール構成)のビルド基盤を土台にしている。そちらの
`doc/cardputer_guide.md` には数ヶ月にわたる実機デバッグの記録があり、**この MSX 移植でも
同じ原因で同じ症状が再発しうる**。詳細調査に入る前に必ずこのリストを確認すること。

## ビルド関連

1. **`ESP_PLATFORM` 未定義による無言のスタブ化(最重要)**: 独自Cモジュールの `.c` ファイルは、
   ESP-IDFの `esp-idf/main` コンポーネントとしてのビルドと、MicroPythonの
   トップレベル `micropython.elf` ターゲット(QSTR抽出等)の**2箇所で別々にコンパイルされる**。
   前者だけが `-DESP_PLATFORM` を自動付与するため、`#ifdef ESP_PLATFORM` で本実装/no-opスタブを
   分岐しているコードは、後者のオブジェクトがリンクで採用されると**エラーも警告も無しに
   スタブのまま動く**。対策として `src/msx/micropython_esp32.cmake` の `msx_lib` INTERFACE
   ターゲットに `target_compile_definitions(msx_lib INTERFACE ESP_PLATFORM)` を無条件で
   付与済み(実装済み)。新しいCモジュールを追加する際もこの原則を忘れないこと。
   検証方法: `strings build-M5STACK_CARDPUTER/micropython.elf | grep '自分の入れた文字列'`、
   または `objdump -d --disassemble=<関数名>` で `entry a1,32 / retw.n` だけ(=スタブ)に
   なっていないか確認する。
2. **GDrive FUSEマウントのmtime粒度問題**: `src/*.c` をGDrive経由で編集しても、
   インクリメンタルビルドが変更を拾わないことがある。疑わしい時は
   `rm -rf build-M5STACK_CARDPUTER` からのクリーンビルドが必要。
3. **ボード定義がGDrive未同期**: `ports/esp32/boards/M5STACK_CARDPUTER/` の実体は
   ローカルMicroPythonチェックアウトにのみ存在し、`esp32_board_backup/` はビルド当時の
   古いバックアップに過ぎない。ビルド環境を新調する際は差分確認/再構築が必要。
4. **Bluetooth無効化(2026-08-21、実機検証で確認・適用済み)**: 本プロジェクトの
   Phase 2実機検証で、ボード既定の `boards/sdkconfig.ble`(`CONFIG_BT_ENABLED=y`等)が
   有効なままだと実機がBOOTモードから正常に起動しない症状を確認した
   (PB-1000側の既知のPORハングと同じ原因と推測)。**対策は2点セットが必要**
   (片方だけでは不十分/ビルド失敗する):
   1. `boards/M5STACK_CARDPUTER/sdkconfig.no_bt`(`CONFIG_BT_ENABLED=n`等)を
      `mpconfigboard.cmake` の `SDKCONFIG_DEFAULTS` に **`boards/sdkconfig.ble` より後**に追加。
   2. `boards/M5STACK_CARDPUTER/mpconfigboard.h` に `#define MICROPY_PY_BLUETOOTH (0)` を追加。
      — `ports/esp32/mpconfigport.h` が `#ifndef MICROPY_PY_BLUETOOTH` で無条件に `1` を
      デフォルト設定しており、(1)だけ適用すると `extmod/nimble/modbluetooth_nimble.c` が
      もう存在しない NimBLE ヘッダ(`host/ble_hs.h` 等)を要求してビルドが
      `fatal error: host/ble_hs.h: No such file or directory` で失敗する。
   両方とも `esp32_board_backup/M5STACK_CARDPUTER/` に反映済み(GDrive側)。
   ローカルMicroPythonチェックアウトを作り直す場合は、この2ファイルの内容を
   必ず復元すること(GDrive未同期になりやすい既知の問題、項目3参照)。

4.5. **コールドPOR専用の別ハング(2026-08-22判明、`sdkconfig.skip_validate_poweron`)**:
   項目4のBluetooth無効化を適用した後も、**真の電源投入(コールドPOR)でのみ**
   起動しない別のハングがあった(RTS/ソフトリセットやBOOTSEL/ダウンロードモードでは
   再現しない — この非対称性が診断の決め手)。JTAG(openocd+gdb)による切り分けで、
   CPUがROM内のRF/PHYキャリブレーション用の無名ブロブ(0x40034000〜0x40048000番地)で
   完全停止していることを確認。根本原因は、ブートローダーがコールドPOR時のみ
   アプリイメージ全体(約1.9MB)を80MHzの連続読み込みでSHA256検証する処理が、
   フラッシュチップ自身の電源/発振器が安定する前ぎりぎりのタイミングで走ってしまうこと。
   `CONFIG_BOOTLOADER_SKIP_VALIDATE_ON_POWER_ON=y`
   (`boards/M5STACK_CARDPUTER/sdkconfig.skip_validate_poweron`、
   `mpconfigboard.cmake`のSDKCONFIG_DEFAULTSに追加済み)で解消。
   **項目4(BT無効化)とこの項目は両方必要**— 片方だけでは別の症状が残る。
   詳細な調査記録は `memo/hangup_cause_memo.txt` を参照。
   症状の見分け方: esptoolでのROM/ダウンロードモード通信は常に正常に成功するのに、
   実際にアプリを起動しようとすると(RTS経由のリセットも含め)無応答・coredumpも
   記録されない、という場合はこの2つ(Bluetooth・POR検証スキップ)を疑うこと。

## 表示(msxdisp)関連

4.7. **`machine.SPI`と独自Cモジュールの`spi_bus_initialize()`はSPI2_HOSTを奪い合う
   (2026-08-22判明)**: `mp/st7789_cardputer.py`が使う`machine.SPI(1, sck=Pin(36),
   mosi=Pin(35))`と、`src/modmsx_display.c`(`msxdisp`モジュール)が独自に呼ぶ
   ESP-IDFの`spi_bus_initialize(SPI2_HOST, ...)`は**同一の物理ペリフェラル
   (SPI2_HOST)を奪い合う**。先に確保した側が勝ち、後から呼んだ側は
   `machine.SPI`なら`OSError: SPI host already in use`で分かりやすく失敗するが、
   Cモジュール側の`spi_bus_initialize()`は`ESP_ERR_INVALID_STATE`を返すだけで、
   これをエラーとして扱わず許容していると**一見成功したように見えてしまう**。
   その状態で`machine.SPI`側が先に確保していた場合、実際のバス設定
   (`max_transfer_sz`等)は`machine.SPI`が決めたものになり、Cモジュール側が
   要求する大きな転送(例: 240×20×2=9600バイトの行バッチ転送)は
   `ESP_ERR_INVALID_ARG`で**無言で失敗する**(CASET/PASET/RAMWR等の小さい
   コマンド転送は同じバスでも成功するため、「setup_displayは成功したのに
   何も表示されない」という非常に分かりにくい症状になる)。
   **対策**: `st7789_cardputer.py`でパネルのリセット・初期化を終えたら、
   その`machine.SPI`オブジェクトの`.deinit()`を呼んでバスを明示的に解放してから
   `msxdisp.setup_display()`を呼ぶこと(`src/modmsx_display.c`のdocstring参照)。
   一度Cモジュール側が`msxdisp.setup_display()`を実行した後は、同じ電源サイクル内で
   `machine.SPI(1, ...)`を再構築しようとすると同様に`OSError`になる
   (Cモジュール側の静的状態はソフトリセットしても電源サイクルしても保持される
   ので、混在させたい場合は明示的な解放/再取得の設計が必要)。
   なお、CモジュールがCS/DC/RSTの初期化シーケンスまで自前で実装する案も試したが、
   コマンドバイト列は`st7789_cardputer.py`と完全に一致させたにも関わらず画面が
   真っ暗のままで、原因を特定できなかった(未解決のまま放棄)。実績があるのは
   あくまで「Python側でリセット・初期化 → `spi.deinit()` → Cモジュールへ引き継ぎ」
   という組み合わせのみ。

4.8. **バックライト(GPIO38)の制御はどこにも実装されていない**: `st7789_cardputer.py`にも
   PB-1000側のコードにもGPIO38(バックライト)を明示的に駆動する処理は無い
   (PB-1000のドキュメントのピン表に記載があるのみ)。実機では明示的に
   `Pin(38, Pin.OUT, value=1)`を呼ばなくても表示できる場合があるが、念のため
   毎回明示的にHIGHへ設定しておくと安全(初期状態が不定な可能性があるため)。

4.9. **microSDの`machine.SPI()`に明示的な`baudrate`を渡すとCMD8がタイムアウトする
   (2026-08-22判明)**: `SPI(2, baudrate=400_000, sck=Pin(40), mosi=Pin(14),
   miso=Pin(39))` のように**SPIオブジェクト構築時に明示的な`baudrate`引数を
   渡すと**、`sdcard.SDCard`の初期化シーケンス(CMD8)が`timeout waiting for
   v1 card`で失敗する(このプロジェクトで実際に発生。同じSDカード・同じ配線・
   同じ実機がPB-1000エミュレータでは問題なくマウントできていたため、
   カード/配線自体の問題ではなくソフトウェア側の問題と判明)。
   **対策**: `SPI(2, sck=Pin(40), mosi=Pin(14), miso=Pin(39))` のように
   `baudrate`引数を渡さず、`sdcard.SDCard(sd_spi, sd_cs)`側にも
   `baudrate`/`restore_baudrate`を渡さない(既定値に任せる)こと。
   `sdcard.py`自身が初期化ハンドシェイク中に`self.spi.init(baudrate=400000,
   polarity=0, phase=0)`を内部で呼ぶため、外側で明示的に渡す必要はそもそも無い。
   PB-1000_emu_cardputerの`main_boot_cardputer.py::mount_sd_cardputer()`も
   同様に引数無しで構築しており、これが実績のある正しい呼び方。

## デバッグ手法

5. **`printf()` ではなく `mp_printf(&mp_plat_print, ...)` を使う**(`py/mpprint.h` を
   include): ESP-IDFの生 `printf()` は、Cardputerのネイティブ USB CDC 経由の
   MicroPython出力とは別経路に向かうことがあり、実機で一切表示されないことがある。
6. **パニック出力が見えない**: Cardputerのコンソールはネイティブ USB CDC のみで、
   ESP-IDFのパニックハンドラのデフォルト出力先(UART0 / USB-Serial-JTAG)とは別経路。
   クラッシュ時にログが一切出ない場合、原因不明のハングではなくパニックである可能性を疑う。
   flash coredump (`CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH`) を使うか、
   MicroPython側から `esp32.Partition.readblocks()` で直接読み出す方法がBOOTボタン操作
   無しで手軽(`esptool.py read_flash` より簡単)。
7. **Cモジュール側でPythonオブジェクト(コールバック等)を静的変数に保持する場合**、
   単なる `static mp_obj_t` ではGCのルートポインタとして認識されず、
   `gc.collect()` のタイミングで回収されてダングリングポインタ化しクラッシュする。
   `MP_REGISTER_ROOT_POINTER(...)` で正式に登録し、`MP_STATE_PORT(...)` 経由でアクセスする
   こと(`machine_pin.c` 等、既存のMicroPythonポートコードの作法に準拠)。
   また、初期化のたびにリストへ「追加」するのではなく「新しい空リストに置き換える」形に
   しないと、再初期化のたびにメモリリークする。

7.5. **MicroPythonのファイルオブジェクトに`writelines()`は無い**(2026-08-23判明):
   CPythonでは当たり前に使える`f.writelines(list_of_lines)`が、MicroPythonの
   `TextIOWrapper`には実装されておらず`AttributeError: 'TextIOWrapper' object
   has no attribute 'writelines'`で例外になる。`mpremote run`でホスト接続を
   早めに切ってバックグラウンド実行させていると、この例外で対話ループが
   静かに終了しているだけなのに「キー入力に反応しない」ように見えて
   紛らわしい(実機は単にPythonプロセスが終了して待機状態になっているだけ)。
   `f.write(''.join(lines))`または`for line in lines: f.write(line)`で代用する。
   反応が無い系の不具合を調べる際は、まずホスト接続を維持したまま(または
   ログファイルへリダイレクトしたまま)再現させ、tracebackが出ていないか
   確認すること。

7.6. **`esp32.idf_heap_info()`(Python)が報告する「空きヒープ」は、C側の
   `malloc()`/`heap_caps_malloc()`が実際に確保できる量と大きく食い違うことがある
   (2026-08-23判明、Mega ROM回帰の根本原因調査で発見)**: この基板(ESP32-S3、
   PSRAM非搭載)では、`esp32.idf_heap_info(esp32.HEAP_DATA)`(実体は
   `MALLOC_CAP_8BIT`でのヒープ領域一覧)が「ある領域に約35〜39KBの空きがある」と
   報告していたにもかかわらず、C側で`heap_caps_get_free_size(MALLOC_CAP_8BIT)`/
   `heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)`を直接呼んで確認すると、
   実際にアロケータが確保に使える量ははるかに少なかった(グローバル空き約44KB・
   最大連続ブロック約31.7KBが実際の上限)。原因は特定できていないが(推測: 複数の
   ヒープ領域が同じ`MALLOC_CAP_8BIT`タグを持ちながら、`malloc()`のデフォルト検索が
   一部の領域を優先的に使い切り、別の「空き」領域にはほぼ手を出さない挙動をしている
   可能性がある)、`MALLOC_CAP_EXEC`を併用して確保先を誘導する対策やダミー確保に
   よる誘導も効果がなかった。**教訓**: 「Python側のヒープ情報で十分空きがあるように
   見える」ことは、C側の実際の`malloc()`成否を保証しない。malloc失敗の原因調査は
   必ずC側に`heap_caps_get_free_size()`/`heap_caps_get_largest_free_block()`の
   デバッグ出力(`mp_printf(&mp_plat_print, ...)`、項目5参照)を仕込んで直接確認する
   こと。この基板では約31.7KBを実質的な「動かせない上限」として設計する必要がある
   (Mega ROMのページキャッシュはこれを踏まえ4窓専有から3バッファLRU共有方式に
   変更した — development_log.md「Mega ROM読み込み回帰の根本解決」参照)。

7.7. **`modmsx.c`の`msx.set_audio_volume()`/`audio_volume`はCardputer版では
   デッドコードだった(2026-08-23判明、2026-12-26解消)**: 関数自体は実装されており値の設定・取得は
   できるが、実際の音声経路(`msx_py_run_frame()`のリングバッファproducer・
   `msx_py_drain_audio_ring()`のconsumer)のどちらもこの変数を一切参照して
   いない。ミュート機能実装時に`set_audio_volume(0)`を呼んでも実機で音が
   止まらず発覚(おそらくPico2版のPWM出力経路向けに書かれた機能が、
   Cardputer版のI2Sリングバッファ経路へ移植される際に配線し忘れられたまま
   残っていた)。`audio_lpf_shift`(ローパスフィルタ)も同様に未検証・
   未配線の疑いがあるため、音声関連のC側APIを使う前に必ず実機で実際に
   効果があるか確認すること。ミュートはC側を直さず、Python側
   (`mp/cardputer_audio.py`)のI2S書き込み直前で実装した(該当APIの
   実装場所を鵜呑みにせず、実際の信号経路の末端で確認・対処するのが
   確実という教訓)。
   **2026-12-26追記**: 音量調整の追加にあわせ、`audio_volume`は
   `msx_py_drain_audio_ring()`で適用するようにした(256=等倍)。
   `audio_lpf_shift`は未配線のまま。

7.8. **フリーズドモジュール化した後、古い`mpremote fs cp`のファイルシステム
   コピーが残っていると、新しいフリーズド版ではなく古いファイルシステム版が
   優先され続ける(2026-08-24判明)**: MicroPythonはインポート時、フリーズド
   モジュールより実ファイルシステム上の同名ファイルを優先する(開発中の
   個別上書きに便利な仕様、[build_guide.md](build_guide.md)参照)。裏を返すと、
   `mp/`をフリーズドモジュール化(プラグアンドプレイ配布用)した後にビルドを
   焼き直しても、**それ以前のセッションで`fs cp`していた古いファイルが
   ファイルシステムに残っていれば、そちらが実行され続ける**。新しいマージ
   イメージを実機テストした際、これが原因で「一部のカートリッジだけ動作が
   おかしい」という紛らわしい症状が出た(実際にはコードの不具合ではなく、
   単に古いコードが動いていただけだった)。フリーズドモジュール化した
   ファームウェアを実機テストする際は、必ず`uos.listdir('/')`で
   ファイルシステム上に想定外の`.py`ファイルが残っていないか確認すること。
   クリーンな配布物として検証したい場合は`uos.remove()`で削除するか、
   `esptool erase_flash`で内蔵フラッシュを完全消去してから書き込むこと。

7.9. **他のファームウェアが入っていた実機に書き込むと、内蔵ファイル領域を
   読めず起動しない(2026-12-25判明)**: vfsの開始位置(0x210000)が同じでも、
   サイズが異なるファームウェア(実例: PB-1000版の約6MBに対し本プロジェクトは
   1MB)のファイルシステムはマウントできない。MicroPythonは先頭セクタが
   空(0xFF)のときしか自動フォーマットしないため、`The filesystem appears to
   be corrupted.`を繰り返して止まる。**対策**: 他のファームウェアからの
   入れ替えでは`esptool erase_flash`で全消去してから書き込む(必要なら先に
   `read_flash`でバックアップする)。本プロジェクトの以前の版からの更新では
   vfsの位置もサイズも同じなので消去は不要。

7.10. **ソフトリセット(Ctrl-D)では再起動できない**: 項目4.7のSPIの状態が
   残り、`SPI host already in use`で止まる。電源の入れ直しか
   `machine.reset()`を使うこと。

## 実機セットアップ(ビルド成功後も見落としやすい)

8. **ROMファイル・設定ファイルの配置忘れ**: ファームウェアが正しくビルド・書き込みできても、
   BIOS/ROM/config が実機のflashまたはSDカードに配置されていなければ動かない
   (症状: PCレジスタがアドレス空間全域を彷徨い続ける=空メモリ実行)。
   MSX版では `/sd/msx/MSX_jp.rom` の配置を必ず確認すること。
9. **表示スケール/オフセットの設定漏れ**: Cardputerの物理LCDは240×135と狭いため、
   他機種向けのデフォルトスケール値をそのまま使うと描画ウィンドウが画面幅を超え、
   「文字が階段状に崩れる」ような分かりにくい症状になる。本プロジェクトは最初から
   256×192→240×135のフルスケールダウンを前提に設計する(`msx_core.c`の4bpp化と
   新規表示blitモジュールの実装、計画書参照)ため、この種の「デフォルト値の想定漏れ」
   は起きにくいはずだが、実装時に念のため注意する。

## ハードウェア仕様(確定情報、そのまま使える)

- LCD (ST7789V2, 240×135): `CS=G37 DC=G34 RST=G33 MOSI=G35 SCK=G36 BL=G38`。
  MISOなし。GRAMオフセット `X=40, Y=53` を CASET/PASET に加算必須。`INVON`(0x21)必須
  (`INVOFF` だと色が反転する)。
- microSD(LCDとは別SPIバス): `CS=G12 MOSI=G14 CLK=G40 MISO=G39`。
  `machine.SPI(2, sck=Pin(40), mosi=Pin(14), miso=Pin(39))` + `Pin(12)`。
- キーボード(無印、74HC138): アドレス `G8/G9/G11`、行入力(プルアップ)
  `G13/G15/G3/G4/G5/G6/G7`。
- I2S(スピーカー、NS4168): `BCLK=G41 SDATA=G42 LRCLK=G43`(LRCLKはマイクCLKと時分割共用)。
- REPL: ネイティブUSB CDC、`mpremote connect /dev/ttyACM0`(外付けUSB-シリアル不要)。

## 参照元

`M5Stack/PB-1000_emu_cardputer/doc/cardputer_guide.md`(全文、詳細な発生経緯・調査過程込み)。
上記で解決に至らなかった/未検証の項目(Cardputer ADV実機未検証、間欠クラッシュの完全解決は
GCルートポインタ修正で概ね解消、等)も含め、行き詰まった際は同ファイルを直接参照すること。
