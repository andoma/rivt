# rivt

A modern Linux terminal emulator written in C++20 with first-class tmux integration.

## Highlights

- **Splits, tabs, and windows** — vertical/horizontal split panes, tabbed windows, and multi-window support built in
- **Inline search** — search scrollback with highlighted matches, navigate between results with keyboard shortcuts
- **Native tmux control mode** — connects via `tmux -CC` and renders tmux panes, tabs, and splits as native UI elements with proper scrollback, search, and clipboard
- **GPU-accelerated rendering** — OpenGL 3.3+ renderer with FreeType/HarfBuzz font shaping, LCD subpixel antialiasing, and color emoji support
- **Inline images** — Kitty graphics protocol for displaying images directly in the terminal
- **Fast and lightweight** — single-threaded, epoll-driven event loop with dirty-line tracking so only changed content is re-rendered
- **Kitty keyboard protocol** — full support for advanced key reporting used by modern TUI applications
- **Clipboard integration** — OSC 52 with Kitty extended clipboard protocol for text and image clipboard access

## Build

Dependencies (install via your package manager):

```
freetype2 harfbuzz fontconfig
xcb xcb-keysyms xcb-icccm xcb-xkb xkbcommon xkbcommon-x11 x11-xcb x11
egl glesv2 gl
openssl
```

The QUIC remote transport (`RIVT_QUIC`, on by default) downloads pinned
picoquic and picotls from GitHub at configure time, so the first configure
needs git and network access. Pass `-DRIVT_QUIC=OFF` to build without it.

If freetype2 is not found, only the `rivtd` daemon is built. Pass
`-DRIVT_UI=ON` to make a missing UI dependency a configure error instead.

On Ubuntu/Debian:

```bash
sudo apt install build-essential cmake ninja-build pkg-config git \
  libssl-dev libfreetype-dev libharfbuzz-dev libfontconfig-dev \
  libxcb1-dev libxcb-keysyms1-dev libxcb-icccm4-dev libxcb-xkb-dev \
  libxkbcommon-dev libxkbcommon-x11-dev libx11-xcb-dev libx11-dev \
  libegl-dev libgles2-mesa-dev libgl-dev
```

Build:

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release .
cmake --build build
```

## Install

```bash
sudo ninja -C build install
```

This installs `rivt` to `/usr/local/bin` by default. To change the prefix:

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr .
```

### Set as default terminal (Debian/Ubuntu)

```bash
sudo update-alternatives --install /usr/bin/x-terminal-emulator x-terminal-emulator /usr/local/bin/rivt 50
sudo update-alternatives --set x-terminal-emulator /usr/local/bin/rivt
```

## Usage

Standalone terminal:

```bash
rivt
```

Connect to a tmux session:

```bash
rivt tmux -CC new -A -s main
```

## Remote sessions

`rivtd` is a session daemon for Linux machines you connect into. It owns
the shells, so sessions survive disconnects, sleep and network changes;
`rivt --connect <name>` attaches to them from another machine, with no SSH
or VPN. Devices find and trust each other through a small rendezvous
service you host (`spike/rendezvous/`) and pairing codes.

In short, once the rendezvous is deployed:

```bash
# on the server
rivtd join <code>        # code from `rivt pair` / `rivtd pair` on a member
rivtd install            # systemd --user service, listens on udp/7433

# on the client
rivt join <code>
rivt --connect <server-name>
rivt --connect <server-name> --session <task>   # one named session per window
```

The first device founds the set with `rivt join` or `rivtd join` and no
code. See [doc/manual.md](doc/manual.md) for the full setup, including
keeping the daemon running after logout, upgrades and limitations.

## License

MIT
