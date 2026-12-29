# xbx-a01-plus-fw-patch

**[English](README.md)** | **日本語 (Japanese)**

**XREAL xbx a01+**（`helen_pro` / `P1012010`）の MCU ファームウェア向けオフラインパッチビルダー、macOS IOKit USB-HID フラッシャー、および 120Hz シフト診断ツールです。

**Linux / Windows 向け移植フラッシャー**：[PORTABLE.md](PORTABLE.md)（英語）にビルド方法と利用上の注意を記載しています。

- **ベースパッチ（`make patch`, v2）**：**ホスト側アプリ不要**で、**Mac・iPhone Pro の両方で挿し直すたびに「手ブレ補正（Follow Stabilization）」と「AI-HDR」が自動で有効**になります。
- **オプション：端切れ抑制＆ちらつき低減パッチ（`make patch-xonly` / `make patch-sync1px`）**：
  - **デッドゾーン＋ソフトウォール（`--follow-preset deadzone`）**：`±28px` 内は純正と完全同一の応答（着座時の揺れゼロ）を保ちつつ、外側で滑らかに戻りを強めて `X: ±64px / Y: ±44px` で画面の大きな端切れを防ぎます。
  - **高デューティ 94% 連続点灯（`--no-bfi`）**：手ブレ補正 ON 時に 1%〜31% の低残光 BFI ストロボへ切り替わるのを抑止し、純正の 94% 連続点灯（Mode 0/1・14段階輝度）を維持します。
  - **クリーン横 X 軸 1px 手ブレ補正（`--shift-mode x-only`）**：縦シフト（`Y=0` / `PX8618=0`）を固定しつつ、横 1px シフトを Dirty-check（無変化フレームは I2C 書き込みゼロ）で駆動し、縦由来のちらつき・ブレを完全に解消します。
  - **左右同期 1px 縦＋横シフト（`--shift-mode sync-1px`）**：実験的モード。左右目の Y 座標を完全同期＋Dirty-check した 1px 縦横補正に加え、`CMD 0x0097` によるライブ A/B 検証モード（`0..6`）を搭載しています。

> [!CAUTION]
> **MCU ファームウェアの書き換えには端末が起動不能（文鎮化）になるリスクが伴います。**
> 本リポジトリは非公式のリバースエンジニアリングによる実験的ツールであり、一切の保証はありません。完全に自己責任でご利用ください。
> 書き込み中（約25〜30秒）は絶対に USB-C ケーブルを抜かないでください。
> XREAL の純正バイナリは本リポジトリに含まれていません。パッチ適用前に対象ストック FW（`19.1.01.125_20260624`）のサイズ・MD5・CRC-32・元命令バイト列を厳密検証するため、別バージョンの FW には適用されません。

---

## 解決する問題（リバースエンジニアリングと実機解析の知見）

純正 MCU ファームウェア（`19.1.01.125_20260624`）の逆アセンブルと 120Hz ライブ計測により、以下の挙動が判明しました：

1. **手ブレ補正（`FollowStabilization` / `0x2000DE11`）は揮発性 RAM のみで管理**されており、Flash 保存処理が存在しません。
2. **AI-HDR（`DynamicRange = 3`）自体は Flash（`0x5B3BE`, magic `0xBEEF`）に保存される仕組みがあるのに、手ブレ補正処理側が毎回 `0 (SDR)` で潰しています**：
   - OSD で手ブレ補正を ON にする処理（`0x28176`）が無条件で `save_hdr_nv(0)`（`0x2354A`）を呼び、Flash `0x5B3BE` を SDR で上書きしてしまいます。
   - さらに手ブレ補正の ON（`0x22E26`）・OFF（`0x22E7A`）・フォールバック（`0x23022`, `0x23088`, `0x230FA`）でも RAM `0x2000DE0F = 0` で上書きしています。
   - 一方で、PX8618 PQ ドライバ（`0x22B6A`）および OLED ドライバ（`0x2F078`：`stab == 1 && (dr == 3 || dr == 5)` のとき明示的に `lut_mode = 4` を選択）は **手ブレ補正 ON ＋ AI-HDR 併用をネイティブサポート済み** です。
