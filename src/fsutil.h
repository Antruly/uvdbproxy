#pragma once

#include <cstddef>
#include <string>

namespace mdp {

// Creates `path` and any missing parents. Returns false with *err on failure.
bool ensure_directory(const std::string& path, std::string* err);

bool path_exists(const std::string& path);
bool is_directory(const std::string& path);

// Default data directory: $XDG_DATA_HOME/uvdbproxy, falling back to
// $HOME/.local/share/uvdbproxy. Returns an empty string when neither
// variable is usable; callers must report that instead of guessing.
std::string default_data_dir();

// Reads a whole file. Returns false with *err on I/O failure.
bool read_file(const std::string& path, std::string* out, std::string* err);

// Atomically replaces `path` with `content` using a sibling temp file and
// rename, with permissions forced to `mode` (e.g. 0600). The temp file is
// created 0600 before any bytes are written, so content is never world
// readable even if the process dies mid-write.
bool write_file_atomic(const std::string& path, const std::string& content,
                       unsigned mode, std::string* err);

// chmods an existing file. Returns false when it cannot be inspected or set.
bool set_file_mode(const std::string& path, unsigned mode, std::string* err);

// Current permission bits of `path` (e.g. 0600), or -1 when unavailable.
int file_mode(const std::string& path);

// True when the file exists and its permission bits are not wider than
// `required` for owner/group/other (e.g. required=0600 flags 0640 and 0666).
bool mode_is_at_most(int actual, unsigned required);

// True for loopback literals only: 127.0.0.0/8, ::1, localhost.
bool is_loopback_host(const std::string& host);

// True for addresses that bind every interface (0.0.0.0, ::, empty).
bool is_wildcard_host(const std::string& host);

}  // namespace mdp
