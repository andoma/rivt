#include "net/x11.h"
#include <cerrno>
#include <cstdio>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

namespace rivt::net::x11 {

static const char X11_DIR[] = "/tmp/.X11-unix";

static std::string socket_path(int n) { return std::string(X11_DIR) + "/X" + std::to_string(n); }

// Listening unix socket at addr (abstract when name[0] == 0).
static int listen_unix(const char *name, size_t name_len) {
    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    if (name_len >= sizeof(addr.sun_path)) return -1;
    memcpy(addr.sun_path, name, name_len);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    socklen_t len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + name_len +
                                (name[0] ? 1 : 0));
    if (bind(fd, (struct sockaddr *)&addr, len) < 0 || listen(fd, 16) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

static int connect_unix(const char *name, size_t name_len);

static bool try_display(Display &d, int n, bool ours) {
    // A real X server holds a lock file; never touch its display.
    std::string lock = "/tmp/.X" + std::to_string(n) + "-lock";
    struct stat st {};
    if (lstat(lock.c_str(), &st) == 0) return false;

    int fa = -1;
#ifdef __linux__
    std::string abs = std::string(1, '\0') + socket_path(n);
    fa = listen_unix(abs.data(), abs.size());
    if (fa < 0) return false;  // in use (by an X server or anyone else)
#endif

    int fp = -1;
    std::string path;
    struct stat dst {};
    if (stat(X11_DIR, &dst) == 0 && S_ISDIR(dst.st_mode)) {
        path = socket_path(n);
        if (lstat(path.c_str(), &st) == 0) {
            // Our own socket may be replaced: from before an upgrade, or
            // left by a daemon that died (nobody accepts on it any more).
            // Anything else means the display is taken.
            bool mine = S_ISSOCK(st.st_mode) && st.st_uid == geteuid();
            if (mine && !ours) {
                int probe = connect_unix(path.c_str(), path.size());
                if (probe >= 0) ::close(probe);
                mine = probe < 0;
            }
            if (mine) {
                unlink(path.c_str());
            } else {
                if (fa >= 0) ::close(fa);
                return false;
            }
        }
        fp = listen_unix(path.c_str(), path.size());
        if (fp < 0) {
            if (fa >= 0) ::close(fa);
            return false;
        }
        chmod(path.c_str(), 0600);
    }
#ifndef __linux__
    if (fp < 0) return false;  // no abstract namespace: the file is all there is
#endif
    d.number = n;
    d.fd_abstract = fa;
    d.fd_path = fp;
    d.path = fp >= 0 ? path : std::string();
    return true;
}

bool open_display(Display &d, int preferred) {
    close_display(d);
    if (preferred >= DISPLAY_FIRST && preferred <= DISPLAY_LAST && try_display(d, preferred, true))
        return true;
    for (int n = DISPLAY_FIRST; n <= DISPLAY_LAST; n++)
        if (n != preferred && try_display(d, n, false)) return true;
    return false;
}

void close_display(Display &d) {
    if (d.fd_path >= 0) ::close(d.fd_path);
    if (d.fd_abstract >= 0) ::close(d.fd_abstract);
    if (!d.path.empty()) unlink(d.path.c_str());
    d = Display{};
}

bool peer_is_self(int fd) {
#ifdef __linux__
    struct ucred cred {};
    socklen_t len = sizeof cred;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) < 0) return false;
    return cred.uid == geteuid();
#else
    uid_t uid;
    gid_t gid;
    if (getpeereid(fd, &uid, &gid) < 0) return false;
    return uid == geteuid();
#endif
}

// ---------------- client side ----------------