3. **頭を動かしたときの大きな画面端切れ**：
   - 純正のシフト上限は `X: ±1920px / Y: ±100px`、追従復帰ゲインも非常に緩やか（`k0 = 0.0005`, `k2 = 0.486` yaw）なため、少し頭を振るだけで画面の端が大きく切れて戻るまで時間がかかります。
4. **手ブレ補正 ON 時のちらつき・微振動（120Hz `ZDF0` 実測＋軸別 A/B 切り分け結果）**：
   - 純正では手ブレ補正 ON 時に SeeYA OLED を 94% 連続点灯（`0x3C96C`）から 1%〜31% の BFI ストロボ（`0x3C030`）へ切り替えます。
   - さらに左右ディスプレイの工場キャリブレーション差により縦シフト値が常に 1px ずれており（`R_Y = L_Y + 1`）、SeeYA OLED（2px 単位の縦シフト `0x9102/0x9103`）と PX8618（奇数ライン `-1px` 補正 `0xF1140008`）が左右逆位相で毎秒約 40 回切り替わり、静止中も毎秒 120 回 I2C 書き込みを連打しています。
   - 実機での軸別ライブ切り分けにより、**横 X 軸の 1px シフト（`0x9100/0x9101`）は完全にちらつきゼロ** である一方、縦 Y 軸のシフト（SeeYA 2px 単位＋PX8618 1px 補間）がちらつき・上下カクつきの主因であることが確認されました。

---

## 対応環境

| 項目 | 条件 |
|---|---|
| 対象機器 | **XREAL xbx a01+**（`P1012010` / コードネーム `helen_pro`） |
| USB ID | VID `0x3318` / Kernel PID `0x0442` / Boot PID `0x0441` |
| 対象ストック MCU FW | **`19.1.01.125_20260624`**（190,520 B / MD5 `71fae50e9030ff2ac4b9f6191e937951`） |
| 書き込み用ホスト OS | macOS（Apple Silicon / Intel、Clang + IOKit + Python 3） |
| 動作確認済み映像ホスト | Mac（1080p@120Hz）、iPhone Pro（USB-C DP Alt Mode：初回60Hz → `dp_mode=6` で120Hz切替） |

---

## パッチ適用後の挙動

| シーン | 挙動 |
|---|---|
| **Mac 接続時**（1080p@120Hz） | 挿すだけで自動的に `dp_mode=6`（手ブレ補正 ON）＋ AI-HDR ON に移行します。 |
| **iPhone Pro 接続時**（USB-C DP） | 初回リンク（60Hz / `dp_mode=0`）直後に自動で `dp_mode=6`（120Hz手ブレ補正用EDID）へ切替 → 120Hzリンク成立し **手ブレ補正 ON ＋ AI-HDR ON** になります。 |
| **60Hz専用ホスト接続時** | 1回だけ `dp_mode=6` を試行後、純正の `0x230A4` フォールバックにより AI-HDR を維持したまま通常60Hzへ自動復帰します（1回限りフラグ `0x2000DE16` により再試行ループしません）。 |
| **OSD で手動 OFF にしたとき** | 手ブレ補正を OFF にしても AI-HDR は落ちず、抜き差しするまで勝手に再 ON になりません。 |
| **3D（3840×1080）/ HDR10（`5`）** | `width == 1920`・`dp_mode == 0`・`DE0F != 5` のガードにより干渉しません。HDR10 から OSD で手ブレ補正を ON にした場合のみ Flash を AI-HDR（`3`）へ降格保存します。 |
| **書き込み初回のみ** | 純正 FW 操作時に Flash `0x5B3BE` へ `0 (SDR)` が書き込まれていた場合、パッチ適用後の **初回だけ** OSD で AI-HDR を 1 回 ON にしてください。以後は抜き差ししても永続保持されます。 |

---

## クイックスタート（macOS）

### 1. macOS IOKit ツールをビルド

```bash
make all
```

接続中のグラスを読み取り専用で確認します：

```bash
./build/xbx_mcu_flasher --probe
```

対象機・対象バージョンであれば以下のように表示されます：

```text
[PROBE] Device is in KERNEL mode (0x3318:0x0442)
  READ-DEVICE  (0x00DF): "P1012010"
  READ-MCU     (0x0026): "19.1.01.125_20260624"
  READ-DP      (0x0016): "001C"
  READ-OSD     (0x00E1): "OSD.V0013"
```

