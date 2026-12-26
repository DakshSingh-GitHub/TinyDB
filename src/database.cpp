#include "tinydb/database.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <memory>

#include "tinydb/common/crypto.hpp"
#include "tinydb/query/parser.hpp"

namespace tinydb {

Session::~Session()
{
    std::lock_guard<std::mutex> s_lock(session_mutex_);
    if (active_txn_ != nullptr && db_ != nullptr &&
        (db_alive_ == nullptr || db_alive_->load(std::memory_order_acquire)) &&
        !db_->crashed_ && db_->txn_manager_ != nullptr) {
        if (active_txn_->touched_catalog) {
            std::unique_lock<std::shared_mutex> schema_lk(db_->schema_latch_);
            (void)db_->txn_manager_->abort(*active_txn_);
            if (db_->catalog_ != nullptr) {
                (void)db_->catalog_->reload();
            }
        } else {
            std::shared_lock<std::shared_mutex> schema_lk(db_->schema_latch_);
            (void)db_->txn_manager_->abort(*active_txn_);
        }
        active_txn_ = nullptr;
    }
}

void Session::set_principal(AuthPrincipal principal)
{
    std::lock_guard<std::mutex> lock(session_mutex_);
    principal_ = std::move(principal);
}

bool Session::in_transaction() const noexcept
{
    std::lock_guard<std::mutex> lock(session_mutex_);
    return active_txn_ != nullptr;
}

bool Database::in_transaction() const noexcept
{
    return default_session_.in_transaction();
}

Result<void> Session::authenticate(std::string_view username, std::string_view password)
{
    std::lock_guard<std::mutex> lock(session_mutex_);
    return db_->authenticate_session(*this, username, password);
}

Result<QueryResult> Session::execute(std::string_view sql)
{
    std::lock_guard<std::mutex> lock(session_mutex_);
    return db_->execute_on_session(*this, sql);
}

Result<PreparedStatementInfo> Session::prepare(std::string_view sql)
{
    std::lock_guard<std::mutex> lock(session_mutex_);
    auto parsed = query::Parser::parse_prepared(sql);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    const uint64_t id = next_prepared_id_++;
    const uint32_t param_count = parsed->second;
    prepared_stmts_.emplace(id, PreparedEntry{std::move(parsed->first), param_count});
    return PreparedStatementInfo{id, param_count};
}

Result<QueryResult> Session::execute_prepared(uint64_t stmt_id, std::span<const Value> params)
{
    std::lock_guard<std::mutex> lock(session_mutex_);
    auto it = prepared_stmts_.find(stmt_id);
    if (it == prepared_stmts_.end()) {
        return make_error(ErrorCode::InvalidArgument,
                          "Unknown prepared statement id: " + std::to_string(stmt_id));
    }
    if (params.size() < it->second.param_count) {
        return make_error(ErrorCode::InvalidArgument,
                          "Prepared statement expects at least " +
                              std::to_string(it->second.param_count) + " parameter(s), got " +
                              std::to_string(params.size()));
    }
    const auto start = std::chrono::steady_clock::now();
    if (auto auth_res = auth::authorize_statement(principal_, it->second.stmt); !auth_res) {
        return std::unexpected(auth_res.error());
    }
    std::vector<Value> param_vec(params.begin(), params.end());
    auto res = db_->execute_statement_on_session(*this, it->second.stmt, &param_vec);
    if (!res) {
        return res;
    }
    const auto end = std::chrono::steady_clock::now();
    res->elapsed_ms = std::chrono::duration<double, std::milli>(end - start).count();
    return res;
}

Result<void> Session::close_prepared(uint64_t stmt_id)
{
    std::lock_guard<std::mutex> lock(session_mutex_);
    if (prepared_stmts_.erase(stmt_id) == 0) {
        return make_error(ErrorCode::InvalidArgument,
                          "Unknown prepared statement id: " + std::to_string(stmt_id));
    }
    return {};
}

Result<std::string> Session::explain(std::string_view sql) const
{
    std::lock_guard<std::mutex> lock(session_mutex_);
    return db_->explain_on_session(*this, sql);
}

Result<void> Session::checkpoint()
{
    {
        std::lock_guard<std::mutex> lock(session_mutex_);
        if (!principal_.is_privileged()) {
            return make_error(ErrorCode::PermissionDenied, "CHECKPOINT requires admin privileges");
        }
    }
    return db_->checkpoint();
}

Database::~Database()
{
    if (alive_) {
        alive_->store(false, std::memory_order_release);
    }
    if (txn_manager_ != nullptr) {
        txn_manager_->mvcc_manager().stop_vacuum_worker();
    }
    if (crashed_) {
        // Intentional abrupt exit without flushing dirty buffers or aborting active txn.
        return;
    }
    std::unique_lock<std::shared_mutex> schema_lk(schema_latch_);
    {
        std::lock_guard<std::mutex> s_lock(default_session_.session_mutex_);
        if (default_session_.active_txn_ != nullptr && txn_manager_ != nullptr) {
            (void)txn_manager_->abort(*default_session_.active_txn_);
            default_session_.active_txn_ = nullptr;
        }
    }
    bool remove_wal = false;
    std::filesystem::path wal_path_to_remove;
    if (disk_manager_ != nullptr && !disk_manager_->is_read_only() && txn_manager_ != nullptr) {
        if (txn_manager_->checkpoint() && !txn_manager_->has_pending_transactions() &&
            wal_manager_ != nullptr) {
            if (wal_manager_->truncate()) {
                remove_wal = true;
                wal_path_to_remove = disk_manager_->wal_path();
            }
        }
    }
    query_engine_.reset();
    catalog_.reset();
    txn_manager_.reset();
    buffer_pool_.reset();
    wal_manager_.reset();
    disk_manager_.reset();
    if (remove_wal && !wal_path_to_remove.empty()) {
        std::error_code ec;
        std::filesystem::remove(wal_path_to_remove, ec);
    }
}

Result<std::unique_ptr<Database>> Database::open(const std::filesystem::path& db_path, Config cfg)
{
    auto dm = storage::DiskManager::open(db_path, cfg.read_only);
    if (!dm) {
        return std::unexpected(dm.error());
    }

    auto db = std::unique_ptr<Database>(new Database());
    db->disk_manager_ = std::move(*dm);
    db->wal_manager_ =
        std::make_unique<transaction::WALManager>(db->disk_manager_.get(), cfg.sync_on_commit);
    db->buffer_pool_ = std::make_unique<storage::BufferPool>(
        db->disk_manager_.get(), cfg.buffer_pool_size, db->wal_manager_.get());
    db->txn_manager_ = std::make_unique<transaction::TransactionManager>(
        db->buffer_pool_.get(), db->wal_manager_.get());

    // Run ARIES 3-phase crash recovery on startup (in read-only mode this still
    // recovers max_lsn and MVCC max_txn_id from heap pages without writing).
    auto rec_stats = db->txn_manager_->recover();
    if (!rec_stats) {
        return std::unexpected(rec_stats.error());
    }
    db->last_recovery_ = *rec_stats;

    db->catalog_ = std::make_unique<query::Catalog>(db->buffer_pool_.get(), db->txn_manager_.get());
    if (auto load_res = db->catalog_->load(); !load_res) {
        return std::unexpected(load_res.error());
    }

    if (!cfg.read_only) {
        db->txn_manager_->set_free_pages_callback(
            [bp = db->buffer_pool_.get(), cat = db->catalog_.get()](std::span<const PageID> pages) {
                bp->reclaim_pages(pages);
                (void)cat->save(nullptr);
            });
    }

    db->query_engine_ = std::make_unique<query::QueryEngine>(
        db->buffer_pool_.get(), db->catalog_.get(), db->txn_manager_.get());

    return db;
}

std::unique_ptr<Session> Database::create_session()
{
    return std::unique_ptr<Session>(new Session(this, alive_));
}

void Database::start_vacuum_worker(std::chrono::milliseconds interval)
{
    if (txn_manager_ == nullptr) {
        return;
    }
    txn_manager_->mvcc_manager().start_vacuum_worker(
        [this]() {
            std::unique_lock<std::shared_mutex> lock(schema_latch_);
            if (query_engine_ != nullptr) {
                (void)query_engine_->execute_statement(query::VacuumStmt{}, nullptr);
            }
        },
        interval);
}

void Database::stop_vacuum_worker()
{
    if (txn_manager_ != nullptr) {
        txn_manager_->mvcc_manager().stop_vacuum_worker();
    }
}

Result<QueryResult> Database::execute_on_session(Session& session, std::string_view sql)
{
    const auto start = std::chrono::steady_clock::now();

    auto stmts = query::Parser::parse_sql(sql);
    if (!stmts) {
        return std::unexpected(stmts.error());
    }
    if (stmts->empty()) {
        QueryResult empty{};
        empty.message = "OK";
        return empty;
    }

    // Authorize all statements in the batch upfront before executing any.
    for (const auto& stmt : *stmts) {
        if (auto auth_res = auth::authorize_statement(session.principal(), stmt); !auth_res) {
            return std::unexpected(auth_res.error());
        }
    }

    QueryResult last_result{};
    for (const auto& stmt : *stmts) {
        auto res = execute_statement_on_session(session, stmt, nullptr);
        if (!res) {
            return std::unexpected(res.error());
        }
        last_result = std::move(*res);
    }

    const auto end = std::chrono::steady_clock::now();
    last_result.elapsed_ms =
        std::chrono::duration<double, std::milli>(end - start).count();
    return last_result;
}

Result<QueryResult> Database::execute_statement_on_session(Session& session,
                                                           const query::Statement& stmt,
                                                           const std::vector<Value>* params)
{
    const bool is_ddl_or_vacuum =
        std::holds_alternative<query::CreateTableStmt>(stmt) ||
        std::holds_alternative<query::DropTableStmt>(stmt) ||
        std::holds_alternative<query::DropIndexStmt>(stmt) ||
        std::holds_alternative<query::AlterTableStmt>(stmt) ||
        std::holds_alternative<query::CreateIndexStmt>(stmt) ||
        std::holds_alternative<query::VacuumStmt>(stmt) ||
        std::holds_alternative<query::RollbackPreparedStmt>(stmt);
    const bool is_catalog_tcl =
        session.active_txn_ != nullptr && session.active_txn_->touched_catalog &&
        (std::holds_alternative<query::CommitStmt>(stmt) ||
         std::holds_alternative<query::RollbackStmt>(stmt) ||
         std::holds_alternative<query::RollbackToSavepointStmt>(stmt));

    std::unique_lock<std::shared_mutex> exclusive_lk(schema_latch_, std::defer_lock);
    std::shared_lock<std::shared_mutex> shared_lk(schema_latch_, std::defer_lock);
    if (is_ddl_or_vacuum || is_catalog_tcl) {
        exclusive_lk.lock();
    } else {
        shared_lk.lock();
    }

    if (const auto* begin_stmt = std::get_if<query::BeginStmt>(&stmt)) {
        if (session.active_txn_ != nullptr) {
            return make_error(ErrorCode::InvalidArgument,
                              "A transaction is already active (nested BEGIN not supported)");
        }
        const auto iso = begin_stmt->isolation_level.value_or(session.isolation_level_);
        auto txn = txn_manager_->begin(iso);
        if (!txn) {
            return std::unexpected(txn.error());
        }
        session.active_txn_ = *txn;
        QueryResult r{};
        r.message = "Transaction started";
        return r;
    }

    if (const auto* set_iso = std::get_if<query::SetIsolationLevelStmt>(&stmt)) {
        session.isolation_level_ = set_iso->isolation_level;
        if (session.active_txn_ != nullptr) {
            session.active_txn_->isolation_level = set_iso->isolation_level;
            txn_manager_->mvcc_manager().update_isolation(session.active_txn_->txn_id,
                                                          set_iso->isolation_level);
        }
        QueryResult r{};
        r.message = "Isolation level updated";
        return r;
    }

    if (std::holds_alternative<query::CommitStmt>(stmt)) {
        if (session.active_txn_ == nullptr) {
            return make_error(ErrorCode::InvalidArgument, "No active transaction to COMMIT");
        }
        const bool need_reload_on_abort = session.active_txn_->touched_catalog;
        auto res = txn_manager_->commit(*session.active_txn_);
        session.active_txn_ = nullptr;
        if (!res) {
            if (need_reload_on_abort) {
                (void)catalog_->reload();
            }
            return std::unexpected(res.error());
        }
        QueryResult r{};
        r.message = "Transaction committed";
        return r;
    }

    if (std::holds_alternative<query::RollbackStmt>(stmt)) {
        if (session.active_txn_ == nullptr) {
            return make_error(ErrorCode::InvalidArgument, "No active transaction to ROLLBACK");
        }
        const bool need_reload = session.active_txn_->touched_catalog;
        auto res = txn_manager_->abort(*session.active_txn_);
        session.active_txn_ = nullptr;
        if (!res) {
            return std::unexpected(res.error());
        }
        if (need_reload) {
            if (auto reload_res = catalog_->reload(); !reload_res) {
                return std::unexpected(reload_res.error());
            }
        }
        QueryResult r{};
        r.message = "Transaction rolled back";
        return r;
    }

    if (const auto* sp = std::get_if<query::SavepointStmt>(&stmt)) {
        if (session.active_txn_ == nullptr) {
            return make_error(ErrorCode::InvalidArgument,
                              "SAVEPOINT requires an active transaction");
        }
        if (auto res = txn_manager_->savepoint(*session.active_txn_, sp->name); !res) {
            return std::unexpected(res.error());
        }
        QueryResult r{};
        r.message = "Savepoint '" + sp->name + "' created";
        return r;
    }

    if (const auto* rel = std::get_if<query::ReleaseSavepointStmt>(&stmt)) {
        if (session.active_txn_ == nullptr) {
            return make_error(ErrorCode::InvalidArgument,
                              "RELEASE SAVEPOINT requires an active transaction");
        }
        if (auto res = txn_manager_->release_savepoint(*session.active_txn_, rel->name); !res) {
            return std::unexpected(res.error());
        }
        QueryResult r{};
        r.message = "Savepoint '" + rel->name + "' released";
        return r;
    }

    if (const auto* rb_to = std::get_if<query::RollbackToSavepointStmt>(&stmt)) {
        if (session.active_txn_ == nullptr) {
            return make_error(ErrorCode::InvalidArgument,
                              "ROLLBACK TO SAVEPOINT requires an active transaction");
        }
        const bool need_reload = session.active_txn_->touched_catalog;
        if (auto res = txn_manager_->rollback_to_savepoint(*session.active_txn_, rb_to->name);
            !res) {
            return std::unexpected(res.error());
        }
        if (need_reload) {
            if (auto reload_res = catalog_->reload(); !reload_res) {
                return std::unexpected(reload_res.error());
            }
        }
        QueryResult r{};
        r.message = "Rolled back to savepoint '" + rb_to->name + "'";
        return r;
    }

    if (const auto* prep = std::get_if<query::PrepareTransactionStmt>(&stmt)) {
        if (session.active_txn_ == nullptr) {
            return make_error(ErrorCode::InvalidArgument,
                              "PREPARE TRANSACTION requires an active transaction");
        }
        auto res = txn_manager_->prepare(*session.active_txn_, prep->gid);
        if (!res) {
            return std::unexpected(res.error());
        }
        session.active_txn_ = nullptr;
        QueryResult r{};
        r.message = "Transaction prepared: " + prep->gid;
        return r;
    }

    if (const auto* cp = std::get_if<query::CommitPreparedStmt>(&stmt)) {
        if (auto res = txn_manager_->commit_prepared(cp->gid); !res) {
            return std::unexpected(res.error());
        }
        QueryResult r{};
        r.message = "Prepared transaction committed: " + cp->gid;
        return r;
    }

    if (const auto* rp = std::get_if<query::RollbackPreparedStmt>(&stmt)) {
        if (auto res = txn_manager_->rollback_prepared(rp->gid); !res) {
            return std::unexpected(res.error());
        }
        if (auto reload_res = catalog_->reload(); !reload_res) {
            return std::unexpected(reload_res.error());
        }
        QueryResult r{};
        r.message = "Prepared transaction rolled back: " + rp->gid;
        return r;
    }

    if (std::holds_alternative<query::VacuumStmt>(stmt)) {
        return query_engine_->execute_statement(stmt, nullptr, params);
    }

    // Read-only SELECT: if in an explicit txn, run inside it; otherwise take a snapshot.
    const bool is_read_only = std::holds_alternative<query::SelectStmt>(stmt);
    if (session.active_txn_ != nullptr || is_read_only) {
        return query_engine_->execute_statement(stmt, session.active_txn_, params);
    }

    // Auto-commit implicit transaction for standalone DDL/DML statements.
    auto implicit_txn = txn_manager_->begin(session.isolation_level_);
    if (!implicit_txn) {
        return std::unexpected(implicit_txn.error());
    }
    auto res = query_engine_->execute_statement(stmt, *implicit_txn, params);
    if (!res) {
        const bool need_reload = (*implicit_txn)->touched_catalog;
        (void)txn_manager_->abort(**implicit_txn);
        if (need_reload) {
            (void)catalog_->reload();
        }
        return std::unexpected(res.error());
    }
    if (auto c = txn_manager_->commit(**implicit_txn); !c) {
        return std::unexpected(c.error());
    }
    return res;
}

Result<QueryResult> Database::execute(std::string_view sql)
{
    return default_session_.execute(sql);
}

Result<std::string> Database::explain(std::string_view sql) const
{
    return default_session_.explain(sql);
}

Result<std::string> Database::explain_on_session(const Session& session, std::string_view sql) const
{
    std::shared_lock<std::shared_mutex> lock(schema_latch_);
    auto stmts = query::Parser::parse_sql(sql);
    if (!stmts) {
        return std::unexpected(stmts.error());
    }
    if (stmts->empty()) {
        return make_error(ErrorCode::InvalidArgument, "No SQL statement to explain");
    }
    std::string out;
    for (std::size_t i = 0; i < stmts->size(); ++i) {
        if (auto auth_res = auth::authorize_explain(session.principal(), (*stmts)[i]);
            !auth_res) {
            return std::unexpected(auth_res.error());
        }
        auto plan = query_engine_->explain_statement((*stmts)[i]);
        if (!plan) {
            return std::unexpected(plan.error());
        }
        if (i > 0) {
            out.push_back('\n');
        }
        out += *plan;
    }
    return out;
}

Result<void> Database::checkpoint()
{
    std::unique_lock<std::shared_mutex> lock(schema_latch_);
    return txn_manager_->checkpoint();
}

DatabaseStats Database::stats() const
{
    const bool in_txn = default_session_.in_transaction();
    std::shared_lock<std::shared_mutex> lock(schema_latch_);
    DatabaseStats s{};
    s.db_path = disk_manager_->db_path();
    s.num_pages = disk_manager_->num_pages();
    s.wal_bytes = disk_manager_->wal_size();
    s.table_count = catalog_->table_count();
    s.buffer_pool_size = buffer_pool_->pool_size();
    s.buffer_hits = buffer_pool_->hit_count();
    s.buffer_misses = buffer_pool_->miss_count();
    s.buffer_evictions = buffer_pool_->eviction_count();
    s.pages_read = disk_manager_->pages_read();
    s.pages_written = disk_manager_->pages_written();
    s.in_transaction = in_txn;
    s.last_recovery = last_recovery_;
    return s;
}

std::vector<std::string> Database::list_tables() const
{
    std::shared_lock<std::shared_mutex> lock(schema_latch_);
    return catalog_->list_tables();
}

std::optional<TableInfo> Database::table_schema(std::string_view table_name) const
{
    if (auth::is_internal_table(table_name)) {
        return std::nullopt;
    }
    std::shared_lock<std::shared_mutex> lock(schema_latch_);
    auto t = catalog_->get_table(table_name);
    if (t == nullptr) {
        return std::nullopt;
    }
    return *t;
}

Result<QueryResult> Database::execute_internal_locked(const query::Statement& stmt)
{
    if (std::holds_alternative<query::SelectStmt>(stmt)) {
        return query_engine_->execute_statement(stmt, nullptr);
    }

    auto implicit_txn = txn_manager_->begin(transaction::IsolationLevel::READ_COMMITTED);
    if (!implicit_txn) {
        return std::unexpected(implicit_txn.error());
    }
    auto res = query_engine_->execute_statement(stmt, *implicit_txn);
    if (!res) {
        const bool need_reload = (*implicit_txn)->touched_catalog;
        (void)txn_manager_->abort(**implicit_txn);
        if (need_reload) {
            (void)catalog_->reload();
        }
        return std::unexpected(res.error());
    }
    if (auto c = txn_manager_->commit(**implicit_txn); !c) {
        return std::unexpected(c.error());
    }
    return res;
}

Result<void> Database::ensure_users_table_locked()
{
    if (catalog_->get_table(auth::kUsersTableName) != nullptr) {
        return {};
    }

    query::CreateTableStmt create_stmt;
    create_stmt.table_name = std::string(auth::kUsersTableName);
    create_stmt.if_not_exists = true;
    create_stmt.columns = {
        query::ColumnDef{"username", DataType::VARCHAR, false, true},
        query::ColumnDef{"password_hash", DataType::VARCHAR, false, false},
        query::ColumnDef{"role", DataType::VARCHAR, false, false},
        query::ColumnDef{"allowed_tables", DataType::VARCHAR, true, false},
    };
    auto res = execute_internal_locked(query::Statement{std::move(create_stmt)});
    if (!res) {
        return std::unexpected(res.error());
    }
    return {};
}

Result<void> Database::authenticate_session(Session& session, std::string_view username,
                                            std::string_view password)
{
    if (username.empty() || password.empty()) {
        return make_error(ErrorCode::PermissionDenied, "Invalid username or password");
    }

    if (username == auth::kMasterUsername) {
        auto parent_res = auth::authenticate_parent_user(username, password);
        if (!parent_res) {
            return std::unexpected(parent_res.error());
        }
        if (!parent_res->has_value()) {
            return make_error(ErrorCode::PermissionDenied, "Invalid username or password");
        }
        session.principal_ = std::move(**parent_res);
        return {};
    }

    {
        auto parent_res = auth::authenticate_parent_user(username, password);
        if (!parent_res) {
            return std::unexpected(parent_res.error());
        }
        if (parent_res->has_value()) {
            session.principal_ = std::move(**parent_res);
            return {};
        }
    }

    std::shared_lock<std::shared_mutex> lock(schema_latch_);
    if (catalog_->get_table(auth::kUsersTableName) == nullptr) {
        return make_error(ErrorCode::PermissionDenied, "Invalid username or password");
    }

    query::SelectStmt select_stmt;
    select_stmt.table_name = std::string(auth::kUsersTableName);
    select_stmt.select_list.push_back(query::SelectItem{true, nullptr, std::nullopt});

    auto lhs = std::make_unique<query::Expr>(
        query::Expr{query::ColumnRefExpr{"", "username"}});
    auto rhs = std::make_unique<query::Expr>(
        query::Expr{query::LiteralExpr{Value{std::string(username)}}});
    select_stmt.where_clause = std::make_unique<query::Expr>(
        query::Expr{query::BinaryExpr{query::BinaryOp::EQ, std::move(lhs), std::move(rhs)}});

    auto res =
        query_engine_->execute_statement(query::Statement{std::move(select_stmt)}, nullptr);
    if (!res) {
        return std::unexpected(res.error());
    }
    if (res->rows.empty()) {
        // Constant-time mitigation for DB username enumeration.
        static constexpr std::string_view kDummyHash =
            "pbkdf2_sha256$100000$000102030405060708090a0b0c0d0e0f$"
            "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
        (void)crypto::verify_password(password, kDummyHash);
        return make_error(ErrorCode::PermissionDenied, "Invalid username or password");
    }

    const auto& row = res->rows.front();
    if (row.size() < 4 || !std::holds_alternative<std::string>(row[1]) ||
        !std::holds_alternative<std::string>(row[2])) {
        return make_error(ErrorCode::CorruptPage, "Corrupt user record in __tinydb_users");
    }

    const std::string& stored_hash = std::get<std::string>(row[1]);
    if (!crypto::verify_password(password, stored_hash)) {
        return make_error(ErrorCode::PermissionDenied, "Invalid username or password");
    }

    const auto role_opt = auth::parse_user_role(std::get<std::string>(row[2]));
    if (!role_opt.has_value()) {
        return make_error(ErrorCode::CorruptPage, "Invalid user role in __tinydb_users");
    }

    std::unordered_set<std::string> allowed_set;
    if (const auto* allowed_str = std::get_if<std::string>(&row[3])) {
        for (auto& tbl : auth::parse_allowed_tables(*allowed_str)) {
            allowed_set.insert(std::move(tbl));
        }
    }

    session.principal_ = AuthPrincipal{std::string(username), *role_opt, std::move(allowed_set)};
    return {};
}

Result<void> Database::upsert_user(const Session& actor, std::string_view username,
                                   std::string_view password, UserRole role,
                                   std::vector<std::string> allowed_tables)
{
    if (!actor.principal().is_privileged()) {
        return make_error(ErrorCode::PermissionDenied,
                          "User management requires admin privileges");
    }
    if (username.empty()) {
        return make_error(ErrorCode::InvalidArgument, "Username cannot be empty");
    }
    for (const char c : username) {
        if (std::isspace(static_cast<unsigned char>(c)) || c == ':') {
            return make_error(ErrorCode::InvalidArgument,
                              "Username cannot contain whitespace or ':'");
        }
    }
    if (username == auth::kMasterUsername) {
        if (actor.principal().role == UserRole::Admin) {
            return make_error(ErrorCode::PermissionDenied,
                              "Non-tdb admins cannot create or overwrite user 'tdb'");
        }
        return make_error(ErrorCode::InvalidArgument,
                          "Cannot create database user named 'tdb'");
    }
    if (password.empty()) {
        return make_error(ErrorCode::InvalidArgument, "Password cannot be empty");
    }
    if (role != UserRole::Admin && role != UserRole::Editor && role != UserRole::Viewer) {
        return make_error(ErrorCode::InvalidArgument,
                          "User role must be admin, editor, or viewer");
    }
    if (role == UserRole::Admin && !allowed_tables.empty()) {
        return make_error(ErrorCode::InvalidArgument,
                          "Admin role cannot be restricted to specific tables");
    }

    auto hashed = crypto::hash_password(password);
    if (!hashed) {
        return std::unexpected(hashed.error());
    }
    const std::string encoded_tables = auth::serialize_allowed_tables(allowed_tables);
    const std::string role_str(auth::role_to_string(role));

    std::unique_lock<std::shared_mutex> lock(schema_latch_);
    for (const auto& tbl : allowed_tables) {
        if (auth::is_internal_table(tbl) || catalog_->get_table(tbl) == nullptr) {
            return make_error(ErrorCode::SemanticError, "Table does not exist: " + tbl);
        }
    }
    if (auto ensure = ensure_users_table_locked(); !ensure) {
        return ensure;
    }

    query::SelectStmt check_stmt;
    check_stmt.table_name = std::string(auth::kUsersTableName);
    check_stmt.select_list.push_back(query::SelectItem{true, nullptr, std::nullopt});
    check_stmt.where_clause = std::make_unique<query::Expr>(query::Expr{query::BinaryExpr{
        query::BinaryOp::EQ,
        std::make_unique<query::Expr>(query::Expr{query::ColumnRefExpr{"", "username"}}),
        std::make_unique<query::Expr>(
            query::Expr{query::LiteralExpr{Value{std::string(username)}}})}});

    auto existing =
        query_engine_->execute_statement(query::Statement{std::move(check_stmt)}, nullptr);
    if (!existing) {
        return std::unexpected(existing.error());
    }

    if (existing->rows.empty()) {
        query::InsertStmt ins;
        ins.table_name = std::string(auth::kUsersTableName);
        std::vector<query::ExprPtr> row;
        row.push_back(std::make_unique<query::Expr>(
            query::Expr{query::LiteralExpr{Value{std::string(username)}}}));
        row.push_back(
            std::make_unique<query::Expr>(query::Expr{query::LiteralExpr{Value{*hashed}}}));
        row.push_back(
            std::make_unique<query::Expr>(query::Expr{query::LiteralExpr{Value{role_str}}}));
        row.push_back(std::make_unique<query::Expr>(
            query::Expr{query::LiteralExpr{Value{encoded_tables}}}));
        ins.rows.push_back(std::move(row));
        auto ins_res = execute_internal_locked(query::Statement{std::move(ins)});
        if (!ins_res) {
            return std::unexpected(ins_res.error());
        }
    } else {
        query::UpdateStmt upd;
        upd.table_name = std::string(auth::kUsersTableName);
        upd.assignments.push_back(query::Assignment{
            "password_hash",
            std::make_unique<query::Expr>(query::Expr{query::LiteralExpr{Value{*hashed}}})});
        upd.assignments.push_back(query::Assignment{
            "role",
            std::make_unique<query::Expr>(query::Expr{query::LiteralExpr{Value{role_str}}})});
        upd.assignments.push_back(query::Assignment{
            "allowed_tables",
            std::make_unique<query::Expr>(
                query::Expr{query::LiteralExpr{Value{encoded_tables}}})});
        upd.where_clause = std::make_unique<query::Expr>(query::Expr{query::BinaryExpr{
            query::BinaryOp::EQ,
            std::make_unique<query::Expr>(query::Expr{query::ColumnRefExpr{"", "username"}}),
            std::make_unique<query::Expr>(
                query::Expr{query::LiteralExpr{Value{std::string(username)}}})}});
        auto upd_res = execute_internal_locked(query::Statement{std::move(upd)});
        if (!upd_res) {
            return std::unexpected(upd_res.error());
        }
    }
    if (txn_manager_ != nullptr) {
        (void)txn_manager_->checkpoint();
    }
    return {};
}

Result<void> Database::alter_user(const Session& actor, std::string_view username,
                                  std::string_view current_password, std::string_view attribute,
                                  std::string_view new_value,
                                  std::vector<std::string> new_allowed_tables)
{
    if (!actor.principal().is_privileged()) {
        return make_error(ErrorCode::PermissionDenied,
                          "User management requires admin privileges");
    }
    if (username.empty() || current_password.empty() || attribute.empty() || new_value.empty()) {
        return make_error(ErrorCode::InvalidArgument,
                          "Username, password, attribute, and new value cannot be empty");
    }

    const std::string attr = auth::to_lower_ascii(attribute);
    if (attr != "username" && attr != "role" && attr != "password") {
        return make_error(ErrorCode::InvalidArgument,
                          "Attribute must be username, role, or password");
    }

    if (username == auth::kMasterUsername) {
        if (actor.principal().role == UserRole::Admin) {
            return make_error(ErrorCode::PermissionDenied,
                              "Non-tdb admins cannot alter user 'tdb'");
        }
        auto verified = auth::verify_master_user(username, current_password);
        if (!verified) {
            return std::unexpected(verified.error());
        }
        if (!*verified) {
            return make_error(ErrorCode::PermissionDenied, "Invalid password for user 'tdb'");
        }
        if (attr != "password") {
            return make_error(ErrorCode::InvalidArgument,
                              "Cannot change username or role of parent superuser 'tdb'");
        }
        return auth::create_master_user(new_value);
    }

    std::unique_lock<std::shared_mutex> lock(schema_latch_);
    if (attr == "role") {
        for (const auto& tbl : new_allowed_tables) {
            if (auth::is_internal_table(tbl) || catalog_->get_table(tbl) == nullptr) {
                return make_error(ErrorCode::SemanticError, "Table does not exist: " + tbl);
            }
        }
    }
    if (catalog_->get_table(auth::kUsersTableName) == nullptr) {
        return make_error(ErrorCode::KeyNotFound,
                          "User '" + std::string(username) + "' not found");
    }

    query::SelectStmt check_stmt;
    check_stmt.table_name = std::string(auth::kUsersTableName);
    check_stmt.select_list.push_back(query::SelectItem{true, nullptr, std::nullopt});
    check_stmt.where_clause = std::make_unique<query::Expr>(query::Expr{query::BinaryExpr{
        query::BinaryOp::EQ,
        std::make_unique<query::Expr>(query::Expr{query::ColumnRefExpr{"", "username"}}),
        std::make_unique<query::Expr>(
            query::Expr{query::LiteralExpr{Value{std::string(username)}}})}});

    auto existing =
        query_engine_->execute_statement(query::Statement{std::move(check_stmt)}, nullptr);
    if (!existing) {
        return std::unexpected(existing.error());
    }
    if (existing->rows.empty()) {
        return make_error(ErrorCode::KeyNotFound,
                          "User '" + std::string(username) + "' not found");
    }

    const auto& row = existing->rows.front();
    if (row.size() < 4 || !std::holds_alternative<std::string>(row[1])) {
        return make_error(ErrorCode::CorruptPage, "Corrupt user record in __tinydb_users");
    }
    if (!crypto::verify_password(current_password, std::get<std::string>(row[1]))) {
        return make_error(ErrorCode::PermissionDenied,
                          "Invalid password for user '" + std::string(username) + "'");
    }

    query::UpdateStmt upd;
    upd.table_name = std::string(auth::kUsersTableName);
    upd.where_clause = std::make_unique<query::Expr>(query::Expr{query::BinaryExpr{
        query::BinaryOp::EQ,
        std::make_unique<query::Expr>(query::Expr{query::ColumnRefExpr{"", "username"}}),
        std::make_unique<query::Expr>(
            query::Expr{query::LiteralExpr{Value{std::string(username)}}})}});

    if (attr == "username") {
        for (const char c : new_value) {
            if (std::isspace(static_cast<unsigned char>(c)) || c == ':') {
                return make_error(ErrorCode::InvalidArgument,
                                  "Username cannot contain whitespace or ':'");
            }
        }
        if (new_value == auth::kMasterUsername) {
            return make_error(ErrorCode::InvalidArgument,
                              "Cannot rename a database user to 'tdb'");
        }
        if (new_value != username) {
            query::SelectStmt dup_stmt;
            dup_stmt.table_name = std::string(auth::kUsersTableName);
            dup_stmt.select_list.push_back(query::SelectItem{true, nullptr, std::nullopt});
            dup_stmt.where_clause = std::make_unique<query::Expr>(query::Expr{query::BinaryExpr{
                query::BinaryOp::EQ,
                std::make_unique<query::Expr>(query::Expr{query::ColumnRefExpr{"", "username"}}),
                std::make_unique<query::Expr>(
                    query::Expr{query::LiteralExpr{Value{std::string(new_value)}}})}});
            auto dup =
                query_engine_->execute_statement(query::Statement{std::move(dup_stmt)}, nullptr);
            if (!dup) {
                return std::unexpected(dup.error());
            }
            if (!dup->rows.empty()) {
                return make_error(ErrorCode::DuplicateKey,
                                  "User '" + std::string(new_value) + "' already exists");
            }
        }
        upd.assignments.push_back(query::Assignment{
            "username",
            std::make_unique<query::Expr>(
                query::Expr{query::LiteralExpr{Value{std::string(new_value)}}})});
    } else if (attr == "password") {
        auto hashed = crypto::hash_password(new_value);
        if (!hashed) {
            return std::unexpected(hashed.error());
        }
        upd.assignments.push_back(query::Assignment{
            "password_hash",
            std::make_unique<query::Expr>(query::Expr{query::LiteralExpr{Value{*hashed}}})});
    } else {
        const auto role_opt = auth::parse_user_role(new_value);
        if (!role_opt.has_value()) {
            return make_error(ErrorCode::InvalidArgument,
                              "User role must be admin, editor, or viewer");
        }
        if (*role_opt == UserRole::Admin && !new_allowed_tables.empty()) {
            return make_error(ErrorCode::InvalidArgument,
                              "Admin role cannot be restricted to specific tables");
        }
        const std::string role_str(auth::role_to_string(*role_opt));
        const std::string encoded_tables = auth::serialize_allowed_tables(new_allowed_tables);
        upd.assignments.push_back(query::Assignment{
            "role",
            std::make_unique<query::Expr>(query::Expr{query::LiteralExpr{Value{role_str}}})});
        upd.assignments.push_back(query::Assignment{
            "allowed_tables",
            std::make_unique<query::Expr>(
                query::Expr{query::LiteralExpr{Value{encoded_tables}}})});
    }

    auto upd_res = execute_internal_locked(query::Statement{std::move(upd)});
    if (!upd_res) {
        return std::unexpected(upd_res.error());
    }
    if (txn_manager_ != nullptr) {
        (void)txn_manager_->checkpoint();
    }
    return {};
}

Result<std::vector<UserSummary>> Database::list_users(const Session& actor) const
{
    if (!actor.principal().is_privileged()) {
        return make_error(ErrorCode::PermissionDenied, "Listing users requires admin privileges");
    }

    std::shared_lock<std::shared_mutex> lock(schema_latch_);
    if (catalog_->get_table(auth::kUsersTableName) == nullptr) {
        return std::vector<UserSummary>{};
    }

    query::SelectStmt select_stmt;
    select_stmt.table_name = std::string(auth::kUsersTableName);
    select_stmt.select_list.push_back(query::SelectItem{true, nullptr, std::nullopt});

    auto res =
        query_engine_->execute_statement(query::Statement{std::move(select_stmt)}, nullptr);
    if (!res) {
        return std::unexpected(res.error());
    }

    std::vector<UserSummary> users;
    users.reserve(res->rows.size());
    for (const auto& row : res->rows) {
        if (row.size() < 4 || !std::holds_alternative<std::string>(row[0]) ||
            !std::holds_alternative<std::string>(row[2])) {
            continue;
        }
        const auto role_opt = auth::parse_user_role(std::get<std::string>(row[2]));
        if (!role_opt.has_value()) {
            continue;
        }
        UserSummary summary;
        summary.username = std::get<std::string>(row[0]);
        summary.role = *role_opt;
        if (const auto* allowed_str = std::get_if<std::string>(&row[3])) {
            summary.allowed_tables = auth::parse_allowed_tables(*allowed_str);
        }
        users.push_back(std::move(summary));
    }
    std::sort(users.begin(), users.end(),
              [](const UserSummary& a, const UserSummary& b) {
                  return a.username < b.username;
              });
    return users;
}

} // namespace tinydb
