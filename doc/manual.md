# rivt manual

rivt lets you attach to persistent terminal *sessions* on other
machines, reached by name through a small coordination service, with no
SSH and no VPN. It is also a plain local terminal.

There are two roles, set up **independently**:

- **Server** — a machine you connect *into*. Runs the `rivtd` daemon,
  which owns the shells so sessions survive disconnects. Linux only.
- **Client** — a machine you connect *from*, using the `rivt` UI (which
  is also your local terminal). Linux or macOS.

A machine can be both: just do the server setup and the client setup on
it. There is no combined mode — the two are wholly separate.

Every machine, of either role, is a **device** in your **device set**
(like a Tailscale tailnet): membership is what lets devices trust each
other. See `doc/remote-design.md` for internals.

---

## Prerequisite: the rendezvous (once, ever)

Both roles need a **rendezvous**: a Cloudflare Worker + Durable Object
you host. It lets devices find each other by name and stores the signed
membership log. It is untrusted — it cannot read sessions or join your
set.

Deploy it once from `spike/rendezvous/` (`wrangler deploy`) and note its
URL, e.g. `https://rivt-rendezvous.<you>.workers.dev`. You never type
this URL on most devices: it travels inside pairing codes. A brand-new
`workers.dev` subdomain can take a few minutes to get its TLS
certificate; until then HTTPS requests fail with a handshake error.

Then give the Worker a Cloudflare TURN key, so devices that cannot reach
each other directly or by hole punching can fall back to a relay. Create
one under **Realtime → TURN Server** in the dashboard and store it:
```
wrangler secret put TURN_KEY_ID
wrangler secret put TURN_KEY_API_TOKEN
```
Without it, `/turn/credentials` returns an error and connections across
NATs or corporate firewalls fail with "no punched/relayed path".

The very first device you set up (server or client, doesn't matter)
**founds** the set: at its join prompt, press Enter instead of pasting
a code, and give the rendezvous URL once. Every other device then
**joins** with a pairing code minted from an existing member
(`rivt pair` or `rivtd pair`).

---

## Server setup (`rivtd`, Linux)

### 1. Build & install
```
cmake -B build -G Ninja -DRIVT_UI=OFF .    # daemon only, no graphics deps
cmake --build build
```
No install step: `rivtd join`/`rivtd install` below copy the binary to
`~/.local/bin/rivtd`, so the service keeps working when the OS image is
refreshed but `$HOME` persists. (`sudo cmake --install build` still
works for a system-wide prefix.)
Needs a C++20 compiler, CMake+Ninja, OpenSSL headers, and network access
at configure time (fetches pinned picoquic). Runtime deps are just
libc/libstdc++/libcrypto.

### 2. Enroll and run
```
rivtd join <code>      # paste a code from `rivtd pair`/`rivt pair` on a member
```
This joins the set (learning the rendezvous URL from the code), then
offers to install and start the background service. Accept it, or run it
yourself:
```
rivtd install                            # ~/.local/bin/rivtd --listen (udp/7433)
sudo loginctl enable-linger $USER        # keep running at boot / after logout
```
Upgrading later is `cmake --build build && ./build/rivtd install`: the
new binary replaces `~/.local/bin/rivtd` and the running daemon re-execs
it with sessions intact.

That's it — the box publishes itself under its hostname and is now
reachable by name.

To make this the founding device instead, run `rivtd join` with no code
and press Enter.

### Surviving logout: linger, and hostile images

A `systemd --user` service dies with your last login unless lingering is
on for your user — that's the `loginctl enable-linger` above (use sudo:
non-root goes through polkit, which needs an agent and a login session
you may not have). Check it with:
```
loginctl show-user $USER -p Linger     # Linger=yes / Linger=no
```
The flag is a file under `/var/lib/systemd/linger/`, i.e. on the OS
image: a refreshed image resets it to `no` even though `~/.local/bin/rivtd`
and the unit in `$HOME` survive. Re-check after every refresh.

Minimal/provisioned images can fight back in layered ways: no
`pkttyagent` (non-root loginctl fails with a bare "No such file or
directory"), a polkitd that won't start, or users provided by an NSS
overlay that a long-running logind can't resolve (enable-linger returns
ENOENT even as root). For the last one, write the flag by hand and
restart logind so it re-reads NSS:
```
sudo touch /var/lib/systemd/linger/$USER
sudo systemctl restart systemd-logind
```
On provisioned dev boxes this is often the only variant that works, so
keep it around; it is what to run after each image refresh.

If the login stack is too broken to bother, bypass it entirely with a
system-level unit — pid1 resolves the user itself and no
logind/linger/polkit is involved:
```
sudo rivtd install --system     # per-user unit rivtd-<you>.service
```
Several users can do this on one box: units are per-user, control
sockets are per-uid, and a second daemon picks a free QUIC port
automatically (clients dial directory candidates, not a fixed port).

### Server admin
```
rivtd --fingerprint    # identity + config paths
rivtd pair             # mint a code to add another device
rivtd --upgrade        # re-exec a new build in place; sessions/PTYs/clients survive
rivtd --listen [port]  # run in the foreground (default udp/7433)
rivtd install          # copy to ~/.local/bin, (re)install the systemd --user
                       # service, upgrade a running daemon in place
rivtd install --system # system-level unit instead (see above)
```

---

## Client setup (`rivt`, Linux or macOS)

