#include "remote/remote_controller.h"
#include "core/debug.h"
#include "core/pane.h"
#include "core/tab_manager.h"
#include "core/window.h"
#include "proto/messages.h"
#include "proto/snapshot.h"
#include <algorithm>

namespace rivt {

RemoteController::RemoteController(RemoteClient &client, Window &window, TabManager &tabs)
    : m_client(client), m_window(window), m_tabs(tabs) {

    m_client.on_hello_ok = [this]() {
        if (m_target_sid == ATTACH_NEWEST || m_target_sid == ATTACH_NAMED) {
            m_client.list_sessions();
        } else if (m_target_sid) {
            dbg("remote: attaching to session %u", m_target_sid);
            m_client.attach(m_target_sid);
        } else {
            dbg("remote: creating session (%dx%d)", m_cols, m_rows);
            m_client.create_session(m_target_name, "", m_cols, m_rows);
        }
    };

    m_client.on_session_list = [this](const std::vector<RemoteSessionInfo> &list) {
        if (m_resyncing) {
            // We are attached: learn the session's name for the title.
            for (const auto &s : list)
                if (s.id == m_session_id && s.name != m_session_label) {
                    set_session_label(s.name);
                    refresh_status();
                    break;
                }
            // Attach barrier (see on_attach_ok): every live window has
            // been announced. Local tabs not re-announced were closed
            // daemon-side while we were away.
            m_resyncing = false;
            std::vector<uint32_t> gone;
            for (const auto &[wid, tab] : m_windows)
                if (!m_announced.count(wid)) gone.push_back(wid);
            m_announced.clear();
            for (uint32_t wid : gone) {
                dbg("remote: window %u closed while detached", wid);
                drop_window(wid);
            }
            return;
        }
        if (m_active) return;
        if (m_target_sid == ATTACH_NAMED) {
            // Names are not unique daemon-side; the newest match wins.
            for (auto it = list.rbegin(); it != list.rend(); ++it) {
                if (it->name == m_target_name) {
                    dbg("remote: attaching to session '%s' (%u)",
                        m_target_name.c_str(), it->id);
                    m_client.attach(it->id);
                    return;
                }
            }
            dbg("remote: creating session '%s'", m_target_name.c_str());
            m_client.create_session(m_target_name, "", m_cols, m_rows);
            return;
        }
        if (m_target_sid != ATTACH_NEWEST) return;
        if (list.empty()) {
            m_client.create_session("", "", m_cols, m_rows);
        } else {
            m_client.attach(list.back().id);
        }
    };

    m_client.on_upload_done = [this](uint32_t id, const std::string &path,
                                     const std::string &err) {
        finish_upload(id, path, path.empty() && err.empty() ? "upload failed" : err);
    };

    m_client.on_session_created = [this](uint32_t sid, uint32_t pane, const std::string &err) {
        if (pane == 0) {
            rivt::logmsg("rivt: remote session failed: %s\n", err.c_str());
            exit();
            return;
        }
        m_client.attach(sid);
    };

    m_client.on_attach_ok = [this](uint32_t sid) {
        m_session_id = sid;
        m_active = true;
        m_sent_cols = m_sent_rows = 0;  // new attach: size not negotiated yet
        if (m_reconnecting) {
            rivt::logmsg("rivt: re-attached to session %u (%s)\n", sid,
                         m_client.transport().c_str());
            m_reconnecting = false;
        } else {
            rivt::logmsg("rivt: attached to session %u (%s)\n", sid,
                         m_client.transport().c_str());
        }
        m_fetching.clear();
        m_fetch_done.clear();
        // The daemon announces each live window (WindowAdded) right
        // behind AttachOk, with no end marker. The control stream is
        // ordered and the daemon handles Attach in full before the next
        // request, so the SessionList reply marks the end of the list.
        m_announced.clear();
        m_resyncing = true;
        m_client.list_sessions();
        refresh_status();
    };

    m_client.on_window_added = [this](uint32_t sid, uint32_t wid) {
        if (sid != m_session_id) return;
        if (m_resyncing) m_announced.insert(wid);
        if (m_windows.count(wid)) return;
        Tab *tab = m_tabs.new_empty_tab("rivtd");
        tab->tmux_managed = true;  // pane rects are ours, not the layout engine's
        m_windows[wid] = tab;
        reposition_for_tab_bar();
        if (m_tabs.on_needs_render) m_tabs.on_needs_render();
    };

    m_client.on_window_closed = [this](uint32_t sid, uint32_t wid) {
        if (sid != m_session_id) return;
        // Last window: SessionClosed follows and drives exit().
        drop_window(wid);
    };

    m_client.on_layout = [this](uint32_t sid, uint32_t wid, int cols, int rows,
                                const std::vector<RemotePaneGeom> &panes) {
        if (sid != m_session_id) return;
        apply_layout(wid, cols, rows, panes);
    };

    m_client.on_snapshot = [this](uint32_t pane_id, const uint8_t *data, size_t len) {
        auto it = m_pane_map.find(pane_id);
        if (it == m_pane_map.end()) {
            auto &q = m_early[pane_id];
            if (q.size() < 64 && len < EARLY_MAX)
                q.push_back({0, std::string((const char *)data, len)});
            return;
        }
        Pane *p = it->second.pane;
        int cols = p->screen().cols(), rows = p->screen().rows();
        if (!proto::Snapshot::deserialize(p->screen(), p->parser(), data, len)) {
            rivt::logmsg("rivt: bad snapshot for pane %u\n", pane_id);
            return;
        }
        // The snapshot may predate the layout we already applied; the
        // layout geometry wins.
        if (p->screen().cols() != cols || p->screen().rows() != rows)
            p->resize(cols, rows);
        // Fresh authoritative state: outstanding predictions are void.
        auto shit = m_shadow.find(pane_id);
        if (shit != m_shadow.end()) predict_reset(pane_id, shit->second, "snapshot");
        if (p->on_needs_render) p->on_needs_render();
    };

    m_client.on_scrollback = [this](uint32_t pane_id, const uint8_t *data, size_t len) {
        m_fetching.erase(pane_id);
        auto it = m_pane_map.find(pane_id);
        if (it == m_pane_map.end()) return;
        ScreenBuffer &sb = it->second.pane->screen();

        proto::Reader r(data, len);
        uint32_t start = r.u32();
        uint32_t n = r.u32();
        std::vector<Line> lines;
        lines.reserve(n);
        for (uint32_t i = 0; i < n && r.ok; i++) {
            Line l(sb.cols());
            if (!proto::Snapshot::decode_line(r, l)) return;
            lines.push_back(std::move(l));
        }
        if (!r.ok) return;
        // Contiguity: the chunk must end exactly where our history
        // starts. A short/empty or gapped reply means the daemon
        // evicted those lines — stop asking.
        if (n == 0 || start + n != (uint32_t)sb.scrollback_trimmed()) {
            m_fetch_done.insert(pane_id);
            return;
        }
        sb.prepend_scrollback(std::move(lines));
        if (it->second.pane->on_needs_render) it->second.pane->on_needs_render();
        // Still pinned near the top with more available? Keep going.
        if (sb.scrollback_trimmed() > 0 &&
            sb.viewport_offset() <= -(sb.scrollback_count() - 200))
            request_scrollback(pane_id);
    };

    m_client.on_output = [this](uint32_t pane_id, const char *data, size_t len) {
        auto it = m_pane_map.find(pane_id);
        if (it != m_pane_map.end()) {
            it->second.pane->feed_data(data, len);
            return;
        }
        auto &q = m_early[pane_id];
        if (q.size() < 64 && len < EARLY_MAX)
            q.push_back({1, std::string(data, len)});
    };

    m_client.on_pane_exited = [this](uint32_t pane_id) {
        auto it = m_pane_map.find(pane_id);
        if (it == m_pane_map.end()) return;
        Pane *pane = it->second.pane;
        auto wit = m_windows.find(it->second.wid);
        m_pane_map.erase(it);
        if (wit != m_windows.end()) m_tabs.remove_pane(wit->second, pane);
        // Window/session lifecycle is driven by WindowClosed/SessionClosed.
        if (m_tabs.on_needs_render) m_tabs.on_needs_render();
    };

    m_client.on_session_closed = [this](uint32_t sid) {
        if (sid == m_session_id) {
            rivt::logmsg("rivt: session %u closed by rivtd\n", sid);
            exit();
        }
    };

    m_client.on_disconnect = [this]() {
        if (m_reconnecting) {
            // A reconnect attempt's handshake failed asynchronously
            // (QUIC connects resolve after connect() returns) — retry.
            schedule_reconnect_attempt();
            return;
        }
        if (m_active && m_session_id) {
            // A daemon upgrade (exec) drops all sockets but keeps the
            // sessions. Try to reconnect and re-attach before giving up.
            rivt::logmsg("rivt: rivtd connection lost, reconnecting...\n");
            begin_reconnect();
        } else {
            rivt::logmsg("rivt: lost connection to rivtd\n");
            exit();
        }
    };

    m_client.on_error = [this](const std::string &e) {
        rivt::logmsg("rivt: rivtd error: %s\n", e.c_str());
        // During a reconnect, "no such session" means the daemon came
        // back without our state — nothing to re-attach to.
        if (m_reconnecting) exit();
    };

    m_client.on_pane_ack = [this](uint32_t pane_id, uint32_t seq, bool echo_off) {
        shadow_ack(pane_id, seq, echo_off);
    };

    m_client.on_status = [this]() { refresh_status(); };
    // Re-evaluate staleness periodically (no rx for a while => stale).
    m_status_timer = m_client.loop().add_timer(5000, [this]() { refresh_status(); }, true);
}

RemoteController::~RemoteController() {
    // The EventLoop outlives us (shared): drop any timers we registered,
    // or they'd fire into a freed controller when a window is closed.
    if (m_status_timer >= 0) m_client.loop().remove_timer(m_status_timer);
    if (m_reconnect_timer >= 0) m_client.loop().remove_timer(m_reconnect_timer);
    if (m_resize_timer >= 0) m_client.loop().remove_timer(m_resize_timer);
    for (auto &[id, up] : m_uploads)
        if (up.timer >= 0) m_client.loop().remove_timer(up.timer);
}

void RemoteController::upload(const std::string &ext, const std::string &data,
                              UploadCallback cb) {
    if (!m_active) { cb("", "not connected"); return; }
    if (!(m_client.daemon_caps() & proto::CAP_UPLOAD)) {
        cb("", "the rivtd on this server is too old for image paste; upgrade it");
        return;
    }
    if (data.size() > proto::UPLOAD_MAX) { cb("", "image too large"); return; }
    uint32_t id = m_client.upload_file(ext, data);
    // Generous: a few MB through a TURN relay on a weak link.
    int ms = 30000 + (int)(data.size() / 1024);  // + ~1 s per MB
    int timer = m_client.loop().add_timer(ms, [this, id]() {
        auto it = m_uploads.find(id);
        if (it != m_uploads.end()) it->second.timer = -1;  // one-shot, already gone
        finish_upload(id, "", "timed out uploading to the server");
    }, false);
    m_uploads[id] = {std::move(cb), timer};
}

void RemoteController::finish_upload(uint32_t id, const std::string &path,
                                     const std::string &err) {
    auto it = m_uploads.find(id);
    if (it == m_uploads.end()) return;
    PendingUpload up = std::move(it->second);
    m_uploads.erase(it);
    if (up.timer >= 0) m_client.loop().remove_timer(up.timer);
    if (up.cb) up.cb(path, err);
}

void RemoteController::initialize(int cols, int rows, int cell_w, int cell_h,
                                  int content_x, int content_y, uint32_t target_sid,
                                  bool kill_on_close) {
    m_target_sid = target_sid;
    m_kill_on_close = kill_on_close;
    m_cols = cols;
    m_rows = rows;
    m_cell_w = cell_w;
    m_cell_h = cell_h;
    m_content_x = content_x;
    m_content_y = content_y;
    m_client.hello();
}

void RemoteController::handle_resize(int cols, int rows, int cell_w, int cell_h,
                                     int content_x, int content_y) {
    m_cols = cols;
    m_rows = rows;
    bool geom_changed = cell_w != m_cell_w || cell_h != m_cell_h ||
                        content_x != m_content_x || content_y != m_content_y;
    m_cell_w = cell_w;
    m_cell_h = cell_h;
    m_content_x = content_x;
    m_content_y = content_y;
    // Pane rects are in pixels. A new backing scale (wake from sleep,
    // window moved to another screen) changes the cell size but not the
    // grid, so no resize goes to the daemon and no layout comes back.
    // Compute the rects again here.
    if (geom_changed) {
        for (auto &[id, e] : m_pane_map)
            e.pane->rect = {m_content_x + e.gx * m_cell_w,
                            m_content_y + e.gy * m_cell_h,
                            e.pane->screen().cols() * m_cell_w,
                            e.pane->screen().rows() * m_cell_h};
    }
    if (!m_active) return;
    // The daemon owns the layout: send our new grid; it relayouts and
    // answers with a LayoutUpdate carrying every pane's rect.
    maybe_send_resize();
}

void RemoteController::maybe_send_resize() {
    if (!m_active) return;
    if (m_cols == m_sent_cols && m_rows == m_sent_rows) return;
    if (m_resize_timer >= 0) {
        m_resize_pending = true;  // trailing send when the window closes
        return;
    }
    m_sent_cols = m_cols;
    m_sent_rows = m_rows;
    dbg("remote: resize_session %dx%d", m_cols, m_rows);
    m_client.resize_session(m_cols, m_rows);
    m_resize_timer = m_client.loop().add_timer(150, [this]() {
        m_client.loop().remove_timer(m_resize_timer);
        m_resize_timer = -1;
        if (m_resize_pending) {
            m_resize_pending = false;
            maybe_send_resize();
        }
    }, true);
}

void RemoteController::apply_layout(uint32_t wid, int cols, int rows,
                                    const std::vector<RemotePaneGeom> &panes) {
    auto wit = m_windows.find(wid);
    if (wit == m_windows.end()) return;
    Tab *tab = wit->second;

    // The daemon's grid is authoritative: on attach, and when another
    // client resizes the session, our OS window follows. The exception
    // is the echo of our own in-flight resize request (a corner drag
    // outrunning the round trip) — adopting that would fight the drag;
    // the resize timer's trailing send reconciles instead. Marking the
    // adopted size as sent keeps the follow-up resize event from
    // echoing it back (unless the WM clamped us, in which case our
    // actual size is a real request and everyone converges on it).
    if (cols != m_cols || rows != m_rows) {
        if (cols != m_sent_cols || rows != m_sent_rows) {
            dbg("remote: adopting daemon grid %dx%d (ours %dx%d, sent %dx%d)",
                cols, rows, m_cols, m_rows, m_sent_cols, m_sent_rows);
            m_sent_cols = cols;
            m_sent_rows = rows;
            m_window.resize_to_cells(cols, rows);
        } else {
            dbg("remote: ignoring layout echo %dx%d (ours %dx%d)",
                cols, rows, m_cols, m_rows);
        }
    }

    // Create/update panes present in the layout.
    for (const auto &g : panes) {
        if (g.cols < 2 || g.rows < 2) continue;  // degenerate geometry
        Pane *p;
        auto it = m_pane_map.find(g.id);
        if (it == m_pane_map.end()) {
            p = create_remote_pane(tab, g.id, g.cols, g.rows);
            if (!p) continue;
            m_pane_map[g.id].wid = wid;
        } else {
            p = it->second.pane;
        }
        if (p->screen().cols() != g.cols || p->screen().rows() != g.rows)
            p->resize(g.cols, g.rows);
        PaneEntry &e = m_pane_map[g.id];
        e.gx = g.x;
        e.gy = g.y;
        p->rect = {m_content_x + g.x * m_cell_w, m_content_y + g.y * m_cell_h,
                   g.cols * m_cell_w, g.rows * m_cell_h};
    }

    // Drop panes this window no longer has.
    for (auto it = m_pane_map.begin(); it != m_pane_map.end();) {
        if (it->second.wid != wid) { ++it; continue; }
        bool present = false;
        for (const auto &g : panes)
            if (g.id == it->first) { present = true; break; }
        if (present) { ++it; continue; }
        Pane *pane = it->second.pane;
        it = m_pane_map.erase(it);
        m_tabs.remove_pane(tab, pane);
    }

    if (m_tabs.on_needs_render) m_tabs.on_needs_render();
}

void RemoteController::drop_window(uint32_t wid) {
    auto it = m_windows.find(wid);
    if (it == m_windows.end()) return;
    Tab *tab = it->second;
    m_windows.erase(it);
    for (auto pit = m_pane_map.begin(); pit != m_pane_map.end();) {
        if (pit->second.wid == wid) {
            m_shadow.erase(pit->first);
            m_tabs.remove_pane(tab, pit->second.pane);
            pit = m_pane_map.erase(pit);
        } else {
            ++pit;
        }
    }
    m_tabs.close_tab_ptr(tab);
    reposition_for_tab_bar();
    if (m_tabs.on_needs_render) m_tabs.on_needs_render();
}

uint32_t RemoteController::focused_pane_id() const {
    const Tab *tab = m_tabs.active_tab();
    if (!tab || !tab->focused_pane) return 0;
    for (const auto &[id, e] : m_pane_map)
        if (e.pane == tab->focused_pane) return id;
    return 0;
}

void RemoteController::new_window() {
    if (m_active) m_client.new_window();
}

bool RemoteController::request_close_tab(Tab *tab) {
    for (const auto &[wid, t] : m_windows)
        if (t == tab) {
            m_client.close_window(wid);
            return true;
        }
    return false;
}

void RemoteController::split(bool horizontal) {
    uint32_t id = focused_pane_id();
    if (id) m_client.split(id, horizontal);
}

void RemoteController::close_focused_pane() {
    uint32_t id = focused_pane_id();
    if (id) m_client.close_pane(id);
}

Pane *RemoteController::create_remote_pane(Tab *tab, uint32_t pane_id, int cols, int rows) {
    Pane *pane = m_tabs.add_pane_to_tab(tab, cols, rows);
    if (!pane) return nullptr;

    pane->m_write_callback = [this, pane_id, pane](const std::string &data) {
        uint32_t seq = m_client.send_input(pane_id, data.data(), data.size());
        shadow_predict(pane_id, pane, data, seq);
    };
    // Query responses (DA, DSR, ...) are answered once, by the daemon's
    // authoritative parser. The replica must stay silent or every query
    // would be answered twice.
    pane->screen().on_write_back = nullptr;
    pane->screen().on_scrollback_wanted = [this, pane_id]() {
        request_scrollback(pane_id);
    };

    m_pane_map[pane_id] = {pane, 0};  // wid filled by caller

    // Replay pane frames that raced ahead of the layout on their own
    // QUIC stream (arrival order within the pane stream is preserved).
    auto eit = m_early.find(pane_id);
    if (eit != m_early.end()) {
        dbg("remote: pane %u: replaying %zu early frame(s)", pane_id,
            eit->second.size());
        for (auto &f : eit->second) {
            if (f.kind == 0 && m_client.on_snapshot)
                m_client.on_snapshot(pane_id, (const uint8_t *)f.data.data(),
                                     f.data.size());
            else if (f.kind == 1)
                pane->feed_data(f.data.data(), f.data.size());
        }
        m_early.erase(eit);
    }
    return pane;
}

void RemoteController::notify_window_closing() {
    dbg("remote: window closing (kill_on_close=%d active=%d sid=%u)",
        m_kill_on_close, m_active, m_session_id);
    if (m_kill_on_close && m_active && m_session_id) {
        // Throwaway session: a clean close ends it. send_frame flushes
        // eagerly, so the message leaves before the socket does.
        m_client.kill_session(m_session_id);
    }
    m_active = false;
}

void RemoteController::detach() {
    if (!m_active) return;
    m_active = false;
    m_client.detach();
}

// The tab bar appears at 2 tabs and disappears at 1. Grow/shrink the
// window so the terminal grid is unchanged, and shift existing pane
// rects by the content-origin delta (same dance as TmuxController).
// ---------------- predictive echo ----------------

static int predict_mode() {  // 0=off 1=auto 2=on
    static int mode = [] {
        const char *e = getenv("RIVT_PREDICT");
        if (e && !strcmp(e, "off")) return 0;
        if (e && !strcmp(e, "on")) return 2;
        return 1;
    }();
    return mode;
}

// Push the current outstanding predictions into the pane's render
// overlay (or clear it when not showing / none left).
void RemoteController::predict_overlay_sync(uint32_t pane_id, const PanePredict &ps) {
    auto pit = m_pane_map.find(pane_id);
    if (pit == m_pane_map.end()) return;
    auto &ov = pit->second.pane->screen().predictions;
    ov.cells.clear();
    if (!ps.showing || ps.preds.empty()) {
        ov.clear();
        if (pit->second.pane->on_needs_render) pit->second.pane->on_needs_render();
        return;
    }
    for (const auto &pr : ps.preds)
        ov.cells.push_back({pr.row, pr.col, pr.ch});
    ov.cursor_row = ps.preds.back().row;
    ov.cursor_col = ps.preds.back().col + 1;
    ov.active = true;
    if (pit->second.pane->on_needs_render) pit->second.pane->on_needs_render();
}

void RemoteController::predict_reset(uint32_t pane_id, PanePredict &ps, const char *why) {
    if (ps.showing || !ps.preds.empty())
        dbg("predict[%u]: reset (%s)", pane_id, why);
    ps.preds.clear();
    ps.streak = 0;
    ps.showing = false;
    predict_overlay_sync(pane_id, ps);
}

void RemoteController::shadow_predict(uint32_t pane_id, Pane *pane,
                                      const std::string &data, uint32_t seq) {
    if (predict_mode() == 0) return;
    m_shadow_stats.keys++;
    auto &ps = m_shadow[pane_id];
    shadow_expire(pane_id, ps);
    const ScreenBuffer &sb = pane->screen();

    // Backspace during a burst: retract the last unconfirmed prediction
    // instead of waiting a round trip.
    if (data.size() == 1 && (data[0] == 0x7f || data[0] == 0x08)) {
        if (!ps.preds.empty()) {
            ps.preds.pop_back();
            predict_overlay_sync(pane_id, ps);
        }
        return;
    }

    // Policy: single printable ASCII, primary screen, echo known on,
    // cursor (speculative) clear of the right margin.
    if (data.size() != 1 || (unsigned char)data[0] < 0x20 ||
        (unsigned char)data[0] > 0x7e || sb.alt_screen() || ps.remote_echo_off)
        return;
    int row = sb.cursor_row();
    int col = sb.cursor_col();
    if (!ps.preds.empty() && ps.preds.back().row == row &&
        ps.preds.back().col + 1 > col)
        col = ps.preds.back().col + 1;
    if (col >= sb.cols() - 2) return;
    ps.preds.push_back({seq, row, col, (uint32_t)(unsigned char)data[0],
                        std::chrono::steady_clock::now()});
    m_shadow_stats.predicted++;

    // Confidence gate: show after a confirmed streak; in auto mode only
    // when the measured confirm latency makes prediction worthwhile.
    if (!ps.showing) {
        bool latency_worth = m_shadow_stats.confirm_ewma_ms >= 60.0;
        if (predict_mode() == 2 || (ps.streak >= 8 && latency_worth)) {
            ps.showing = true;
            dbg("predict[%u]: showing (streak %d, confirm %.0f ms)", pane_id,
                ps.streak, m_shadow_stats.confirm_ewma_ms);
        } else if (m_shadow_stats.predicted % 8 == 0) {
            dbg("predict[%u]: gate closed (streak %d/8, confirm %.0f ms, "
                "need >=60)", pane_id, ps.streak, m_shadow_stats.confirm_ewma_ms);
        }
    }
    if (ps.showing) predict_overlay_sync(pane_id, ps);
}

void RemoteController::shadow_ack(uint32_t pane_id, uint32_t seq, bool echo_off) {
    auto sit = m_shadow.find(pane_id);
    if (sit == m_shadow.end()) return;
    auto &ps = sit->second;
    if (echo_off != ps.remote_echo_off) {
        ps.remote_echo_off = echo_off;
        if (echo_off) predict_reset(pane_id, ps, "remote echo off");
    }
    auto pit = m_pane_map.find(pane_id);
    if (pit == m_pane_map.end()) return;
    const ScreenBuffer &sb = pit->second.pane->screen();
    shadow_expire(pane_id, ps);
    size_t done = 0;
    bool missed = false;
    for (auto &pr : ps.preds) {
        if (pr.seq > seq) break;
        double ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - pr.at).count();
        bool hit = !sb.alt_screen() && pr.row < sb.rows() && pr.col < sb.cols() &&
                   sb.cell(pr.row, pr.col).codepoint == pr.ch;
        if (hit) {
            m_shadow_stats.hits++;
            m_shadow_stats.latency_sum_ms += ms;
            m_shadow_stats.confirm_ewma_ms =
                m_shadow_stats.confirm_ewma_ms
                    ? 0.8 * m_shadow_stats.confirm_ewma_ms + 0.2 * ms
                    : ms;
            ps.streak++;
        } else {
            m_shadow_stats.miss_cell++;
            missed = true;
        }
        dbg("predict[%u]: seq %u '%c' %s (%.0f ms)", pane_id, pr.seq, (char)pr.ch,
            hit ? "HIT" : "miss", ms);
        done++;
    }
    ps.preds.erase(ps.preds.begin(), ps.preds.begin() + done);
    if (missed) {
        predict_reset(pane_id, ps, "misprediction");
    } else if (done) {
        predict_overlay_sync(pane_id, ps);
    }
    if (done && (m_shadow_stats.hits + m_shadow_stats.miss_cell) % 50 == 0 &&
        m_shadow_stats.predicted) {
        uint64_t scored = m_shadow_stats.hits + m_shadow_stats.miss_cell +
                          m_shadow_stats.miss_timeout;
        dbg("predict: %llu keys, %llu predicted, %llu/%llu hits (%.0f%%), "
            "%llu stale-timeout, mean confirm %.0f ms",
            (unsigned long long)m_shadow_stats.keys,
            (unsigned long long)m_shadow_stats.predicted,
            (unsigned long long)m_shadow_stats.hits,
            (unsigned long long)scored,
            scored ? 100.0 * m_shadow_stats.hits / scored : 0.0,
            (unsigned long long)m_shadow_stats.miss_timeout,
            m_shadow_stats.hits ? m_shadow_stats.latency_sum_ms / m_shadow_stats.hits : 0.0);
    }
}

