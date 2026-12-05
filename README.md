# Q2 Customizer (`q2-customizer`)

A lightweight **Q2 Pod** card app for **Shanling Q2** that lets you switch **custom fonts** and **Now Playing background images** directly on the device—no firmware flashing required.

## Features
- **Fonts**: Place any compatible TrueType (`.ttf`) font into `.customizer/fonts/` and switch between them (or restore **Stock Font**). Only replaces `default.ttf` via `mount --bind`, preserving native `bold.ttf` / `classic-light.ttf`.
- **Now Playing Background**: Place `.png` / `.jpg` backgrounds (recommended `375 × 288`) into `.customizer/backgrounds/` and switch between them or **Stock (Solid Color)**.
  - **On-device thumbnail previews**: Automatically decodes and generates `128 × 128` JPEG thumbnails on the Q2 using `stb_image` + `stb_image_write` for Q2 Pod's native `art` list view.
  - **True-color rendering**: Binds to `menu_coverflowdown.png` so Minimal theme preserves original RGB colors without monochrome desaturation.
- **Respects your `Boot to` setting**: Never modifies `/mnt/data/boot-target` or overwrites Rockbox / RockWheel boot choices.
  - To auto-apply on every boot, manually choose **System settings → Power → Boot to → Customizer Boot** after selecting your font or background.

## Installation
1. Install from **Library → App Store** (or unzip `q2-customizer-v1.0.1.zip` to the root of your microSD card so `.customizer/q2-customizer` exists).
2. Drop your own `.ttf` fonts into `.customizer/fonts/` and custom images into `.customizer/backgrounds/`.
3. Open **Library → Apps → Customizer** on your Q2, pick your font/background, and select **System settings → Power → Boot to → Customizer Boot** if you want it applied automatically on boot.

> **Safe fallback:** Hold **Play/Pause** at power-on (or remove the SD card) to bypass custom boot mounts and boot straight into stock Q2 Pod.

## Building from Source
Requires [Zig](https://ziglang.org/) (0.17+):
```sh
zig cc -target mipsel-linux-musleabi -mcpu=mips32r2+nan2008 -msoft-float -static -Os -Wall -Wextra -Wno-unused-function -o .customizer/q2-customizer src/q2-customizer.c -lm
```
