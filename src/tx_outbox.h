#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include <sqlite3.h>

namespace mdp {

struct TxOutboxRecord {
  std::string tx_id;
  std::string state;  // prepared | committed | ambiguous
  std::string db;
  std::vector<std::string> statements;
};

// Durable journal for buffered transactions. A transaction is written as
// `prepared` before the primary COMMIT is sent; after the primary confirms it
// becomes `committed`, and after replica replay succeeds it is removed.
// SQLite WAL with synchronous=NORMAL survives process crashes (a power loss
// may lose the latest prepared marker; the ambiguous recovery path is
// documented in docs/WODENBASE-VERIFICATION.md).
class TxOutbox {
 public:
  TxOutbox() = default;
  ~TxOutbox();
  TxOutbox(const TxOutbox&) = delete;
  TxOutbox& operator=(const TxOutbox&) = delete;

  bool open(const std::string& path, std::string* err);
  void close();
  bool is_open() const { return db_ != nullptr; }

  bool prepare(const std::string& tx_id, const std::string& db,
               const std::vector<std::string>& statements, std::string* err);
  bool mark_committed(const std::string& tx_id, std::string* err);
  bool mark_applied(const std::string& tx_id, std::string* err);
  bool discard(const std::string& tx_id, std::string* err);
  // Removes every pending record; used after a successful resync-all, since
  // the replica now mirrors the primary state and older queued SQL must not
  // be replayed over it.
  bool clear_all(std::string* err);
  bool load_pending(std::vector<TxOutboxRecord>* out, std::string* err);

 private:
  bool exec_locked(const char* sql, std::string* err);
  sqlite3* db_ = nullptr;
  std::mutex mu_;
};

// Replays committed outbox entries on the mirror before serving traffic.
// Prepared entries are ambiguous (crash between primary COMMIT and the
// committed marker); they are marked ambiguous and reported via stderr.
int recover_tx_outbox(TxOutbox* outbox, const struct Config& cfg);

}  // namespace mdp
