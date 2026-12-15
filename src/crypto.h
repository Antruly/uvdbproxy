#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace mdp {

// --- hashing --------------------------------------------------------------

std::string sha1(const std::string& data);
std::string sha256(const std::string& data);
std::string hmac_sha256(const std::string& key, const std::string& data);

// PBKDF2-HMAC-SHA256. Returns false when the iteration count is 0 or the
// derived key would be empty.
bool pbkdf2_hmac_sha256(const std::string& password, const std::string& salt,
                        uint32_t iterations, std::size_t out_len,
                        std::string* out);

// --- encoding -------------------------------------------------------------

std::string base64_encode(const std::string& in);
// Strict decoder: rejects invalid characters, bad padding and truncated
// input. Whitespace is not accepted (auth files are written by this program).
bool base64_decode(const std::string& in, std::string* out);

// --- comparison -----------------------------------------------------------

// Length-independent compare that does not short-circuit on the first
// differing byte. Both lengths are folded into the result.
bool constant_time_equal(const std::string& a, const std::string& b);

// --- randomness -----------------------------------------------------------

// Fills `out` from the OS CSPRNG. Returns false when no source is available;
// callers must fail closed rather than fall back to a weak generator.
bool random_bytes(std::size_t len, std::string* out);

// --- MySQL native password ------------------------------------------------

// SHA1(SHA1(password)) -- the value MySQL stores in mysql.user and the only
// form uvdbproxy keeps for proxy client accounts.
std::string mysql_native_password_hash(const std::string& password);

// The client's scramble response, using the documented MySQL formula:
//   SHA1(password) XOR SHA1(scramble + SHA1(SHA1(password)))
// Exposed for tests and documentation; the server never needs the plaintext.
std::string mysql_native_password_token(const std::string& password,
                                        const std::string& scramble);

// Server side: true when `response` is the native-password token for
// `scramble` and the account whose stored double-SHA1 is `native_hash`.
// The recovered SHA1(password) is re-hashed and compared in constant time, so
// no plaintext or single hash is ever stored.
bool verify_mysql_native_password(const std::string& native_hash,
                                  const std::string& scramble,
                                  const std::string& response);

}  // namespace mdp
