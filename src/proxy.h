#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <utility>
#include <vector>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "auth.h"
#include "compare.h"
#include "config.h"
#include "mysql_proto.h"
#include "sql_store.h"
#include "tx_outbox.h"
#include "state.h"
#include "upstream.h"

namespace uvcpp {
class uvcpp_tcp_client;
class uvcpp_tcp_server;
class uvcpp_timer;
class uvcpp_loop;
}  // namespace uvcpp

namespace mdp {

class ClientSession;
class WorkItem;
class BinlogSync;
struct FailureCapture;
struct MirrorJob;

// Liveness marker shared with in-flight WorkItems: a client may disconnect
// while a worker still runs, and the after-work callback must not touch the
// session afterwards.
struct SessionToken {
  std::atomic<bool> alive{true};
};

// One upstream role. `conn` is handed to a worker while a statement runs and
// given back on completion; a cancelled/broken one is replaced next time.
struct UpstreamLink {
  BackendConfig backend;
  std::unique_ptr<UpstreamConnection> conn;
};

struct Stats {
  uint64_t connections = 0;
  uint64_t reads_equal = 0;
  uint64_t reads_diff = 0;
  uint64_t reads_missing = 0;
  uint64_t writes_equal = 0;
  uint64_t writes_failed = 0;
  uint64_t primary_only = 0;
  uint64_t unsupported = 0;
  uint64_t equal_read_mysql_ms = 0;
  uint64_t equal_read_mirror_ms = 0;
};

// Both binlog probes report into this; the `stopped` record is written once
// both have finished.
struct FailureCapture {
  std::string reason;
  std::string sql;
  std::string started;
  uint64_t connection_id = 0;
  uint64_t generation = 0;
  BinlogPosition mysql;
  BinlogPosition mirror;
  int captured = 0;
  std::mutex mu;
};

// Process-wide services, owned by main. All callbacks run on the loop thread.
class ProxyContext {
 public:
  ProxyContext(const Config& cfg, DiffLogger* logger, FailureState* state,
               AuthStore* auth, SqlStore* sql_store = nullptr,
               TxOutbox* tx_outbox = nullptr);
  ~ProxyContext();

  Config cfg() const;
  // Apply a validated config change at runtime (called on the proxy loop
  // thread). Existing client sessions switch their backend snapshots and drop
  // idle upstream connections so the new primary/replica settings take effect
  // immediately instead of requiring a process restart.
  void apply_config(const Config& cfg);
  DiffLogger* logger() const { return logger_; }
  FailureState* state() const { return state_; }
  AuthStore* auth() const { return auth_; }
  SqlStore* sql_store() const { return sql_store_; }
  TxOutbox* tx_outbox() const { return tx_outbox_; }
  BinlogSync* binlog_sync() const { return binlog_sync_.get(); }
  void set_binlog_sync(std::unique_ptr<BinlogSync> sync) {
    binlog_sync_ = std::move(sync);
  }
  uvcpp::uvcpp_loop* loop() const { return loop_; }
  uvcpp::uvcpp_tcp_server* server() const { return server_; }
  uint64_t next_connection_id() { return ++next_conn_id_; }
  const std::string& server_version() const { return server_version_; }
  Stats& stats() { return stats_; }

  // Startup state for the handshake: when no admin/proxy credentials exist,
  // only loopback clients are allowed and the session is marked unauthenticated.
  // Resolved from the store on every use so a /setup completed after startup
  // takes effect without a restart.
  bool auth_ready() const {
    return auth_ != nullptr && (auth_->initialized() || auth_->has_proxy_users());
  }
  // True when `ip` is a loopback literal (used only for the no-auth fallback).
  bool is_loopback_peer(const std::string& ip) const;

  void set_loop(uvcpp::uvcpp_loop* loop) { loop_ = loop; }
  void set_server(uvcpp::uvcpp_tcp_server* server) { server_ = server; }

  void add_session(ClientSession* s) { sessions_.push_back(s); }
  void remove_session(ClientSession* s);
  bool has_sessions() const { return !sessions_.empty(); }
  void abort_all_mirror();