### 2. 公式ストック MCU イメージを取得＆検証

```bash
make fetch
```

XREAL の公開 OTA API から `19.1.01.125_20260624` を `fw/mcu_stock.bin` へ取得し、サイズ・MD5・CRC-32 を検証します。

### 3. パッチ済みバイナリをオフライン生成＆逆アセンブル検証

用途に合わせていずれかのターゲットを実行します（いずれも元命令バイト列検証・CRC-32 検証・LLVM `objdump` による Thumb-2 / VFP 逆アセンブル検証を自動実行します）：

| Make ターゲット | オプション | 出力ファイル | `READ-MCU` | 内容 |
|---|---|---|---|---|
| `make patch` | *(ベース v2)* | `build/mcu_patched.bin` | `...20260630` | 自動手ブレ補正 ON ＋ AI-HDR 永続保持のみ（追従・BFI は純正そのまま）。 |
| `make patch-xonly` | `--follow-preset deadzone --no-bfi --shift-mode x-only` | `build/mcu_patched_deadzone_nobfi_xonly.bin` | `...20260640` | **推奨・ちらつきゼロ構成**：端切れ抑制（`±28px` 純正デッドゾーン＋`X: ±64px` ソフトウォール）、94% 連続点灯、Dirty-check 付き横 1px 手ブレ補正（`Y=0`, `PX8618=0` 固定）。 |
| `make patch-sync1px` | `--follow-preset deadzone --no-bfi --shift-mode sync-1px` | `build/mcu_patched_deadzone_nobfi_sync1px.bin` | `...20260639` | 実験版：左右同期＋Dirty-check 付き 1px 縦横シフト＋`CMD 0x0097` ライブ検証モード（`0..6`）。 |

どのターゲットでも同時に `build/mcu_stage0_noop.bin`（**Stage 0 プローブ**：コード変更ゼロ・バージョン末尾 `...20260625` のみ・CRC-32 `0x76C8CED6`）が生成されます。

### 4. 読み取り専用ドライラン確認

```bash
./build/xbx_mcu_flasher --dry-run build/mcu_stage0_noop.bin
```

### 5. 推奨：2段階フラッシュ手順

まずコード変更ゼロの **Stage 0** を焼き、ブートローダの CRC 受理と再起動を安全に確認します：

```bash
./build/xbx_mcu_flasher --flash build/mcu_stage0_noop.bin
```

映像出力と `READ-MCU = 19.1.01.125_20260625` を確認できたら、好みのパッチ版を書き込みます：

```bash
# ベース v2（純正手ブレ補正＋AI-HDR 永続保持）:
./build/xbx_mcu_flasher --flash build/mcu_patched.bin

# または ちらつきゼロ横 1px＋端切れ抑制＋94% 連続点灯版:
./build/xbx_mcu_flasher --flash build/mcu_patched_deadzone_nobfi_xonly.bin
```

約 26 秒で自動再起動し、`READ-MCU` のバージョン一致まで自動検証されます。

### 6. 純正ストック FW への書き戻し（いつでも可能）

```bash
./build/xbx_mcu_flasher --restore
```

（※Kernel モード `0x0442` からでも、Bootloader モード `0x0441` から直接でも復旧可能です。）

---

## 120Hz シフト計測＆ライブ切替ツール（`xbx_shift_diag`）

`build/xbx_shift_diag` は MCU 内蔵コマンド `CMD 0x0096`（`GET_SHIFT_DEBUG`）/ `CMD 0x0097`（`SET_SHIFT_DEBUG`）を使い、フラッシュ書き込みなしで 120Hz の生シフト波形計測や一時停止ができます：

```bash
# 2秒間 120Hz の "ZDF0" シフト波形（HID Interface 2）を取得して自動再開
./build/xbx_shift_diag 2.0

# 手ブレ補正 ON モードのまま毎フレームシフト更新だけ一時停止／再開
./build/xbx_shift_diag --pause
./build/xbx_shift_diag --resume
```

`sync-1px`（`...20260639`）書き込み時は `--mode <0..6>` で約 5ms で動作を切り替えられます（抜き差しで Mode 0 に戻ります）：

