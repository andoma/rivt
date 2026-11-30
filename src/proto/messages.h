#pragma once
#include <cstdint>

namespace rivt::proto {

// Bump on ANY wire-format change (messages, payloads, snapshot framing).
// Daemon and client hard-reject mismatches with a clear error, so a
// stale running daemon fails loudly instead of rendering nothing.
constexpr uint32_t PROTO_VERSION = 5;  // 5: per-pane QUIC streams

// Frame types on pane channels (channel = pane id, > 0)
enum PaneFrame : uint16_t {
    PANE_OUT = 0,       // daemon -> client: raw VT output bytes
    PANE_IN = 1,        // client -> daemon: u32 seq, raw input bytes (v5+)
    PANE_SNAPSHOT = 2,  // daemon -> client: proto::Snapshot blob
    PANE_SCROLLBACK = 3,// daemon -> client: u32 start_abs, u32 n, n lines
    PANE_ACK = 4,       // daemon -> client: u32 seq — the output sent so
                        //   far reflects this client's input through seq
                        //   (predictive-echo confirmation anchor)
    PANE_RESUME = 5,    // daemon -> client: u64 offset — the pane's byte
                        //   stream continues from this absolute offset;
                        //   the client's replica is current through it.
                        //   Sent instead of a snapshot on resumable
                        //   re-attach, and after each snapshot to anchor
                        //   the client's offset counting.
                        //   (Snapshot::encode_line each, oldest first)
};

// Control messages (channel 0, type = MsgType). Payload encodings use
// proto::Writer primitives; str = u32 length + bytes.
enum class MsgType : uint16_t {
    // client -> daemon
    Hello = 1,          // u32 proto_version, u32 client caps (CCAP_*;
                        //   absent from older clients = 0)
    ListSessions = 2,   // -
    CreateSession = 3,  // str name, str cwd, u16 cols, u16 rows
    Attach = 4,         // u32 session_id, then 0..n resume entries
                        //   { u32 pane_id, u64 offset }: "my replica of
                        //   pane P is current through absolute output
                        //   offset X". Daemon replays the gap from its
                        //   ring instead of snapshotting when it can.
    Detach = 5,         // -
    Resize = 6,         // u16 cols, u16 rows (session grid; server relayouts)
    KillSession = 7,    // u32 session_id
    Split = 8,          // u32 pane_id, u8 dir (0 = vertical/right, 1 = horizontal/below)
    ClosePane = 9,      // u32 pane_id
    NewWindow = 10,     // - (in the attached session)
    CloseWindow = 11,   // u32 window_id
    FetchScrollback = 12, // u32 pane_id, u32 end_abs (exclusive), u32 count
                          //   — absolute line indices; reply is a
                          //   PANE_SCROLLBACK frame, possibly clamped
    UpgradeDaemon = 13,   // - ; accepted even before Hello and across
                          //   protocol versions (it exists to upgrade
                          //   mismatched daemons): re-exec with sessions
                          //   preserved
    ResizePane = 16,      // u32 pane_id, i32 dx, i32 dy (cells): move the
                          //   pane's right (dx) or bottom (dy) divider
                          //   edge; LayoutUpdate broadcasts the result
    Ping = 14,            // - ; no reply. Exists to elicit a QUIC ACK
                          //   datagram: the client's link watchdog sends
                          //   it after wake / network change to verify
                          //   the path. Old daemons ignore unknown types.
    UploadChunk = 17,     // u32 upload_id, u8 final, str ext, raw bytes
                          //   (rest of payload). A pasted image: chunks
                          //   (<= UPLOAD_CHUNK) accumulate per upload_id
                          //   until final, then the daemon saves the file
                          //   and replies UploadDone. Only sent when
                          //   HelloOk advertised CAP_UPLOAD.

    // daemon -> client
    HelloOk = 64,        // u32 proto_version, u32 epoch, u32 caps (CAP_*;
                         //   absent from older daemons = 0)
    SessionList = 65,    // u32 n, n x { u32 id, str name, u32 npanes }
    SessionCreated = 66, // u32 session_id, u32 pane_id (0 = failed), str error
    AttachOk = 67,       // u32 session_id — followed per window by
                         //   WindowAdded + LayoutUpdate, then one
                         //   PANE_SNAPSHOT frame per pane
    SessionClosed = 68,  // u32 session_id
    PaneExited = 69,     // u32 pane_id
    TitleChanged = 70,   // u32 pane_id, str title
    CwdChanged = 71,     // u32 pane_id, str cwd (raw OSC 7 uri)
    Bell = 72,           // u32 pane_id
    Error = 73,          // str message
    LayoutUpdate = 74,   // u32 session_id, u32 window_id, u16 cols, u16 rows,
                         //   u32 n, n x { u32 pane_id, u16 x, u16 y, u16 cols, u16 rows }
                         //   (cell units; 1-cell gaps are divider space)
    WindowAdded = 75,    // u32 session_id, u32 window_id
    WindowClosed = 76,   // u32 session_id, u32 window_id
    UploadDone = 77,     // u32 upload_id, str path ("" on failure), str error

    // SSH agent forwarding: connections to the session's SSH_AUTH_SOCK
    // on the daemon become streams bridged to the attached client's
    // local agent. Stream ids are daemon-allocated; Data/Close flow in
    // both directions. Old peers ignore unknown types, so mixed
    // versions just mean a dead agent socket (ssh falls back).
    AgentOpen = 80,      // daemon -> client: u32 stream_id
    AgentData = 81,      // both: u32 stream_id, raw bytes
    AgentClose = 82,     // both: u32 stream_id
};

// HelloOk capability bits. Optional features ride on these instead of a
// PROTO_VERSION bump, so mixed versions still connect.
constexpr uint32_t CAP_UPLOAD = 1u << 0;   // UploadChunk / UploadDone

// Hello capability bits: what the client offers the daemon.
constexpr uint32_t CCAP_X11 = 1u << 0;     // accepts x11 forward channels

// Forward channels: byte relays for connections accepted on the daemon
// (today X11 clients on the session's DISPLAY), one channel per
// connection so each rides its own QUIC stream. The daemon allocates
// them per client from this range; pane ids stay below it. A channel is
// free again only once FWD_CLOSE went both ways, so a late frame of an
// old connection can never land in a new one.
constexpr uint16_t FWD_CHANNEL_MIN = 0xF000;
constexpr uint16_t FWD_CHANNEL_MAX = 0xFFFE;

enum FwdFrame : uint16_t {
    FWD_OPEN = 16,   // daemon -> client: u8 kind (FWD_KIND_*)
    FWD_DATA = 17,   // both: raw bytes
    FWD_CLOSE = 18,  // both: - ; answered with FWD_CLOSE unless already sent
};
constexpr uint8_t FWD_KIND_X11 = 1;

constexpr size_t UPLOAD_CHUNK = 1 << 20;   // payload bytes per UploadChunk
constexpr size_t UPLOAD_MAX = 64 << 20;    // per upload, daemon-enforced

} // namespace rivt::proto