  // True when 从库 must receive nothing (latch set or failure pending).
  bool wodenbase_failed() const;
  // True only for the real failure latch/pending state; intentionally closing
  // the proxy mode (mirror_enabled=false) is not a failure and must not fill the
  // pending backlog with every primary-only statement.
  bool replica_locked() const;
  bool failure_pending() const { return failure_pending_.load(); }
  bool mirror_enabled() const { return mirror_enabled_.load(); }
  // True for mode=binlog_test: Wodenbase primary is authoritative for all
  // results/writes; MySQL replica only receives read-only timing queries.
  bool binlog_mode() const;
  // True when a read may launch the replica branch. binlog_test ignores any
  // persisted latch/failure state from another mode and only requires the
  // proxy mode to be enabled; mirror_test keeps the original rule.
  bool replica_read_allowed() const;
  // Dashboard controls: pause/resume only the 从库 side. MySQL traffic is
  // never interrupted.
  void set_mirror_enabled(bool enabled);
  bool resume_mirror(std::string* err);
  bool stop_on_mismatch() const { return stop_on_mismatch_.load(); }
  void set_stop_on_mismatch(bool stop) { stop_on_mismatch_.store(stop); }
  // The first failure latches synchronously; both binlog positions are then
  // captured on worker threads and the state file is written.
  void begin_failure(const std::string& reason, uint64_t connection_id,
                     const std::string& sql);
  void on_binlog_captured(ProxyContext* owner, FailureCapture* cap,
                          uint64_t connection_id, BinlogPosition pos,
                          bool mirror);
  bool shutting_down() const { return shutting_down_.load(); }
  // Run a short callback on the proxy loop thread (atomic with client commands).
  void post_to_loop(std::function<void()> fn);
  void request_shutdown();

 private:
  void finalize_failure(FailureCapture* cap);

  Config cfg_;
  mutable std::mutex cfg_mu_;
  DiffLogger* logger_;
  FailureState* state_;
  AuthStore* auth_;
  SqlStore* sql_store_;
  TxOutbox* tx_outbox_;
  std::unique_ptr<BinlogSync> binlog_sync_;
  uvcpp::uvcpp_loop* loop_ = nullptr;
  uvcpp::uvcpp_tcp_server* server_ = nullptr;
  uint64_t next_conn_id_ = 0;
  std::vector<ClientSession*> sessions_;
  std::string server_version_ = "8.0.46-dualproxy-0.1";
  Stats stats_;
  std::atomic<bool> failure_pending_{false};
  // Incremented whenever a failure starts or is cleared. Binlog capture
  // callbacks from an older failure must not finalize (re-latch) a state that
  // the operator already cleared with "清除错误状态并继续".
  std::atomic<uint64_t> failure_generation_{0};
  std::atomic<bool> mirror_enabled_{false};
  std::atomic<bool> stop_on_mismatch_{false};
  std::atomic<bool> shutting_down_{false};
  std::mutex pending_mu_;
  std::vector<std::shared_ptr<FailureCapture>> pending_captures_;
};

// Detailed per-attempt outcome for DML trace logging. Captures the failed
// connection attempt before the single replica retry as well as the final
// retry result, so logs can distinguish a real SQL error from a false failure.
struct UpstreamAttemptTrace {
  bool freshly_connected = false;
  bool connect_failed = false;
  std::string connect_error;
  bool ok = true;
  uint16_t error_code = 0;
  std::string sqlstate;
  std::string error_message;
  uint64_t affected_rows = 0;
  uint64_t last_insert_id = 0;
  std::string info;
  uint64_t elapsed_ms = 0;
};

// One unit of blocking work. The worker opens the connection itself when it is
// not connected. The WorkItem is always deleted by its after-work callback;
// nothing on the loop thread keeps a pointer to it, so a session may end while
// it runs. Cancellation is signalled through the shared CancelToken.
class WorkItem {
 public:
  enum class Op { kQuery, kBinlog, kCallback };

