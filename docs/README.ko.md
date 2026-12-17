# d2r-handheld

[English](../README.md) | **한국어** | [简体中文](README.zh.md) | [日本語](README.ja.md) | [Español](README.es.md)

**muOS** 기반 리눅스 휴대용 게임기(**Trimui Brick 1 GB RAM**, **Anbernic RG34XXSP 2 GB RAM**)에서 **디아블로 II: 레저렉션**(Switch 빌드 95035)을 오프라인 **60 FPS**로 구동하기 위한 네이티브 ARM64 호환 런타임, NVN→OpenGL ES 3.2 번역기 및 경량화 툴체인입니다.

> **BYOG (Bring Your Own Game):** 이 저장소에는 저작권이 있는 게임 바이너리, 에셋, 셰이더, 콘솔 키가 **단 1바이트도 포함되어 있지 않습니다.** 사용자가 합법적으로 보유·덤프한 Switch 게임 파일이 필요합니다.

---

## 주요 특징

- **네이티브 ARM64 Switch 런타임 (`nsoload`)**: 언팩된 Switch NSO 이미지를 Linux ARM64에서 직접 실행하며, `nn::os`, `nn::fs`, `nn::hid`, `nn::vi`, `nn::audio`, `nn::aoc` 및 완전 오프라인 `nn::account` / `nn::friends` / `nn::nifm` 서비스를 제공합니다.
- **NVN → OpenGL ES 3.2 렌더러**: 전용 렌더 스레드, BCn → ETC2/EAC 텍스처 변환, 미표시 렌더 타깃 회수를 지원하며 **PowerVR Rogue GE8300** 및 **ARM Mali-G31** 실기기에서 검증되었습니다.
- **60 FPS 레거시 2D + 프론트엔드 3D 스킵**: 자동 레거시 2D 전환(`--legacy`)과 프론트엔드 3D 패스 스킵으로 타이틀·메뉴·캐릭터 선택을 **5~10 FPS → 60 FPS**로 끌어올리고, 액트 1 전투를 **60 FPS**로 유지합니다.
- **1 GB RAM 극한 경량화 (`--wave4-fast`)**: `tools/mkbrickmod.py`로 미사용 로케일 폰트·문자열 정리, PopcornFX 셰이더 팩 중복 제거(`111.5 MB → 204 KB`), `texture_desc_cache.json` 축소(`20.1 MB → 123 KB`), 3D 전용 HD 리프 제거를 수행해 Trimui Brick 기준 RAM **-156~159 MB 절감** 및 액트 1 **스왑 `0 kB`**를 달성했습니다.
- **기기 비율 맞춤 UI**: Trimui Brick 전용 `4:3 (1024×768)` 및 RG34XXSP 전용 `3:2 (720×480)` HUD 오버레이와 대형 2D 타이틀 로고(`--big-logo`)를 생성합니다.
- **기기별 차등 조작계**: 단일 D-pad 기기(`brick-quick`)와 듀얼 아날로그 스틱 기기(`dpad`)에 맞춰 포션 조작을 자동 전환합니다.
- **Switch DLC(`nn::aoc`) 및 악마술사 레거시 지원**: `--aoc <dir>`로 사용자 보유 DLC의 `.cnmt` 메타데이터를 읽어 **악마술사의 군림(Reign of the Warlock)** 및 **악마술사 60 FPS 레거시 2D 모드**를 지원합니다.

---

## 지원 기기

| 기기 | SoC / GPU | RAM | 화면 | 설치 경로 | 오버레이 / 조작 모드 |
|---|---|---|---|---|---|
| **Trimui Brick** | Allwinner A133P (4× A53) / PowerVR GE8300 | 1 GB | `1024×768` (4:3) | `/mnt/mmc/ports/d2r-brick` | `brick-mod` / `brick-quick` |
| **Anbernic RG34XXSP** | Allwinner H700 (4× A53) / Mali-G31 | 2 GB | `720×480` (3:2) | **`/mnt/sdcard/ports/d2r-brick` (TF2)** | `rg34-mod` / `dpad` |

> **RG34XXSP 주의:** 반드시 **TF2(`/mnt/sdcard`)**에 설치하세요. 런처를 `/mnt/sdcard/ROMS/Ports/Diablo II Resurrected.sh`에 두면 TF1(`/mnt/mmc`)을 건드리지 않고도 muOS unionfs(`/mnt/union/ROMS/Ports/`)에 자동 노출됩니다.

---

## 기기별 조작법

런처가 기기에 맞춰 `--potion-mode`를 자동 선택합니다(`--potion-mode <auto|dpad|brick-quick|brick-l1|brick-r1|brick-fn>` 또는 `D2R_POTION_MODE`로 변경 가능).

