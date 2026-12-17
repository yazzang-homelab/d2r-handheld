# d2r-handheld

[English](../README.md) | [한국어](README.ko.md) | [简体中文](README.zh.md) | [日本語](README.ja.md) | **Español**

Entorno de ejecución nativo ARM64 para Linux, traductor NVN→OpenGL ES 3.2 y cadena de herramientas de optimización offline para ejecutar **Diablo II: Resurrected** (compilación Switch 95035) a **60 FPS** en consolas portátiles Linux con **muOS** — verificado en **Trimui Brick (1 GB RAM)** y **Anbernic RG34XXSP (2 GB RAM)**.

> **Trae Tu Propio Juego (BYOG):** Este repositorio contiene **cero** binarios, recursos, shaders o claves de consola con derechos de autor. Debes aportar tus propios archivos volcados legalmente de Nintendo Switch.

---

## Características Principales

- **Entorno Nativo ARM64 Switch (`nsoload`)**: Carga imágenes Switch NSO desempaquetadas directamente en Linux ARM64 con servicios propios `nn::os`, `nn::fs`, `nn::hid`, `nn::vi`, `nn::audio`, `nn::aoc` y servicios 100 % offline `nn::account` / `nn::friends` / `nn::nifm`.
- **Traductor NVN → OpenGL ES 3.2**: Hilo de renderizado dedicado, transcodificación acotada BCn → ETC2/EAC y recuperación de objetivos de renderizado no visibles, verificado en **PowerVR Rogue GE8300** y **ARM Mali-G31**.
- **60 FPS en Legado 2D + Omisión 3D en Menús**: El cambio automático al renderizador Legado 2D (`--legacy`) y la omisión de pases 3D en portada/menús elevan el rendimiento de **5–10 FPS → 60 FPS** y mantienen **60 FPS** en combate del Acto 1.
- **Optimización Extrema para 1 GB de RAM (`--wave4-fast`)**: `tools/mkbrickmod.py` recorta fuentes/cadenas de idiomas no usados, deduplica paquetes de shaders PopcornFX (`111,5 MB → 204 KB`), reduce `texture_desc_cache.json` (`20,1 MB → 123 KB`) y elimina nodos HD exclusivos de 3D — ahorrando **156–159 MB de RAM** en Trimui Brick con **`0 kB` de swap** en el Acto 1.
- **Interfaz Nativa por Relación de Aspecto**: Overlay `4:3 (1024×768)` para Trimui Brick y `3:2 (720×480)` para Anbernic RG34XXSP, con logotipo 2D ampliado en la pantalla de título (`--big-logo`).
- **Controles Ergonómicos por Dispositivo**: Adapta automáticamente los atajos de pociones entre consolas de una sola cruceta (`brick-quick`) y consolas con doble joystick (`dpad`).
- **Soporte de DLC (`nn::aoc`) y Modo Legado para Warlock**: Lee metadatos `.cnmt` desempaquetados mediante `--aoc <dir>` para habilitar DLC de tu propiedad (incluido *Reign of the Warlock* a 60 FPS en Legado 2D).

---

## Dispositivos Compatibles

| Dispositivo | SoC / GPU | RAM | Pantalla | Ruta de Instalación | Overlay / Modo |
|---|---|---|---|---|---|
| **Trimui Brick** | Allwinner A133P (4× A53) / PowerVR GE8300 | 1 GB | `1024×768` (4:3) | `/mnt/mmc/ports/d2r-brick` | `brick-mod` / `brick-quick` |
| **Anbernic RG34XXSP** | Allwinner H700 (4× A53) / Mali-G31 | 2 GB | `720×480` (3:2) | **`/mnt/sdcard/ports/d2r-brick` (TF2)** | `rg34-mod` / `dpad` |

> **Nota para RG34XXSP:** Instala siempre en **TF2 (`/mnt/sdcard`)**. Al colocar el lanzador en `/mnt/sdcard/ROMS/Ports/Diablo II Resurrected.sh`, muOS lo muestra automáticamente a través de `/mnt/union/ROMS/Ports/` sin tocar TF1 (`/mnt/mmc`).

---

## Controles por Dispositivo

El lanzador selecciona `--potion-mode` automáticamente según la consola (configurable con `--potion-mode <auto|dpad|brick-quick|brick-l1|brick-r1|brick-fn>` o `D2R_POTION_MODE`).

