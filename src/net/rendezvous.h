#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace rivt::net {

class Identity;

// Device directory client (phase 3). The rendezvous binds names to
// device keys and stores connection candidates. It is NOT part of the
// E2E trust: peers pin each other's certificates, so a hostile
// directory can at worst deny service.

// Base URL from $RIVT_RENDEZVOUS or ~/.config/rivt/rendezvous (single
// line). Empty string when unconfigured.
std::string rendezvous_url();

// An on/off setting: $RIVT_<NAME> (name upper-cased, '-' -> '_'), else
// the file ~/.config/rivt/<name>. On when the value is empty (a bare
// file), "1", "on", "yes" or "true"; off when unset.
bool config_switch(const std::string &name);

// Persist the rendezvous URL to ~/.config/rivt/rendezvous (mkdir -p).
bool set_rendezvous_url(const std::string &url);

// A connection candidate and where it came from. kind is one of:
//   "local"    interface address the peer advertised
//   "observed" peer's public IP as seen by the rendezvous (HTTP edge)
//   "stun"     server-reflexive (peer's own STUN of its QUIC socket)
//   "turn"     relayed through a TURN server
//   "direct"   an address typed on the command line
struct Candidate {
    std::string host;
    uint16_t port = 0;
    std::string kind;
};

struct RosterDevice {
    std::string name;
    int64_t last_seen_ms = 0;
};

// All devices registered in the directory (for the attach picker).
bool list_devices(const std::string &base_url, std::vector<RosterDevice> &out);
// Remove a device from the directory (signed by our device key).
bool delete_device(const std::string &base_url, const Identity &self,
                   const std::string &name);

struct DirEntry {
    std::string fingerprint;
    std::string sig_id;  // peer's signaling id (SHA-256 of its SPKI)
    uint16_t port = 0;
    std::vector<Candidate> candidates;  // local addrs (+ observed public ip)
    int64_t last_seen_ms = 0;
};

// Blocking HTTPS calls — run from a forked child (daemon registration)
// or before any window exists (client lookup).
bool register_device(const std::string &base_url, const Identity &id,
                     const std::string &name, uint16_t port);
bool lookup_device(const std::string &base_url, const std::string &name, DirEntry &out);

// Non-loopback interface addresses, v4 first.
std::vector<std::string> local_addresses();

// --- membership log sync (ops are opaque binary; base64 on the wire) ---
// Push one op at expected position seq. Returns: 0 = appended,
// 1 = seq conflict (caller should re-fetch and retry), -1 = error.
int membership_push(const std::string &base_url, const std::string &set_id,
                    uint32_t seq, const std::string &op);
// Fetch all ops for a set (verified by the caller, not here).
bool membership_fetch(const std::string &base_url, const std::string &set_id,
                      std::vector<std::string> &ops_out);

// --- pairing mailbox (opaque base64 payloads, box = "offer"/"answer") ---
bool pair_put(const std::string &base_url, const std::string &invite_id,
              const std::string &box, const std::string &payload_b64);
// Returns true and fills out when a payload is present; false if empty/error.
bool pair_get(const std::string &base_url, const std::string &invite_id,
              const std::string &box, std::string &payload_b64_out);

// base64 (std, with padding) — shared with pairing.
std::string b64_encode(const std::string &in);
std::string b64_decode(const std::string &in);

// Fetch short-lived TURN credentials from the rendezvous. Fills the
// long-term username/credential and the udp turn host:port.
bool turn_credentials(const std::string &base_url, std::string &user,
                      std::string &pass, std::string &host, uint16_t &port);

} // namespace rivt::net