  Op op = Op::kQuery;
  bool mirror = false;
  bool trace_write = false;
  std::vector<UpstreamAttemptTrace> attempt_traces;
  std::unique_ptr<UpstreamConnection> conn;
  BackendConfig backend;
  Config config;
  std::string sql;
  std::string db;
  // Raw SET SESSION sql_mode statement from this client session, applied to a
  // newly opened upstream connection before its first statement.
  std::string session_sql_mode_sql;
  std::string pre_sql;  // executed on the same upstream connection first
  std::shared_ptr<CancelToken> cancel;  // may be null (never cancels)
  uint64_t elapsed_ms = 0;  // worker-measured upstream execution time
  bool pre_sql_ok = false;
  bool write_link = false;  // uses the dedicated write connection
  // Safe to retry once on a lost/unavailable replica connection. Disabled for
  // statements that belong to an open replica transaction or batch replay:
  // a lost connection rolls back that session's uncommitted state, so the
  // normal latch/backlog path must handle it instead of silently restarting.
  bool retry_connection = false;
  QueryResult result;
  bool connect_failed = false;
  std::string connect_error;
  // Optional post-primary rewrite for ON UPDATE CURRENT_TIMESTAMP columns.
  bool rewrite_on_update = false;
  // Optional post-primary rewrite adding the primary-generated AUTO_INCREMENT
  // column/id to an INSERT so the replica keeps identical row ids.
  bool rewrite_insert = false;
  std::string mirror_sql;
  // Buffered transaction replay: run each statement in order on one connection.
  std::vector<std::string> batch_sql;
  // Durable outbox prepared before the primary COMMIT/DDL.
  TxOutbox* outbox = nullptr;
  std::string outbox_tx_id;
  std::string outbox_db;
  std::vector<std::string> outbox_sqls;
  bool outbox_ddl = false;
  bool multi_statements = false;
  bool prepare_only = false;
  uint32_t prepare_stmt_id = 0;
  uint16_t prepare_params = 0;

  // Session dispatch.
  ClientSession* session = nullptr;
  std::shared_ptr<SessionToken> alive;
  uint64_t token = 0;

  // Binlog dispatch.
  ProxyContext* owner = nullptr;
  FailureCapture* failure = nullptr;  // owned by the context's shared_ptr
  uint64_t connection_id = 0;
  BinlogPosition binlog;
  std::function<void()> callback;  // kCallback
};

struct QueuedCommand {
  enum class Kind { kQuery, kPrepare, kInitDb, kPing, kQuit } kind = Kind::kQuery;
  std::string sql;
  uint8_t seq = 1;  // first response sequence byte (request seq + 1)
  bool multi = false;       // part of a COM_QUERY batch
  bool multi_more = false;  // another result set follows this one
  bool binary_result = false;  // COM_STMT_EXECUTE response uses binary rows
  uint32_t stmt_id = 0;
  uint16_t num_params = 0;
};

struct PreparedStmt {
  std::string sql;
  uint16_t num_params = 0;
  std::vector<uint16_t> last_types;
  std::vector<std::string> long_data;
  std::vector<bool> long_set;
};

// One mirror unit of work. Reads compare full result sets; writes compare
// affected rows. At most one runs per session.
struct MirrorJob {
  enum class Kind { kRead, kWrite } kind = Kind::kRead;
  // Compare is the classic primary-mode read mirror. ReplicaRead/RaceReplica
  // are read_mode direct replica reads; they never enter comparison/latch.
  // TimingOnly is binlog_test: the replica result is discarded, only the real
  // primary/replica durations are recorded and the primary result is returned.
  enum class Route { kCompare, kReplicaRead, kRaceReplica, kTimingOnly };
  Route route = Route::kCompare;

  uint64_t token = 0;
  std::string sql;
  bool has_order_by = false;
  QueryResult primary;
  uint64_t primary_ms = 0;
  uint8_t answer_seq = 1;

