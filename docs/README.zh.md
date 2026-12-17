# d2r-handheld

[English](../README.md) | [한국어](README.ko.md) | **简体中文** | [日本語](README.ja.md) | [Español](README.es.md)

面向 **muOS** Linux 掌机（**Trimui Brick 1 GB 内存**、**Anbernic RG34XXSP 2 GB 内存**）的原生 ARM64 兼容运行时、NVN→OpenGL ES 3.2 翻译器及离线优化工具链，可在入门级掌机上以 **60 FPS** 离线运行 **《暗黑破坏神 II：狱火重生》**（Switch 95035 版本）。

> **自带正版游戏（BYOG）：** 本仓库**不包含**任何受版权保护的游戏二进制文件、资源、着色器或主机密钥。您必须使用自己合法提取的 Nintendo Switch 游戏文件。

---

## 核心特性

- **原生 ARM64 Switch 运行时（`nsoload`）**：直接在 Linux ARM64 上加载解包后的 Switch NSO 镜像，实现 `nn::os`、`nn::fs`、`nn::hid`、`nn::vi`、`nn::audio`、`nn::aoc` 及纯离线 `nn::account` / `nn::friends` / `nn::nifm` 服务。
- **NVN → OpenGL ES 3.2 渲染翻译器**：独立渲染线程、有界 BCn → ETC2/EAC 纹理转码、未显示渲染目标回收，已在 **PowerVR Rogue GE8300** 与 **ARM Mali-G31** 实机验证。
- **60 FPS 经典 2D + 前端 3D 跳过**：自动切换经典 2D 渲染（`--legacy`）并跳过标题/菜单/选人界面的 3D 通道，前端帧率从 **5–10 FPS → 60 FPS**，第一幕实机战斗稳定 **60 FPS**。
- **1 GB 内存极限优化（`--wave4-fast`）**：`tools/mkbrickmod.py` 裁剪未使用的多语言字体与文本、去重冗余 PopcornFX 着色器包（`111.5 MB → 204 KB`）、精简 `texture_desc_cache.json`（`20.1 MB → 123 KB`）并移除仅用于 3D 的高清节点——Trimui Brick 内存占用降低 **156–159 MB**，第一幕实测 **`0 kB` Swap**。
- **原生屏幕比例 UI**：为 Trimui Brick 定制 `4:3 (1024×768)` 布局，为 RG34XXSP 定制 `3:2 (720×480)` 布局，并放大 2D 标题 Logo（`--big-logo`）。
- **按机型差异化操控**：针对单十字键掌机（`brick-quick`）与双摇杆掌机（`dpad`）自动切换药水快捷键方案。
- **Switch DLC（`nn::aoc`）与术士经典模式支持**：通过 `--aoc <dir>` 读取合法提取的 `.cnmt` 元数据，支持已拥有的扩展内容（含 *Reign of the Warlock* 60 FPS 经典 2D 模式）。

---

## 支持设备

| 设备 | SoC / GPU | 内存 | 屏幕 | 安装路径 | 覆盖包 / 操控模式 |
|---|---|---|---|---|---|
| **Trimui Brick** | Allwinner A133P (4× A53) / PowerVR GE8300 | 1 GB | `1024×768` (4:3) | `/mnt/mmc/ports/d2r-brick` | `brick-mod` / `brick-quick` |
| **Anbernic RG34XXSP** | Allwinner H700 (4× A53) / Mali-G31 | 2 GB | `720×480` (3:2) | **`/mnt/sdcard/ports/d2r-brick` (TF2)** | `rg34-mod` / `dpad` |

> **RG34XXSP 提示：** 请务必安装到 **TF2（`/mnt/sdcard`）**。将启动脚本放在 `/mnt/sdcard/ROMS/Ports/Diablo II Resurrected.sh` 即可通过 `/mnt/union/ROMS/Ports/` 自动显示在 muOS 菜单中，无需触碰 TF1（`/mnt/mmc`）。

---

## 按机型操控说明

启动脚本会自动为不同掌机选择 `--potion-mode`（可通过 `--potion-mode <auto|dpad|brick-quick|brick-l1|brick-r1|brick-fn>` 或环境变量 `D2R_POTION_MODE` 自定义）。