void RemoteController::shadow_expire(uint32_t pane_id, PanePredict &ps) {
    // Generous: confirms on the links prediction exists for take 0.5-2s,
    // and predictions must survive a 10s outage (they confirm after it —
    // that persistence IS the feature). Expiry only catches truly
    // unechoed input; termios echo-off already covers passwords.
    auto now = std::chrono::steady_clock::now();
    size_t stale = 0;
    while (stale < ps.preds.size() &&
           std::chrono::duration<double>(now - ps.preds[stale].at).count() > 10.0)
        stale++;
    if (stale) {
        m_shadow_stats.miss_timeout += stale;
        ps.preds.erase(ps.preds.begin(), ps.preds.begin() + stale);
        predict_reset(pane_id, ps, "stale predictions");
    }
}

void RemoteController::connectivity_event(Platform::ConnEvent e) {
    using CE = Platform::ConnEvent;
    switch (e) {
    case CE::Sleep:
        // Sticky: nothing runs (no probes, no reconnects, no relay
        // flows burned by dark-wake churn) until a real Wake.
        m_asleep = true;
        park();
        break;
    case CE::PathDown:
        park();
        break;
    case CE::Wake:
        m_asleep = false;
        [[fallthrough]];
    case CE::PathUp:
        if (m_asleep) break;  // dark-wake path noise: stay parked
        if (m_reconnecting) {
            // Fresh budget: the outage was sleep or a network change,
            // not the peer being gone.
            dbg("rivt: resuming reconnect (budget reset)\n");
            m_reconnect_attempts = 0;
            schedule_reconnect_attempt();
        } else if (m_active) {
            m_client.verify_link();
        }
        break;
    }
    refresh_status();
}

