#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mdp {

// --- capability flags (client/server) -------------------------------------
enum : uint32_t {
  kClientLongPassword = 0x00000001,
  kClientFoundRows = 0x00000002,
  kClientLongFlag = 0x00000004,
  kClientConnectWithDb = 0x00000008,
  kClientLocalFiles = 0x00000080,
  kClientIgnoreSpace = 0x00000100,
  kClientProtocol41 = 0x00000200,
  kClientInteractive = 0x00000400,
  kClientSsl = 0x00000800,
  kClientTransactions = 0x00002000,
  kClientSecureConnection = 0x00008000,
  kClientMultiStatements = 0x00010000,
  kClientMultiResults = 0x00020000,
  kClientPsMultiResults = 0x00040000,
  kClientPluginAuth = 0x00080000,
  kClientConnectAttrs = 0x00100000,
  kClientPluginAuthLenencClientData = 0x00200000,
  kClientSessionTrack = 0x00800000,
  kClientDeprecateEof = 0x01000000,
};

// Capabilities this proxy advertises. Deliberately: no LOCAL_FILES (LOAD DATA
// would need a server-to-client file transfer, which is not implemented), no
// DEPRECATE_EOF (the classic EOF terminator is always used), no SSL.
// MULTI_STATEMENTS / MULTI_RESULTS are advertised because COM_QUERY batches
// are split into individual statements and their responses are chained below.
enum : uint32_t {
  kServerCapabilities = kClientLongPassword | kClientLongFlag |
                        kClientConnectWithDb | kClientProtocol41 |
                        kClientInteractive | kClientTransactions |
                        kClientSecureConnection | kClientPluginAuth |
                        kClientPluginAuthLenencClientData |
                        kClientMultiStatements | kClientMultiResults,
};

// --- command bytes --------------------------------------------------------
enum : uint8_t {
  kComQuit = 0x01,
  kComInitDb = 0x02,
  kComQuery = 0x03,
  kComFieldList = 0x04,
  kComRefresh = 0x07,
  kComStatistics = 0x09,
  kComProcessInfo = 0x0a,
  kComConnect = 0x0b,
  kComProcessKill = 0x0c,
  kComDebug = 0x0d,
  kComPing = 0x0e,
  kComChangeUser = 0x11,
  kComBinlogDump = 0x12,
  kComStmtPrepare = 0x16,
  kComStmtExecute = 0x17,
  kComStmtSendLongData = 0x18,
  kComStmtClose = 0x19,
  kComStmtReset = 0x1a,
  kComSetOption = 0x1b,
  kComStmtFetch = 0x1c,
  kComResetConnection = 0x1f,
};

// --- server status flags --------------------------------------------------
enum : uint16_t {
  kServerStatusInTrans = 0x0001,
  kServerStatusAutocommit = 0x0002,
  kServerStatusMoreResultsExists = 0x0008,
  kServerStatusCursorExists = 0x0040,
  kServerStatusLastRowSent = 0x0080,
  kServerMoreResultsExist = 0x0008,
};

// UTF-8 colation id used on column definitions and the handshake.
enum : uint16_t { kCollationUtf8mb4 = 255 };
// Binary charset (63) is what MySQL reports for numeric/temporal columns; the
// proxy passes the upstream charset through unchanged.

// One column of a result set, already reduced to what goes on the wire.
struct ColumnDef {
  std::string catalog = "def";
  std::string schema;
  std::string table;
  std::string org_table;
  std::string name;
  std::string org_name;
  uint16_t charset = kCollationUtf8mb4;
  uint32_t length = 0;
  uint8_t type = 253;  // MYSQL_TYPE_VAR_STRING
  uint16_t flags = 0;
  uint8_t decimals = 0;
};

// A length-encoded value. Nullness is explicit so NULL and "" stay distinct.
struct Cell {
  bool is_null = true;
  std::string value;
};

struct Row {
  std::vector<Cell> cells;
};

// A query result, normalized to wire-level strings. Either an error, a plain
// OK (affected rows), or a result set with columns/rows.
struct QueryResult {
  bool ok = true;
  uint16_t error_code = 0;
  std::string sqlstate = "HY000";
  std::string error_message;

  uint64_t affected_rows = 0;
  uint64_t last_insert_id = 0;
  uint16_t status_flags = kServerStatusAutocommit;
  // Server-provided human info for OK packets, e.g. "Rows matched: 1  Changed:
  // 0  Warnings: 0" for UPDATE. Used to distinguish "matched no row" from
  // "matched rows but values unchanged" when engines report affected rows
  // differently (MySQL changed rows vs Wodenbase matched rows).
  std::string info;

  std::vector<ColumnDef> columns;
  std::vector<Row> rows;

  // Captured byte size of all non-null cell payloads; used to bound logging.
  uint64_t payload_bytes = 0;

  bool has_result_set() const { return !columns.empty(); }
  void set_error(uint16_t code, const std::string& state, const std::string& msg) {
    ok = false;
    error_code = code;
    sqlstate = state.empty() ? "HY000" : state;
    error_message = msg;
  }
};