### 1. Build
Linux:
```
cmake -B build -G Ninja .
cmake --build build && sudo cmake --install build
```
macOS:
```
brew install openssl@3
cmake -B build -G Ninja .
cmake --build build
cmake --install build --prefix /Applications              # -> /Applications/rivt.app
ln -sf /Applications/rivt.app/Contents/MacOS/rivt ~/.local/bin/rivt   # CLI verbs
```
The bundle links Homebrew dylibs by absolute path: it runs on the machine
that built it, not on a colleague's. Debug builds carry AddressSanitizer
(slower, great crash reports); use `-DCMAKE_BUILD_TYPE=Release` for the
copy you live in.

### 2. Enroll
```
rivt join <code>       # paste a code from `rivt pair`/`rivtd pair` on a member
```
Joins the set (rendezvous URL comes from the code) and writes this
device's trust bundle. No daemon, nothing to run in the background.

To make this the founding device instead, run `rivt join` with no code
and press Enter.

### 3. Connect
```
rivt --connect devbox            # by name (via the directory)
rivt --connect 10.0.0.5:7433     # or a direct address
```
Attaches to the newest session on that server (creating one if none).
The session lives in the server's `rivtd`: drop the connection or close
the window and it keeps running; reconnect and it's exactly as you left
it, scrollback and split layout restored.

A server can hold any number of sessions. To keep one per task, each in
its own window, name them:
```
rivt --connect devbox --session backend   # attach to "backend", creating it if missing
rivt --connect devbox --session infra     # a second, independent session
rivt --connect devbox --new               # always start a new unnamed session
```
The session name shows in the window title. Names are not unique on the
daemon: if two sessions share one (say, two windows created it at the
same moment), `--session` attaches to the newest.

### Client admin
```
rivt pair              # mint a code to add another device
rivt                   # plain local terminal (no daemon, no persistence)
```

---

## Using a rivt window

Applies to any rivt window, local or connected to a server:

| Keys | Action |
|---|---|
| Ctrl+Shift+N | new window |
| Ctrl+Shift+T | new tab |
| Ctrl+Shift+D / E | split right / below |
| Ctrl+Shift+W | close pane |
| Ctrl+Shift+←↑↓→ | move focus between panes |
| Alt+1…9 | switch tab |
| Ctrl+Shift+F | search scrollback |
| Ctrl+Shift+C / V | copy / paste |
| Ctrl+Shift + / − / 0 | font size up / down / reset |

**Pasting images.** When the clipboard holds an image and no text,
paste saves the image to a file and pastes the file's path instead. In a
window connected to a server, the file is created *on the server*
(`paste/` next to the daemon socket, e.g. `/run/rivt-<uid>/paste/`), so
programs there can open it: paste a screenshot into Claude Code running
on the server and it attaches the image. In a local window the file goes
to `$TMPDIR/rivt-paste` (macOS) or `$XDG_RUNTIME_DIR/rivt/paste` (Linux).
Files are private to you and deleted after a day. Needs a rivtd that
supports uploads; an older one shows a notice instead. Not available in
tmux windows.

**X11 forwarding.** Like `ssh -Y`: X programs started in a session on a
server (`xeyes`, a plot window, `gitk`) open their windows on the display
of the machine you are sitting at. Off by default on both ends:

- On the server, `touch ~/.config/rivt/serve-x11`. Sessions created
  after that get `DISPLAY=:10` (or the next free number), served by
  rivtd. Sessions that already exist keep running without X11, because
  their shells' environment is fixed.
- On the client, start with `rivt --connect <name> --forward-x11`, or
  `touch ~/.config/rivt/forward-x11` to always allow it. On Linux it uses
  your `$DISPLAY` (Xorg, or XWayland under Wayland). On macOS it needs
  XQuartz.

This gives the server full access to your display, including what you
type in other windows, so turn it on only for servers you trust. Your X
cookie never leaves your machine: the server needs none, and rivt adds
your local cookie to each connection. X programs exit when the window
that forwards them disconnects or detaches, as with ssh. Expect the speed
of `ssh -Y` over the same network: fine for dialogs, terminals and plots,
slow for browsers.

---

## Reference

### Files (per device)
- `~/.local/state/rivt/device_key.pem` — private device key (0600)
- `~/.local/state/rivt/device_cert.pem` — self-signed cert
- `~/.local/state/rivt/membership.log` — the verified device set
- `~/.config/rivt/rendezvous` — rendezvous URL (one line)
- `~/.config/rivt/serve-x11`: server: give new sessions an X11 display
- `~/.config/rivt/forward-x11`: client: forward X11 (as `--forward-x11`)
- `~/.config/rivt/authorized_certs.pem` — QUIC trust bundle, derived
  from the membership log (never hand-edited)
- `$XDG_RUNTIME_DIR/rivt/daemon.sock` — local daemon socket (server)

### Environment
- `RIVT_RENDEZVOUS` — rendezvous URL (overrides the config file)
- `RIVT_STATE_DIR`, `XDG_CONFIG_HOME` — relocate state/config
- `RIVT_QUIC_IDLE_MS` — QUIC idle timeout (default 60000)
- `RIVT_QUIC_DEBUG=1` — QUIC packet/event trace to stderr
- `RIVT_SERVE_X11`, `RIVT_FORWARD_X11`: `1`/`0` override the files
  above

### Identity
Delete `device_key.pem` for a fresh identity (must re-pair). Delete only
`device_cert.pem` to keep the key and refresh the cert (do this once if
you built before certs carried a unique subject).

---

## Current limitations

- **UDP only.** Direct, hole-punched and TURN-relayed paths all use
  UDP; the TURN client ignores TCP/TLS relay URLs, so a network that
  blocks outbound UDP entirely cannot connect.
- **Kitty graphics** are not carried in remote snapshots (they reappear
  when the app redraws).
