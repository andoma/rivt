#include "core/pane.h"
#include "core/debug.h"
#include "core/event_loop.h"
#include "platform/platform.h"
#include <cerrno>
#include <cstring>

namespace rivt {

Pane::Pane(int cols, int rows, const Config &config)
    : m_screen(cols, rows, config.scrollback_lines)
    , m_parser(m_screen)
{
}

Pane::~Pane() {
    // The event loop callback captures `this`. A window that closes frees
    // its panes without a detach() call, so remove the callback here.
    // If it stays, the next fd with the same number runs it on freed memory.
    if (m_loop) detach(*m_loop);
}

bool Pane::spawn_shell(EventLoop &loop, const std::string &start_cwd,
                       const std::string &auth_sock, const std::string &display) {
    dbg("spawn_shell: cwd='%s'", start_cwd.c_str());
    if (!m_pty.spawn(m_screen.cols(), m_screen.rows(), "", start_cwd, auth_sock, display))
        return false;
    register_pty(loop);
    return true;
}

void Pane::adopt_shell(EventLoop &loop, int master_fd, pid_t child_pid) {
    m_pty.adopt(master_fd, child_pid);
    register_pty(loop);
}

void Pane::register_pty(EventLoop &loop) {
    m_loop = &loop;
    m_pty_fd_registered = m_pty.fd();
    loop.add_fd(m_pty.fd(), [this](uint32_t events) {
        if (events & EV_WRITE) {
            m_pty.flush_writes();
            update_pty_write_interest();
        }
        if (events & EV_READ) {
            char buf[65536];
            int n;
            while ((n = m_pty.read(buf, sizeof(buf))) > 0) {
                // If in tmux PTY mode, forward all data to override
                if (m_pty_data_override) {
                    m_pty_data_override(buf, n);
                    continue;
                }

                // Check for tmux control mode DCS: \033P1000p
                if (on_tmux_control_mode) {
                    static const char marker[] = "\033P1000p";
                    static const int marker_len = 7;
                    const char *found = nullptr;
                    for (int i = 0; i <= n - marker_len; i++) {
                        if (buf[i] == '\033' && memcmp(buf + i, marker, marker_len) == 0) {
                            found = buf + i;
                            break;
                        }
                    }
                    if (found) {
                        // Feed data before marker to VtParser
                        if (found > buf) {
                            m_parser.feed(buf, found - buf);
                            if (on_needs_render) on_needs_render();
                        }
                        // Fire callback — handler sets m_pty_data_override
                        on_tmux_control_mode(this);
                        // Feed remainder after marker to tmux client
                        const char *after = found + marker_len;
                        int remaining = n - (int)(after - buf);
                        if (remaining > 0 && m_pty_data_override) {
                            m_pty_data_override(after, remaining);
                        }
                        continue;
                    }
                }

                m_parser.feed(buf, n);
                if (on_output) on_output(buf, n);
                if (!m_screen.synchronized_update()) {
                    if (on_needs_render) on_needs_render();
                }
            }
            // If still in synchronized update after draining all available
            // data, render anyway to avoid indefinitely frozen display
            // (e.g. if the end-sync arrives in a later event loop iteration
            // or the application crashes before sending it).
            if (m_screen.synchronized_update()) {
                if (on_needs_render) on_needs_render();
            }
            // Incrementally update search matches for new output
            if (m_screen.search.active && !m_screen.search.query.empty()) {
                m_screen.find_matches_incremental();
            }
            if (n < 0) {
                dbg("pane: pty read failed (errno %d) — marking dead", errno);
                if (on_dead) on_dead(this);
            }
        }
        if (events & (EV_HUP | EV_ERR)) {
            dbg("pane: pty %s — marking dead", (events & EV_ERR) ? "error" : "hangup");
            if (on_dead) on_dead(this);
        }
    });
}

void Pane::detach(EventLoop &loop) {
    if (m_pty_fd_registered >= 0) {
        loop.remove_fd(m_pty_fd_registered);
        m_pty_fd_registered = -1;
    }
    m_loop = nullptr;
    m_pty_write_armed = false;
}

void Pane::update_pty_write_interest() {
    if (!m_loop || m_pty_fd_registered < 0) return;
    bool want = m_pty.has_pending();
    if (want == m_pty_write_armed) return;  // avoid redundant epoll_ctl
    m_pty_write_armed = want;
    uint32_t mask = (m_read_paused ? 0 : EV_READ) | (want ? EV_WRITE : 0);
    m_loop->modify_fd(m_pty_fd_registered, mask);
}

void Pane::set_read_paused(bool paused) {
    if (paused == m_read_paused) return;
    m_read_paused = paused;
    if (!m_loop || m_pty_fd_registered < 0) return;
    uint32_t mask = (m_read_paused ? 0 : EV_READ) | (m_pty_write_armed ? EV_WRITE : 0);
    m_loop->modify_fd(m_pty_fd_registered, mask);
}

void Pane::write(const std::string &data) {
    if (m_write_callback) { m_write_callback(data); return; }
    m_pty.write(data);
    update_pty_write_interest();
}

void Pane::write(const char *data, size_t len) {
    if (m_write_callback) { m_write_callback(std::string(data, len)); return; }
    m_pty.write(data, (int)len);
    update_pty_write_interest();
}

void Pane::feed_data(const char *buf, size_t len) {
    m_parser.feed(buf, len);
    if (m_screen.search.active && !m_screen.search.query.empty())
        m_screen.find_matches_incremental();
    if (!m_screen.synchronized_update()) {
        if (on_needs_render) on_needs_render();
    }
}

void Pane::resize(int cols, int rows) {
    m_screen.resize(cols, rows);
    // Don't resize the PTY if this pane is a tmux gateway — the tmux
    // window controls the client size via refresh-client -C, and a
    // TIOCSWINSZ here would cause tmux to fight over the dimensions.
    if (m_pty_fd_registered >= 0 && !m_pty_data_override) m_pty.resize(cols, rows);
}

void Pane::setup_callbacks(Platform *platform, const Config &config) {
    m_screen.on_title_change = [this](const std::string &title) {
        if (on_title_change) on_title_change(this, title);
    };

    m_screen.on_cwd_change = [this](const std::string &uri) {
        dbg("OSC 7 received: '%s'", uri.c_str());
        // OSC 7 sends file://hostname/path — extract the path
        const std::string prefix = "file://";
        if (uri.substr(0, prefix.size()) == prefix) {
            auto slash = uri.find('/', prefix.size());
            if (slash != std::string::npos)
                cwd = uri.substr(slash);
            else
                cwd = uri.substr(prefix.size());
        } else {
            cwd = uri;
        }
        dbg("pane cwd set to: '%s'", cwd.c_str());
    };

    m_screen.on_osc52_write = [platform, &config](const std::string &sel, const std::string &base64, const std::string &mime_type) {
        if (!config.osc52_write) return;
        std::string data = base64_decode(base64);
        bool primary = (sel.find('p') != std::string::npos);
        if (!mime_type.empty() && mime_type != "text/plain") {
            platform->set_clipboard_data(data, mime_type, primary);
        } else {
            platform->set_clipboard(data, primary);
            if (!primary) platform->set_clipboard(data, false);
        }
    };

    m_screen.on_write_back = [this](const std::string &data) {
        write(data);
    };

    m_screen.on_osc52_read = [this, platform, &config](const std::string &sel, const std::string &mime_type) {
        if (!config.osc52_read) return;
        bool primary = (sel.find('p') != std::string::npos);
        bool typed = !mime_type.empty() && mime_type != "text/plain";
        // The reply is asynchronous on X11 and can arrive after this pane
        // is gone, so gate the response on the liveness token.
        auto respond = [this, alive = alive_token(), sel, mime_type, typed](const std::string &data) {
            if (alive.expired()) return;
            if (typed)
                write("\033]52;" + sel + ";type=" + mime_type + ";" + base64_encode(data) + "\033\\");
            else
                write("\033]52;" + sel + ";" + base64_encode(data) + "\033\\");
        };
        if (typed)
            platform->request_clipboard_data(mime_type, primary, respond);
        else
            platform->request_clipboard(primary, respond);
    };
}

} // namespace rivt