// --- wire readers / writers ----------------------------------------------

class Reader {
 public:
  Reader() : p_(nullptr), n_(0), pos_(0) {}
  Reader(const uint8_t* p, std::size_t n) : p_(p), n_(n), pos_(0) {}

  void reset(const uint8_t* p, std::size_t n) { p_ = p; n_ = n; pos_ = 0; }
  bool eof() const { return pos_ >= n_; }
  std::size_t remaining() const { return pos_ >= n_ ? 0 : n_ - pos_; }
  std::size_t position() const { return pos_; }

  bool u8(uint8_t* out);
  bool u16le(uint16_t* out);
  bool u24le(uint32_t* out);
  bool u32le(uint32_t* out);
  bool u64le(uint64_t* out);
  bool bytes(const uint8_t** out, std::size_t len);
  bool skip(std::size_t len);
  // NUL-terminated string; the returned std::string excludes the NUL. Also
  // succeeds (with an empty string) when the NUL is the last byte.
  bool nul_string(std::string* out);
  bool lenenc_int(uint64_t* out);
  bool lenenc_str(std::string* out);
  bool peek_byte(uint8_t* out) const;

 private:
  const uint8_t* p_;
  std::size_t n_;
  std::size_t pos_;
};

// Builds a single MySQL packet payload. `frame` prepends the 4-byte header.
class PacketOut {
 public:
  void clear() { buf_.clear(); }
  const std::string& data() const { return buf_; }
  std::size_t size() const { return buf_.size(); }

  void u8(uint8_t v);
  void u16le(uint16_t v);
  void u24le(uint32_t v);
  void u32le(uint32_t v);
  void u64le(uint64_t v);
  void bytes(const void* p, std::size_t n);
  void str(const std::string& s) { bytes(s.data(), s.size()); }
  void nul_string(const std::string& s) {
    bytes(s.data(), s.size());
    u8(0);
  }
  void lenenc_int(uint64_t v);
  void lenenc_str(const std::string& s) {
    lenenc_int(s.size());
    bytes(s.data(), s.size());
  }

 private:
  std::string buf_;
};

// Serializes `out` into one framed packet with `seq`, appending to `dst`.
// Returns false (and appends nothing) when the payload exceeds the 16 MiB
// single-packet limit.
bool frame_packet(uint8_t seq, const PacketOut& out, std::string* dst,
                  std::string* err);

// Parses one framed packet out of `input` starting at `*offset`. On success
// advances `*offset` and fills payload/seq. Returns:
//   1  -> a complete packet was consumed
//   0  -> need more bytes
//  -1  -> protocol violation (length above the 16 MiB limit)
int take_packet(const std::string& input, std::size_t* offset,
                std::string* payload, uint8_t* seq);

// --- client handshake response (HandshakeResponse41) ----------------------

// The parts of a client handshake response this proxy uses. `auth_response`
// is the raw bytes for the advertised mysql_native_password plugin (20 bytes
// for a real password, 0 for an empty one). SSL-requested responses are
// recognized so the connection can be refused cleanly instead of being parsed
// as if it carried credentials.
struct HandshakeResponse {
  uint32_t capabilities = 0;
  uint32_t max_packet_size = 0;
  uint8_t charset = 0;
  std::string username;
  std::string auth_response;
  std::string database;  // present only with CONNECT_WITH_DB
  std::string plugin_name;
  bool ssl_requested = false;
  bool plugin_auth = false;
  bool lenenc_auth = false;
};

// Parses a HandshakeResponse41 payload. Returns false with *err describing the
// malformed field (never echoing payload bytes). Bounds-checked throughout:
// a truncated or hostile packet cannot read past the buffer.
bool parse_handshake_response(const std::string& payload,
                              HandshakeResponse* out, std::string* err);

// --- server-side packet builders (payload only) ---------------------------

void build_handshake_v10(PacketOut* out, uint32_t connection_id,
                         const std::string& server_version,
                         const std::string& scramble, uint32_t capabilities,
                         uint8_t charset);

void build_ok(PacketOut* out, uint64_t affected_rows, uint64_t last_insert_id,
              uint16_t status_flags, const std::string& info = std::string());

void build_err(PacketOut* out, uint16_t code, const std::string& sqlstate,
               const std::string& message);

void build_eof(PacketOut* out, uint16_t warnings, uint16_t status_flags);

void build_column_def(PacketOut* out, const ColumnDef& col);

// The text-protocol row packet (length-encoded strings / 0xFB for NULL).
void build_row(PacketOut* out, const Row& row);

// Appends a complete response for `r` to `out`, starting at sequence
// `first_seq`. Result sets use column_count / column defs / EOF / rows / EOF.
// Returns false when the response cannot be represented in one 16 MiB packet;
// in that case `out` is left untouched so the caller can send an ERR instead.
bool append_query_response(const QueryResult& r, uint8_t first_seq,
                           std::string* out);
// Binary-protocol result for COM_STMT_EXECUTE (column defs + binary rows).
bool append_binary_query_response(const QueryResult& r, uint8_t first_seq,
                                  std::string* out);

}  // namespace mdp
