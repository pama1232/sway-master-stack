# sway-mstack

[![CI](https://github.com/pama1232/sway-master-stack/actions/workflows/ci.yml/badge.svg)](https://github.com/pama1232/sway-master-stack/actions/workflows/ci.yml)
[![Release](https://img.shields.io/badge/release-2.4.0-blue.svg)](https://github.com/pama1232/sway-master-stack/releases/tag/v2.4.0)
[![Platform](https://img.shields.io/badge/Sway%20%7C%20SwayFX-orange.svg)](https://swaywm.org/)
[![License](https://img.shields.io/badge/license-MIT-green.svg)](LICENSE)

English | [Русский](README_ru.md)

![sway-mstack demo](demo.gif)

> [!NOTE]
> The demo was recorded in **SwayFX** with `animation_duration_ms 200`.
> Vanilla Sway can show a one-frame step when a window opens or closes.
> Swapping existing windows does not flicker; SwayFX only smooths the
> appearance and disappearance of windows.

Automatic master/stack tiling for Sway, implemented as a small IPC daemon.
Sway has manual tiling: you split, move and resize containers yourself.
`sway-mstack` adds the missing layout. One window becomes the master on the
left, the rest go into a stack on the right, and the standard `move` bindings
give you dwm-style zoom. The daemon runs as a normal Sway client, talks over
`$SWAYSOCK`, and does not patch the compositor or require new keybindings.

```text
+---------------------------+----------------------+
|                           |       Stack 1        |
|                           +----------------------+
|         Master            |       Stack 2        |
|                           +----------------------+
|                           |       Stack 3        |
|           55%             |         45%          |
+---------------------------+----------------------+
```

## Features

- Automatic master/stack layout on every workspace. The newest window becomes
  the master immediately; the previous master joins the top of the stack.
  Floating windows that become tiled are promoted the same way.
- Zoom with the standard bindings. A stacked window moves to the master with
  `move left` in one direct swap. The master keeps the native move and can
  travel to the left output; `move right` first restores a remembered zoom,
  otherwise swaps it with the stack top. From the stack, `move right` joins
  the next output's stack and takes focus with it. The full table is in
  [Usage](#usage).
- `move up` and `move down` on the master swap it with the top or bottom of the
  stack in one batch, without an intermediate full-width frame.
- Mouse drag keeps the layout. Drop on the left edge of the master to promote;
  drop to the right of the master to join the top of the stack; drop on a stack
  edge to reorder; drop onto another stack window to swap places. On another
  output the drop zone decides too: the stack side keeps that output's master
  and focus moves with the window.
- Standard bindings are intercepted at runtime: the daemon reads `GET_CONFIG`,
  temporarily replaces only the effective top-level `move up`/`move down`/
  `move right`/`move left` binds, and restores them on exit. Your config is
  never modified.
- Fullscreen windows are left alone. A window spawned during fullscreen is
  queued and promoted when the last fullscreen exits.
- Windows stay on their output when the master closes, and focus stays on the
  workspace. Spawn snapshots are checked against the live tree before use.
- No compositor patch, plugin, custom Sway build or config file. The release
  build takes about 2–3 MB RSS; the bench measures 0 ms CPU while idle.

## Install

No package yet. Requirements: clang >= 19 (C23), Meson >= 1.3, Ninja, lld,
json-c, pkgconf.

Arch Linux:

```sh
sudo pacman -S --needed clang lld meson ninja json-c pkgconf
```

Ubuntu 24.04 ships clang 18, which lacks C23 `constexpr`. Install clang 19 or
newer from [apt.llvm.org](https://apt.llvm.org/).

Build and install:

```sh
git clone https://github.com/pama1232/sway-master-stack.git
cd sway-master-stack

CC=clang meson setup build --buildtype=release
meson compile -C build
sudo meson install -C build
```

`meson install` also creates the `sway-master-stack` compatibility symlink.
The canonical binary is `sway-mstack`. For a portable x86-64 binary that is
not tied to the build host CPU, add `-Dnative=false` to `meson setup`.

If you want to maintain an AUR or distro package, open an issue.

## Setup

Add to `~/.config/sway/config`:

```sway
exec sway-mstack
```

Optional master share:

```sway
exec sway-mstack 60
```

Range 10..90, default 55.

## Usage

| Action | On the master | On a stacked window |
| --- | --- | --- |
| `move left` | Native move, can travel to the left output | Promote to master |
| `move right` | Restore the remembered zoom, otherwise swap with the stack top | Move to the right output's stack and take focus; otherwise promote |
| `move up` / `move down` | Swap with the stack top / bottom | Native move |
| Mouse drag | Left edge promotes; right of the master joins the stack top; a stack drop on another output keeps its master | Edges reorder; center swaps |

No new keybindings are needed. The daemon replaces the effective top-level
`move` binds at runtime and restores them when it exits, so your Sway config
stays untouched.

## Troubleshooting

Run the daemon with debug logging:

```sh
SMS_DEBUG=1 sway-mstack
```

Start it inside a Sway session so `$SWAYSOCK` is set.

## How it compares

- **Stock Sway** has manual splits and containers. It does not maintain a master
  area, stack order or zoom memory.
- **autotiling** flips the split orientation as windows open. It does not keep a
  master/stack invariant or zoom state.
- **swayr** is a window and workspace switcher, not an automatic layout daemon.
- **SwayFX** is a Sway fork with animations, blur and rounded corners.
  `sway-mstack` runs on both stock Sway and SwayFX; use SwayFX if you want
  animated transitions.

## Development

The daemon is one C23 translation unit built with Meson. See
[CONTRIBUTING.md](CONTRIBUTING.md) for the build, test and commit rules,
[SPEC.md](SPEC.md) for the normative behavior contract,
[ARCHITECTURE_en.md](ARCHITECTURE_en.md) for the internal design, and
[tests/README.md](tests/README.md) for the test harness.

## License

[MIT](LICENSE) © 2026 pama1232

AI assistance: DeepSeek V4.1 Flash.
