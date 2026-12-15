#include "mysql_proto.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace mdp {
namespace {

const uint32_t kMaxPayload = 0xFFFFFF;  // 16 MiB - 1

uint32_t rd_u24(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16);
}

}  // namespace

// --- Reader ---------------------------------------------------------------

bool Reader::u8(uint8_t* out) {
  if (remaining() < 1) return false;
  *out = p_[pos_];
  ++pos_;
  return true;
}

bool Reader::u16le(uint16_t* out) {
  if (remaining() < 2) return false;
  *out = static_cast<uint16_t>(p_[pos_]) |
         (static_cast<uint16_t>(p_[pos_ + 1]) << 8);
  pos_ += 2;
  return true;
}

bool Reader::u24le(uint32_t* out) {
  if (remaining() < 3) return false;
  *out = rd_u24(p_ + pos_);
  pos_ += 3;
  return true;
}

bool Reader::u32le(uint32_t* out) {
  if (remaining() < 4) return false;
  *out = static_cast<uint32_t>(p_[pos_]) |
         (static_cast<uint32_t>(p_[pos_ + 1]) << 8) |
         (static_cast<uint32_t>(p_[pos_ + 2]) << 16) |
         (static_cast<uint32_t>(p_[pos_ + 3]) << 24);
  pos_ += 4;
  return true;
}

bool Reader::u64le(uint64_t* out) {
  uint32_t lo = 0, hi = 0;
  if (!u32le(&lo) || !u32le(&hi)) return false;
  *out = static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
  return true;
}

bool Reader::bytes(const uint8_t** out, std::size_t len) {
  if (remaining() < len) return false;
  *out = p_ + pos_;
  pos_ += len;
  return true;
}

bool Reader::skip(std::size_t len) {
  if (remaining() < len) return false;
  pos_ += len;
  return true;
}

bool Reader::nul_string(std::string* out) {
  std::size_t start = pos_;
  while (pos_ < n_ && p_[pos_] != 0) ++pos_;
  if (pos_ >= n_) return false;
  out->assign(reinterpret_cast<const char*>(p_ + start), pos_ - start);
  ++pos_;
  return true;
}

bool Reader::lenenc_int(uint64_t* out) {
  uint8_t b = 0;
  if (!u8(&b)) return false;
  if (b < 0xfb) {
    *out = b;
    return true;
  }
  if (b == 0xfc) {
    uint16_t v = 0;
    if (!u16le(&v)) return false;
    *out = v;
    return true;
  }
  if (b == 0xfd) {
    uint32_t v = 0;
    if (!u24le(&v)) return false;
    *out = v;
    return true;
  }
  if (b == 0xfe) return u64le(out);
  return false;  // 0xfb / 0xff are not valid length-encoded integers here
}

bool Reader::lenenc_str(std::string* out) {
  uint64_t len = 0;
  if (!lenenc_int(&len)) return false;
  if (len > remaining()) return false;
  const uint8_t* p = nullptr;
  if (!bytes(&p, static_cast<std::size_t>(len))) return false;
  out->assign(reinterpret_cast<const char*>(p), static_cast<std::size_t>(len));
  return true;
}

bool Reader::peek_byte(uint8_t* out) const {
  if (remaining() < 1) return false;
  *out = p_[pos_];
  return true;
}

// --- PacketOut ------------------------------------------------------------

void PacketOut::u8(uint8_t v) { buf_.push_back(static_cast<char>(v)); }

void PacketOut::u16le(uint16_t v) {
  buf_.push_back(static_cast<char>(v & 0xff));
  buf_.push_back(static_cast<char>((v >> 8) & 0xff));
}

void PacketOut::u24le(uint32_t v) {
  buf_.push_back(static_cast<char>(v & 0xff));
  buf_.push_back(static_cast<char>((v >> 8) & 0xff));
  buf_.push_back(static_cast<char>((v >> 16) & 0xff));
}

void PacketOut::u32le(uint32_t v) {
  for (int i = 0; i < 4; ++i) {
    buf_.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
  }
}

void PacketOut::u64le(uint64_t v) {
  for (int i = 0; i < 8; ++i) {
    buf_.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
  }
}

void PacketOut::bytes(const void* p, std::size_t n) {
  buf_.append(static_cast<const char*>(p), n);
}

void PacketOut::lenenc_int(uint64_t v) {
  if (v < 0xfb) {
    u8(static_cast<uint8_t>(v));
  } else if (v <= 0xffff) {
    u8(0xfc);
    u16le(static_cast<uint16_t>(v));
  } else if (v <= 0xffffff) {
    u8(0xfd);
    u24le(static_cast<uint32_t>(v));
  } else {
    u8(0xfe);
    u64le(v);
  }
}