void RemoteController::park() {
    m_client.suspend_probes();
    if (m_reconnect_timer >= 0) {
        m_client.loop().remove_timer(m_reconnect_timer);
        m_reconnect_timer = -1;
    }
}

void RemoteController::begin_reconnect() {
    m_active = false;
    m_target_sid = m_session_id;  // hello_ok re-attaches to the same session
    m_reconnecting = true;
    m_reconnect_attempts = 0;
    refresh_status();
    schedule_reconnect_attempt();
}

void RemoteController::resize_pane_edge(Pane *pane, bool horizontal, int delta_cells) {
    if (!m_active || !delta_cells) return;
    for (const auto &[id, e] : m_pane_map)
        if (e.pane == pane) {
            m_client.resize_pane(id, horizontal ? delta_cells : 0,
                                 horizontal ? 0 : delta_cells);
            return;
        }
}

void RemoteController::refresh_status() {
    std::string t = m_client.transport();
    std::string state;
    if (m_reconnecting) state = "reconnecting";
    else if (!m_active) state = "connecting";
    else if (m_client.seconds_since_rx() > 45) state = "stale";
    std::string s = m_peer_name.empty() ? "remote" : m_peer_name;
    if (!t.empty()) s += "  \u00b7  " + t;   // middle dot
    if (!state.empty()) s += "  \u00b7  " + state;
    // Latency, only when it's worth knowing: silent under 150ms, then a
    // ~100ms-bucketed figure so the title doesn't flicker (5s cadence).
    int rtt = m_client.rtt_ms();
    if (m_active && state.empty() && rtt >= 150)
        s += "  \u00b7  ~" + std::to_string(((rtt + 50) / 100) * 100) + " ms";
    if (s == m_last_suffix) return;
    m_last_suffix = s;
    m_tabs.set_title_suffix(s);
    // The window dims while offline; every state change alters the
    // suffix, so this repaints on connect, loss and re-attach.
    if (m_tabs.on_needs_render) m_tabs.on_needs_render();
}