- `0`：左右同期＋Dirty-check 付き 1px 縦横シフト（PX8618＋SeeYA 同フレーム）
- `1`：シフト更新一時停止＋120Hz `ZDF0` テレメトリ送信
- `2`：PX8618 を 1 フレーム先行（SeeYA 1 フレーム遅延）
- `3`：SeeYA を 1 フレーム先行（PX8618 1 フレーム遅延）
- `4`：PX8618 単独 1px 縦シフトテスト（`SeeYA Y = 0` 固定）＋横 1px
- `5`：横 X 軸 1px のみ（`Y = 0`, `PX8618 = 0` 固定）
- `6`：同期 1px 縦横シフト＋VBLANK 直後タイミング書き込み（`0x20000524 = 8.13 ms`）

---

## 技術詳細

### コンテナ構造と CRC-32

- ペイロードはファイルオフセット `0x40` から始まり、Cortex-M4F 仮想アドレス `0x0000F000` に配置されます（`file_offset = VA - 0xEFC0`）。
- 先頭 64B ヘッダ：
  - `0x00..0x03`: `headerCrc`（u32 LE）— `file[8 : 8 + fwLength]` に対する非反転 CRC-32（`poly=0xF4ACFB13`, `init=0`, `xorout=0`）
  - `0x04..0x07`: `fwLength`（`190,512 = fileSize - 8`）
  - `0x08..0x0B`: `projectCode`（`0x00001900`）
  - `0x0C..0x0F`: `fwType`（`1` = MCU）
- `0x0441` ブートローダには RSA/ECDSA 等の署名検証はなく、`MCU-FINISH` で上記 CRC-32 の整合性検証のみが行われます。

### ベースパッチ一覧（122 バイト・常時適用）

`0x22FD8..0x2303D` と `0x2303E..0x230A3` は完全に同一内容のクローン関数（`0x2303E` の呼び出し元は `0x2D228` の 1 箇所のみ）です。`0x2303E` に `b.w 0x22FD8`（4B）を置くことで、ベクタテーブルや `.data` 展開テーブルを一切動かさずに **`0x23042..0x230A3`（98バイト）** の実行可能領域を確保しています。

| VA | 元コード | パッチ後 | 役割 |
|---|---|---|---|
| `0x2303E` | 重複フォールバック関数 | `b.w 0x22FD8` + 98B cave | クローン関数を集約し、98B のコードケーブを確保。 |
| `0x22ED2` | `strb r0,[r4]; strb r0,[r1]` | `bl 0x23042` (`cave_init_de0f`) | Flash `0x5B3BE` 未設定時の起動デフォルトを `DE0F = 3 (AI-HDR)` に設定。 |
| `0x28180` | `bl 0x2354a` (`save_hdr_nv(0)`) | `bl 0x2304a` (`cave_fix_hdr_on_stab`) | OSD 手ブレ補正 ON 時、AI-HDR(`3`)/SDR(`0`) は保持し、HDR10(`5`) のみ AI-HDR(`3`) へ降格保存。 |
| `0x22E26` | `strb r1, [r0]` (`DE0F = 0`) | `nop` | 手ブレ補正 ON 時の RAM `DE0F` 消去を無効化。 |
| `0x22E7A` | `movw r1, #0xde0f` | `movw r1, #0xde15` | 手ブレ補正 OFF 時の `DE0F` 消去を回避（共有合流先 `0x22E8E` を維持）。 |
| `0x23022` | `strb r6, [r0]` (`DE0F = 0`) | `nop` | フォールバック `0x22FD8`（`0x2303E` 共有）での `DE0F` 消去を無効化。 |
| `0x230FA` | `strb r4, [r0]` (`DE0F = 0`) | `nop` | 非 120Hz フォールバック `0x230A4` での `DE0F` 消去を無効化。 |
| `0x2D320` | `bl 0x23116` | `bl 0x23062` (`cave_on_display_active`) | State 3 突入時に `0x23116` を実行後、未使用 `.bss` パディング `0x2000DE16 == 0`・`DE0F != 5`・`DE11 == 0`・`width == 1920`・`dp_mode == 0` なら `DE16 = 1` を立てて `0x234F0(1)` を 1 回だけ発行。 |
| `0x1A87A` | `"24"` | `"30"` / `"39"` / `"40"` | `READ-MCU` 応答バージョン末尾を識別変更。 |