// --- framing --------------------------------------------------------------

bool frame_packet(uint8_t seq, const PacketOut& out, std::string* dst,
                  std::string* err) {
  const std::size_t len = out.size();
  if (len > kMaxPayload) {
    if (err) *err = "response packet exceeds the 16 MiB payload limit";
    return false;
  }
  const std::string& payload = out.data();
  char header[4];
  header[0] = static_cast<char>(len & 0xff);
  header[1] = static_cast<char>((len >> 8) & 0xff);
  header[2] = static_cast<char>((len >> 16) & 0xff);
  header[3] = static_cast<char>(seq);
  dst->append(header, 4);
  dst->append(payload);
  return true;
}

int take_packet(const std::string& input, std::size_t* offset,
                std::string* payload, uint8_t* seq) {
  if (input.size() - *offset < 4) return 0;
  const uint8_t* p = reinterpret_cast<const uint8_t*>(input.data()) + *offset;
  const uint32_t len = rd_u24(p);
  if (len > kMaxPayload) return -1;
  const std::size_t total = 4 + static_cast<std::size_t>(len);
  if (input.size() - *offset < total) return 0;
  *seq = p[3];
  payload->assign(input.data() + *offset + 4, len);
  *offset += total;
  return 1;
}

// --- HandshakeResponse41 --------------------------------------------------

