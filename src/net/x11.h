#pragma once
#include <cstdint>
#include <string>

// X11 forwarding helpers, shared by both ends:
//   daemon: serve a display number (listening sockets, peer check);
//   client: reach the local X server and put its cookie into each
//           forwarded connection's setup request.
// No X11 protocol is parsed beyond the connection setup request.
namespace rivt::net::x11 {

// ---- daemon side ----

// A display rivtd serves: DISPLAY=:number. fd_path listens on
// /tmp/.X11-unix/X<number> (when that directory exists), fd_abstract on
// the Linux abstract socket of the same name, which Xlib and xcb try
// first. Holding the abstract name means nobody else can squat it.
struct Display {
    int number = -1;
    int fd_path = -1;
    int fd_abstract = -1;
    std::string path;  // file socket path, empty when not bound
    bool open() const { return number >= 0; }
};

constexpr int DISPLAY_FIRST = 10;  // like sshd's X11DisplayOffset
constexpr int DISPLAY_LAST = 999;

// Bind a free display, trying `preferred` first (a session's number
// from a daemon upgrade: our own stale socket file there is replaced).
// Both fds are non-blocking listening sockets. False if none is free.
bool open_display(Display &d, int preferred = -1);
void close_display(Display &d);

// The connecting process runs as our uid (SO_PEERCRED / getpeereid).
bool peer_is_self(int fd);

// ---- client side ----

// Connect (blocking, then switched to non-blocking) to the X server
// named by `display` (":0", "unix:0", "host:0", or a socket path with
// a display suffix as XQuartz uses, "/private/tmp/…/org.xquartz:0").
// Returns the fd or -1, with a reason in err. Fills `number` with the
// display number (for the Xauthority lookup).
int connect_display(const std::string &display, std::string &number, std::string &err);

// The local display to forward to: $DISPLAY, or on macOS the XQuartz
// launchd socket (`launchctl getenv DISPLAY`) when rivt was started
// without one. Empty when there is none.
std::string local_display();

// MIT-MAGIC-COOKIE-1 (or whatever single entry Xlib would pick) for a
// local display number, from $XAUTHORITY or ~/.Xauthority. Matches
// FamilyLocal entries for this host and FamilyWild ones. False if none.
bool find_cookie(const std::string &number, std::string &name, std::string &data);
// Same, from an Xauthority file's contents (testable).
bool find_cookie_in(const std::string &xauth, const std::string &hostname,
                    const std::string &number, std::string &name, std::string &data);

// Rewrites the auth fields of a connection setup request. Feed it the
// first bytes an X client sends; once the whole request is in, out()
// holds the rewritten request plus anything after it, and every later
// byte passes through unchanged.
class SetupRewriter {
public:
    SetupRewriter(std::string auth_name, std::string auth_data)
        : m_name(std::move(auth_name)), m_data(std::move(auth_data)) {}
    // Returns false on a malformed request (close the connection).
    bool feed(const uint8_t *p, size_t n, std::string &out);
    bool done() const { return m_done; }

private:
    std::string m_name, m_data, m_buf;
    bool m_done = false;
};

} // namespace rivt::net::x11
