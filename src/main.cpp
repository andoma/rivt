#include "core/window.h"
#include "remote/remote_client.h"
#include "net/rendezvous.h"
#include "net/identity.h"
#include "net/pairing.h"
#include "net/membership.h"
#include "core/event_loop.h"
#include "core/config.h"
#include "core/debug.h"

#include <climits>
#include <clocale>
#include <cstdio>
#include <cstring>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>
#include <memory>
#include <algorithm>

#ifndef __APPLE__
extern "C" { extern char **environ; }
#endif

using namespace rivt;

// Known one-time leaks in system libraries, reported by LeakSanitizer in
// Debug builds at clean exit. Baked in so no LSAN_OPTIONS env is needed
// (lsan_suppressions.txt kept for ad-hoc additions).
extern "C" const char *__lsan_default_suppressions() {
    return "leak:libfontconfig\n"
           "leak:libexpat\n"
           "leak:libEGL_nvidia.so\n"
           "leak:libnvidia-glsi.so\n";
}

static volatile sig_atomic_t got_sigchld = 0;
static volatile sig_atomic_t got_term = 0;

static void sigchld_handler(int) {
    got_sigchld = 1;
}

// SIGTERM/SIGINT are a clean shutdown (logout, kill, ^C): windows close
// properly, so throwaway daemon sessions are killed. SIGKILL/crash sends
// nothing and sessions survive — that's the recovery feature.
static void sigterm_handler(int) {
    got_term = 1;
}

// Finder and launchd start a process with cwd "/", which would become
// the start directory of every shell in the window. Move to $HOME in
// that case. A start from a shell keeps that shell's cwd.
static void use_home_if_no_cwd() {
    char buf[PATH_MAX];
    if (!getcwd(buf, sizeof buf) || strcmp(buf, "/") != 0) return;
    const char *home = getenv("HOME");
    if (!home || !*home) return;
    if (chdir(home) != 0) rivt::logmsg("cannot chdir to %s\n", home);
}