  bool answer_pending = false;  // client answer still gated on this job
  bool answered = false;        // client response for this read already sent
  bool abandoned = false;       // no longer reported (timeout already logged)
  bool aborted = false;         // failure latch / disconnect
  bool have_result = false;     // the mirror result arrived
  std::string note;             // connect_failed | cancelled | error
  QueryResult result;           // the mirror's result (never the primary's)
  // SQL record fields captured when the job is created.
  std::string sql_kind;
  int table_count = 0;
  std::string replica_engine;
  // Attempt summary set when the mirror WorkItem finishes, recorded on the
  // final SQL record and used to distinguish first-try vs retry success.
  int replica_attempts = 0;
  int replica_success_attempt = 0;
  std::string replica_first_error;
  std::string read_mode;  // configured read policy when the job was created
  bool record_emitted = false;
  bool batch = false;
  std::vector<std::string> batch_sqls;
  // Transactional writes already live-mirrored before a DDL that implicitly
  // committed them on MySQL. If the replica DDL fails/latches, these must be
  // added to the ordered backlog too (the replica connection is rolled back).
  std::vector<std::string> tx_buffer_prior;
  // Live transaction mirroring: a statement executed on the same replica
  // write connection while the client transaction is open.
  bool tx_read = false;
  bool tx_read_race = false;  // tx SELECT raced against primary in read_mode=race
  bool tx_read_replica = false;  // tx SELECT served from replica transaction
  bool tx_control = false;
  bool primary_failed_reply = false;  // commit mirror tx after a failed
                                      // primary DDL implicitly committed it
  bool primary_only_reply = false;    // primary-only implicit-commit stmt:
                                      // commit mirror tx then report primary-only
  std::string primary_only_note;
  bool tx_close_after = false;
  std::string exec_sql;  // mirror SQL when it differs from the recorded SQL
  std::string pre_sql;   // lazy BEGIN executed before the main statement
  bool pre_sql_ok = false;
  std::shared_ptr<CancelToken> cancel;
  uint64_t started_ms = 0;
  uint64_t elapsed_ms = 0;
  uint64_t background_deadline_ms = 0;  // report missing after this
};

// A race-mode SQL record held until both branches (primary and replica) have
// reported their completion time. The client reply is sent immediately by the
// winning branch; the record is emitted once both timings are known so both
// mysql_ms and replica_ms are accurate.
struct PendingRaceRecord {
  std::string sql;
  std::string db;
  uint64_t primary_token = 0;
  uint64_t replica_token = 0;
  uint64_t started_ms = 0;
  bool has_primary_ms = false;
  bool has_replica_ms = false;
  uint64_t mysql_ms = 0;
  uint64_t replica_ms = 0;
  std::string status;
  uint64_t affected_rows = 0;
  std::string error;
  std::string served_by;
  int replica_attempts = 0;
  int replica_success_attempt = 0;
  std::string replica_first_error;
  std::string read_mode;
};

// Per-client protocol state machine. One command at a time; MySQL's result
// gates the answer; 从库 never blocks the client beyond the join window.
class ClientSession {
 public:
  ClientSession(ProxyContext* ctx, uvcpp::uvcpp_tcp_client* client,
                uint64_t connection_id);
  ~ClientSession();

  ClientSession(const ClientSession&) = delete;
  ClientSession& operator=(const ClientSession&) = delete;

  void attach();
  void on_data(const char* data, size_t len);
  void on_closed();
  void abort_mirror();
  // Config changed at runtime while this session exists (loop thread only).
  void on_config_updated();
  bool closed() const { return closed_; }

  uint64_t connection_id() const { return connection_id_; }
  void on_work_done(WorkItem* item);

  // Set by main before the socket is accepted-into-session. Only consulted
  // once, for the no-auth fallback decision.
  void set_peer_ip(const std::string& ip) { peer_ip_ = ip; }
  bool authenticated() const { return authenticated_; }
  const std::string& authenticated_user() const { return authenticated_user_; }

