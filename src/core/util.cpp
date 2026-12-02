#include "core/util.h"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace rivt {

static int base64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

std::string base64_decode(const std::string &in) {
    std::string out;
    int val = 0, bits = -8;
    for (unsigned char c : in) {
        int v = base64_val(c);
        if (v < 0) continue;
        val = (val << 6) | v;
        bits += 6;
        if (bits >= 0) {
            out += (char)((val >> bits) & 0xFF);
            bits -= 8;
        }
    }
    return out;
}

std::string base64_encode(const std::string &in) {
    static const char E[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    int val = 0, bits = -6;
    for (unsigned char c : in) {
        val = (val << 8) | c;
        bits += 8;
        while (bits >= 0) {
            out += E[(val >> bits) & 0x3F];
            bits -= 6;
        }
    }
    if (bits > -6) out += E[(val << (-bits)) & 0x3F];
    while (out.size() % 4) out += '=';
    return out;
}

static bool mkdir_private(const std::string &dir) {
    // Create each missing component; the last one is the private one.
    for (size_t i = 1; i <= dir.size(); i++) {
        if (i != dir.size() && dir[i] != '/') continue;
        std::string part = dir.substr(0, i);
        if (mkdir(part.c_str(), i == dir.size() ? 0700 : 0755) != 0 && errno != EEXIST)
            return false;
    }
    struct stat st;
    return stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == getuid();
}

static void prune_old_pastes(const std::string &dir) {
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    time_t cutoff = time(nullptr) - 24 * 3600;
    while (struct dirent *e = readdir(d)) {
        if (strncmp(e->d_name, "paste-", 6) != 0) continue;
        std::string p = dir + "/" + e->d_name;
        struct stat st;
        if (lstat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_mtime < cutoff)
            unlink(p.c_str());
    }
    closedir(d);
}

std::string save_paste_file(const std::string &dir, const std::string &ext_in,
                            const std::string &data, std::string &err) {
    std::string ext;
    for (char c : ext_in) {
        if (ext.size() == 8) break;
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) ext += c;
        else if (c >= 'A' && c <= 'Z') ext += (char)(c - 'A' + 'a');
    }
    if (ext.empty()) ext = "bin";
    if (!mkdir_private(dir)) {
        err = "cannot create " + dir + ": " + strerror(errno);
        return {};
    }
    prune_old_pastes(dir);

    char stamp[32];
    time_t now = time(nullptr);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
    for (int n = 1; n < 1000; n++) {
        std::string path = dir + "/paste-" + stamp + "-" + std::to_string(n) + "." + ext;
        int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) {
            if (errno == EEXIST) continue;
            err = "cannot create " + path + ": " + strerror(errno);
            return {};
        }
        size_t off = 0;
        while (off < data.size()) {
            ssize_t w = write(fd, data.data() + off, data.size() - off);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) {
                err = std::string("write failed: ") + strerror(errno);
                close(fd);
                unlink(path.c_str());
                return {};
            }
            off += (size_t)w;
        }
        close(fd);
        return path;
    }
    err = "too many pastes this second";
    return {};
}

std::string local_paste_dir() {
#ifdef __APPLE__
    const char *tmp = getenv("TMPDIR");  // per-user, private on macOS
    std::string base = tmp && *tmp ? tmp : "/tmp";
    while (base.size() > 1 && base.back() == '/') base.pop_back();
    return base + "/rivt-paste";
#else
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (rt && *rt) return std::string(rt) + "/rivt/paste";
    return "/tmp/rivt-" + std::to_string(getuid()) + "/paste";
#endif
}

} // namespace rivt