int main(int argc, char *argv[]) {
    setlocale(LC_ALL, "");

    // Membership verbs (foreground, no window). `rivt join` is the
    // client enrollment: join a set (or found one) — no daemon/systemd.
    // "setup" is the legacy spelling.
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            printf(
                "rivt — terminal with resumable remote sessions.\n"
                "Local shells by default; sessions on paired rivtd boxes\n"
                "survive disconnects, sleep and network changes.\n"
                "\n"
                "usage:\n"
                "  rivt                     local terminal\n"
                "  rivt --pick              open the device picker (also Cmd/Ctrl-Shift-N)\n"
                "  rivt --connect <name>    attach to a paired rivtd box (newest session)\n"
                "      --session <s>        attach to session <s> there, creating it if\n"
                "                           missing: one named session per task/window\n"
                "      --new                start a new session instead\n"
                "      --forward-x11        let X clients in remote sessions open windows\n"
                "                           on this display (like ssh -Y; also on with the\n"
                "                           file ~/.config/rivt/forward-x11). The server's\n"
                "                           rivtd needs ~/.config/rivt/serve-x11.\n"
                "  rivt join [code]         join your device set — paste a code from\n"
                "                           `rivt pair` / `rivtd pair` on a paired device,\n"
                "                           or run with no code to found a new set\n"
                "  rivt pair                print an invite code for another device\n"
                "\n"
                "options:\n"
                "  --debug, -d              verbose logging\n"
                "\n"
                "Getting started: `rivt join` here, `rivtd join <code>` on the box you\n"
                "want to reach, then `rivt --connect <name>`.\n");
            return 0;
        }
        if (!strcmp(argv[i], "join") || !strcmp(argv[i], "setup")) {
            std::string code;
            for (int j = 1; j < argc; j++)
                if (argv[j][0] != '-' && strcmp(argv[j], "join") != 0 &&
                    strcmp(argv[j], "setup") != 0) { code = argv[j]; break; }
            printf("rivt — join a device set\n\n");
            if (!rivt::net::interactive_enroll(code)) return 1;
            printf("\nDone. Connect to a device with:  rivt --connect <name>\n");
            return 0;
        }
        if (!strcmp(argv[i], "pair")) {
            auto id = rivt::net::Identity::load_or_create();
            return id && rivt::net::pair_invite(*id) ? 0 : 1;
        }
    }
    signal(SIGCHLD, sigchld_handler);
    signal(SIGTERM, sigterm_handler);
    signal(SIGINT, sigterm_handler);

    // Parse global flags
    bool remote = false;      // daemon-backed sessions + resume all (opt-in)
    bool pick = false;        // open straight to the device picker
    std::string remote_socket;
    // Device name or host[:port] of a rivtd box; open_remote parses it.
    std::string connect_host;
    std::string connect_session;  // --session: attach-or-create by name
    bool connect_new = false;     // --new: always a fresh session
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--debug") == 0 || strcmp(argv[i], "-d") == 0) {
            debug_enabled() = true;
        } else if (strcmp(argv[i], "--remote") == 0) {
            remote = true;
        } else if (strcmp(argv[i], "--pick") == 0) {
            pick = true;
        } else if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            remote_socket = argv[++i];
        } else if (strcmp(argv[i], "--connect") == 0 && i + 1 < argc) {
            connect_host = argv[++i];
        } else if (strcmp(argv[i], "--session") == 0 && i + 1 < argc) {
            connect_session = argv[++i];
        } else if (strcmp(argv[i], "--new") == 0) {
            connect_new = true;
        } else if (strcmp(argv[i], "--forward-x11") == 0) {
            rivt::RemoteClient::set_forward_x11(true);
        }
    }
    // Trusted X11 forwarding hands the server the local display: only
    // when asked for, per run or per device.
    if (rivt::net::config_switch("forward-x11")) rivt::RemoteClient::set_forward_x11(true);
    if ((!connect_session.empty() || connect_new) && connect_host.empty()) {
        rivt::logmsg("rivt: --session and --new need --connect <name>\n");
        return 2;
    }
    if (!connect_session.empty() && connect_new) {
        rivt::logmsg("rivt: use either --session or --new, not both\n");
        return 2;
    }

    use_home_if_no_cwd();

    Config base_config;
    EventLoop loop;
    std::vector<std::unique_ptr<Window>> windows;

    std::function<void(Pane *)> create_tmux_window;
    std::function<void()> create_window;
    // (attach_sid, persistent): sid 0 creates a session; non-persistent
    // sessions are killed on clean window close.
    std::function<bool(uint32_t, bool)> create_remote_window;
    std::function<void()> create_picker_window;      // device picker window (in-process)
    // Ctrl-Shift-N. On Linux each new top-level window is its own
    // process, so a crash (or wedged GPU driver) in one window can't
    // take the rest down. macOS stays in-process: the app model (menu
    // bar, dock, Cmd-N) assumes one process owning all windows.
    std::function<void()> new_window_action;
    std::vector<pid_t> spawned_windows;  // Linux: child rivt processes to reap
    // Connect to a named box: (target, session name, fresh session).
    std::function<bool(const std::string &, const std::string &, bool, uint32_t)> open_remote;
    // Picker selections, opened at loop top.
    struct PendingConnect { std::string target, session; bool fresh; uint32_t session_id; };
    std::vector<PendingConnect> pending_connect;
    // Picker "list this device's sessions" requests, resolved at loop top
    // (the directory lookup blocks). Window pointers are re-checked against
    // `windows` before use: the picker may have closed meanwhile.
    std::vector<std::pair<Window *, std::string>> pending_query;

    create_tmux_window = [&](Pane *gateway) {
        auto win = std::make_unique<Window>(base_config, loop);
        if (!win->init_tmux_pty(gateway)) return;
        Window *raw = win.get();
        loop.add_fd(raw->event_fd(), [raw](uint32_t) {
            raw->platform()->process_events();
        });
        raw->on_close = [](Window *w) { w->mark_closing(); };
        windows.push_back(std::move(win));
    };

    create_remote_window = [&](uint32_t attach_sid, bool persistent) {
        auto win = std::make_unique<Window>(base_config, loop);
        if (!win->init_remote(remote_socket, attach_sid, !persistent)) return false;
        Window *raw = win.get();
        loop.add_fd(raw->event_fd(), [raw](uint32_t) {
            raw->platform()->process_events();
        });
        // New windows from a daemon-backed window get the same lifecycle.
        raw->on_new_window = new_window_action;
        raw->on_new_tmux_window = create_tmux_window;
        raw->on_close = [](Window *w) { w->mark_closing(); };
        windows.push_back(std::move(win));
        return true;
    };

    create_window = [&]() {
        auto win = std::make_unique<Window>(base_config, loop);
        if (!win->init()) return;
        Window *raw = win.get();
        loop.add_fd(raw->event_fd(), [raw](uint32_t) {
            raw->platform()->process_events();
        });
        raw->on_new_window = new_window_action;
        raw->on_new_tmux_window = create_tmux_window;
        raw->on_close = [](Window *w) { w->mark_closing(); };
        windows.push_back(std::move(win));
    };

    // Turn a device name (directory lookup) or host[:port] into dial
    // candidates. Blocking; call from the top of the main loop only.
    auto resolve_target = [&](const std::string &target,
                              std::vector<rivt::net::Candidate> &candidates,
                              std::string &sig_id) -> bool {
        if (target.find('.') == std::string::npos && target.find(':') == std::string::npos) {
            std::string url = rivt::net::rendezvous_url();
            if (url.empty()) {
                rivt::logmsg("rivt: '%s' is a device name but no rendezvous is "
                                "configured\n", target.c_str());
                return false;
            }
            if (auto id = rivt::net::Identity::load_or_create())
                rivt::net::sync_membership(*id, /*found_if_missing=*/false);
            rivt::net::DirEntry e;
            if (!rivt::net::lookup_device(url, target, e)) {
                rivt::logmsg("rivt: device '%s' not found (is rivtd --listen "
                                "running there?)\n", target.c_str());
                return false;
            }
            candidates = e.candidates;
            sig_id = e.sig_id;
            dbg("rivt: %s -> %zu candidate(s) from directory\n",
                    target.c_str(), candidates.size());
        } else {
            std::string host = target;
            uint16_t port = 7433;
            auto c = target.rfind(':');
            if (c != std::string::npos) { port = (uint16_t)atoi(target.c_str() + c + 1); host = target.substr(0, c); }
            candidates.push_back({host, port, "direct"});
        }
        return true;
    };

    // Connect to a device by name (directory lookup) or host[:port].
    // Returns false if it couldn't be set up.
    open_remote = [&](const std::string &target, const std::string &session,
                      bool fresh, uint32_t session_id) -> bool {
        std::vector<rivt::net::Candidate> candidates;
        std::string sig_id;
        if (!resolve_target(target, candidates, sig_id)) return false;
        auto win = std::make_unique<Window>(base_config, loop);
        if (!win->init_remote_quic(target, candidates, sig_id, rivt::net::rendezvous_url(),
                                   session, fresh, session_id))
            return false;
        Window *raw = win.get();
        loop.add_fd(raw->event_fd(), [raw](uint32_t) { raw->platform()->process_events(); });
        raw->on_new_window = new_window_action;
        raw->on_pick_remote = [&](const std::string &n, const std::string &session,
                                  bool fresh, uint32_t sid) {
            pending_connect.push_back({n, session, fresh, sid});
        };
        raw->on_close = [](Window *w) { w->mark_closing(); };
        windows.push_back(std::move(win));
        return true;
    };

    create_picker_window = [&]() {
        auto win = std::make_unique<Window>(base_config, loop);
        if (!win->init_picker(rivt::net::rendezvous_url())) return;
        Window *raw = win.get();
        raw->on_pick_query = [&, raw](const std::string &n) {
            pending_query.emplace_back(raw, n);
        };
        loop.add_fd(raw->event_fd(), [raw](uint32_t) { raw->platform()->process_events(); });
        raw->on_new_window = new_window_action;
        raw->on_pick_remote = [&](const std::string &n, const std::string &session,
                                  bool fresh, uint32_t sid) {
            pending_connect.push_back({n, session, fresh, sid});
        };
        raw->on_close = [](Window *w) { w->mark_closing(); };
        windows.push_back(std::move(win));
    };