void RemoteController::schedule_reconnect_attempt() {
    if (m_asleep) return;  // parked; Wake resumes via connectivity_event
    if (m_reconnect_timer >= 0) return;  // one pending attempt at a time
    // Roaming laptops disappear for a while (network switch, lid close,
    // captive portal); keep trying for several minutes, backing off from
    // 0.5s to 5s between attempts, before declaring the session gone.
    if (m_reconnect_attempts >= 40) {
        m_reconnecting = false;
        rivt::logmsg("rivt: rivtd did not come back\n");
        exit();
        return;
    }
    int delay = std::min(500 * (1 + m_reconnect_attempts), 5000);
    m_reconnect_timer = m_client.loop().add_timer(delay, [this]() {
        m_client.loop().remove_timer(m_reconnect_timer);
        m_reconnect_timer = -1;
        if (!m_reconnecting) return;
        m_reconnect_attempts++;
        dbg("rivt: reconnect attempt %d/10", m_reconnect_attempts);
        // No autostart while the daemon execs — a race would spawn a
        // fresh empty daemon over the upgrading one. For QUIC, a true
        // return only means the handshake started; failures arrive via
        // on_disconnect, which re-schedules.
        if (m_client.reconnect())
            m_client.hello();
        else
            schedule_reconnect_attempt();
    }, true);
}