static int connect_unix(const char *name, size_t name_len) {
    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    if (name_len >= sizeof(addr.sun_path)) return -1;
    memcpy(addr.sun_path, name, name_len);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    socklen_t len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + name_len +
                                (name[0] ? 1 : 0));
    if (::connect(fd, (struct sockaddr *)&addr, len) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

static int connect_tcp(const std::string &host, int port) {
    struct addrinfo hints {}, *res = nullptr;
    hints.ai_socktype = SOCK_STREAM;
    std::string ps = std::to_string(port);
    if (getaddrinfo(host.c_str(), ps.c_str(), &hints, &res) != 0) return -1;
    int fd = -1;
    for (auto *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        if (::connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        ::close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

// "0.1" -> "0"; "" when not a number.
static std::string display_number(const std::string &s) {
    std::string n = s.substr(0, s.find('.'));
    if (n.empty() || n.find_first_not_of("0123456789") != std::string::npos) return {};
    return n;
}

int connect_display(const std::string &display, std::string &number, std::string &err) {
    int fd = -1;
    size_t colon = display.rfind(':');
    if (colon == std::string::npos) {
        err = "DISPLAY '" + display + "' has no display number";
        return -1;
    }
    number = display_number(display.substr(colon + 1));
    if (number.empty()) {
        err = "DISPLAY '" + display + "' has no display number";
        return -1;
    }
    std::string host = display.substr(0, colon);
    if (!host.empty() && host[0] == '/') {
        // A socket path (XQuartz): the ":0" is usually part of the file
        // name itself, so try the whole string first.
        fd = connect_unix(display.c_str(), display.size());
        if (fd < 0) fd = connect_unix(host.c_str(), host.size());
    } else if (host.empty() || host == "unix") {
        std::string path = socket_path(atoi(number.c_str()));
#ifdef __linux__
        std::string abs = std::string(1, '\0') + path;
        fd = connect_unix(abs.data(), abs.size());
#endif
        if (fd < 0) fd = connect_unix(path.c_str(), path.size());
    } else {
        fd = connect_tcp(host, 6000 + atoi(number.c_str()));
    }
    if (fd < 0) {
        err = "cannot connect to X display '" + display + "': " + strerror(errno);
        return -1;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    return fd;
}

std::string local_display() {
    const char *e = getenv("DISPLAY");
    if (e && *e) return e;
#ifdef __APPLE__
    // Started from Finder/Dock: XQuartz's launchd agent still publishes
    // the socket in the launchd environment.
    if (FILE *p = popen("launchctl getenv DISPLAY 2>/dev/null", "r")) {
        char buf[512] = {0};
        std::string out = fgets(buf, sizeof buf, p) ? buf : "";
        pclose(p);
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
        return out;
    }
#endif
    return {};
}

bool find_cookie_in(const std::string &xauth, const std::string &hostname,
                    const std::string &number, std::string &name, std::string &data) {
    // Entries: u16 family, then four u16-length-prefixed fields
    // (address, number, name, data), all big-endian.
    constexpr uint16_t FAMILY_LOCAL = 256, FAMILY_WILD = 65535;
    size_t p = 0;
    auto u16 = [&](uint16_t &v) {
        if (p + 2 > xauth.size()) return false;
        v = (uint16_t)(((uint8_t)xauth[p] << 8) | (uint8_t)xauth[p + 1]);
        p += 2;
        return true;
    };
    auto field = [&](std::string &out) {
        uint16_t len;
        if (!u16(len) || p + len > xauth.size()) return false;
        out.assign(xauth, p, len);
        p += len;
        return true;
    };
    while (p < xauth.size()) {
        uint16_t family;
        std::string addr, num, n, d;
        if (!u16(family) || !field(addr) || !field(num) || !field(n) || !field(d)) return false;
        bool host_ok = family == FAMILY_WILD || (family == FAMILY_LOCAL && addr == hostname);
        if (host_ok && (num.empty() || num == number)) {
            name = n;
            data = d;
            return true;
        }
    }
    return false;
}

bool find_cookie(const std::string &number, std::string &name, std::string &data) {
    std::string file;
    if (const char *e = getenv("XAUTHORITY"); e && *e) file = e;
    else if (const char *h = getenv("HOME")) file = std::string(h) + "/.Xauthority";
    else return false;
    FILE *f = fopen(file.c_str(), "re");
    if (!f) return false;
    std::string buf;
    char tmp[4096];
    size_t n;
    while ((n = fread(tmp, 1, sizeof tmp, f)) > 0 && buf.size() < (1 << 20)) buf.append(tmp, n);
    fclose(f);
    char host[256] = {0};
    gethostname(host, sizeof host - 1);
    return find_cookie_in(buf, host, number, name, data);
}

bool SetupRewriter::feed(const uint8_t *p, size_t n, std::string &out) {
    out.clear();
    if (m_done) {
        out.assign((const char *)p, n);
        return true;
    }
    m_buf.append((const char *)p, n);
    if (m_buf.size() < 12) return true;
    // byte-order, pad, u16 major, u16 minor, u16 name len, u16 data len, u16 pad
    const uint8_t *b = (const uint8_t *)m_buf.data();
    bool big;
    if (b[0] == 'B') big = true;
    else if (b[0] == 'l') big = false;
    else return false;
    auto get16 = [&](size_t off) {
        return big ? (uint16_t)((b[off] << 8) | b[off + 1])
                   : (uint16_t)(b[off] | (b[off + 1] << 8));
    };
    auto pad4 = [](size_t v) { return (v + 3) & ~(size_t)3; };
    size_t nlen = get16(6), dlen = get16(8);
    if (nlen > 1024 || dlen > 1024) return false;
    size_t total = 12 + pad4(nlen) + pad4(dlen);
    if (m_buf.size() < total) return true;

    auto put16 = [&](std::string &s, uint16_t v) {
        if (big) { s += (char)(v >> 8); s += (char)(v & 0xff); }
        else { s += (char)(v & 0xff); s += (char)(v >> 8); }
    };
    out.assign(m_buf, 0, 6);
    put16(out, (uint16_t)m_name.size());
    put16(out, (uint16_t)m_data.size());
    out.append(m_buf, 10, 2);
    out += m_name;
    out.append(pad4(m_name.size()) - m_name.size(), '\0');
    out += m_data;
    out.append(pad4(m_data.size()) - m_data.size(), '\0');
    out.append(m_buf, total, std::string::npos);
    m_buf.clear();
    m_done = true;
    return true;
}

} // namespace rivt::net::x11
