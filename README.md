# d2r-handheld

**English** | [한국어](docs/README.ko.md) | [简体中文](docs/README.zh.md) | [日本語](docs/README.ja.md) | [Español](docs/README.es.md)

A native ARM64 Linux compatibility runtime, NVN-to-OpenGL ES 3.2 translator, and offline optimization toolchain for running **Diablo II: Resurrected** (Switch build 95035) at **60 FPS** on budget Linux handhelds running **muOS** — verified on **Trimui Brick (1 GB RAM)** and **Anbernic RG34XXSP (2 GB RAM)**.

> **Bring Your Own Game (BYOG):** This repository contains **zero** copyrighted game binaries, assets, shaders, or console keys. You must supply your own legally dumped Nintendo Switch game files.

---

## Highlights

- **Native ARM64 Switch Runtime (`nsoload`)**: Loads unpacked Switch NSO images directly on Linux ARM64 with custom `nn::os`, `nn::fs`, `nn::hid`, `nn::vi`, `nn::audio`, `nn::aoc`, and pure-offline `nn::account` / `nn::friends` / `nn::nifm` services.
- **NVN → OpenGL ES 3.2 Translator**: Dedicated render thread, bounded BCn → ETC2/EAC texture transcoding, unseen render-target reclamation, PowerVR Rogue GE8300 & ARM Mali-G31 verified.
- **60 FPS Legacy 2D + Frontend 3D Skip**: Automatic Legacy 2D switch (`--legacy`) and frontend 3D pass skipping raise Title/Menu/Character Select from **5–10 FPS → 60 FPS** and sustain **60 FPS** in Act 1 combat.
- **1 GB RAM Survival (`--wave4-fast`)**: Offline mod generator (`tools/mkbrickmod.py`) prunes unused locale fonts/strings, deduplicates dead PopcornFX shader packs (`111.5 MB → 204 KB`), slims `texture_desc_cache.json` (`20.1 MB → 123 KB`), and strips 3D-only HD leaves — cutting Trimui Brick RAM by **-156 to -159 MB** with **`0 kB` swap** in Act 1.
- **Native Aspect-Ratio UI**: Purpose-built `4:3 (1024×768)` overlay for Trimui Brick and `3:2 (720×480)` overlay for Anbernic RG34XXSP, with enlarged 2D Diablo II logo (`--big-logo`).
- **Per-Device Ergonomic Controls**: Automatically adapts potion chords for single-D-pad handhelds (`brick-quick`) vs. dual-stick handhelds (`dpad`).
- **Add-On Content (`nn::aoc`) & Warlock Legacy Support**: Reads unpacked Switch `.cnmt` metadata via `--aoc <dir>` to enable user-owned DLC (including *Reign of the Warlock* in 60 FPS Legacy 2D mode).

---

## Supported Devices

| Device | SoC / GPU | RAM | Panel | Storage Layout | Overlay / Mode |
|---|---|---|---|---|---|
| **Trimui Brick** | Allwinner A133P (4× A53) / PowerVR GE8300 | 1 GB | `1024×768` (4:3) | `/mnt/mmc/ports/d2r-brick` | `brick-mod` / `brick-quick` |
| **Anbernic RG34XXSP** | Allwinner H700 (4× A53) / Mali-G31 | 2 GB | `720×480` (3:2) | **`/mnt/sdcard/ports/d2r-brick` (TF2)** | `rg34-mod` / `dpad` |

> **RG34XXSP Note:** Always install onto **TF2 (`/mnt/sdcard`)**. Placing the launcher at `/mnt/sdcard/ROMS/Ports/Diablo II Resurrected.sh` automatically exposes it in muOS via `/mnt/union/ROMS/Ports/` without touching TF1 (`/mnt/mmc`).

---

## Per-Device Controls

The launcher automatically selects `--potion-mode` per handheld (override with `--potion-mode <auto|dpad|brick-quick|brick-l1|brick-r1|brick-fn>` or `D2R_POTION_MODE`).

