"""
Cardputer版: SDカードのデータ転送クロック(config.txt の sd_baud=)を
安全に引き上げられる上限を探す開発用スクリプト。

MSX_emu_pico2 の mp/test/sweep_sd_baud.py(2026-10-13、pico2では
4→12MHzで約2.4倍、12MHzで頭打ち)をCardputer向けに移植したもの。

重要: スループットが出ている(エラーなく完了する)ことと、データが壊れて
いないことは別問題。マージナルな速度では「バイト数は正しく読めたことに
なっているが中身が壊れている」ケースがある(sdcard.py はCRCを検査しない)
ため、各クロックで必ず次の2段階を行う:
    1. 同一ブロック範囲を複数回読み直し、基準(sdcard.py既定の1.32MHz)で
       読んだ内容とバイト完全一致するか検証。
    2. 一致した場合のみ、スループットを計測。
不一致/OSErrorが出た時点でそのクロックをNGとし、スイープを打ち切る
(それより高い値は試さない)。

書き込みは一切行わない(読み込みのみ)ので、SDカードの中身を壊すリスク
はない。

使い方(エミュレータが自動起動している場合は、先にCtrl-Cで止めておく):
    mpremote run mp/test/sweep_sd_baud.py

SPI()/SDCard()の構築時にはクロックを渡さない(doc/cardputer_gotchas.md
4.9: 構築時に渡すとCMD8がタイムアウトする)。初期化後に SDCard.baudrate
を書き換える方式で、本番の msx_sd.set_data_baud() と同じ経路を使う。

注意: ここでの検証は「カード初期化後」の読み込みのみ。安全と出た値を
config.txt の sd_baud= に設定した後は、必ず電源再投入からの通常起動
(ROM読み込み・メガロムのフラッシュへのコピーを含む)で最終確認すること。
上限ぎりぎりではなく、OKだった最大値より1〜2段低い値を推奨。
"""

import time
import machine
import sdcard

SD_SPI_ID   = 2
SD_SCK_PIN  = 40
SD_MOSI_PIN = 14
SD_MISO_PIN = 39
SD_CS_PIN   = 12

BASELINE_BAUD = 1_320_000   # sdcard.py の既定値(従来の実効値)
CANDIDATE_BAUDS = [
    BASELINE_BAUD,
    4_000_000,
    8_000_000,
    10_000_000,
    12_000_000,
    16_000_000,
    20_000_000,
]

VERIFY_BLOCKS = 16          # 整合性チェックに使うブロック数 (8KB)
VERIFY_REPEATS = 3          # 同一クロックで何回読み直して一致確認するか
PERF_CALLS = 128            # スループット計測の呼び出し回数
BLOCKS_PER_CALL = 8         # 実運用と同じ4KBチャンク (= 512 x 8)
START_BLOCK = 20000         # ファイルシステム管理領域を踏まない位置


def mount_raw_sd():
    spi = machine.SPI(SD_SPI_ID, sck=machine.Pin(SD_SCK_PIN),
                      mosi=machine.Pin(SD_MOSI_PIN),
                      miso=machine.Pin(SD_MISO_PIN))
    cs = machine.Pin(SD_CS_PIN, machine.Pin.OUT, value=1)
    return sdcard.SDCard(spi, cs)


def read_region(sd, start_block, nblocks):
    buf = bytearray(nblocks * 512)
    sd.readblocks(start_block, buf)
    return buf


def measure_throughput(sd, start_block, perf_calls):
    buf = bytearray(BLOCKS_PER_CALL * 512)
    t0 = time.ticks_ms()
    for i in range(perf_calls):
        sd.readblocks(start_block + i * BLOCKS_PER_CALL, buf)
    elapsed = time.ticks_diff(time.ticks_ms(), t0)
    total_bytes = perf_calls * BLOCKS_PER_CALL * 512
    kbps = (total_bytes / 1024) / (elapsed / 1000) if elapsed > 0 else float('inf')
    return elapsed, kbps


def sweep(sd, start_block=START_BLOCK):
    print("=== SD data baud sweep (Cardputer) ===")
    print("candidates:", CANDIDATE_BAUDS)
    print()

    sd.baudrate = BASELINE_BAUD
    ref = read_region(sd, start_block, VERIFY_BLOCKS)
    print("[baseline {} Hz] captured {} bytes".format(BASELINE_BAUD, len(ref)))
    print()

    last_good = None
    for baud in CANDIDATE_BAUDS:
        sd.baudrate = baud
        ok = True
        err = None
        for attempt in range(VERIFY_REPEATS):
            try:
                got = read_region(sd, start_block, VERIFY_BLOCKS)
            except OSError as e:
                ok = False
                err = "OSError: {}".format(e)
                break
            if got != ref:
                ok = False
                err = "data mismatch on attempt {}".format(attempt)
                break

        if not ok:
            print("[{} Hz] NG -- {}".format(baud, err))
            print()
            print("=== stopping sweep: last known-good = {} Hz ===".format(last_good))
            break

        try:
            elapsed, kbps = measure_throughput(sd, start_block, PERF_CALLS)
        except OSError as e:
            print("[{} Hz] verify OK, but throughput run failed: {}".format(baud, e))
            print()
            print("=== stopping sweep: last known-good = {} Hz ===".format(last_good))
            break

        print("[{} Hz] OK -- verify x{} passed, throughput {:.1f} KB/s ({} ms)".format(
            baud, VERIFY_REPEATS, kbps, elapsed))
        last_good = baud

    sd.baudrate = BASELINE_BAUD

    print()
    print("=== summary ===")
    print("highest verified-safe sd_baud in this sweep: {} Hz".format(last_good))
    print("Set e.g. sd_baud=<one step below that> in /sd/msx/config.txt,")
    print("then confirm with a cold power-cycle boot.")


def main():
    sd = mount_raw_sd()
    print("SD sectors: {} (~{} MB)".format(sd.sectors, sd.sectors // 2048))
    print()
    sweep(sd)


main()