### オプションパッチ一覧

| オプション | 対象 VA | 役割 |
|---|---|---|
| `--follow-preset deadzone` | `0x12870..0x1287F`, `0x1D810`, `0x1D822`, `0x1D854..0x1D895`, `0x1D8BA..0x1D8BF`, `0x1D910`, `0x317E8..0x317EF` | 出力クランプを `X: ±64px / Y: ±44px` に縮小。`±28px`（`0.011490 rad`）内は純正そのまま（`k0 = 0.0005, k2 = 0.486`、着座揺れなし）、外側では `(|err| - dz) * 2.5`（上限 `0.5`）のソフトウォール復帰を適用（Roll 軸 `r0 == 2` は無変更）。 |
| `--no-bfi` | `0x2F080`, `0x2F096` | OLED 駆動モード切替（`0x2F078`）内の `bl 0x22ac6` を `movs r0, #0; nop` に置換し、手ブレ補正中も 94% 連続点灯（Mode 0/1, `0x3C96C`）を維持。 |
| `--shift-mode x-only` | `0x2FD34..0x2FD63`, `0x30182..0x30261` | 120Hz シフト書き込み部をインプレース置換し、横 1px シフト（`Y=0`, `PX8618=0`）＋未使用 `.bss`（`0x20015154`）による Dirty-check を実装。ON/OFF・スリープ復帰時（`0x2FD32`）にキャッシュと `PX8618(0/1, 0)` を自動リセット。 |
| `--shift-mode sync-1px` | `0x1EFD8`, `0x1EFE4`, `0x2FD34..0x2FD63`, `0x2FE2A..0x2FE41`, `0x30182..0x30261` | 左右 Y 完全同期＋Dirty-check 付き 1px 縦横シフト（`cur_sy = L_y >> 1`, `px = -(L_y & 1)`、未使用 `.bss` `0x20015104` / `0x20015154` / `0x2001515C` 使用）＋`CMD 0x0097` ライブ検証モード `0..6`。 |

### Helen USB-HID OTA プロトコル概要

- 64バイト固定 HID Output/Input レポート（Report ID `0`・先頭 `0xFD`・IEEE CRC-32 `0xEDB88320` を `pkt[5 .. 5+len]` へ適用・`len = 17 + payload_len`・`msgId` は `pkt[15..16]`・ペイロードは `pkt[22..63]` 最大 42B）。
- **Kernel (`0x0442`, Interface 0)**: `JUMP-PREPARE (0x003E)` → `JUMP (0x0044)` → Boot (`0x0441`) へ再列挙。
- **Boot (`0x0441`, Interface 0)**: `MCU-START (0x003F)`（先頭 64B を `42B + 22B` 分割、Flash 消去のため 30 秒タイムアウト）→ `MCU-TRANSMIT (0x0040)`（残り `190,456 B` を 42B 以下 × 4,535 チャンク送信）→ `MCU-FINISH (0x0041)` → `JUMP (0x0042)` → Kernel (`0x0442`) へ復帰。

### 復旧のヒント

`cave_on_display_active` は DP 映像が State 3 でロックして初めて実行されます。万一フックを改造して映像ロック後に問題が起きた場合でも、**DP 非対応の USB-A→C ケーブル等（データ給電のみ）** で接続すれば State 3 に遷移しないため、`0x0442` の USB HID が生きたまま `./build/xbx_mcu_flasher --restore` で純正 FW へ戻せます。

---

## リポジトリ構成

```text
.
├── Makefile
├── LICENSE
├── README.md
├── README.ja.md
├── scripts/
│   ├── fetch_stock_fw.py   # 公式 19.1.01.125_20260624 ストック MCU 取得・検証
│   └── build_patch.py      # 決定論的オフラインパッチビルダー＋LLVM objdump 検証
└── src/
    ├── xbx_mcu_flasher.c   # macOS IOKit USB-HID フラッシャー＆復旧ツール
    └── xbx_shift_diag.c    # macOS IOKit 120Hz ZDF0 シフト計測＆ライブ切替ツール
```

## ライセンス

[MIT License](LICENSE)
