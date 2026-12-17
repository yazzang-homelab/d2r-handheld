# Third-Party Notices

`d2r-handheld` is licensed under the GNU General Public License v3.0 (see [LICENSE](LICENSE)).

## Bundled Third-Party Software

### `third_party/bcdec/bcdec.h`
- **Author**: Sergii "iOrange" Kudlai (2022)
- **License**: Dual-licensed under the MIT License or The Unlicense (public domain).
- **Usage**: Block Compression (BC1–BC7) software decoding and ETC2/EAC transcoding support.

## External / Optional Build & Runtime Dependencies (Not Bundled)

When building or preparing your own game dump locally, you may use the following third-party software under their respective licenses:

- **SDL2 headers** (fetched by `scripts/setup-deps.sh`) — zlib License
- **Khronos EGL / OpenGL ES / KHR headers** (`libegl-dev`, `libgles-dev`) — Apache-2.0 / MIT License
- **LLVM `libc++`, `libc++abi`, `libunwind`** (runtime `.so` on target ARM64 device) — Apache-2.0 with LLVM Exception
- **hactool** (optional user tool for unpacking legally owned Switch NSP/NCA dumps) — ISC License
- **envytools** (optional shader disassembly reference) — MIT License
- **FFmpeg** (optional video decoding reference) — LGPL-2.1+ / GPL-2.0+