#ifdef __APPLE__
    new_window_action = create_picker_window;
#else
    new_window_action = [&]() {
        char exe[4096];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        if (n <= 0) { create_picker_window(); return; }
        exe[n] = 0;
        // The child is a fresh rivt showing the picker. closefrom(3)
        // drops every inherited fd (X connection, PTY masters, QUIC
        // sockets) — the child needs none of them, and CLOEXEC flags
        // elsewhere become defense in depth rather than load-bearing.
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addclosefrom_np(&fa, 3);
        // Own session: without SETSID the child shares our terminal's
        // foreground process group, and ^C there SIGINTs every window.
        posix_spawnattr_t attr;
        posix_spawnattr_init(&attr);
        posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);
        const char *args[4];
        int i = 0;
        args[i++] = exe;
        args[i++] = "--pick";
        if (debug_enabled()) args[i++] = "--debug";
        args[i] = nullptr;
        pid_t pid;
        int rc = posix_spawn(&pid, exe, &fa, &attr,
                             const_cast<char *const *>(args), environ);
        posix_spawn_file_actions_destroy(&fa);
        posix_spawnattr_destroy(&attr);
        if (rc != 0) {
            rivt::logmsg("rivt: spawning new window process failed: %s "
                         "— falling back to in-process window\n", strerror(rc));
            create_picker_window();
            return;
        }
        dbg("rivt: new window process pid %d", (int)pid);
        spawned_windows.push_back(pid);
    };