| Action | **Trimui Brick** (`brick-quick`, default) | **Anbernic RG34XXSP** (`dpad`, default) |
|---|---|---|
| **Move** | `D-pad` | `Left Analog Stick` |
| **Belt Potions 1–4** | **`L1 + Y`** (1 `←`) / **`L1 + X`** (2 `↑`) / **`L1 + B`** (3 `↓`) / **`L1 + A`** (4 `→`) *(usable while moving)* | **Independent `D-pad`** (`←` / `↑` / `↓` / `→`) |
| **1-Tap Quick Potion** | **`F1`** (Slot 1 `←`), **`F2`** (Slot 2 `↑`) *(usable while moving)* | — |
| **Mercenary Potion** | **`L2 + (L1+Y/X/B/A or F1/F2)`** | **`L2 + D-pad`** |
| **Show Loot / Tab Left** | **`L1`** alone *(safe while walking)* | **`L1`** |
| **Legacy ↔ HD Toggle** | **`F1 + F2`** | **`L3 + R3`** |
| **New / Change Character** | **`Start (+)`** / **`X`** on Main Menu | **`Start (+)`** / **`X`** on Main Menu |

---

## Quick Start (BYOG)

### 1. Install Build Dependencies & Compile
On Debian/Ubuntu (`x86_64` host):
```bash
sudo apt-get install -y gcc-aarch64-linux-gnu libc6-dev-arm64-cross qemu-user libegl-dev libgles-dev python3 curl
make deps
make
make test
```

### 2. Unpack Your Legally Owned Switch Dump
Use `tools/nspextract.py`, `hactool` (with your own `prod.keys`), and `tools/nsotool.py`:
```bash
# Extract NSP containers and verify NCA hashes
python3 tools/nspextract.py game/ base.nsp update.nsp

# Unpack ExeFS/RomFS with hactool into game/update/exefs and game/update/romfs
# Then unpack the main NSO into game/img/main.img
python3 tools/nsotool.py unpack game/update/exefs/main game/img/main.img

# (Optional) Unpack your owned DLC .cnmt.nca Section 0 into game/aoc/<title_id>/
```

### 3. Translate Shaders & Generate Device Overlay
```bash
# Translate embedded & packed Maxwell shaders to GLES 3.2 GLSL
python3 tools/shader/embedded.py game/img/main.img out/glsl
python3 tools/shader/translate_all.py

# Generate optimized offline overlay (choose --profile brick or rg34)
python3 tools/mkbrickmod.py --profile brick --big-logo --wave4-fast --out brick-mod/mods/brick/brick.mpq
python3 tools/mkbrickmod.py --profile rg34  --big-logo --wave4-fast --out rg34-mod/mods/brick/brick.mpq
```

### 4. Deploy to Handheld (muOS)
Copy `game/main.img`, `game/romfs`, and ARM64 `libc++.so.1` / `libc++abi.so.1` / `libunwind.so.1` to the device once, then deploy the runtime, shaders, overlay, optional `game/aoc/`, and muOS launcher:
```bash
# Trimui Brick (USB ADB or SSH)
ADB_SERIAL=<serial> DEVICE=brick sh port/deploy.sh

# Anbernic RG34XXSP (TF2 /mnt/sdcard ONLY)
ADB_SERIAL=<serial> DEVICE=rg34 sh port/deploy.sh
```
Launch **Explore Content → Ports → Diablo II Resurrected** in muOS. Set `D2R_LANG` (e.g. `en_US.UTF-8`, `ko_KR.UTF-8`, `ja_JP.UTF-8`, `zh_CN.UTF-8`, `es_ES.UTF-8`) in `/mnt/.../ports/d2r-brick/options` or launcher environment if desired.

---

## Repository Structure

| Path | Description |
|---|---|
| `loader/` | ARM64 NSO image loader, dynamic linker, and build-95035 optimization patches (`nsoload.c`) |
| `runtime/` | Switch Horizon OS services (`os`, `fs`, `device`, `pad`, `services`/`nn::aoc`, `audio`, `movie`) and NVN→GLES 3.2 renderer |
| `tools/` | `nsotool.py`, `nspextract.py`, `casc.py`, `mkbrickmod.py`, `make_slim_romfs.py`, and Maxwell→GLSL shader translator (`tools/shader/`) |
| `port/` | Universal muOS Ports launcher (`Diablo II Resurrected.sh`) and deployment script (`deploy.sh`) |
| `tests/` | Synthetic Switch fixture modules (`fixture`, `rtfixture`), controller/pad, AOC, renderer, and shader optimizer tests |
| `bench/` | GPU, texture, and memory microbenchmarks |
| `scripts/` | Reproducible header/dependency setup (`setup-deps.sh`) |

---

## Legal Disclaimer & License

- This project is an independent open-source compatibility layer and is **not affiliated with, endorsed by, or associated with Blizzard Entertainment or Nintendo**.
- No copyrighted game code, artwork, audio, keys, or DLC content are included or distributed. Users must legally own and dump their own copy.
- Licensed under the **GNU General Public License v3.0** — see [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