 private:
  void process_input();
  void handle_packet(const std::string& payload, uint8_t seq);
  void handle_handshake_response(const std::string& payload, uint8_t seq);
  void handle_command(uint8_t cmd, const std::string& payload, uint8_t seq);

  void enqueue(QueuedCommand cmd);
  void pump();
  void start_command();
  void start_mysql(const std::string& sql);
  void finish_command();
  void answer_mysql_only();

  void on_mysql_done(WorkItem* item);
  void on_read_mysql_done();
  void on_write_mysql_done();

  void start_mirror(const std::shared_ptr<MirrorJob>& job);
  void start_replica_read();
  void start_race_replica_read();
  void on_replica_read_done(const std::shared_ptr<MirrorJob>& job,
                            const QueryResult& result, const std::string& note,
                            bool connect_failed, uint64_t worker_ms);
  void on_race_replica_done(const std::shared_ptr<MirrorJob>& job,
                            const QueryResult& result, const std::string& note,
                            bool connect_failed, uint64_t worker_ms);
  void on_race_primary_done(const QueryResult& result, uint64_t elapsed_ms,
                            bool connect_failed);
  void start_primary_fallback(const std::string& note);
  void finish_race_answer(const QueryResult& result,
                          const std::string& served_by, uint64_t mysql_ms,
                          uint64_t replica_ms, const std::string& note);
  void emit_race_record(const PendingRaceRecord& rec);
  PendingRaceRecord* find_pending_race_by_replica(uint64_t token);
  PendingRaceRecord* find_pending_race_by_primary(uint64_t token);
  void finalize_pending_race_records(uint64_t now_ms);
  void abandon_direct_replica_route(const std::string& why);
  void maybe_abandon_direct_on_lock();
  void start_tx_read_mirror();
  void start_tx_read_race_mirror();
  void start_tx_read_replica_mirror();
  bool start_tx_control_mirror(const std::string& exec_sql, bool pre_begin,
                               bool close_after);
  bool start_tx_error_commit_mirror();
  bool start_primary_only_commit_mirror(std::vector<std::string> prior,
                                        const std::string& note);
  void pump_mirror();
  void on_mirror_done(WorkItem* item);
  void after_write_mirror_result(const QueryResult& result,
                                 const std::string& note);
  void report_write_failure(const QueryResult& mirror, uint64_t mirror_ms,
                            const std::string& note, const std::string& detail);
  void latch(const std::string& reason, const std::string& sql);
  void evaluate_read(const std::shared_ptr<MirrorJob>& job);
  void report_background_timeout(const std::shared_ptr<MirrorJob>& job);
  void emit_sql_record(const std::string& sql, const std::string& status,
                       uint64_t mysql_ms, uint64_t replica_ms,
                       uint64_t affected_rows, const std::string& error,
                       const std::string& db_override = std::string(),
                       bool force = false,
                       const std::string& served_by = std::string("primary"),
                       int replica_attempts = 0,
                       int replica_success_attempt = 0,
                       const std::string& replica_first_error = std::string(),
                       const std::string& read_mode = std::string());
  void emit_skipped_batch(const std::vector<std::string>& sqls);
  void emit_job_record(const std::shared_ptr<MirrorJob>& job,
                       const std::string& status, uint64_t replica_ms,
                       const std::string& error,
                       const std::string& served_by = std::string("primary"));
  void schedule_background_timer();
  void retire_pending(const std::shared_ptr<MirrorJob>& job);

  void send_bytes(const std::string& bytes);
  void write_next();
  void write_frame(uint8_t seq, PacketOut& pkt);
  void send_prepare_ok(uint8_t seq, uint32_t stmt_id, uint16_t num_params,
                       const std::vector<ColumnDef>& columns);
  void start_mysql_prepare(const std::string& sql, uint32_t stmt_id,
                           uint16_t num_params);
  void write_ok(uint8_t seq, const QueryResult& source);
  void write_err(uint8_t seq, uint16_t code, const std::string& state,
                 const std::string& message);
  void send_result(uint8_t seq, const QueryResult& r);