#endif

    if (!connect_host.empty()) {
        if (!open_remote(connect_host, connect_session, connect_new, 0)) return 1;
    } else if (pick) {
        create_picker_window();
        if (windows.empty()) return 1;
    } else if (remote) {
        // One window per existing session, so a restart resumes all of
        // them; a fresh session when the daemon holds none.
        std::string path = remote_socket.empty() ? RemoteClient::default_socket_path()
                                                 : remote_socket;
        std::vector<RemoteSessionInfo> sessions;
        RemoteClient::query_sessions(path, /*autostart=*/true, sessions);
        if (sessions.empty()) {
            create_remote_window(0, true);
        } else {
            for (const auto &si : sessions) create_remote_window(si.id, true);
        }
    } else {
        // Plain rivt is a classic in-process terminal: no daemon, no
        // persistence. Daemons belong on remote machines (--connect) or
        // behind an explicit --remote.
        create_window();
    }
    if (windows.empty()) return 1;

    // Process-wide handlers used by macOS for menu items and the dock
    // (Cmd-N from the menu, Cmd-Q routed through our cleanup, dock-icon
    // reopen). On Linux these are stored but never called.
    Platform::set_new_window_handler(create_picker_window);
    Platform::set_quit_handler([&]() { loop.request_quit(); });
    Platform::set_connectivity_handler([&](Platform::ConnEvent e) {
        for (auto &w : windows) w->connectivity_event(e);
    });

    loop.add_timer(600, [&]() {
        for (auto &w : windows) w->toggle_cursor_blink();
    }, true);

    // Only read on macOS (Linux quits when the last window closes).
    [[maybe_unused]] bool quit_requested = false;
    while (!loop.should_quit()) {
        // Picker selections are opened here, at the top of the loop, rather
        // than inline in the picker's key callback: open_remote does blocking
        // HTTPS (membership sync + directory lookup) and starts a timing-
        // sensitive hole-punch, both of which misbehave when run reentrantly
        // from inside an fd callback. This is the same context --connect uses.
        if (!pending_connect.empty()) {
            std::vector<PendingConnect> todo;
            todo.swap(pending_connect);
            for (const auto &p : todo)
                open_remote(p.target, p.session, p.fresh, p.session_id);
        }
        // Session lists for the picker: resolve here (blocking lookup), then
        // the window dials on the event loop without blocking it.
        if (!pending_query.empty()) {
            auto todo = std::move(pending_query);
            pending_query.clear();
            for (auto &[w, name] : todo) {
                bool alive = std::any_of(windows.begin(), windows.end(),
                                         [&](const auto &u) { return u.get() == w; });
                if (!alive) continue;
                std::vector<rivt::net::Candidate> candidates;
                std::string sig_id;
                if (resolve_target(name, candidates, sig_id))
                    w->picker_query_sessions(name, candidates, sig_id,
                                             rivt::net::rendezvous_url());
                else
                    w->picker_query_failed(name, "not found");
            }
        }

        bool any_render = false;
        for (auto &w : windows) {
            if (w->needs_render()) { any_render = true; break; }
        }

        // Drain pending I/O without blocking when a render is pending.
        // Otherwise sleep until an event arrives (up to 16ms for cursor blink).
        loop.poll(any_render ? 0 : 16);

        // Clean up closing windows (deferred from on_close callback)
        std::erase_if(windows, [&](auto &w) {
            if (w->is_closing()) {
                loop.remove_fd(w->event_fd());
                return true;
            }
            return false;
        });

        if (got_term) {
            got_term = 0;
            rivt::logmsg("rivt: SIGINT/SIGTERM — closing all windows\n");
            for (auto &w : windows) w->mark_closing("SIGINT/SIGTERM");
            // Unlike closing the last window (which on macOS keeps the
            // app alive for Cmd-N / dock reopen), ^C or SIGTERM is an
            // explicit terminate: exit once the windows have drained.
            quit_requested = true;
        }

        if (got_sigchld) {
            got_sigchld = 0;
            // Reap exited window processes (Linux Ctrl-Shift-N children).
            // Targeted waitpid per tracked pid — a wait(-1) here could
            // steal a shell's exit status from Pty::alive().
            std::erase_if(spawned_windows, [](pid_t pid) {
                return waitpid(pid, nullptr, WNOHANG) != 0;
            });
            for (int i = (int)windows.size() - 1; i >= 0; i--) {
                if (!windows[i]->reap_dead_panes()) {
                    rivt::logmsg("window(%p): closing (all panes exited)\n",
                                 (void *)windows[i].get());
                    loop.remove_fd(windows[i]->event_fd());
                    windows.erase(windows.begin() + i);
                }
            }
        }

#ifdef __APPLE__
        // Standard macOS behavior: keep the app running even with no
        // windows open. The user reopens via Cmd-N or the dock icon and
        // quits explicitly via Cmd-Q (handled by the app delegate) or
        // ^C/SIGTERM (quit_requested above).
        if (quit_requested && windows.empty()) { loop.request_quit(); break; }
#else
        // A picker that just queued a connect closes itself in this same
        // iteration; don't quit while its replacement window is pending.
        if (windows.empty() && pending_connect.empty()) { loop.request_quit(); break; }
#endif

        // On X11 swap_buffers() doesn't block (swap interval 0 — a
        // vsync-synced swap stalls ~1s for occluded windows, freezing
        // every window in this shared loop); Window::needs_render()
        // paces frames instead. On macOS the swap still blocks until
        // vsync, pacing the loop to the display refresh rate.
        for (auto &w : windows) w->render_if_needed();

        // EGL shares our X connection, so eglSwapBuffers' round trips read
        // the socket and can move events (e.g. SelectionRequest) into xcb's
        // internal queue. The socket then looks idle to epoll, so drain the
        // queue here or those events wait until unrelated X traffic arrives.
        // Index-based: process_events() can append windows via Ctrl-Shift-N.
        for (size_t i = 0; i < windows.size(); i++)
            windows[i]->platform()->process_events();
    }

    return 0;
}
