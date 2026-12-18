# xbx-a01-plus-fw-patch

**[English](README.md)** | **日本語 (Japanese)**

**XREAL xbx a01+**（`helen_pro` / `P1012010`）の MCU ファームウェアを最小パッチし、**ホスト側アプリ不要**で **Mac・iPhone Pro の両方で挿し直すたびに「手ブレ補正（追跡ブレ補正）」と「AI-HDR」が自動で有効になる** ようにするオフラインパッチビルダー＆macOS IOKit USB-HID フラッシャーです。

> [!CAUTION]
> **MCU ファームウェアの書き換えには端末が起動不能（文鎮化）になるリスクが伴います。**
> 本リポジトリは非公式のリバースエンジニアリングによる実験的ツールであり、一切の保証はありません。完全に自己責任でご利用ください。
> 書き込み中（約25〜30秒）は絶対に USB-C ケーブルを抜かないでください。
> XREAL の純正バイナリは本リポジトリに含まれていません。パッチ適用前に対象ストック FW（`19.1.01.125_20260624`）のサイズ・MD5・CRC-32・元命令バイト列を厳密検証するため、別バージョンの FW には適用されません。

---

## 解決する問題（なぜ純正FWでは毎回OFFに戻るのか）

純正 MCU ファームウェア（`19.1.01.125_20260624`）を逆アセンブルした結果、抜き差しで設定が戻る原因は以下の2点でした：

1. **手ブレ補正（`FollowStabilization` / `0x2000DE11`）は揮発性 RAM のみで管理**されており、Flash 保存処理が存在しない。
2. **AI-HDR（`DynamicRange = 3`）自体は Flash（`0x5B3BE`, magic `0xBEEF`）に保存される仕組みがあるのに、手ブレ補正処理側が毎回 `0 (SDR)` で潰している**：
   - OSD で手ブレ補正を ON にする処理（`0x28176`）が無条件で `save_hdr_nv(0)`（`0x2354A`）を呼び、Flash `0x5B3BE` を SDR で上書きしてしまう。
   - さらに手ブレ補正の ON（`0x22E26`）・OFF（`0x22E7A`）・フォールバック（`0x23022`, `0x23088`, `0x230FA`）でも RAM `0x2000DE0F = 0` で上書きしている。
3. 一方で、PX8618 PQ ドライバ（`0x22B6A`）および OLED ドライバ（`0x2F078`：`stab == 1 && (dr == 3 || dr == 5)` のとき明示的に `lut_mode = 4` を選択）は **手ブレ補正 ON ＋ AI-HDR 併用をネイティブサポート済み** でした。

本パッチはこれらをグラス側の ARM Cortex-M MCU ファームウェア内で直接修正します。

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

### 1. macOS IOKit フラッシャーをビルド