  void arm_timer(int which, uint64_t after_ms);
  void stop_timers();
  void on_timer(const std::string& tag);

  void close_socket();
  void log_json(const std::string& body);
  void log_primary_only(const std::string& sql, const std::string& why);

  // Ends the handshake with ERR 1045 and closes. Deliberately identical for
  // unknown user, wrong password and unconfigured auth: the client learns
  // only that access was denied.
  void deny_auth(uint8_t seq, const char* log_reason);

  ProxyContext* ctx_;
  uvcpp::uvcpp_tcp_client* client_;
  uint64_t connection_id_;
  std::shared_ptr<SessionToken> alive_;
  bool tore_down_ = false;

  std::string peer_ip_;
  bool authenticated_ = false;
  std::string authenticated_user_;
  bool allow_ddl_ = true;
  // 20-byte scramble advertised in the handshake. A fresh one is generated per
  // connection; an auth switch hands out a second one.
  std::string scramble_;
  // State across an AuthSwitchRequest: the client answers the switch with a
  // bare auth response, so the username/database from its first packet are
  // what the verification uses.
  bool auth_switch_sent_ = false;
  std::string pending_username_;
  std::string pending_database_;
  uint32_t pending_capabilities_ = 0;

  std::string input_;
  std::string output_;
  bool write_in_flight_ = false;
  bool closed_ = false;
  bool socket_closing_ = false;
  bool handshake_done_ = false;
  bool quit_requested_ = false;

  uint32_t capabilities_ = 0;
  std::string current_db_;
  uint32_t connection_key_ = 0;

  // Explicit BEGIN/START TRANSACTION toggles this. Transaction statements
  // (reads/writes/savepoints/commit/rollback) are mirrored live on the same
  // replica write connection while the transaction is open.
  bool in_transaction_ = false;
  // Explicit transactions and SET autocommit=0 keep this set.
  bool tx_buffer_mode_ = false;
  bool autocommit_off_ = false;
  // The replica write connection currently has an open BEGIN transaction.
  bool mirror_tx_open_ = false;
  bool cmd_is_tx_read_ = false;
  std::vector<std::string> tx_buffer_;
  std::size_t tx_buffer_bytes_ = 0;
  std::vector<std::pair<std::string, std::size_t>> tx_savepoints_;
  std::string pending_outbox_tx_id_;
  std::string pending_outbox_db_;
  std::vector<std::string> pending_outbox_sqls_;
  bool pending_outbox_ddl_ = false;
  std::string completed_outbox_tx_id_;
  std::string replay_outbox_tx_id_;
  void start_tx_buffer_replay(const std::string& label);
  UpstreamLink primary_;
  UpstreamLink mirror_;

  std::deque<QueuedCommand> queue_;
  bool in_command_ = false;
  QueuedCommand cmd_;
  ClassifiedStatement cmd_class_;
  StatementRoute cmd_route_;
  bool cmd_is_read_ = false;
  bool binary_result_ = false;
  bool cmd_sets_session_sql_mode_ = false;
  // Client-issued SET SESSION sql_mode captured for this client session. New
  // upstream connections replay it; the mirror read connection is dropped so
  // subsequent reads reconnect with the new mode.
  bool has_session_sql_mode_ = false;
  std::string session_sql_mode_sql_;
  bool mirror_read_reset_pending_ = false;
  bool config_refresh_pending_ = false;
  std::map<uint32_t, PreparedStmt> prepared_;
  uint32_t next_stmt_id_ = 1;
  uint64_t token_seq_ = 0;
  uint64_t cmd_start_ms_ = 0;
  std::string cmd_read_mode_;
  uint8_t multi_seq_ = 1;
  // Ordered catch-up queue: while the replica is locked, every client SQL
  // statement (SELECT/写/事务控制/OTHER) is recorded once as skipped in
  // arrival order. The normal per-branch success/skipped records are
  // suppressed for that command and finish_command() emits the single queue
  // row after the primary answer.
  bool cmd_backlog_track_ = false;
  bool cmd_backlog_emitted_ = false;
  bool cmd_primary_success_ = false;
  std::string cmd_backlog_sql_;
  uint64_t cmd_backlog_elapsed_ = 0;
  uint64_t cmd_backlog_affected_ = 0;

