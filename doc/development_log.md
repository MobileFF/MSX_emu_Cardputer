# 開発ログ(実機検証の記録)

このファイルは、[MSX_emu_pico2](https://github.com/MobileFF/MSXemu_pico2)から
M5Stack Cardputerへ移植する過程で行った実機検証の記録です。設計判断の根拠や、
実機でしか分からなかった罠の発見経緯を時系列で残しています。日常的な利用や
ビルドには不要ですが、内部動作を深く理解したい場合や、同様の問題に遭遇した
場合の参考にしてください。恒常的なハードウェアの罠は
[cardputer_gotchas.md](cardputer_gotchas.md)にまとめてあります。

## 設計方針

- **実装方式**: MicroPython(ESP32移植)+ Cモジュールの二層構成(Pico2版と同じ)。
- **表示**: MSXネイティブ 256×192 を Cardputer の 240×135 へ全画面フルスケールダウン。
- **メモリ予算対策**: Pico2版の `framebuf[2][256×192]`(RGB565ダブルバッファ、約192KB)は
  PSRAM非搭載のCardputerには載らないため、パレット番号を4bpp(2px/byte)で単一バッファに
  格納する形式に変更(24KB)、RGB565変換は表示送信時にオンザフライで行う。

## Phase 2 実機検証結果(2026-08-22)

`src/msx/modmsxmemtest.c`(BIOS 32KB+RAM 64KB+VRAM 16KB+4bpp framebuf 24KB = 136KB相当の
静的構造体)をM5STACK_CARDPUTER実機でビルド・起動して検証済み:

- 静的構造体サイズ: 139,264バイト(136KB、計画通り)
- タッチチェックサム: 1020(4バッファ全てが実書き込み可能、最適化で消えていないことを確認)
- **MicroPythonヒープ残量: 255,296バイト(約249KB)、136KB確保後も変化なし**
  (GCヒープ外の静的領域に正しく確保されている)

兄弟プロジェクト(PB-1000、約90〜95KBが実績値)より大幅に余裕があり、
MSXコアのメモリ予算は問題にならないことを確認できた。

**この検証の過程で、このボード自体の重大な起動ハングを発見・修正**(詳細は
[cardputer_gotchas.md](cardputer_gotchas.md)項目4・4.5、
[../memo/hangup_cause_memo.txt](../memo/hangup_cause_memo.txt)参照):
1. Bluetooth/BLEが既定で有効(`boards/sdkconfig.ble`)だとPOR時にROM内RF/PHY
   キャリブレーションで無応答になる → `sdkconfig.no_bt` + `mpconfigboard.h`の
   `MICROPY_PY_BLUETOOTH=0`で解消。
2. 上記だけでは真の電源投入(コールドPOR)専用の別ハングが残る
   (ブートローダーのアプリイメージSHA256検証がフラッシュ電源安定前ぎりぎりで実行される) →
   `CONFIG_BOOTLOADER_SKIP_VALIDATE_ON_POWER_ON=y`
   (`sdkconfig.skip_validate_poweron`)で解消。

両修正とも `esp32_board_backup/M5STACK_CARDPUTER/` に反映済み。

## Phase 3 実機検証結果(2026-08-22)

`msx_core.c`/`msx_core.h`/`modmsx.c`をRP2040依存除去・4bpp framebuf化した後、
`src/msx/micropython_esp32.cmake`でM5STACK_CARDPUTER向けにビルド・実機書き込み・
REPL確認まで実施:

- ビルド: エラー無く1回で成功(app領域 20%の空き)。
- `import msx; msx.init()`: 成功。ヒープ残量 127,872 → 111,488バイト
  (VDP+PSGのヒープ確保 約16.8KB相当、想定通り)。
- `msx.get_framebuf_view()`: 24,576バイト(計画通りの4bpp/24KB)。
- `msx.get_palette565_view()`: 32バイト(16色×RGB565)。
- `msx.reset()` / `msx.is_ready()`: 正常動作(BIOS未ロードのため`is_ready()==False`も
  仕様通り)。

Pico2版からのモジュールAPI変更点:
- 削除: `init_display_hardware`/`setup_display`/`render_to_display*`/`wait_display`/
  `init_hdmi_output`/`send_hdmi_palette`/`render_to_hdmi*`/`clear_hdmi`/
  `boost_peri_clock`/`boost_dma_priority`/`setup_audio_pwm`/`debug_spi_baud`/
  `debug_clocks`/`get_framebuf`(RP2040ハードウェア専用のため)。
- 追加: `get_framebuf_view()`(4bppパレットインデックス、24576バイト)、
  `get_palette565_view()`(16色×RGB565、32バイト)。
- オーディオのリングバッファ生成側(`run_frame()`内)はハードウェア非依存化して
  常時動作するようにした。

## Phase 3 表示blit 実機検証結果(2026-08-22)

`src/msx_display.c`/`src/modmsx_display.c`(`msxdisp`Cモジュール)を新規実装し、
M5STACK_CARDPUTER実機でビルド・書き込み・表示確認まで実施:

- 合成テストパターン(16色パレット・横方向色帯パターン)を`msxdisp.render()`に渡し、
  実機LCDに色帯として正しく表示されることを確認。
- 重要な発見: `mp/st7789_cardputer.py`の`machine.SPI(1,...)`と、`msxdisp`独自の
  ESP-IDF `spi_bus_initialize(SPI2_HOST,...)`は同一の物理SPIペリフェラルを奪い合う。
  先に確保した側の設定(`max_transfer_sz`等)が優先され、後から呼んだ側は
  一見成功したように見えても大きな転送だけが無言で失敗する、という非常に紛らわしい
  症状になった。対策: パネルの初期化は引き続き`st7789_cardputer.py`で行うが、
  その後`machine.SPI`オブジェクトの`.deinit()`を呼んでバスを解放してから
  `msxdisp.setup_display()`を呼ぶ、という手順が必須(詳細は
  [cardputer_gotchas.md](cardputer_gotchas.md)項目4.7参照)。
- Cモジュール側でパネルリセット・初期化シーケンスまで自前実装する案も試したが、
  コマンドバイト列を完全に一致させても原因不明で画面が真っ暗のままだったため放棄。
  Python側の実績ある初期化コードを引き続き使う方針とした。

## Phase 3 キーボード 実機検証結果(2026-08-22)

`mp/cardputer_keyboard.py`(PB-1000版のhd61700依存を除去し、`cardputer_msx_keymap.py`の
`MsxKeyEdgeTracker`を使うよう改造)・`mp/cardputer_msx_keymap.py`(新規、Cardputerの
物理(x,y)グリッド→標準USB HIDスキャンコードのテーブル)・`mp/msx_keymap.py`
(Pico2版の`HID_TO_MSX`テーブルをそのままコピー)を実装し、実機でテスト:

- キー押下→解放のエッジが正しく検出され、対応するMSXキーマトリクス行のビットが
  正しくセット/クリアされることを確認。
- 設計のポイント: `HID_TO_MSX`テーブルは既にUSB HIDモディファイア範囲
  (0xE0-0xE7、Shift/Ctrl/Alt)のエントリを含んでいたため、SHIFT/CTRL/GRAPHの
  特別扱いは不要で、他のキーと同じ`HID_TO_MSX`ルックアップ一本で済んだ
  (モディファイア用のスキャンコードは標準的なUSB HID値(0xE0/0xE1/0xE2)を
  そのまま使用)。
- Pico2版の`apply_hid_report()`(USB HIDレポート=全キー状態のスナップショットを
  毎回受け取る前提で11行全てを作り直す)とは異なり、Cardputerは物理スキャンから
  1キーずつのエッジが来るため、`MsxKeyEdgeTracker`はローカルに11行のマトリクス状態を
  保持し、変化した行だけを`msx.set_key_matrix()`に送る設計にした。

## Phase 3 オーディオ 実機検証結果(2026-08-22)

`src/msx/modmsx.c`に`msx.drain_audio_ring(n)`(PSGリングバッファから最大n個の
int16サンプルを取り出す、ノンブロッキング)を新規追加、`mp/cardputer_audio.py`
(`CardputerAudio`クラス、`machine.I2S`でCardputerのスピーカーへ書き込み)を実装し、
実機でテスト:

- `msx.init()`/`msx.reset()`直後は`msx.run_frame()`が0サンプルしか生成しない
  ことを確認 — これはバグではなく仕様通り: `msx_run_frame()`は
  `if (!msx->bios_loaded) return 0;`でBIOS未ロード時は即座に何もせず返るため。
- `CardputerAudio`クラスの構築・`service()`呼び出し(リング空の状態)はエラー無く
  完了することを確認。
- I2Sハードウェア自体の疎通は、msxのリングバッファとは独立した合成データ
  (440Hzサイン波、0.2秒)を`machine.I2S`で直接送信するテストで確認 —
  実機のスピーカーから音が聞こえることを確認済み
  (`sck=Pin(41) ws=Pin(43) sd=Pin(42)`、22050Hz・16bit・モノラル)。

## Phase 3 SD/BIOS/カートリッジ起動 実機検証結果(2026-08-22)

`mp/msx_sd.py`(microSDマウント・BIOS/カートリッジのゼロコピー読み込み)を実装し、
実機でこのプロジェクト最大のマイルストーンを達成:

- SDカードマウントが最初`timeout waiting for v1 card`で失敗 — 原因は
  `machine.SPI()`コンストラクタに明示的な`baudrate`を渡していたこと。
  これを取り除いたところ即座に解決(詳細は[cardputer_gotchas.md](cardputer_gotchas.md)
  項目4.9参照)。
- `msx.get_bios_view()`+`msx.mark_bios_loaded()`でBIOSをゼロコピー読み込み →
  `msx.cart_alloc()`+`msx.cart_finalize()`で`Hydlide1.rom`(32KB)を読み込み →
  `msx.reset()` → `msx.is_ready()`が`True`を返すことを確認。
- `msxdisp.render()`で実機LCDに描画した結果、"MSX System version 1.0
  Copyright 1983 by Microsoft"という実際のMSX BIOS起動メッセージが正しく
  表示されることを実機で確認。Z80命令実行・VDPテキストモード描画・
  4bppフレームバッファパッキング・256×192→240×135縮小blit・SPI送信という
  移植パイプライン全体が実機で正しく動作していることの決定的な証拠。
- カートリッジへの自動起動も実機で確認できた: 600フレーム(10秒)実行後に
  `msx.debug_get_slot()`で確認したところ`0xD4`(page1・page2=カートリッジスロット)
  — CPUが既にカートリッジ側のコードを実行していることを確認。この状態で
  画面を描画したところ、実機に実際のMSXゲーム(Hydlide1)の画面が表示された。

## Phase 3 統合エントリポイント 実機検証結果(2026-08-22)

`mp/main_cardputer.py`(これまで個別に検証してきた全モジュールを統合)を実装し、
実機で`mpremote run`により単体実行:

- SDマウント→`config.txt`読み込み→BIOS読み込み→表示初期化→`msx.reset()`→
  メインループ(`run_frame()`+`msxdisp.render()`+`kb.poll()`+`audio.service()`)
  という一連の起動シーケンスが、REPL操作無しに単体で自律的に完走することを確認。
- 実機で約29fps(毎フレーム描画+キー入力ポーリング+オーディオサービス込み)を計測。
- 実機でMSX BASIC画面が表示され、物理キーボードで打った文字がそのまま
  画面に反映されることを確認 — エミュレータとして最低限必要な「対話的に
  使える」状態に到達。
- `main_cardputer.py`経由でのカートリッジ自動起動も実機確認できた。実際に
  Hydlide1のBGMが実機のスピーカーから聞こえることを確認 — PSGの音声生成
  パイプライン(`run_frame()`内で生成→リングバッファ→`drain_audio_ring()`
  →I2S)が実際のゲームで動作することの実証。ただし「テンポがやや遅い」との
  フィードバックがあり、下記のFPSプロファイリングに繋がった。

### パフォーマンス・プロファイリング(2026-08-22)

BGMのテンポが遅く感じられた原因を実機で計測:

| 処理 | 1フレームあたりのコスト |
|---|---|
| `msx.run_frame()`のみ | 12.82ms |
| + `msxdisp.render()` | +19.83ms(最大のボトルネック) |
| + `kb.poll()` | +3.63ms |
| + `audio.service()` | +0.30ms(無視できるほど小さい) |

`render()`(256×192→240×135縮小blit+SPI送信)がボトルネックと判明。
SPIクロックを40MHz→80MHzに上げたところ`render()`単体が16.5ms→10.0msに短縮
(60MHzは40MHzと同じ実測値になった — ESP32-S3のSPIクロック分周の都合と推測)。
実機で画面の乱れが無いことを目視確認済み。全体のFPSは約29fps→約29〜36fps
(ゲーム内容により変動)に改善。`LCD_RENDER_BAUD`(80MHz)として反映済み
(`LCD_INIT_BAUD`=40MHzは一度きりのパネル初期化用として維持)。

隔フレーム描画(`RENDER_SKIP=2`)を追加し、実機で画面のちらつきはほぼ気に
ならないレベル・BGMテンポもやや改善することを確認。

## Mega ROM(128KB超)対応 実機検証結果(2026-08-22)

`mp/msx_sd.py`に`load_cart_paged()`/`load_cart_smart()`を追加。Pico2版が
必要としていた「オンボードフラッシュへの事前キャッシュ」(LCD/SDが同一SPI
バスを共有するために必要だった)を省略し、SDカードから直接ページ読み込み
する設計にした(Cardputerは SD/LCDが別バスのため、この簡略化が可能)。実機で
128KBのMega ROM(`NEMESIS.ROM`、KONAMIマッパー)を`main_cardputer.py`経由で
ロード・実機画面にNEMESISの画面が表示されることを確認。動作速度は実際に
大きく低下する(バンク切替のたびにSD読み込みが発生するため)。

### Mega ROM読み込みの回帰(メモリ不足)と部分対応(2026-08-23)

CPU 240MHz化・ROM選択UI・キー設定UIなど、上記2026-08-22時点より後に追加した
機能によるメモリ使用量増加が原因で、NEMESIS.ROMの読み込みが失敗する回帰が
発生していたことを実機で発見(`Cart: ... FAILED`、例外は出ず`msx.load_cart_paged()`
がC側のmalloc失敗により`False`を返すだけなので気づきにくい)。
`esp32.idf_heap_info(esp32.HEAP_DATA)`で実機のCヒープ(MicroPythonのGCヒープとは
別、ESP-IDFの`malloc()`が使う領域)を直接確認したところ、Mega ROM用ページキャッシュ
(4窓×8KB=32KB)を1回の`malloc()`で確保しようとした時点で、最大の連続空きブロックが
約31KB(要求32KBよりわずかに不足)だったことが判明。

対応として2点を実装・実機確認:
- `src/msx/msx_core.h`/`msx_core.c`: `cart_cache[slot]`を1個の32KBブロックから
  4個の独立した8KBブロック(`cart_cache[slot][win]`)に変更。
- `mp/main_cardputer.py`: 生LCDドライバの`machine.SPI`オブジェクトの
  `.deinit()`を、カート読み込みの前に前倒し。

実機検証の結果、Cヒープの空きは改善したが、依然として数百バイト〜1KB程度
不足しており、NEMESIS.ROMの読み込みは失敗したままだった。

### Mega ROM読み込み回帰の根本解決(2026-08-23)

上記の部分対応後も数百バイト〜1KB不足していた原因を、`msx_core.c`に
`heap_caps_get_free_size()`/`heap_caps_get_largest_free_block()`の
デバッグ出力を直接埋め込んで特定。**Python側の`esp32.idf_heap_info()`が
「空き」と報告していたヒープ領域(約35〜39KB)の大部分は、実際には
`malloc()`/`heap_caps_malloc()`からほぼ確保できない領域だった**
(C側で直接計測した結果、グローバルな実際の空き容量は最大でも約44KB・
最大連続ブロックは約31.7KBにとどまることが判明。`MALLOC_CAP_EXEC`を
併用して確保先を誘導する対策やダミー確保による誘導も試したが改善せず、
この約31.7KBが動かせない上限であることを確認)。4窓×8KB=32KBはこの上限を
わずかに超えており、SD/LCDドライバの解放をどれだけ行っても解消しなかった
理由がここにあった。この教訓は[cardputer_gotchas.md](cardputer_gotchas.md)
項目7.6に記録した。

**根本対応**: `msx_core.h`/`msx_core.c`のページキャッシュを、4つの論理
ウィンドウ(0x4000-0xBFFFの各8KB領域)それぞれに専用バッファを持つ方式
から、3個の物理バッファをLRU方式で4ウィンドウ間で共有する方式に変更
(`cart_cache_win_buf`/`cart_cache_buf_page`/`cart_cache_lru`等を新設)。
3×8KB=24KBは前述の上限(約31.7KB)に余裕を持って収まる。4番目のウィンドウ
(通常はKONAMIマッパーの固定バンクであるwindow 0)はアクセス時に遅延フェッチ
(`cart_page_ptr()`内でキャッシュミスを検出しその場で`cart_page_refill()`を
呼ぶ)する設計とした。

実機でNEMESIS.ROM(128KB、KONAMIマッパー)のロード成功・画面表示・
BGM再生・20秒以上のクラッシュなし動作を確認。通常カート(Hydlide1)にも
回帰がないことを確認済み。

**パフォーマンス確認**: Mega ROM用に`RENDER_SKIP`を3→5→10と上げて実機比較
したところ、体感速度・実測FPSともにほぼ変化なし(画面描画はボトルネックでは
ないと判明)であったため、RENDER_SKIPは通常カートと同じ値に統一。実測FPS
(NEMESIS.ROM、安定後): 約31〜33fps(参考: 通常カートのHydlide1は約53〜55fps)。
Mega ROMの重さはキャッシュミス時のページフェッチ自体(3バッファ共有によるLRU
入れ替え)がボトルネックであり、描画の間引きでは緩和できないことが実機計測で
裏付けられた。

## メニュー機能(ROM選択・セーブ/ロード表示) 実機検証結果(2026-08-22)

`mp/cardputer_text.py`(行ストリップ単位でのテキスト描画、`framebuf`使用、
240×135全体で約65KBの一括確保を避ける設計)・`mp/cardputer_menu.py`
(起動時ROM選択・ゲーム中のセーブ/ロード画面表示)を新規実装し、実機確認:

- **起動時ROM選択UI**: config.txtに`cart=`が無い場合、SDカード上の`*.ROM`/`*.rom`
  一覧を表示し、`;`(上)/`.`(下)/`ENTER`(決定)で選べる。物理キーボードの
  生スキャン(`CardputerKeyboard._scan_raw()`)を直接読んでおり、
  `MsxKeyEdgeTracker`/`msx.set_key_matrix()`は経由しない(選択中はまだ
  `msx.reset()`前なので、MSXキーマトリクスに触れる必要が無い設計)。
  なお上下キーの物理位置は当初`,`/`.`にしていたが、実機の生スキャン結果を
  ログ出力して確認したところユーザーの意図と食い違っており、`;`/`.`に修正した
  (印字されたキートップの表記を信用せず実機で検証する、という本プロジェクトの
  一貫した方針がここでも活きた)。
- **セーブ/ロードの画面表示**: `Fn+S`/`Fn+L`で保存/読込した際、画面に
  "SAVED"/"LOADED"のメッセージが表示されることを実機で確認。実装上の要点:
  `msx.run_frame()`は呼ぶたびにMSXの内部フレームバッファ全体をVDPの内容で
  上書きするため、メッセージを書き込んだ直後に`render()`を呼ばずに次の
  ループへ進むと、次の`run_frame()`で即座に消されてしまう。正しい実装は:
  メッセージを書き込んだその場で`msxdisp.render()`を呼んで即座に画面へ送り、
  その後`MESSAGE_FRAMES`回分だけメインループの`render()`呼び出しをスキップする
  (物理LCDは最後に送った内容をそのまま表示し続けるので、内部バッファが
  裏で上書きされても画面上のメッセージは保持される)。
- テキスト描画にはMicroPythonの`framebuf.GS4_HMSB`フォーマットを使用 —
  実機で検証したところ、`msx_core.c`が使っている4bppパック順序
  (高位ニブル=偶数x、低位ニブル=奇数x)と完全に一致することを確認できた
  ため、MSXの実フレームバッファに直接テキストを書き込める。

## パフォーマンス改善(CPU 240MHz化) 実機検証結果(2026-08-22)

ビルド後の実際の`sdkconfig`を確認したところ、`CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_160=y`
となっており、ESP32-S3が対応する240MHzではなく160MHzで動作していたことが
判明(ボード定義`mpconfigboard.cmake`のSDKCONFIG_DEFAULTSにCPU周波数の指定が
無かったため)。MicroPython本体が`boards/sdkconfig.240mhz`という240MHz化用の
設定断片を標準で用意しており、兄弟機種`M5STACK_ATOM`を含む複数のESP32-S3
ボードで既に採用実績がある。`SDKCONFIG_DEFAULTS`に追加し再ビルド。

実機で`machine.freq()`が240000000を返すことを確認後、FPSを計測:

| 設定 | FPS(実機・Hydlide1) |
|---|---|
| CPU 160MHz(従来) | 約29〜43fps |
| CPU 240MHz | 約47〜48fps |

CPU周波数を1.5倍にしたことで、FPSもほぼ比例して向上した(Z80インタプリタの
実行がボトルネックの大部分を占めていたことの裏付け)。

続けて`RENDER_SKIP`(2→3)を試し、約51〜52fpsに向上することを確認。

### RENDER_SKIP再調整・最終値確定(2026-08-23)

通常カートで`RENDER_SKIP`を3→4→5と実機A/Bした結果:

| RENDER_SKIP | FPS(実機・Hydlide1) | 体感 |
|---|---|---|
| 3 | 約51〜52fps | カクつきほぼ気にならない |
| 4 | 約53〜55fps | 3との差がほとんど分からない |
| 5 | 約54〜56fps | 気持ちカクつきを感じるが支障なし |

4→5では伸びが小さくなる一方、体感の粗さは増え始めたため、`RENDER_SKIP=4`を
最終値として採用(通常カート・Mega ROM共通)。

## キーマップのカスタマイズ 実機検証結果(2026-08-23)

Cardputer内蔵キーボードは物理的に小さく、標準の入力レイアウト(`mp/cardputer_msx_keymap.py`
の`BASE_XY`)ではカーソルキーが`Fn`併用(`;`/`,`/`.`/`/`)、スペースが右下隅
という配置になっており、リアルタイム性の高いゲーム操作には不向きという
ユーザーからの指摘を受けて対応。

**仕組み**: `/sd/msx/keymap.txt`(任意ファイル、無ければ従来通りFn併用の
タイピング向けレイアウトのまま)に、Cardputerの物理キー位置(x,y)を
MSX機能名に直接割り当てる行を書くと、そのキーはFn状態に関わらず常時
その機能を送るようになる(`cardputer_msx_keymap.py`の`extra_xy`が
`BASE_XY`/`FN_XY`より優先される)。既存のタイピング用レイアウトは
変更されず、あくまで「追加の直接割り当て」として重ねがけされる方式
(ビルド不要、SDカードのテキストファイル編集のみで即反映)。書式・
NAME一覧は[usage_guide.md](usage_guide.md)を参照。

**デフォルト設定**: カーソルクラスタ(`;`=UP・`,`=LEFT・`.`=DOWN・`/`=RIGHT、
Fn有り無し両方で動作するよう既存のFnレイヤーはそのまま維持)をFn無しでも
直接使えるようにし、カーソルクラスタの隣の`m`キーにSPACE(アクションボタン)
を複製。実機でHydlide1を操作し、カーソルキーの単押しでの移動・`m`キーでの
アクション入力が問題なく動作することを確認済み。

### 実機での対話的キー設定画面(2026-08-23)

SDカードを取り外してPCで`keymap.txt`を編集する手間を省くため、起動時の
ROM選択画面に「[Key Config]」エントリを追加(`cardputer_menu.py::
configure_keymap()`)。選択するとUP/DOWN/LEFT/RIGHT/SPACE/ENTERの一覧が
表示され、割り当てたい機能を選んでENTER→表示される案内に従って
物理キーを押すだけでその場で`keymap.txt`に保存される。

実装時、`f.writelines(lines)`がMicroPythonの`TextIOWrapper`に存在せず
`AttributeError`で例外落ちし、「キーを押しても無反応」に見える不具合が
発生(`mpremote run`をバックグラウンド実行していたため、tracebackが
どこにも表示されず原因特定に時間がかかった — [cardputer_gotchas.md](cardputer_gotchas.md)
項目7.5に記録)。`f.write(''.join(lines))`に置き換えて解消。

## ミュート機能(OPT+M) 実機検証結果(2026-08-23)

`OPT`キーをFnと同様のローカルレイヤーシフト(スキャンコードとして転送
されない)として扱い、`OPT+M`でミュートをトグルする機能を追加
(`cardputer_msx_keymap.py`の`_OPT_POS`/`_MUTE_POS`)。`ALT`キーは別の
物理位置にあるため、キーボードからGRAPH機能へのアクセスは引き続き可能。

**実装上の発見**: 当初`msx.set_audio_volume(0)`でミュートしようとしたが
実機で音が止まらなかった。調査したところ、`audio_volume`はC側
(`modmsx.c`)で設定・取得する関数(`set_audio_volume()`/`get_audio_volume()`)
は実装されているものの、実際の音声経路(リングバッファのproducer/
consumer、`msx_py_run_frame()`/`msx_py_drain_audio_ring()`)ではどこにも
参照・適用されていない、実質デッドコードだった(Pico2版のPWM出力経路向けに
書かれた機能が、Cardputer版のI2Sリングバッファ経路には配線されないまま
残っていた — [cardputer_gotchas.md](cardputer_gotchas.md)項目7.7に記録)。
対応として、C側を直さずPython側(`cardputer_audio.py`)のI2S書き込み直前で
ミュートする方式に変更: `CardputerAudio.set_muted()`でフラグを持ち、
ミュート中は`msx.drain_audio_ring()`で取り出したデータと同じ長さの無音
バッファ(事前確保済み、`bytearray`)を書き込む(リングバッファ自体は
引き続きdrainし続けるので、ミュート解除後にバッファ詰まりが起きない)。

実機でOPT+Mによるミュート/ミュート解除・画面上の"MUTED"/"UNMUTED"表示・
実際にBGMが止まる/再開することを確認済み。

## GitHub公開準備(2026-08-23)

公開前の点検で`esp32_board_backup/M5STACK_CARDPUTER/manifest.py`が誤って
兄弟プロジェクト(PB-1000_emu_cardputer)のmanifest.pyのままだったことが
判明(別ユーザーのローカルパスを含んでいた)。この時点ではフリーズド
モジュールを使わない設計(`mp/*.py`は`mpremote fs cp`でファイルシステムに
配置)にしていたため、`freeze()`呼び出しを削除し、ベースの`include()`のみを
残す形に修正。再ビルドでファームウェアイメージが約90KB縮小(不要なコード
除去分)することを確認。GitHubリポジトリ
(https://github.com/MobileFF/MSX_emu_Cardputer)を初期化しプッシュ、公開完了。

## ビルド不要のプラグアンドプレイ化(2026-08-24)

GitHub公開後、「ビルド無しでセットアップできるようにしたい」との要望を
受け、`mp/`以下の全アプリケーションコードをフリーズドモジュールとして
ファームウェアに焼き込む方式に変更(前節で一旦削除した`freeze()`を、
今度はこのプロジェクト自身の`mp/*.py`向けに正しく復活させた形)。加えて
`mp/entry/main.py`(新規、`import main_cardputer; main_cardputer.run()`
だけの1行ディスパッチャ)を`"main.py"`という文字列そのものをモジュールパス
としてフリーズドし、MicroPythonの`boardctrl_startup()`が起動時に自動実行
する仕組みを利用(PB-1000_emu_cardputerの実績あるパターンを踏襲)。これに
より、書き込み後はSDカードを挿して電源投入するだけで自動的にエミュレータが
起動する、真のプラグアンドプレイが実現した(実機で`msx.is_ready()==True`
を、`mpremote`で一切操作していない状態で確認)。

配布用に`esptool merge_bin`でブートローダー・パーティションテーブル・
アプリイメージを単一の`firmware/firmware_cardputer.bin`にマージし、
オフセット`0x0`への単一書き込みだけで完結するようにした。

**実機検証で発覚した罠**: マージイメージを書き込んで自動起動をテストした
際、「16KB・メガロムは起動するが32KBカートは起動しない」という不可解な
症状が発生。原因は、それ以前のセッションで`mpremote fs cp`によって
ファイルシステムに直接コピーしていた**古いバージョンの`mp/*.py`が
残ったまま**だったこと(MicroPythonはフリーズドモジュールより実ファイル
システム上のファイルを優先するため、新しくフリーズドしたコードではなく
古いファイルシステム上のコードが実行され続けていた)。`uos.remove()`で
これらの古いファイルを削除し、フリーズドモジュールのみのクリーンな状態に
してから再テストしたところ正常動作を確認できた。**教訓**: フリーズド
モジュールへ切り替える際は、それ以前に`fs cp`で配置したファイルが
ファイルシステム上に残っていないか必ず確認すること(`uos.listdir('/')`)。
この教訓は[cardputer_gotchas.md](cardputer_gotchas.md)にも記録した。

同日、**OPT+Pでの一時停止(PAUSE)機能**も追加。実機のPAUSEキーのように、
main_cardputer.pyのメインループで`msx.run_frame()`自体を丸ごとスキップする
ことでCPU/VDP/PSGの状態を完全に凍結する設計(ミュートとは異なり、音声も
含めて全処理を止める)。`kb.poll()`だけは一時停止中も呼び続けることで、
OPT+Pでの再開操作を検知できるようにしている。実機で一時停止/再開の
動作を確認済み。

## MSX_emu_pico2の改善の取り込み(2026-12-22、実機確認 2026-12-26)

移植元のMSX_emu_pico2が移植後(2026-08〜11)に実機で確認した修正のうち、
Cardputerにもそのまま当てはまるものを取り込んだ。いずれもホスト上のテスト
(`msx_core.c`をPCのgccでビルドしBIOS/ROMを実行)で確認済み。以下の各項目の
「未確認」は実装時点の記述で、実機での結果は末尾の「実機確認結果」を参照。

- **日本語キーマトリクスの行1・行2**(`mp/msx_keymap.py`、pico2 2026-09-19):
  `M`が行2のbit0(本来は`:`)に置かれ、`, . /`が1ビットずつずれ、`@`が
  入力できなかった。`'`キー(HID 0x34)は未割り当てで`:`も打てなかった。
  pico2の表と同一にした(JIS配列の位置で割り当て。印字との対応は
  usage_guide.md参照)。
- **1フレームあたりの音声サンプル数**(`msx_core.c`、pico2 2026-11-11):
  走査線ごとに固定2サンプル(384/フレーム)を作っていたが、22050Hzでは
  1/60秒は367.5サンプル。PSGがZ80より約4.5%先に進んでいた。端数を持ち
  越す累算器で正確に22050/60にした(ホストで600フレーム=220500サンプルを
  確認)。あわせてPSGの直流成分を除去(pico2と同じ1次ハイパス)し、I2Sへ
  0中心の信号を送るようにした(ミュート・一時停止の前後でのクリック対策)。
- **VDPのフレームフラグ**(`vrEmuTms9918.c`、pico2 2026-11-30): IEと画面
  表示が両方オンのときしか立たなかった。pico2の修正版と同一のファイルに
  置き換えた。
- **8KB/16KBのROMをスロット全体にミラー**(`msx_core.c`、pico2 2026-11-30):
  前後半が同一の32KBイメージは16KBとして扱う。ホストでZenjiが修正前は
  MSXロゴのまま(PC=0x0038で停止)、修正後はタイトル画面まで進むことを確認。
- **SDドライバ**(`mp/sdcard.py`、pico2 2026-09-06〜10-13+C版ドライバの
  2026-11-12): データトークン待ちの毎回の`sleep_ms(1)`を除去(pico2で
  +17〜19%)、readblocks/writeblocksのリトライ、CMD12後のbusy待ち、
  CMD18の途中でタイムアウトしてもCMD12を送る修正(以前は電源を切るまで
  EIOが続いた)。
- **SDのデータ転送クロック**: `config.txt`の`sd_baud=`で設定可能にした
  (`msx_sd.set_data_baud()`)。既定は従来通り1.32MHz。構築時ではなく
  マウント後に`SDCard.baudrate`を書き換える方式なので、
  cardputer_gotchas.md 4.9の罠には当たらない。安全な上限は
  `mp/test/sweep_sd_baud.py`(pico2から移植)で実機確認すること。
- **Z80の直接読み出し表**(`z80/z80.[ch]`・`msx_core.c`、pico2 2026-11-13):
  Z80が命令やデータを1バイト読むたびに`msx_mem_read()`を関数ポインタ
  経由で呼んでいたのを、8KBページごとのポインタ表(`rmap[8]`)から直接
  読むようにした。表は`msx_rmap_update()`で作り直す(スロット選択の
  書き込み、カート領域への書き込み、メガROMキャッシュのミス、カートの
  読み込み/取り外し、リセット、ステートロード、毎フレーム先頭)。
  cardputer版のメガROMは3つのバッファを4つの窓でLRU共有しているので、
  ある窓の読み込みで別の窓のバッファが追い出されることがある。そのため
  キャッシュミスのたびにも作り直す。表を作るときはフラッシュからの読み
  込みを起こさない(読み込み済みのバッファだけを載せる)。
  ホスト(PC)で、高速化の部分だけを無効にした版と1フレームごとのRAM・
  VRAM・PC・サイクル数・音声のハッシュが一致すること(BIOSのみ、Zenji、
  通常32KB ROM、ASCII8/ASCII16/KONAMIのテスト用メガROMを非ページ・
  ページの両方で)を確認。ホストでの1フレームの処理時間は19〜26%短縮。
- **ASCII16メガROMの窓の再読み込みの誤り**(既存のバグ): 追い出された窓を
  読み直すときに`cart_bank[窓番号]`をそのまま8KBページ番号として使って
  いたが、ASCII16の`cart_bank[0..1]`は16KB単位のバンク番号なので違う
  ページを読んでいた。`cart_win_page()`で正しく換算するようにした。また、
  ステートロードの後にページ単位で読み込んだメガROMの窓が古いページの
  ままだったので、ロード時に全窓を復元したバンクで読み直すようにした。
  テスト用ROM(バンクを切り替えて各バンクを合計するZ80プログラム)で、
  修正前はASCII16のページ読み込み時だけ結果が誤り、修正後は全マッパー
  で期待値と一致することを確認。
- **Mega ROMをフラッシュのカート専用領域から直接読む**(`cart_flash.c`
  新規・`modmsx.c`・`msx_core.c`・`mp/msx_sd.py`・`partitions.csv`、pico2
  2026-11-10のXIP方式の移植): 従来はMega ROMを内蔵FATの`/msxroms/`に
  コピーし、3つの8KBバッファでページキャッシュしていた。キャッシュミスの
  たびにフレームの途中でVFSから8KB読むため、Mega ROMは約31〜33fpsだった。
  パーティション表のvfsの後ろ(4MB設定の空き)に`msxcart`(data,
  subtype 0x40, 0x310000, 960KB)を追加し、ROMをそこへ書いて
  `esp_partition_mmap()`で丸ごとメモリに見せる。C側はこれを「RAMに全体が
  あるカート」と同じ経路で扱う(`msx_load_cart_mapped()`、`cart_paged`は
  false、取り外しで`free()`しない)ので、バンク切り替えはポインタの変更
  だけになり、Z80の直接読み出し表(上記)もそのまま効く。ページキャッシュ
  用の24KBのmallocも不要になる。
  - 配置: ROMはパーティション先頭から(64KB境界なのでそのままmmap)、
    ヘッダ(マジック・サイズ・キー)は最後の4KB。ヘッダを最初に消して最後に
    書くので、途中で止まったコピーを有効と誤認しない。ROM領域は書き込みが
    到達した64KBブロックごとに消去する(1回の呼び出しが長く止まらない)。
  - キーは`パス|サイズ|更新日時`。同じなら2回目以降はコピーしない。置ける
    ROMは1本。入らない・パーティションがない・書き込み失敗のときは従来の
    ページキャッシュに戻る。
  - 既存のパーティションは動かさないので、新しいイメージを書いてもvfsの
    中身は残る。リポジトリの`esp32_board_backup/.../partitions.csv`には
    vfs行がなかったので、あわせて追加した。
  - あわせて、RAM上のカートのバンク番号がROMサイズを超えたときに0xFFを
    返していたのを、ページ方式と同じく折り返す(上位ビットを無視する)
    ようにした(`cart_bank_wrap()`)。実機のカートリッジも上位ビットを
    デコードしない。
  ホスト(PC)で、テスト用メガROM(ASCII8/ASCII16/KONAMI)を「RAM」「ページ
  キャッシュ」「マップ」の3方式で読み込み、1フレームごとのハッシュが3方式
  とも一致すること、ステートの保存・読み込み後も期待値どおりになることを
  確認。`esp_partition_mmap`の部分は実機でしか確かめられないため未確認。
- **画面描画をCPUコア0へ**(`msx_display.c`・`modmsx_display.c`・
  `msx_core.c`・`mp/main_cardputer.py`、pico2の「描画は別コア」の考え方の
  移植): MicroPythonはコア1で動き(`MP_TASK_COREID=1`)、コア0はほぼ空いて
  いた。描画(80MHzで約10ms)をメインループで同期的に行っていたため、
  4フレームに1回しか描いていなかった(`RENDER_SKIP=4`)。
  - `msx_run_frame()`が最後の表示ライン(191)を描き終えた時点で
    `msx_frame_hook`を呼び、`msxdisp`がコア0の描画タスクを起こしてすぐ
    戻る。前の描画が終わっていなければそのフレームは描かない。
  - フレームバッファは二重化していない(Cヒープに24KBの余裕がない)。
    コア1は次のフレームで行0を書き換える前に帰線期間の70ラインを実行する
    ので、上から描く描画がそれに追い越されることは、描画がエミュレー
    ションよりかなり遅くない限り起きない(起きても下端付近が1フレーム
    新しくなるだけ)。パレットはキック時にコピーする。
  - 転送はキュー方式のDMAで、10行ずつの2つのバッファを交互に使う(合計
    9.6KBで従来と同じ)。変換と転送が重なり、転送中にCPUが空転しない。
  - タスクは優先度1(コア0のアイドルタスクの1つ上)。esp_timer・IPC・
    USBなどのシステムタスクが常に優先する。
  - メッセージ表示(SAVEDなど)の間は自動描画を止める。同期の
    `msxdisp.render()`は進行中の自動描画の完了を待ってから描く。
  - `config.txt`の`render_every=`で間引きを指定できる(既定1)。FPSの
    表示に描いた数/飛ばした数を追加した。
  - I2Sへの書き込みはバッファ(約93ms)が埋まるとブロックするので、
    メインループが速くなっても、音声のサンプル数が正確になった(上記)
    ことで、エミュレーションは実時間の60fpsに揃うはず。
  ホストでは`msx_frame_hook`がNULLのとき結果が変わらないことのみ確認。
  描画タスクの動作は実機で確認が必要。

### 実機確認結果(2026-12-26)

- **問題なし**: 画面描画(乱れなし、動きは良好)、Mega ROMの速度(体感で通常
  ROMと遜色なし)、音程・テンポ、キー入力、セーブ/ロード、一時停止、
  8KB/16KB ROMの起動、通常の32KB ROM。
- **フリーズの疑い(再現せず)**: 一部のゲームでフリーズらしき現象があった
  可能性があったが、同じゲームをしばらくプレイしても再発しなかった。接続して
  いたPC側のフリーズとの関連が疑われるが、原因は特定していない。再発したら
  `render_every=2`で描画タスクとの関連を調べる。
- **FPS**: 転送直後(2026-12-25)のコンソール出力で59.4〜60.0fps、描画の
  取りこぼしは899フレームで0(動いていたROMは不明)。Mega ROMでの数値は
  未計測。
- **未確認**: `sd_baud`の上限(`mp/test/sweep_sd_baud.py`)。

### 配布イメージの作り直し(2026-12-26)

コミット`f62f607`のソースから、MicroPython v1.28.0・ESP-IDF v5.5.2で
`firmware/firmware_cardputer.bin`を作り直した(1,639,664バイト、SHA-256
`ec7686035b9f628f3c5c4ffd2f6f146946b6bbe78c5da43e1ce5ae780cdee105`)。
パーティション表に`msxcart`が含まれること、Bluetooth無効・240MHz・
POR検証スキップの設定、今回の変更がバイナリに入っていること、結合前の
各イメージと内容が一致することを確認。

上の「実機確認結果」は、同じソースから別にビルドしたイメージでのもの。
その後、この配布イメージ自体も実機に書き込み(照合一致)、通常ROMとMega ROMの
動作、電源を入れ直しての起動に問題がないことを確認した。書き込んだ実機には
すでに同じパーティション表の版が入っていたため、全消去からの初回起動は
未確認。

## 音量調整(OPT+; / OPT+.)(2026-12-26、実機確認済み)

`OPT`+`;`で上げ、`OPT`+`.`で下げる11段階(0〜10)の音量調整を追加した。
未配線だった`msx.set_audio_volume()`の値を`msx_py_drain_audio_ring()`(I2Sへ
渡す直前)で適用する。最大の10が従来と同じ音量(等倍、既定値)で、1段階
ごとに約3dB下がる。従来より大きくする必要はないため、増幅はしない。
起動時の音量は`config.txt`の`volume_level=`で指定する(Pico 2版の`volume=`は
尺度が違うため別名にした)。ミュート中に音量を変えるとミュートを解除する。

実機で、音量の増減と表示、上限と無音、ミュートの解除、音質に問題がない
ことを確認した。`firmware/firmware_cardputer.bin`は、このとき実機に書き込んだ
イメージに差し替えた(1,640,480バイト、SHA-256
`d0578bdd2f4197a87a5bd1b1f968e906a4b7d7e7cf72fa6276be69acaead9825`)。