```bash
make flasher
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

```bash
make patch
```

`scripts/build_patch.py` が元ファイルと同サイズ（`190,520 B`）の2バイナリを `build/` に生成し、LLVM `objdump` で全変更箇所・Thumb-2 分岐先を自動検証します：

- `build/mcu_stage0_noop.bin` — **Stage 0 プローブ**：コード変更ゼロ。`READ-MCU` の末尾文字のみ（`...20260624` → `...20260625`）変更＋CRC-32更新（`0x76C8CED6`）。
- `build/mcu_patched.bin` — **Stage 1 フルパッチ**：AI-HDR 永続保持＋1回自動手ブレ補正（`...20260630` / CRC-32 `0x0D7EF5E9`）。

### 4. 読み取り専用ドライラン確認

```bash
./build/xbx_mcu_flasher --dry-run build/mcu_stage0_noop.bin
```

### 5. 推奨：2段階フラッシュ手順

まずコード変更ゼロの **Stage 0** を焼き、ブートローダの CRC 受理と再起動を安全に確認します：

```bash
./build/xbx_mcu_flasher --flash build/mcu_stage0_noop.bin
```

映像出力と `READ-MCU = 19.1.01.125_20260625` を確認できたら、**フルパッチ版** を書き込みます：

```bash
./build/xbx_mcu_flasher --flash build/mcu_patched.bin
```

約26秒で自動再起動し、`19.1.01.125_20260630` として復帰します。

### 6. 純正ストック FW への書き戻し（いつでも可能）

```bash
./build/xbx_mcu_flasher --restore
```

（※Kernel モード `0x0442` からでも、Bootloader モード `0x0441` から直接でも復旧可能です。）

---

## 技術詳細

### コンテナ構造と CRC-32

- ペイロードはファイルオフセット `0x40` から始まり、Cortex-M 仮想アドレス `0x0000F000` に配置されます（`file_offset = VA - 0xEFC0`）。
- 先頭 64B ヘッダ：
  - `0x00..0x03`: `headerCrc`（u32 LE）— `file[8 : 8 + fwLength]` に対する非反転 CRC-32（`poly=0xF4ACFB13`, `init=0`, `xorout=0`）
  - `0x04..0x07`: `fwLength`（`190,512 = fileSize - 8`）
  - `0x08..0x0B`: `projectCode`（`0x00001900`）
  - `0x0C..0x0F`: `fwType`（`1` = MCU）
- `0x0441` ブートローダには RSA/ECDSA 等の署名検証はなく、`MCU-FINISH` で上記 CRC-32 の整合性検証のみが行われます。

### サイズ無変更の 98B コードケーブ確保

`0x22FD8..0x2303D` と `0x2303E..0x230A3` は完全に同一内容のクローン関数（`0x2303E` の呼び出し元は `0x2D228` の1箇所のみ）です。`0x2303E` に `b.w 0x22FD8`（4B）を置くことで、ベクタテーブルや `.data` 展開テーブルを一切動かさずに **`0x23042..0x230A3`（98バイト）** の実行可能領域を確保しています。

### パッチ一覧（計 122 バイト変更）

| VA | 元コード | パッチ後 | 役割 |
|---|---|---|---|
| `0x2303E` | 重複フォールバック関数 | `b.w 0x22FD8` + 98B cave | クローン関数を集約し、98B のコードケーブを確保。 |
| `0x22ED2` | `strb r0,[r4]; strb r0,[r1]` | `bl 0x23042` (`cave_init_de0f`) | Flash `0x5B3BE` 未設定時の起動デフォルトを `DE0F = 3 (AI-HDR)` に設定。 |
| `0x28180` | `bl 0x2354a` (`save_hdr_nv(0)`) | `bl 0x2304a` (`cave_fix_hdr_on_stab`) | OSD 手ブレ補正 ON 時、AI-HDR(`3`)/SDR(`0`) は保持し、HDR10(`5`) のみ AI-HDR(`3`) へ降格保存。 |
| `0x22E26` | `strb r1, [r0]` (`DE0F = 0`) | `nop` | 手ブレ補正 ON 時の RAM `DE0F` 消去を無効化。 |
| `0x22E7A` | `movw r1, #0xde0f` | `movw r1, #0xde15` | 手ブレ補正 OFF 時の `DE0F` 消去を回避（共有合流先 `0x22E8E` を維持）。 |
| `0x23022` | `strb r6, [r0]` (`DE0F = 0`) | `nop` | フォールバック `0x22FD8`（`0x2303E` 共有）での `DE0F` 消去を無効化。 |
| `0x230FA` | `strb r4, [r0]` (`DE0F = 0`) | `nop` | 非120Hz フォールバック `0x230A4` での `DE0F` 消去を無効化。 |
| `0x2D320` | `bl 0x23116` | `bl 0x23062` (`cave_on_display_active`) | State 3 突入時に `0x23116` を実行後、未使用 `.bss` パディング `0x2000DE16 == 0`・`DE0F != 5`・`DE11 == 0`・`width == 1920`・`dp_mode == 0` なら `DE16 = 1` を立てて `0x234F0(1)` を 1 回だけ発行。 |
| `0x1A87A` | `"24"` | `"30"` | `READ-MCU` 応答バージョン末尾を `19.1.01.125_20260630` に識別変更。 |

### Helen USB-HID OTA プロトコル概要

- 64バイト固定 HID Output/Input レポート（Report ID `0`・先頭 `0xFD`・IEEE CRC-32 `0xEDB88320` を `pkt[5 .. 5+len]` へ適用・`len = 17 + payload_len`・`msgId` は `pkt[15..16]`・ペイロードは `pkt[22..63]` 最大 42B）。
- **Kernel (`0x0442`, Interface 0)**: `JUMP-PREPARE (0x003E)` → `JUMP (0x0044)` → Boot (`0x0441`) へ再列挙。
- **Boot (`0x0441`, Interface 0)**: `MCU-START (0x003F)`（先頭 64B を `42B + 22B` 分割、Flash 消去のため 30 秒タイムアウト）→ `MCU-TRANSMIT (0x0040)`（残り `190,456 B` を 42B 以下 × 4,535 チャンク送信）→ `MCU-FINISH (0x0041)` → `JUMP (0x0042)` → Kernel (`0x0442`) へ復帰。

### 復旧のヒント

`cave_on_display_active` は DP 映像が State 3 でロックして初めて実行されます。万一フックを改造して映像ロック後に問題が起きた場合でも、**DP 非対応の USB-A→C ケーブル等（データ給電のみ）** で接続すれば State 3 に遷移しないため、`0x0442` の USB HID が生きたまま `./build/xbx_mcu_flasher --restore` で純正 FW へ戻せます。

---

## ライセンス

[MIT License](LICENSE)
