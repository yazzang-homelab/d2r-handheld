# d2r-handheld

[English](../README.md) | [한국어](README.ko.md) | [简体中文](README.zh.md) | **日本語** | [Español](README.es.md)

**muOS** 搭載の Linux 携帯ゲーム機（**Trimui Brick 1 GB RAM** / **Anbernic RG34XXSP 2 GB RAM**）上で **『ディアブロ II リザレクテッド』**（Switch ビルド 95035）をオフライン **60 FPS** で動作させるための、ネイティブ ARM64 互換ランタイム、NVN→OpenGL ES 3.2 トランスレーター、および軽量化ツールチェーンです。

> **BYOG（Bring Your Own Game）：** 本リポジトリには著作権で保護されたゲームバイナリ、アセット、シェーダー、コンソールキーは**一切含まれていません。** ご自身で合法的に所有・ダンプした Nintendo Switch 版ファイルを用意してください。

---

## 主な特徴

- **ネイティブ ARM64 Switch ランタイム（`nsoload`）**：展開した Switch NSO イメージを Linux ARM64 上で直接実行し、`nn::os`、`nn::fs`、`nn::hid`、`nn::vi`、`nn::audio`、`nn::aoc` および完全オフラインの `nn::account` / `nn::friends` / `nn::nifm` サービスを提供します。
- **NVN → OpenGL ES 3.2 トランスレーター**：専用レンダースレッド、BCn → ETC2/EAC テクスチャ変換、非表示レンダーターゲットの解放を実装し、**PowerVR Rogue GE8300** と **ARM Mali-G31** の実機で検証済みです。
- **60 FPS レガシー 2D + フロントエンド 3D スキップ**：自動レガシー 2D 切替（`--legacy`）とタイトル・メニュー・キャラ選択の 3D パス省略により、フロントエンドを **5–10 FPS → 60 FPS** に改善し、Act 1 戦闘でも **60 FPS** を維持します。
- **1 GB RAM 向け徹底最適化（`--wave4-fast`）**：`tools/mkbrickmod.py` により未使用ロケールフォント・文字列を削除し、不要な PopcornFX シェーダーパックを重複排除（`111.5 MB → 204 KB`）、`texture_desc_cache.json` を軽量化（`20.1 MB → 123 KB`）。Trimui Brick で **RAM -156〜159 MB 削減**、Act 1 で **Swap `0 kB`** を達成しました。
- **画面比別ネイティブ UI**：Trimui Brick 向け `4:3 (1024×768)`、RG34XXSP 向け `3:2 (720×480)` の専用 HUD と拡大 2D タイトルロゴ（`--big-logo`）を生成します。
- **機種別エルゴノミクス操作**：十字キー一体型（`brick-quick`）とデュアルスティック機（`dpad`）でポーション操作を自動切替します。
- **Switch DLC（`nn::aoc`）＆ ウォーロック・レガシー対応**：`--aoc <dir>` で展開済み `.cnmt` メタデータを読み込み、所有している DLC（*Reign of the Warlock* の 60 FPS レガシー 2D 動作を含む）に対応します。

---

## 対応デバイス

| デバイス | SoC / GPU | RAM | 画面 | 配置パス | オーバーレイ / 操作モード |
|---|---|---|---|---|---|
| **Trimui Brick** | Allwinner A133P (4× A53) / PowerVR GE8300 | 1 GB | `1024×768` (4:3) | `/mnt/mmc/ports/d2r-brick` | `brick-mod` / `brick-quick` |
| **Anbernic RG34XXSP** | Allwinner H700 (4× A53) / Mali-G31 | 2 GB | `720×480` (3:2) | **`/mnt/sdcard/ports/d2r-brick` (TF2)** | `rg34-mod` / `dpad` |

> **RG34XXSP 注意事項：** 必ず **TF2（`/mnt/sdcard`）** にインストールしてください。ランチャーを `/mnt/sdcard/ROMS/Ports/Diablo II Resurrected.sh` に配置すると、TF1（`/mnt/mmc`）に触れることなく `/mnt/union/ROMS/Ports/` 経由で muOS メニューに表示されます。

---

## 機種別コントロール

ランチャーが機種に応じて `--potion-mode` を自動選択します（`--potion-mode <auto|dpad|brick-quick|brick-l1|brick-r1|brick-fn>` または `D2R_POTION_MODE` で変更可能）。

