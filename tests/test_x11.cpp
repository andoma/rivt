// X11 forwarding helpers: setup-request auth rewrite and Xauthority lookup.
#include "net/x11.h"
#include <cstdio>
#include <cstdlib>
#include <string>

// Not assert(): Release builds define NDEBUG.
#define CHECK(c) \
    do { \
        if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } \
    } while (0)

using rivt::net::x11::SetupRewriter;
using rivt::net::x11::find_cookie_in;

static std::string u16(bool big, uint16_t v) {
    std::string s;
    if (big) { s += (char)(v >> 8); s += (char)(v & 0xff); }
    else { s += (char)(v & 0xff); s += (char)(v >> 8); }
    return s;
}

static std::string pad4(std::string s) {
    s.append((4 - s.size() % 4) % 4, '\0');
    return s;
}

// A setup request as an X client sends it.
static std::string setup(bool big, const std::string &name, const std::string &data) {
    std::string s(1, big ? 'B' : 'l');
    s += '\0';
    s += u16(big, 11) + u16(big, 0);
    s += u16(big, (uint16_t)name.size()) + u16(big, (uint16_t)data.size());
    s += std::string(2, '\0');
    return s + pad4(name) + pad4(data);
}

static void test_rewrite(bool big) {
    const std::string cookie(16, '\x5a');
    SetupRewriter rw("MIT-MAGIC-COOKIE-1", cookie);
    // Stale remote auth in, trailing request after it, fed byte by byte.
    std::string in = setup(big, "XDM-AUTHORIZATION-1", "stale-data") + "NEXT";
    std::string out, all;
    for (char ch : in) {
        CHECK(rw.feed((const uint8_t *)&ch, 1, out));
        all += out;
    }
    CHECK(rw.done());
    CHECK(all == setup(big, "MIT-MAGIC-COOKIE-1", cookie) + "NEXT");
    // Later bytes pass through untouched.
    CHECK(rw.feed((const uint8_t *)"abc", 3, out) && out == "abc");
}

static void test_strip() {
    SetupRewriter rw("", "");
    std::string in = setup(false, "MIT-MAGIC-COOKIE-1", std::string(16, 'x'));
    std::string out;
    CHECK(rw.feed((const uint8_t *)in.data(), in.size(), out));
    CHECK(out == setup(false, "", ""));
}

static void test_malformed() {
    SetupRewriter rw("", "");
    std::string out;
    std::string bad = "Q" + std::string(11, '\0');
    CHECK(!rw.feed((const uint8_t *)bad.data(), bad.size(), out));
    SetupRewriter rw2("", "");
    std::string huge = setup(false, "", "");
    huge[6] = (char)0xff;
    huge[7] = (char)0xff;  // 65535-byte auth name
    CHECK(!rw2.feed((const uint8_t *)huge.data(), huge.size(), out));
}

static std::string field(const std::string &s) { return u16(true, (uint16_t)s.size()) + s; }

static std::string entry(uint16_t family, const std::string &addr, const std::string &num,
                         const std::string &name, const std::string &data) {
    return u16(true, family) + field(addr) + field(num) + field(name) + field(data);
}

static void test_xauth() {
    std::string file = entry(256, "otherhost", "0", "MIT-MAGIC-COOKIE-1", "AAAA") +
                       entry(256, "myhost", "1", "MIT-MAGIC-COOKIE-1", "BBBB") +
                       entry(256, "myhost", "0", "MIT-MAGIC-COOKIE-1", "CCCC") +
                       entry(65535, "", "", "MIT-MAGIC-COOKIE-1", "WILD");
    std::string name, data;
    CHECK(find_cookie_in(file, "myhost", "0", name, data) && data == "CCCC");
    CHECK(name == "MIT-MAGIC-COOKIE-1");
    CHECK(find_cookie_in(file, "myhost", "1", name, data) && data == "BBBB");
    CHECK(find_cookie_in(file, "myhost", "7", name, data) && data == "WILD");
    CHECK(!find_cookie_in(entry(256, "a", "0", "n", "d"), "myhost", "0", name, data));
    // Truncated file: no match, no overread.
    std::string trunc = file.substr(0, 5);
    CHECK(!find_cookie_in(trunc, "otherhost", "0", name, data));
}

int main() {
    test_rewrite(false);
    test_rewrite(true);
    test_strip();
    test_malformed();
    test_xauth();
    printf("x11 helpers ok\n");
    return 0;
}
