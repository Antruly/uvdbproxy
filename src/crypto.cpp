#include "crypto.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <cstring>

namespace mdp {
namespace {

std::string to_string(const unsigned char* p, std::size_t n) {
  return std::string(reinterpret_cast<const char*>(p), n);
}

}  // namespace

std::string sha1(const std::string& data) {
  unsigned char digest[SHA_DIGEST_LENGTH];
  SHA1(reinterpret_cast<const unsigned char*>(data.data()), data.size(),
       digest);
  return to_string(digest, sizeof(digest));
}

std::string sha256(const std::string& data) {
  unsigned char digest[SHA256_DIGEST_LENGTH];
  SHA256(reinterpret_cast<const unsigned char*>(data.data()), data.size(),
         digest);
  return to_string(digest, sizeof(digest));
}

std::string hmac_sha256(const std::string& key, const std::string& data) {
  unsigned char out[EVP_MAX_MD_SIZE];
  unsigned int len = 0;
  HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
       reinterpret_cast<const unsigned char*>(data.data()), data.size(), out,
       &len);
  return to_string(out, len);
}

bool pbkdf2_hmac_sha256(const std::string& password, const std::string& salt,
                        uint32_t iterations, std::size_t out_len,
                        std::string* out) {
  if (iterations == 0 || out_len == 0) return false;
  std::string derived(out_len, '\0');
  const int rc = PKCS5_PBKDF2_HMAC(
      password.data(), static_cast<int>(password.size()),
      reinterpret_cast<const unsigned char*>(salt.data()),
      static_cast<int>(salt.size()), static_cast<int>(iterations),
      EVP_sha256(), static_cast<int>(out_len),
      reinterpret_cast<unsigned char*>(&derived[0]));
  if (rc != 1) {
    OPENSSL_cleanse(&derived[0], derived.size());
    return false;
  }
  *out = derived;
  return true;
}

std::string base64_encode(const std::string& in) {
  static const char* tbl =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((in.size() + 2) / 3) * 4);
  std::size_t i = 0;
  while (i + 3 <= in.size()) {
    const uint32_t v = (static_cast<unsigned char>(in[i]) << 16) |
                       (static_cast<unsigned char>(in[i + 1]) << 8) |
                       (static_cast<unsigned char>(in[i + 2]));
    out.push_back(tbl[(v >> 18) & 0x3f]);
    out.push_back(tbl[(v >> 12) & 0x3f]);
    out.push_back(tbl[(v >> 6) & 0x3f]);
    out.push_back(tbl[v & 0x3f]);
    i += 3;
  }
  const std::size_t rem = in.size() - i;
  if (rem == 1) {
    const uint32_t v = static_cast<unsigned char>(in[i]) << 16;
    out.push_back(tbl[(v >> 18) & 0x3f]);
    out.push_back(tbl[(v >> 12) & 0x3f]);
    out.append("==");
  } else if (rem == 2) {
    const uint32_t v = (static_cast<unsigned char>(in[i]) << 16) |
                       (static_cast<unsigned char>(in[i + 1]) << 8);
    out.push_back(tbl[(v >> 18) & 0x3f]);
    out.push_back(tbl[(v >> 12) & 0x3f]);
    out.push_back(tbl[(v >> 6) & 0x3f]);
    out.push_back('=');
  }
  return out;
}

bool base64_decode(const std::string& in, std::string* out) {
  if (in.size() % 4 != 0) return false;
  auto value_of = [](char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  };
  std::string result;
  result.reserve(in.size() / 4 * 3);
  std::size_t i = 0;
  const std::size_t n = in.size();
  while (i < n) {
    const bool last = (i + 4 == n);
    int v[4];
    int pad = 0;
    for (int k = 0; k < 4; ++k) {
      const char c = in[i + k];
      if (c == '=') {
        // Padding is only valid at the end and only in the last two slots.
        if (!last || k < 2) return false;
        ++pad;
        v[k] = 0;
      } else {
        if (pad != 0) return false;
        v[k] = value_of(c);
        if (v[k] < 0) return false;
      }
    }
    const uint32_t triple = (static_cast<uint32_t>(v[0]) << 18) |
                            (static_cast<uint32_t>(v[1]) << 12) |
                            (static_cast<uint32_t>(v[2]) << 6) |
                            static_cast<uint32_t>(v[3]);
    if (pad > 2) return false;
    result.push_back(static_cast<char>((triple >> 16) & 0xff));
    if (pad < 2) result.push_back(static_cast<char>((triple >> 8) & 0xff));
    if (pad < 1) result.push_back(static_cast<char>(triple & 0xff));
    i += 4;
  }
  *out = std::move(result);
  return true;
}

bool constant_time_equal(const std::string& a, const std::string& b) {
  // Fold the length difference into the accumulator so an early length
  // mismatch still runs the same number of comparisons over the common prefix.
  unsigned char diff = (a.size() == b.size()) ? 0 : 1;
  const std::size_t n = a.size() < b.size() ? a.size() : b.size();
  for (std::size_t i = 0; i < n; ++i) {
    diff |= static_cast<unsigned char>(a[i] ^ b[i]);
  }
  return diff == 0;
}

bool random_bytes(std::size_t len, std::string* out) {
  std::string buf(len, '\0');
  if (RAND_bytes(reinterpret_cast<unsigned char*>(&buf[0]),
                 static_cast<int>(len)) != 1) {
    return false;
  }
  *out = std::move(buf);
  return true;
}

std::string mysql_native_password_hash(const std::string& password) {
  return sha1(sha1(password));
}

std::string mysql_native_password_token(const std::string& password,
                                        const std::string& scramble) {
  const std::string stage1 = sha1(password);
  const std::string stage2 = sha1(scramble + sha1(stage1));
  std::string out(stage1.size(), '\0');
  const std::size_t n =
      stage1.size() < stage2.size() ? stage1.size() : stage2.size();
  for (std::size_t i = 0; i < n; ++i) {
    out[i] = static_cast<char>(stage1[i] ^ stage2[i]);
  }
  return out;
}

bool verify_mysql_native_password(const std::string& native_hash,
                                  const std::string& scramble,
                                  const std::string& response) {
  // A native-password hash is always 20 bytes; anything else is not a value
  // this program wrote, so fail closed instead of hashing the mismatch away.
  if (native_hash.size() != 20) return false;
  if (response.size() != 20) return false;
  if (scramble.empty()) return false;
  // Recover SHA1(password) from the token. The client XORs SHA1(password) with
  // SHA1(scramble + SHA1(SHA1(password))), so knowing the double hash is
  // enough to rebuild the second half and invert the token. The recovered
  // SHA1(password) is then verified against the stored double hash instead of
  // being trusted: a forged token yields a value whose hash does not match.
  const std::string stage2 = sha1(scramble + native_hash);
  std::string stage1(response.size(), '\0');
  for (std::size_t i = 0; i < response.size(); ++i) {
    stage1[i] = static_cast<char>(response[i] ^ stage2[i]);
  }
  const std::string recovered = sha1(stage1);
  OPENSSL_cleanse(&stage1[0], stage1.size());
  return constant_time_equal(recovered, native_hash);
}

}  // namespace mdp
