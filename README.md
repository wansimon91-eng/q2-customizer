# Q2 Customizer (`q2-customizer`)

A lightweight, single-folder **Q2 Pod** card app (`takeover=1`) for **Shanling Q2** that lets you switch **custom fonts** and **Now Playing background images** and apply them automatically on every boot—with zero external folders, zero `/mnt/data/boot-target` writes, and full preservation of firmware translations.

## How It Works (Single-Folder Lifecycle)
Everything lives strictly inside `.customizer/`—App Store Install and Remove are 100% self-contained with zero leftover folders or orphan `Boot to` entries:
- **At boot** (when the user explicitly chooses **System settings → Power → Boot to → Customizer**): `S90play` runs `q2-customizer` before `/tmp/q2-bt` exists. `q2-customizer` applies your saved bind mounts in `< 0.2 s` and exits immediately into Q2 Pod.
- **From Library → Apps → Customizer** (when `/tmp/q2-bt` exists): `q2-customizer` opens a clean full-screen `/dev/fb0` selector (with live Now Playing background preview), saves your selection, applies the bind mounts, and returns straight into Q2 Pod.
- **Never modifies `/mnt/data/boot-target`**: Existing Rockbox / RockWheel `Boot to` choices are never overwritten.
- **Preserves Now Playing layout & translations**: Patches the device's live `/release/assets/default/raw/ui/playing_page.bin` at runtime—injecting only the root window's `bg_image` properties while keeping every child widget and `tr_text` translation byte-for-byte intact. *(Now Playing custom backgrounds apply to **Minimal** and **Modern** themes only.)*

## Controls (In-App Menu)
- **Prev / Next buttons** (or touch wheel): Move selection up / down
- **Centre button**: Open submenu / pick font or background
- **Back button**: Return to menu / Save, apply & return to Q2 Pod

## Installation
1. Install from **Library → App Store** (or unzip `q2-customizer-v1.1.0.zip` to the root of your microSD card).
2. Drop your own `.ttf` fonts into `.customizer/fonts/` and `.png` / `.jpg` images (recommended `375 × 288`) into `.customizer/backgrounds/`.
3. Open **Library → Apps → Customizer** to pick your font/background.
4. *(Optional, for auto-apply on every boot)*: Go to **System settings → Power → Boot to → Customizer**. Hold **Play/Pause** at power-on to skip anytime.

## Building from Source
Requires [Zig](https://ziglang.org/) (0.17+):
```sh
zig cc -target mipsel-linux-musleabi -mcpu=mips32r2+nan2008 -msoft-float -static -Os -Wall -Wextra -Wno-unused-function -o .customizer/q2-customizer src/q2-customizer.c -lm
```
