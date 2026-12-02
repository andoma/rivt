#pragma once
#include <string>

namespace rivt {

std::string base64_encode(const std::string &in);
std::string base64_decode(const std::string &in);

// Save pasted data (an image from the clipboard) as a new private file
// in dir (created 0700), named paste-<timestamp>-<n>.<ext>, and return its
// path; on failure return "" and set err. ext is reduced to [a-z0-9]
// (max 8) or "bin". Pastes older than a day are deleted from dir first.
std::string save_paste_file(const std::string &dir, const std::string &ext,
                            const std::string &data, std::string &err);
// Where local pastes go: $TMPDIR/rivt-paste on macOS, else
// $XDG_RUNTIME_DIR/rivt/paste or /tmp/rivt-<uid>/paste.
std::string local_paste_dir();

} // namespace rivt