bool parse_handshake_response(const std::string& payload,
                              HandshakeResponse* out, std::string* err) {
  *out = HandshakeResponse();
  Reader r(reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
  uint32_t caps = 0, max_packet = 0;
  uint8_t charset = 0;
  if (!r.u32le(&caps) || !r.u32le(&max_packet) || !r.u8(&charset)) {
    *err = "short handshake response header";
    return false;
  }
  out->capabilities = caps;
  out->max_packet_size = max_packet;
  out->charset = charset;
  out->ssl_requested = (caps & kClientSsl) != 0;

  // The 23 reserved bytes are part of HandshakeResponse41 whether or not the
  // client filled them. A client that stopped after the charset (or is
  // sending the 32-byte SSLRequest header, which is the same 4+4+1+23
  // layout) leaves nothing after them.
  if (!r.skip(23)) {
    *err = "short handshake response reserved block";
    return false;
  }
  if (out->ssl_requested) {
    // This proxy advertises no SSL capability. An SSLRequest is therefore a
    // protocol violation from our side; report it without reading further
    // (the 23-byte reserved block is all an SSLRequest contains).
    return true;
  }

  if (!r.nul_string(&out->username)) {
    *err = "missing username in handshake response";
    return false;
  }
  out->plugin_auth = (caps & kClientPluginAuth) != 0;
  if (out->plugin_auth) {
    if (caps & kClientPluginAuthLenencClientData) {
      out->lenenc_auth = true;
      uint64_t authlen = 0;
      if (!r.lenenc_int(&authlen)) {
        *err = "invalid auth response length";
        return false;
      }
      const uint8_t* p = nullptr;
      if (authlen > r.remaining() || !r.bytes(&p, authlen)) {
        *err = "auth response exceeds the packet";
        return false;
      }
      out->auth_response.assign(reinterpret_cast<const char*>(p),
                                static_cast<std::size_t>(authlen));
    } else {
      uint8_t authlen = 0;
      if (!r.u8(&authlen)) {
        *err = "missing auth response length";
        return false;
      }
      const uint8_t* p = nullptr;
      if (!r.bytes(&p, authlen)) {
        *err = "auth response exceeds the packet";
        return false;
      }
      out->auth_response.assign(reinterpret_cast<const char*>(p),
                                static_cast<std::size_t>(authlen));
    }
  } else if ((caps & kClientSecureConnection) && !r.eof()) {
    // Old clients: 8-byte NUL-terminated scramble buffer.
    uint8_t authlen = 0;
    if (!r.u8(&authlen)) {
      *err = "missing legacy auth length";
      return false;
    }
    const uint8_t* p = nullptr;
    if (!r.bytes(&p, authlen)) {
      *err = "legacy auth response exceeds the packet";
      return false;
    }
    out->auth_response.assign(reinterpret_cast<const char*>(p),
                              static_cast<std::size_t>(authlen));
  }

  if ((caps & kClientConnectWithDb) && !r.eof()) {
    if (!r.nul_string(&out->database)) {
      *err = "missing database terminator";
      return false;
    }
  }
  if (out->plugin_auth && !r.eof()) {
    // Trailing plugin name. Absent fields are fine; a truncated one is not.
    if (!r.nul_string(&out->plugin_name)) {
      *err = "missing plugin name terminator";
      return false;
    }
  }
  return true;
}

// --- server-side builders -------------------------------------------------

void build_handshake_v10(PacketOut* out, uint32_t connection_id,
                         const std::string& server_version,
                         const std::string& scramble, uint32_t capabilities,
                         uint8_t charset) {
  out->clear();
  out->u8(10);  // protocol version
  out->nul_string(server_version);
  out->u32le(connection_id);
  std::string s1 = scramble.substr(0, 8);
  s1.resize(8, '\0');
  out->bytes(s1.data(), 8);
  out->u8(0);  // filler
  out->u16le(static_cast<uint16_t>(capabilities & 0xffff));
  out->u8(charset);
  out->u16le(kServerStatusAutocommit);
  out->u16le(static_cast<uint16_t>((capabilities >> 16) & 0xffff));
  // auth-plugin-data length counts the 20 scramble bytes plus the NUL
  // terminator. MySQL clients size the scramble from this byte; 21 is what a
  // real server sends and what makes the client hash all 20 bytes.
  out->u8(21);
  out->bytes(std::string(10, '\0').data(), 10);  // reserved
  std::string s2 = scramble.substr(8);
  s2.resize(12, '\0');
  s2.push_back('\0');
  out->bytes(s2.data(), s2.size());
  // Even though credentials are not verified, a real plugin name keeps
  // mysql_native_password clients (the CLI, JDBC, MyBatis) from failing to
  // parse the packet.
  out->nul_string("mysql_native_password");
}

void build_ok(PacketOut* out, uint64_t affected_rows, uint64_t last_insert_id,
              uint16_t status_flags, const std::string& info) {
  out->clear();
  out->u8(0x00);
  out->lenenc_int(affected_rows);
  out->lenenc_int(last_insert_id);
  out->u16le(status_flags);
  out->u16le(0);  // warnings
  out->str(info);
}

void build_err(PacketOut* out, uint16_t code, const std::string& sqlstate,
               const std::string& message) {
  out->clear();
  out->u8(0xff);
  out->u16le(code);
  out->u8('#');
  std::string state = sqlstate;
  if (state.size() != 5) state = "HY000";
  out->str(state);
  out->str(message);
}

void build_eof(PacketOut* out, uint16_t warnings, uint16_t status_flags) {
  out->clear();
  out->u8(0xfe);
  out->u16le(warnings);
  out->u16le(status_flags);
}

void build_column_def(PacketOut* out, const ColumnDef& col) {
  out->clear();
  out->lenenc_str(col.catalog);
  out->lenenc_str(col.schema);
  out->lenenc_str(col.table);
  out->lenenc_str(col.org_table);
  out->lenenc_str(col.name);
  out->lenenc_str(col.org_name);
  out->u8(0x0c);  // length of the fixed-length fields
  out->u16le(col.charset);
  out->u32le(col.length);
  out->u8(col.type);
  out->u16le(col.flags);
  out->u8(col.decimals);
  out->u16le(0);  // filler
}

void build_row(PacketOut* out, const Row& row) {
  out->clear();
  for (const Cell& c : row.cells) {
    if (c.is_null) {
      out->u8(0xfb);
    } else {
      out->lenenc_str(c.value);
    }
  }
}

bool append_query_response(const QueryResult& r, uint8_t first_seq,
                           std::string* out) {
  PacketOut pkt;
  if (!r.ok) {
    build_err(&pkt, r.error_code, r.sqlstate, r.error_message);
    frame_packet(first_seq, pkt, out, nullptr);
    return true;
  }

  if (r.columns.empty()) {
    build_ok(&pkt, r.affected_rows, r.last_insert_id, r.status_flags);
    frame_packet(first_seq, pkt, out, nullptr);
    return true;
  }

  // Build into a scratch buffer so a too-large response leaves `out` intact.
  std::string scratch;
  uint8_t seq = first_seq;
  pkt.clear();
  pkt.lenenc_int(r.columns.size());
  if (!frame_packet(seq++, pkt, &scratch, nullptr)) return false;
  for (const ColumnDef& c : r.columns) {
    build_column_def(&pkt, c);
    if (!frame_packet(seq++, pkt, &scratch, nullptr)) return false;
  }
  build_eof(&pkt, 0, r.status_flags);
  if (!frame_packet(seq++, pkt, &scratch, nullptr)) return false;
  for (const Row& row : r.rows) {
    build_row(&pkt, row);
    if (!frame_packet(seq++, pkt, &scratch, nullptr)) return false;
  }
  build_eof(&pkt, 0, r.status_flags);
  if (!frame_packet(seq++, pkt, &scratch, nullptr)) return false;
  out->append(scratch);
  return true;
}


namespace {

enum : uint8_t {
  kBinstmtDecimal = 0,
  kBinstmtTiny = 1,
  kBinstmtShort = 2,
  kBinstmtLong = 3,
  kBinstmtFloat = 4,
  kBinstmtDouble = 5,
  kBinstmtNull = 6,
  kBinstmtTimestamp = 7,
  kBinstmtLonglong = 8,
  kBinstmtInt24 = 9,
  kBinstmtDate = 10,
  kBinstmtTime = 11,
  kBinstmtDatetime = 12,
  kBinstmtYear = 13,
  kBinstmtNewdate = 14,
  kBinstmtVarchar = 15,
  kBinstmtBit = 16,
  kBinstmtNewdecimal = 246,
  kBinstmtEnum = 247,
  kBinstmtSet = 248,
  kBinstmtTinyBlob = 249,
  kBinstmtMediumBlob = 250,
  kBinstmtLongBlob = 251,
  kBinstmtBlob = 252,
  kBinstmtVarString = 253,
  kBinstmtString = 254,
  kBinstmtGeometry = 255,
};

void bin_u(PacketOut* out, uint64_t v, int bytes) {
  for (int i = 0; i < bytes; ++i) {
    out->u8(static_cast<uint8_t>((v >> (8 * i)) & 0xff));
  }
}

int parse_int_text(const std::string& s, bool unsigned_flag,
                   uint64_t* u, int64_t* si) {
  if (unsigned_flag) {
    char* end = nullptr;
    *u = std::strtoull(s.c_str(), &end, 10);
    return end != s.c_str() ? 0 : -1;
  }
  char* end = nullptr;
  *si = std::strtoll(s.c_str(), &end, 10);
  *u = static_cast<uint64_t>(*si);
  return end != s.c_str() ? 0 : -1;
}

void build_binary_row(PacketOut* out, const Row& row,
                      const std::vector<ColumnDef>& cols) {
  out->clear();
  out->u8(0x00);
  const std::size_t n = cols.size();
  const std::size_t bitmap_bytes = (n + 7 + 2) / 8;
  std::string bitmap(bitmap_bytes, '\0');
  for (std::size_t i = 0; i < n; ++i) {
    if (i >= row.cells.size() || row.cells[i].is_null) {
      const std::size_t bit = i + 2;
      bitmap[bit / 8] = static_cast<char>(
          static_cast<unsigned char>(bitmap[bit / 8]) | (1u << (bit % 8)));
    }
  }
  out->bytes(bitmap.data(), bitmap.size());
  for (std::size_t i = 0; i < n; ++i) {
    if (i >= row.cells.size() || row.cells[i].is_null) continue;
    const std::string& v = row.cells[i].value;
    const ColumnDef& c = cols[i];
    const bool uns = (c.flags & 0x20) != 0;
    switch (c.type) {
      case kBinstmtTiny: {
        uint64_t u = 0; int64_t si = 0;
        parse_int_text(v, uns, &u, &si);
        bin_u(out, u, 1);
        break;
      }
      case kBinstmtShort:
      case kBinstmtYear: {
        uint64_t u = 0; int64_t si = 0;
        parse_int_text(v, uns, &u, &si);
        bin_u(out, u, 2);
        break;
      }
      case kBinstmtLong:
      case kBinstmtInt24: {
        uint64_t u = 0; int64_t si = 0;
        parse_int_text(v, uns, &u, &si);
        bin_u(out, u, 4);
        break;
      }
      case kBinstmtLonglong: {
        uint64_t u = 0; int64_t si = 0;
        parse_int_text(v, uns, &u, &si);
        bin_u(out, u, 8);
        break;
      }
      case kBinstmtFloat: {
        const float f = std::strtof(v.c_str(), nullptr);
        unsigned char b[4];
        std::memcpy(b, &f, 4);
        out->bytes(b, 4);
        break;
      }
      case kBinstmtDouble: {
        const double d = std::strtod(v.c_str(), nullptr);
        unsigned char b[8];
        std::memcpy(b, &d, 8);
        out->bytes(b, 8);
        break;
      }
      case kBinstmtDate:
      case kBinstmtNewdate: {
        int y = 0, m = 0, d = 0;
        if (std::sscanf(v.c_str(), "%d-%d-%d", &y, &m, &d) == 3 &&
            (y || m || d)) {
          out->u8(4);
          out->u16le(static_cast<uint16_t>(y));
          out->u8(static_cast<uint8_t>(m));
          out->u8(static_cast<uint8_t>(d));
        } else {
          out->u8(0);
        }
        break;
      }
      case kBinstmtDatetime:
      case kBinstmtTimestamp: {
        int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0, us = 0;
        const int n = std::sscanf(v.c_str(), "%d-%d-%d %d:%d:%d.%d",
                                 &y, &mo, &d, &h, &mi, &s, &us);
        if (n < 3 || (y == 0 && mo == 0 && d == 0)) {
          out->u8(0);
        } else if (us != 0) {
          out->u8(11);
          out->u16le(static_cast<uint16_t>(y));
          out->u8(static_cast<uint8_t>(mo));
          out->u8(static_cast<uint8_t>(d));
          out->u8(static_cast<uint8_t>(h));
          out->u8(static_cast<uint8_t>(mi));
          out->u8(static_cast<uint8_t>(s));
          out->u32le(static_cast<uint32_t>(us));
        } else if (h || mi || s) {
          out->u8(7);
          out->u16le(static_cast<uint16_t>(y));
          out->u8(static_cast<uint8_t>(mo));
          out->u8(static_cast<uint8_t>(d));
          out->u8(static_cast<uint8_t>(h));
          out->u8(static_cast<uint8_t>(mi));
          out->u8(static_cast<uint8_t>(s));
        } else {
          out->u8(4);
          out->u16le(static_cast<uint16_t>(y));
          out->u8(static_cast<uint8_t>(mo));
          out->u8(static_cast<uint8_t>(d));
        }
        break;
      }
      case kBinstmtTime: {
        int neg = 0, h = 0, mi = 0, s = 0, us = 0;
        const char* p = v.c_str();
        if (*p == '-') { neg = 1; ++p; }
        std::sscanf(p, "%d:%d:%d.%d", &h, &mi, &s, &us);
        const uint32_t days = static_cast<uint32_t>(h / 24);
        const uint8_t hour = static_cast<uint8_t>(h % 24);
        if (us != 0) {
          out->u8(12);
          out->u8(static_cast<uint8_t>(neg));
          out->u32le(days);
          out->u8(hour);
          out->u8(static_cast<uint8_t>(mi));
          out->u8(static_cast<uint8_t>(s));
          out->u32le(static_cast<uint32_t>(us));
        } else {
          out->u8(8);
          out->u8(static_cast<uint8_t>(neg));
          out->u32le(days);
          out->u8(hour);
          out->u8(static_cast<uint8_t>(mi));
          out->u8(static_cast<uint8_t>(s));
        }
        break;
      }
      default: {
        // Strings/decimal/blob/json: binary protocol uses a length-encoded
        // string. This is also a safe fallback for unhandled types.
        out->lenenc_str(v);
        break;
      }
    }
  }
}

}  // namespace

bool append_binary_query_response(const QueryResult& r, uint8_t first_seq,
                                  std::string* out) {
  PacketOut pkt;
  if (!r.ok) {
    build_err(&pkt, r.error_code, r.sqlstate, r.error_message);
    frame_packet(first_seq, pkt, out, nullptr);
    return true;
  }
  if (r.columns.empty()) {
    build_ok(&pkt, r.affected_rows, r.last_insert_id, r.status_flags);
    frame_packet(first_seq, pkt, out, nullptr);
    return true;
  }
  std::string scratch;
  uint8_t seq = first_seq;
  pkt.clear();
  pkt.lenenc_int(r.columns.size());
  if (!frame_packet(seq++, pkt, &scratch, nullptr)) return false;
  for (const ColumnDef& c : r.columns) {
    build_column_def(&pkt, c);
    if (!frame_packet(seq++, pkt, &scratch, nullptr)) return false;
  }
  build_eof(&pkt, 0, r.status_flags);
  if (!frame_packet(seq++, pkt, &scratch, nullptr)) return false;
  for (const Row& row : r.rows) {
    build_binary_row(&pkt, row, r.columns);
    if (!frame_packet(seq++, pkt, &scratch, nullptr)) return false;
  }
  build_eof(&pkt, 0, r.status_flags);
  if (!frame_packet(seq++, pkt, &scratch, nullptr)) return false;
  out->append(scratch);
  return true;
}

}  // namespace mdp