| 操作 | **Trimui Brick**（`brick-quick`、既定） | **Anbernic RG34XXSP**（`dpad`、既定） |
|---|---|---|
| **移動** | `十字キー (D-pad)` | `左アナログスティック` |
| **ベルトポーション 1〜4** | **`L1 + Y`**(1 `←`) / **`L1 + X`**(2 `↑`) / **`L1 + B`**(3 `↓`) / **`L1 + A`**(4 `→`) *（移動しながら即使用可能）* | **独立 `十字キー (D-pad)`**（`←` / `↑` / `↓` / `→`） |
| **ワンタップ緊急ポーション** | **`F1`**（1 `←`）、**`F2`**（2 `↑`）*（移動中も使用可能）* | — |
| **傭兵へのポーション** | **`L2 + (L1+Y/X/B/A または F1/F2)`** | **`L2 + 十字キー`** |
| **アイテム表示 / タブ左** | **`L1` 単体** *（歩行中でも誤飲しない）* | **`L1`** |
| **レガシー ↔ HD 切替** | **`F1 + F2`** | **`L3 + R3`** |
| **新規作成 / キャラ切替** | メインメニュー **`Start (+)`** / **`X`** | メインメニュー **`Start (+)`** / **`X`** |

---

## クイックスタート（BYOG）

### 1. 依存関係の準備とビルド
Debian/Ubuntu（`x86_64` ホスト）：
```bash
sudo apt-get install -y gcc-aarch64-linux-gnu libc6-dev-arm64-cross qemu-user libegl-dev libgles-dev python3 curl
make deps
make
make test
```

### 2. 所有する Switch ダンプの展開
`tools/nspextract.py`、`hactool`（ご自身の `prod.keys` を使用）、`tools/nsotool.py` を使用します：
```bash
# NSP 展開および NCA ハッシュ検証
python3 tools/nspextract.py game/ base.nsp update.nsp

# hactool で ExeFS/RomFS を game/update/exefs と game/update/romfs に展開後、
# main NSO を game/img/main.img にアンパック
python3 tools/nsotool.py unpack game/update/exefs/main game/img/main.img

# （任意）所有 DLC の .cnmt.nca Section 0 を game/aoc/<title_id>/ へ展開
```

### 3. シェーダー変換と機種別オーバーレイ生成
```bash
# 組み込み・パック内 Maxwell シェーダーを GLES 3.2 GLSL へ事前変換
python3 tools/shader/embedded.py game/img/main.img out/glsl
python3 tools/shader/translate_all.py

# 機種別オフライン軽量化オーバーレイを生成（--profile brick または rg34）
python3 tools/mkbrickmod.py --profile brick --big-logo --wave4-fast --out brick-mod/mods/brick/brick.mpq
python3 tools/mkbrickmod.py --profile rg34  --big-logo --wave4-fast --out rg34-mod/mods/brick/brick.mpq
```

### 4. 実機デプロイ（muOS）
初回のみ `game/main.img`、`game/romfs`、ARM64 版 `libc++.so.1` / `libc++abi.so.1` / `libunwind.so.1` を本体へコピーし、その後デプロイスクリプトを実行します：
```bash
# Trimui Brick（USB ADB または SSH）
ADB_SERIAL=<シリアル> DEVICE=brick sh port/deploy.sh

# Anbernic RG34XXSP（TF2 /mnt/sdcard 専用）
ADB_SERIAL=<シリアル> DEVICE=rg34 sh port/deploy.sh
```
muOS の **Explore Content → Ports → Diablo II Resurrected** から起動できます。表示言語は `D2R_LANG`（例：`ja_JP.UTF-8`、`en_US.UTF-8`、`ko_KR.UTF-8`、`zh_CN.UTF-8`、`es_ES.UTF-8`）で変更可能です。

---

## リポジトリ構成

| パス | 説明 |
|---|---|
| `loader/` | ARM64 NSO イメージローダー、動的リンカー、build 95035 最適化パッチ（`nsoload.c`） |
| `runtime/` | Switch Horizon OS サービス（`os`, `fs`, `device`, `pad`, `services`/`nn::aoc`, `audio`, `movie`）および NVN→GLES 3.2 レンダラー |
| `tools/` | `nsotool.py`、`nspextract.py`、`casc.py`、`mkbrickmod.py`、`make_slim_romfs.py`、Maxwell→GLSL 変換器（`tools/shader/`） |
| `port/` | 共通 muOS Ports ランチャー（`Diablo II Resurrected.sh`）およびデプロイスクリプト（`deploy.sh`） |
| `tests/` | 合成 Switch モジュール（`fixture`, `rtfixture`）、パッド、AOC、レンダラー、シェーダー最適化テスト |
| `bench/` | GPU・テクスチャ・メモリ マイクロベンチマーク |
| `scripts/` | クロスビルド用ヘッダー取得スクリプト（`setup-deps.sh`） |

---

## 免責事項・ライセンス

- 本プロジェクトは独立したオープンソース互換レイヤーであり、**Blizzard Entertainment および Nintendo とは一切関係ありません。**
- 著作権で保護されたゲームコード、アートワーク、音声、キー、DLC コンテンツは一切含まれず配布もしません。合法的に所有するご自身のダンプファイルをご利用ください。
- **GNU General Public License v3.0** の下で公開されています。詳細は [LICENSE](../LICENSE) および [THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md) をご覧ください。