| Acción | **Trimui Brick** (`brick-quick`, por defecto) | **Anbernic RG34XXSP** (`dpad`, por defecto) |
|---|---|---|
| **Movimiento** | `Cruceta (D-pad)` | `Joystick Analógico Izquierdo` |
| **Pociones del Cinturón 1–4** | **`L1 + Y`** (1 `←`) / **`L1 + X`** (2 `↑`) / **`L1 + B`** (3 `↓`) / **`L1 + A`** (4 `→`) *(sin dejar de moverte)* | **`Cruceta (D-pad)` independiente** (`←` / `↑` / `↓` / `→`) |
| **Poción Rápida (1 toque)** | **`F1`** (Ranura 1 `←`), **`F2`** (Ranura 2 `↑`) *(sin dejar de moverte)* | — |
| **Poción para Mercenario** | **`L2 + (L1+Y/X/B/A o F1/F2)`** | **`L2 + Cruceta`** |
| **Mostrar Botín / Pestaña Izq.** | **`L1`** solo *(seguro al caminar)* | **`L1`** |
| **Cambiar Legado ↔ HD** | **`F1 + F2`** | **`L3 + R3`** |
| **Nuevo / Cambiar Personaje** | **`Start (+)`** / **`X`** en el Menú Principal | **`Start (+)`** / **`X`** en el Menú Principal |

---

## Inicio Rápido (BYOG)

### 1. Instalar Dependencias y Compilar
En Debian/Ubuntu (host `x86_64`):
```bash
sudo apt-get install -y gcc-aarch64-linux-gnu libc6-dev-arm64-cross qemu-user libegl-dev libgles-dev python3 curl
make deps
make
make test
```

### 2. Desempaquetar Tu Volcado Legal de Switch
Utiliza `tools/nspextract.py`, `hactool` (con tu propio `prod.keys`) y `tools/nsotool.py`:
```bash
# Extraer contenedores NSP y verificar hashes NCA
python3 tools/nspextract.py game/ base.nsp update.nsp

# Extraer ExeFS/RomFS con hactool en game/update/exefs y game/update/romfs
# y desempaquetar el NSO principal en game/img/main.img
python3 tools/nsotool.py unpack game/update/exefs/main game/img/main.img

# (Opcional) Extraer la Sección 0 de tu .cnmt.nca de DLC en game/aoc/<title_id>/
```

### 3. Traducir Shaders y Generar el Overlay
```bash
# Traducir shaders Maxwell integrados y empaquetados a GLSL ES 3.2
python3 tools/shader/embedded.py game/img/main.img out/glsl
python3 tools/shader/translate_all.py

# Generar overlay offline optimizado (--profile brick o rg34)
python3 tools/mkbrickmod.py --profile brick --big-logo --wave4-fast --out brick-mod/mods/brick/brick.mpq
python3 tools/mkbrickmod.py --profile rg34  --big-logo --wave4-fast --out rg34-mod/mods/brick/brick.mpq
```

### 4. Desplegar en la Consola (muOS)
Copia una sola vez `game/main.img`, `game/romfs` y las librerías ARM64 `libc++.so.1` / `libc++abi.so.1` / `libunwind.so.1` a la consola, y luego despliega:
```bash
# Trimui Brick (USB ADB o SSH)
ADB_SERIAL=<serial> DEVICE=brick sh port/deploy.sh

# Anbernic RG34XXSP (solo TF2 /mnt/sdcard)
ADB_SERIAL=<serial> DEVICE=rg34 sh port/deploy.sh
```
Ejecuta **Explore Content → Ports → Diablo II Resurrected** en muOS. Puedes elegir el idioma con `D2R_LANG` (p. ej. `es_ES.UTF-8`, `en_US.UTF-8`, `ko_KR.UTF-8`, `ja_JP.UTF-8`, `zh_CN.UTF-8`).

---

## Estructura del Repositorio

| Ruta | Descripción |
|---|---|
| `loader/` | Cargador de imágenes ARM64 NSO, enlazador dinámico y parches de optimización build 95035 (`nsoload.c`) |
| `runtime/` | Servicios Switch Horizon OS (`os`, `fs`, `device`, `pad`, `services`/`nn::aoc`, `audio`, `movie`) y renderizador NVN→GLES 3.2 |
| `tools/` | `nsotool.py`, `nspextract.py`, `casc.py`, `mkbrickmod.py`, `make_slim_romfs.py` y traductor Maxwell→GLSL (`tools/shader/`) |
| `port/` | Lanzador universal muOS Ports (`Diablo II Resurrected.sh`) y script de despliegue (`deploy.sh`) |
| `tests/` | Módulos Switch sintéticos (`fixture`, `rtfixture`), pruebas de mando, AOC, renderizador y optimizador de shaders |
| `bench/` | Microbenchmarks de GPU, texturas y memoria |
| `scripts/` | Script reproducible de cabeceras y dependencias (`setup-deps.sh`) |

---

## Aviso Legal y Licencia

- Este proyecto es una capa de compatibilidad de código abierto independiente y **no está afiliado, respaldado ni asociado con Blizzard Entertainment ni Nintendo**.
- No se incluye ni distribuye código, arte, audio, claves ni DLC con derechos de autor. Los usuarios deben poseer y volcar legalmente su propia copia.
- Distribuido bajo la licencia **GNU General Public License v3.0** — consulta [LICENSE](../LICENSE) y [THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md).