  bool waiting_mysql_ = false;
  uint64_t mysql_token_ = 0;
  uint64_t write_job_item_token_ = 0;

  QueryResult primary_result_;
  uint64_t primary_read_ms_ = 0;
  // Commands are routed at start_command() using the current read_mode; in
  // flight commands keep their route even if the config changes live.
  enum class ReadRoute { kPrimary, kReplica, kRace };
  ReadRoute read_route_ = ReadRoute::kPrimary;
  std::shared_ptr<MirrorJob> replica_read_job_;
  std::shared_ptr<MirrorJob> race_read_job_;
  bool replica_fallback_ = false;
  std::string replica_fallback_note_;
  int replica_fallback_attempts_ = 0;
  int replica_fallback_success_attempt_ = 0;
  std::string replica_fallback_first_error_;
  uint64_t replica_fallback_ms_ = 0;
  // Race state: both branches run independently. The first successful branch
  // answers; failures wait for the other side. When the replica answers first,
  // race_primary_inflight_ keeps the next queued command from starting until
  // the primary WorkItem returns and reclaims primary_.conn.
  bool race_primary_inflight_ = false;
  bool race_primary_done_ = false;
  bool race_primary_ok_ = false;
  QueryResult race_primary_result_;
  uint64_t race_primary_ms_ = 0;
  uint64_t race_primary_token_ = 0;
  bool race_replica_done_ = false;
  bool race_replica_ok_ = false;
  QueryResult race_replica_result_;
  uint64_t race_replica_ms_ = 0;
  std::string race_replica_error_;
  int race_replica_attempts_ = 0;
  int race_replica_success_attempt_ = 0;
  std::string race_replica_first_error_;
  uint64_t race_replica_token_ = 0;
  bool race_answered_ = false;
  bool tx_race_mirror_inflight_ = false;
  bool tx_race_latch_pending_ = false;
  std::vector<PendingRaceRecord> pending_race_records_;
  QueryResult write_primary_;
  uint64_t write_primary_ms_ = 0;
  // Set when the primary worker produced an ON UPDATE-rewritten mirror SQL.
  std::string pending_mirror_sql_;

  std::shared_ptr<MirrorJob> read_job_;
  std::shared_ptr<MirrorJob> write_job_;
  std::deque<std::shared_ptr<MirrorJob>> mirror_queue_;
  std::shared_ptr<MirrorJob> active_job_;
  // Read jobs the client was already answered for; still running on the mirror
  // and still subject to the background deadline.
  std::deque<std::shared_ptr<MirrorJob>> pending_reads_;
  bool read_link_busy_ = false;
  bool write_link_busy_ = false;
  UpstreamLink mirror_read_;  // dedicated connection for read jobs

  uvcpp::uvcpp_timer* join_timer_ = nullptr;
  uvcpp::uvcpp_timer* background_timer_ = nullptr;
  uvcpp::uvcpp_timer* write_timer_ = nullptr;
  void* timer_owners_[3] = {nullptr, nullptr, nullptr};

  std::vector<std::string> noted_primary_only_;
};

std::string build_diff_record(const std::string& kind, uint64_t connection_id,
                              const std::string& sql,
                              const QueryResult& primary, uint64_t primary_ms,
                              const QueryResult& mirror, uint64_t mirror_ms,
                              const ComparisonResult* cmp,
                              const CaptureLimits& limits,
                              const std::string& mirror_note);

std::string build_write_failed_record(uint64_t connection_id,
                                      const std::string& sql,
                                      const QueryResult& primary,
                                      uint64_t primary_ms,
                                      const QueryResult& mirror,
                                      uint64_t mirror_ms,
                                      const std::string& mirror_note,
                                      const std::string& detail);

}  // namespace mdp