| 功能 | **Trimui Brick**（`brick-quick`，默认） | **Anbernic RG34XXSP**（`dpad`，默认） |
|---|---|---|
| **移动** | `方向键 (D-pad)` | `左摇杆` |
| **腰带药水 1–4 格** | **`L1 + Y`**(1 `←`) / **`L1 + X`**(2 `↑`) / **`L1 + B`**(3 `↓`) / **`L1 + A`**(4 `→`) *（移动中可直接使用）* | **独立 `方向键 (D-pad)`**（`←` / `↑` / `↓` / `→`） |
| **一键快捷药水** | **`F1`**（1 格 `←`）、**`F2`**（2 格 `↑`）*（移动中可用）* | — |
| **雇佣兵药水** | **`L2 + (L1+Y/X/B/A 或 F1/F2)`** | **`L2 + 方向键`** |
| **显示掉落 / 左侧标签** | 单按 **`L1`** *（行走时不误喝药水）* | **`L1`** |
| **经典 ↔ 高清切换** | **`F1 + F2`** | **`L3 + R3`** |
| **新建 / 切换角色** | 主菜单 **`Start (+)`** / **`X`** | 主菜单 **`Start (+)`** / **`X`** |

---

## 快速开始（BYOG）

### 1. 安装构建依赖并编译
Debian/Ubuntu（`x86_64` 主机）：
```bash
sudo apt-get install -y gcc-aarch64-linux-gnu libc6-dev-arm64-cross qemu-user libegl-dev libgles-dev python3 curl
make deps
make
make test
```

### 2. 提取您合法拥有的 Switch 游戏文件
使用 `tools/nspextract.py`、`hactool`（配合您自己的 `prod.keys`）与 `tools/nsotool.py`：
```bash
# 提取 NSP 并校验 NCA 哈希
python3 tools/nspextract.py game/ base.nsp update.nsp

# 用 hactool 提取 ExeFS/RomFS 至 game/update/exefs 与 game/update/romfs
# 再将 main NSO 解包为 game/img/main.img
python3 tools/nsotool.py unpack game/update/exefs/main game/img/main.img

# （可选）将合法拥有的 DLC .cnmt.nca Section 0 提取至 game/aoc/<title_id>/
```

### 3. 翻译着色器并生成设备覆盖包
```bash
# 将内置与打包的 Maxwell 着色器预翻译为 GLES 3.2 GLSL
python3 tools/shader/embedded.py game/img/main.img out/glsl
python3 tools/shader/translate_all.py

# 生成离线优化覆盖包（--profile brick 或 rg34）
python3 tools/mkbrickmod.py --profile brick --big-logo --wave4-fast --out brick-mod/mods/brick/brick.mpq
python3 tools/mkbrickmod.py --profile rg34  --big-logo --wave4-fast --out rg34-mod/mods/brick/brick.mpq
```

### 4. 部署到掌机（muOS）
首次需将 `game/main.img`、`game/romfs` 与 ARM64 `libc++.so.1` / `libc++abi.so.1` / `libunwind.so.1` 拷入掌机，随后运行部署脚本：
```bash
# Trimui Brick（USB ADB 或 SSH）
ADB_SERIAL=<序列号> DEVICE=brick sh port/deploy.sh

# Anbernic RG34XXSP（仅 TF2 /mnt/sdcard）
ADB_SERIAL=<序列号> DEVICE=rg34 sh port/deploy.sh
```
在 muOS 中打开 **Explore Content → Ports → Diablo II Resurrected** 即可游玩。可通过 `D2R_LANG`（例如 `zh_CN.UTF-8`、`en_US.UTF-8`、`ko_KR.UTF-8`、`ja_JP.UTF-8`、`es_ES.UTF-8`）切换语言。

---

## 目录结构

| 路径 | 说明 |
|---|---|
| `loader/` | ARM64 NSO 镜像加载器、动态链接器与 95035 优化补丁（`nsoload.c`） |
| `runtime/` | Switch Horizon OS 服务（`os`、`fs`、`device`、`pad`、`services`/`nn::aoc`、`audio`、`movie`）与 NVN→GLES 3.2 渲染器 |
| `tools/` | `nsotool.py`、`nspextract.py`、`casc.py`、`mkbrickmod.py`、`make_slim_romfs.py` 及 Maxwell→GLSL 翻译器（`tools/shader/`） |
| `port/` | 通用 muOS Ports 启动脚本（`Diablo II Resurrected.sh`）与部署脚本（`deploy.sh`） |
| `tests/` | 合成 Switch 模块（`fixture`、`rtfixture`）、手柄、AOC、渲染器与着色器优化测试 |
| `bench/` | GPU、纹理与内存微基准测试 |
| `scripts/` | 跨平台头文件与依赖初始化脚本（`setup-deps.sh`） |

---

## 免责声明与开源协议

- 本项目为独立开源兼容层，**与 Blizzard Entertainment 或 Nintendo 没有任何关联或背书关系。**
- 本仓库不包含亦不分发任何受版权保护的游戏代码、美术、音频、密钥或 DLC 内容。用户必须使用自己合法购买并提取的游戏文件。
- 采用 **GNU General Public License v3.0** 协议开源，详见 [LICENSE](../LICENSE) 与 [THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md)。