| 동작 | **Trimui Brick** (`brick-quick`, 기본) | **Anbernic RG34XXSP** (`dpad`, 기본) |
|---|---|---|
| **이동** | `D-pad` | `왼쪽 아날로그 스틱` |
| **벨트 포션 1~4번** | **`L1 + Y`**(1번 `←`) / **`L1 + X`**(2번 `↑`) / **`L1 + B`**(3번 `↓`) / **`L1 + A`**(4번 `→`) *(이동 중 즉시 복용)* | **독립 `D-pad`** (`←` / `↑` / `↓` / `→`) |
| **1탭 긴급 물약** | **`F1`**(1번 `←`), **`F2`**(2번 `↑`) *(이동 중 즉시 복용)* | — |
| **용병 물약** | **`L2 + (L1+Y/X/B/A 또는 F1/F2)`** | **`L2 + D-pad`** |
| **아이템 표시 / 인벤 탭 왼쪽** | **`L1` 단독** *(걸으면서 눌러도 물약 오발 없음)* | **`L1`** |
| **레거시 ↔ HD 전환** | **`F1 + F2`** | **`L3 + R3`** |
| **새 캐릭터 / 캐릭터 변경** | 메인 메뉴 **`Start (+)`** / **`X`** | 메인 메뉴 **`Start (+)`** / **`X`** |

---

## 빠른 시작 (BYOG)

### 1. 빌드 의존성 설치 및 컴파일
Debian/Ubuntu (`x86_64` 호스트):
```bash
sudo apt-get install -y gcc-aarch64-linux-gnu libc6-dev-arm64-cross qemu-user libegl-dev libgles-dev python3 curl
make deps
make
make test
```

### 2. 본인 소유 Switch 덤프 추출
`tools/nspextract.py`, `hactool`(본인 `prod.keys` 사용), `tools/nsotool.py`로 추출합니다:
```bash
# NSP 추출 및 NCA 해시 검증
python3 tools/nspextract.py game/ base.nsp update.nsp

# hactool로 ExeFS/RomFS를 game/update/exefs 및 game/update/romfs로 추출 후
# main NSO를 game/img/main.img로 언팩
python3 tools/nsotool.py unpack game/update/exefs/main game/img/main.img

# (선택) 보유 DLC의 .cnmt.nca Section 0을 game/aoc/<title_id>/로 추출
```

### 3. 셰이더 번역 및 기기별 오버레이 생성
```bash
# 내장/팩 Maxwell 셰이더를 GLES 3.2 GLSL로 사전 번역
python3 tools/shader/embedded.py game/img/main.img out/glsl
python3 tools/shader/translate_all.py

# 기기별 오프라인 경량화 오버레이 생성 (--profile brick 또는 rg34)
python3 tools/mkbrickmod.py --profile brick --big-logo --wave4-fast --out brick-mod/mods/brick/brick.mpq
python3 tools/mkbrickmod.py --profile rg34  --big-logo --wave4-fast --out rg34-mod/mods/brick/brick.mpq
```

### 4. 기기 배포 및 실행 (muOS)
최초 1회 `game/main.img`, `game/romfs`, ARM64 `libc++.so.1` / `libc++abi.so.1` / `libunwind.so.1`을 기기에 배치한 뒤, 런타임·셰이더·오버레이·선택적 `game/aoc/`·런처를 배포합니다:
```bash
# Trimui Brick (USB ADB 또는 SSH)
ADB_SERIAL=<시리얼> DEVICE=brick sh port/deploy.sh

# Anbernic RG34XXSP (TF2 /mnt/sdcard 전용)
ADB_SERIAL=<시리얼> DEVICE=rg34 sh port/deploy.sh
```
muOS에서 **콘텐츠 탐색(Explore Content) → Ports → Diablo II Resurrected**로 실행합니다. 언어는 기본 `ko_KR.UTF-8`이며 `D2R_LANG`으로 변경할 수 있습니다.

---

## 디렉터리 구조

| 경로 | 설명 |
|---|---|
| `loader/` | ARM64 NSO 이미지 로더, 동적 링커, build 95035 최적화 패치 (`nsoload.c`) |
| `runtime/` | Switch Horizon OS 서비스(`os`, `fs`, `device`, `pad`, `services`/`nn::aoc`, `audio`, `movie`) 및 NVN→GLES 3.2 렌더러 |
| `tools/` | `nsotool.py`, `nspextract.py`, `casc.py`, `mkbrickmod.py`, `make_slim_romfs.py`, Maxwell→GLSL 셰이더 번역기(`tools/shader/`) |
| `port/` | 공용 muOS Ports 런처(`Diablo II Resurrected.sh`) 및 배포 스크립트(`deploy.sh`) |
| `tests/` | 합성 Switch 픽스처(`fixture`, `rtfixture`), 패드, AOC, 렌더러, 셰이더 최적화 테스트 |
| `bench/` | GPU·텍스처·메모리 마이크로벤치마크 |
| `scripts/` | 크로스 빌드 헤더 준비 스크립트(`setup-deps.sh`) |

---

## 법적 고지 및 라이선스

- 본 프로젝트는 독립적인 오픈소스 호환 레이어이며 **Blizzard Entertainment 또는 Nintendo와 무관합니다.**
- 저작권이 있는 게임 코드, 아트워크, 오디오, 키, DLC 콘텐츠는 포함되거나 배포되지 않습니다. 합법적으로 소유한 본인의 덤프 파일을 사용해야 합니다.
- **GNU General Public License v3.0** 라이선스를 따릅니다. 자세한 내용은 [LICENSE](../LICENSE) 및 [THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md)를 참고하세요.