void RemoteController::request_scrollback(uint32_t pane_id) {
    if (!m_active || m_fetching.count(pane_id) || m_fetch_done.count(pane_id)) return;
    auto it = m_pane_map.find(pane_id);
    if (it == m_pane_map.end()) return;
    int trimmed = it->second.pane->screen().scrollback_trimmed();
    if (trimmed <= 0) return;
    m_fetching.insert(pane_id);
    m_client.fetch_scrollback(pane_id, (uint32_t)trimmed, 500);
}

void RemoteController::reposition_for_tab_bar() {
    int new_y = m_window.tab_bar_height();
    if (new_y == m_content_y) return;
    int delta = new_y - m_content_y;
    m_content_y = new_y;
    m_window.adjust_tab_bar_height();
    for (auto &[id, e] : m_pane_map)
        e.pane->rect.y += delta;
}

void RemoteController::exit() {
    m_active = false;
    m_pane_map.clear();
    m_early.clear();
    m_windows.clear();
    m_fetching.clear();
    m_fetch_done.clear();
    m_resyncing = false;
    m_announced.clear();
    if (m_status_timer >= 0) { m_client.loop().remove_timer(m_status_timer); m_status_timer = -1; }
    m_tabs.set_title_suffix("");
    if (on_exit) on_exit();
}

} // namespace rivt
