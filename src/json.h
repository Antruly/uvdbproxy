#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace mdp {

// A deliberately small JSON value. The proxy only needs to read request
// bodies (setup/login/config) and its own auth file, so this is a parser, not
// a general-purpose library: no serialization, no dates, no comments.
struct JsonValue {
  enum class Type { kNull, kBool, kNumber, kString, kArray, kObject };

  Type type = Type::kNull;
  bool boolean = false;
  double number = 0.0;
  std::string text;
  std::vector<JsonValue> items;
  std::vector<std::pair<std::string, JsonValue>> members;

  bool is_null() const { return type == Type::kNull; }
  bool is_string() const { return type == Type::kString; }
  bool is_number() const { return type == Type::kNumber; }
  bool is_object() const { return type == Type::kObject; }
  bool is_array() const { return type == Type::kArray; }
  bool is_bool() const { return type == Type::kBool; }

  // Object lookup; nullptr when this is not an object or the key is absent.
  const JsonValue* find(const std::string& key) const;
  // Convenience: string value or `fallback` when absent/not a string.
  std::string string_or(const std::string& key,
                        const std::string& fallback) const;
};

// Parses exactly one JSON value. Rejects trailing non-whitespace, invalid
// UTF-8 escapes, and nesting deeper than 64 levels. On failure returns false
// and fills *err without echoing input bytes (they may be a password).
bool json_parse(const std::string& input, JsonValue* out, std::string* err);

// Counts Unicode code points in a UTF-8 string; returns 0 for invalid UTF-8.
// Used for password length checks so a multi-byte password is not counted as
// several characters.
std::size_t utf8_length(const std::string& s);

}  // namespace mdp
