#include "tdb/database.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <memory>

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

#include "tdb/common/crypto.hpp"
#include "tdb/query/parser.hpp"

namespace tdb {

Session::~Session()
{
    std::lock_guard<std::mutex> s_lock(session_mutex_);
    open_cursors_.clear();
    if (active_txn_ != nullptr && db_ != nullptr &&
        (db_alive_ == nullptr || db_alive_->load(std::memory_order_acquire)) &&
        !db_->crashed_ && db_->txn_manager_ != nullptr) {
        if (active_txn_->touched_catalog) {
            std::unique_lock<std::shared_mutex> schema_lk(db_->schema_latch_);
            (void)db_->txn_manager_->abort(*active_txn_);
            if (db_->catalog_ != nullptr) {
                (void)db_->catalog_->reload();
            }
            if (db_->query_engine_ != nullptr) {
                (void)db_->query_engine_->load_stats_from_storage();
            }
        } else {
            std::shared_lock<std::shared_mutex> schema_lk(db_->schema_latch_);
            (void)db_->txn_manager_->abort(*active_txn_);
        }
        active_txn_ = nullptr;
    }
}

void Session::close_txn_cursors_locked()
{
    std::erase_if(open_cursors_,
                  [](const auto& kv) { return kv.second.bound_to_explicit_txn; });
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

std::shared_ptr<query::Statement> Session::lookup_parse_cache_locked(std::string_view sql)
{
    if (sql.size() > 512) {
        return nullptr;
    }
    auto it = ad_hoc_parse_map_.find(std::string(sql));
    if (it == ad_hoc_parse_map_.end()) {
        return nullptr;
    }
    ad_hoc_parse_lru_.splice(ad_hoc_parse_lru_.begin(), ad_hoc_parse_lru_, it->second);
    return it->second->second;
}

void Session::insert_parse_cache_locked(std::string_view sql,
                                        std::shared_ptr<query::Statement> stmt)
{
    if (sql.size() > 512 || stmt == nullptr) {
        return;
    }
    std::string key(sql);
    auto existing = ad_hoc_parse_map_.find(key);
    if (existing != ad_hoc_parse_map_.end()) {
        existing->second->second = std::move(stmt);
        ad_hoc_parse_lru_.splice(ad_hoc_parse_lru_.begin(), ad_hoc_parse_lru_, existing->second);
        return;
    }
    if (ad_hoc_parse_lru_.size() >= kAdHocParseCacheCap) {
        const auto& lru_key = ad_hoc_parse_lru_.back().first;
        ad_hoc_parse_map_.erase(lru_key);
        ad_hoc_parse_lru_.pop_back();
    }
    ad_hoc_parse_lru_.emplace_front(key, std::move(stmt));
    ad_hoc_parse_map_.emplace(std::move(key), ad_hoc_parse_lru_.begin());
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
    auto stmt_ptr = std::make_shared<query::Statement>(std::move(parsed->first));
    std::optional<query::CompiledSelectPlan> compiled;
    if (db_ != nullptr && db_->query_engine_ != nullptr) {
        compiled = db_->query_engine_->try_compile_select_plan(
            *stmt_ptr, db_->catalog_epoch_.load(std::memory_order_acquire));
    }
    prepared_stmts_.emplace(id, PreparedEntry{std::move(stmt_ptr), param_count, std::move(compiled)});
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
    if (auto auth_res = auth::authorize_statement(principal_, *it->second.stmt); !auth_res) {
        return std::unexpected(auth_res.error());
    }

    const uint64_t cur_epoch = db_->catalog_epoch_.load(std::memory_order_acquire);
    if (!it->second.cached_plan.has_value() ||
        it->second.cached_plan->catalog_epoch != cur_epoch) {
        it->second.cached_plan =
            db_->query_engine_->try_compile_select_plan(*it->second.stmt, cur_epoch);
    }
    if (it->second.cached_plan.has_value() &&
        it->second.cached_plan->is_simple_pk_or_index_point_lookup &&
        it->second.cached_plan->lookup_param_index >= 0 &&
        static_cast<std::size_t>(it->second.cached_plan->lookup_param_index) < params.size()) {
        const auto pidx = static_cast<std::size_t>(it->second.cached_plan->lookup_param_index);
        auto fast = db_->exec_fast_point_lookup_on_session(*this, *it->second.cached_plan,
                                                           params[pidx]);
        if (fast) {
            const auto end = std::chrono::steady_clock::now();
            fast->elapsed_ms = std::chrono::duration<double, std::milli>(end - start).count();
            return fast;
        }
        if (fast.error().code != ErrorCode::TxAborted) {
            return fast;
        }
        // Catalog changed concurrently: invalidate cached plan and fall back.
        it->second.cached_plan.reset();
    }

    std::vector<Value> param_vec(params.begin(), params.end());
    auto res = db_->execute_statement_on_session(*this, *it->second.stmt, &param_vec);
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

Result<OpenCursorInfo> Session::open_cursor(std::string_view sql, uint32_t batch_size)
{
    std::lock_guard<std::mutex> lock(session_mutex_);
    auto parsed = query::Parser::parse_single(sql);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    if (auto auth_res = auth::authorize_statement(principal_, *parsed); !auth_res) {
        return std::unexpected(auth_res.error());
    }
    auto stmt_ptr = std::make_shared<query::Statement>(std::move(*parsed));
    return db_->open_cursor_on_session(*this, std::move(stmt_ptr), nullptr, batch_size);
}

Result<OpenCursorInfo> Session::open_cursor_prepared(uint64_t stmt_id,
                                                     std::span<const Value> params,
                                                     uint32_t batch_size)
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
    if (auto auth_res = auth::authorize_statement(principal_, *it->second.stmt); !auth_res) {
        return std::unexpected(auth_res.error());
    }
    std::vector<Value> param_vec(params.begin(), params.end());
    return db_->open_cursor_on_session(*this, it->second.stmt, &param_vec, batch_size);
}

Result<CursorBatch> Session::fetch_cursor(uint64_t cursor_id, uint32_t batch_size)
{
    std::lock_guard<std::mutex> lock(session_mutex_);
    return db_->fetch_cursor_on_session(*this, cursor_id, batch_size);
}

Result<void> Session::close_cursor(uint64_t cursor_id)
{
    std::lock_guard<std::mutex> lock(session_mutex_);
    return db_->close_cursor_on_session(*this, cursor_id);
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
    stats_catalog_.reset();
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
    auto dm = storage::DiskManager::open(db_path, cfg.read_only, cfg.encryption_key,
                                         cfg.mmap_size_bytes);
    if (!dm) {
        return std::unexpected(dm.error());
    }

    auto db = std::unique_ptr<Database>(new Database());
    db->db_path_ = db_path;
    db->config_ = cfg;
    db->disk_manager_ = std::move(*dm);
    db->wal_manager_ = std::make_unique<transaction::WALManager>(
        db->disk_manager_.get(), cfg.sync_on_commit, cfg.group_commit_linger_us);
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

    db->stats_catalog_ = std::make_unique<query::StatsCatalog>();
    const std::filesystem::path temp_dir =
        cfg.temp_dir.empty() ? db_path.parent_path() : cfg.temp_dir;
    db->query_engine_ = std::make_unique<query::QueryEngine>(
        db->buffer_pool_.get(), db->catalog_.get(), db->txn_manager_.get(),
        db->stats_catalog_.get(), cfg.work_mem_bytes, temp_dir);
    // Load persisted __tdb_stats into memory (read-only safe; ignores missing table).
    (void)db->query_engine_->load_stats_from_storage();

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

Result<QueryResult> Database::vacuum_full_locked(Session& session,
                                                 const query::VacuumStmt& stmt)
{
    (void)stmt;
    if (config_.read_only) {
        return make_error(ErrorCode::PermissionDenied,
                          "VACUUM FULL is not permitted in read-only mode");
    }
    if (session.active_txn_ != nullptr) {
        return make_error(ErrorCode::TxAborted,
                          "VACUUM FULL cannot run inside a transaction or with active cursors");
    }
    if (!session.open_cursors_.empty()) {
        return make_error(ErrorCode::TxAborted,
                          "VACUUM FULL cannot run inside a transaction or with active cursors");
    }
    // Reject if any other transaction is currently active.
    const auto snap = txn_manager_->current_snapshot();
    if (!snap.active_txns.empty()) {
        return make_error(ErrorCode::TxAborted,
                          "VACUUM FULL cannot run inside a transaction or with active cursors");
    }

    if (auto cp = txn_manager_->checkpoint(); !cp) {
        return std::unexpected(cp.error());
    }

    // Snapshot all tables (including __tdb_users and __tdb_stats) and their live visible rows.
    struct TableDump {
        query::TableInfo schema;
        std::vector<Tuple> rows;
    };
    std::vector<TableDump> dumps;
    std::vector<std::string> table_names = catalog_->list_tables();
    for (std::string_view internal_name : {auth::kUsersTableName, auth::kStatsTableName}) {
        if (catalog_->get_table(internal_name) != nullptr) {
            table_names.emplace_back(internal_name);
        }
    }
    const std::vector<query::ViewInfo> saved_views = catalog_->list_views();
    const std::vector<query::TriggerInfo> saved_triggers = catalog_->list_triggers();
    dumps.reserve(table_names.size());
    uint64_t total_rows = 0;

    for (const auto& tname : table_names) {
        auto info = catalog_->get_table(tname);
        if (info == nullptr) {
            continue;
        }
        query::SelectStmt sel{};
        sel.table_name = tname;
        sel.select_list.push_back(query::SelectItem{true, nullptr, std::nullopt, ""});

        auto res = query_engine_->execute_statement(query::Statement{std::move(sel)}, nullptr);
        if (!res) {
            return std::unexpected(res.error());
        }
        total_rows += res->rows.size();
        dumps.push_back(TableDump{*info, std::move(res->rows)});
    }

    const std::filesystem::path tmp_path(db_path_.string() + ".vacuum_tmp");
    const std::filesystem::path tmp_wal_path(tmp_path.string() + ".wal");
    const std::filesystem::path old_wal_path = disk_manager_->wal_path();
    std::error_code ec;
    std::filesystem::remove(tmp_path, ec);
    std::filesystem::remove(tmp_wal_path, ec);

    auto cleanup_tmp = [&]() {
        std::error_code rem_ec;
        std::filesystem::remove(tmp_path, rem_ec);
        std::filesystem::remove(tmp_wal_path, rem_ec);
    };

    // Build compacted database with identical Config (preserving encryption_key).
    {
        auto tmp_db_res = Database::open(tmp_path, config_);
        if (!tmp_db_res) {
            cleanup_tmp();
            return std::unexpected(tmp_db_res.error());
        }
        auto& tmp_db = **tmp_db_res;

        for (const auto& dump : dumps) {
            query::TableInfo fresh{};
            fresh.name = dump.schema.name;
            fresh.columns = dump.schema.columns;
            fresh.check_constraints = dump.schema.check_constraints;
            fresh.foreign_keys = dump.schema.foreign_keys;
            fresh.next_auto_inc_id = dump.schema.next_auto_inc_id;
            fresh.first_heap_page_id = INVALID_PAGE_ID;
            fresh.last_heap_page_id = INVALID_PAGE_ID;

            auto tbl_res = tmp_db.catalog_->create_table(std::move(fresh));
            if (!tbl_res) {
                tmp_db_res->reset();
                cleanup_tmp();
                return std::unexpected(tbl_res.error());
            }

            for (const auto& idx : dump.schema.indexes) {
                auto tree_res = index::BPlusTree::create(
                    tmp_db.buffer_pool_.get(), idx.key_type, idx.is_unique,
                    tmp_db.txn_manager_.get(), nullptr);
                if (!tree_res) {
                    tmp_db_res->reset();
                    cleanup_tmp();
                    return std::unexpected(tree_res.error());
                }
                query::IndexInfo fresh_idx{};
                fresh_idx.name = idx.name;
                fresh_idx.table_name = idx.table_name;
                fresh_idx.column_name = idx.column_name;
                fresh_idx.column_index = idx.column_index;
                fresh_idx.key_type = idx.key_type;
                fresh_idx.root_page_id = tree_res->root_page_id();
                fresh_idx.is_unique = idx.is_unique;
                fresh_idx.is_fulltext = idx.is_fulltext;
                fresh_idx.column_indices = idx.column_indices;
                fresh_idx.column_names = idx.column_names;
                if (auto ar = tmp_db.catalog_->add_index(dump.schema.name, std::move(fresh_idx));
                    !ar) {
                    tmp_db_res->reset();
                    cleanup_tmp();
                    return std::unexpected(ar.error());
                }
            }

            if (auto lr = tmp_db.query_engine_->bulk_load_rows(dump.schema.name, dump.rows); !lr) {
                tmp_db_res->reset();
                cleanup_tmp();
                return std::unexpected(lr.error());
            }
        }

        for (const auto& v : saved_views) {
            if (auto vr = tmp_db.catalog_->create_view(v, true, nullptr); !vr) {
                tmp_db_res->reset();
                cleanup_tmp();
                return std::unexpected(vr.error());
            }
        }
        for (const auto& tr : saved_triggers) {
            if (auto trr = tmp_db.catalog_->create_trigger(tr, nullptr); !trr) {
                tmp_db_res->reset();
                cleanup_tmp();
                return std::unexpected(trr.error());
            }
        }

        if (auto cp = tmp_db.checkpoint(); !cp) {
            tmp_db_res->reset();
            cleanup_tmp();
            return std::unexpected(cp.error());
        }
        // tmp_db destructor cleanly checkpoints, truncates, removes tmp .wal, and closes fd.
    }

    // Close current subsystems, atomically replace db file, and reopen in-place.
    query_engine_.reset();
    stats_catalog_.reset();
    catalog_.reset();
    txn_manager_.reset();
    buffer_pool_.reset();
    wal_manager_.reset();
    disk_manager_.reset();

    std::filesystem::remove(old_wal_path, ec);
    ec.clear();
    std::filesystem::rename(tmp_path, db_path_, ec);
    if (ec) {
        cleanup_tmp();
        return make_error(ErrorCode::IOError, "VACUUM FULL rename failed: " + ec.message());
    }
    std::filesystem::remove(tmp_wal_path, ec);

    auto reopen_dm = storage::DiskManager::open(db_path_, config_.read_only, config_.encryption_key,
                                                config_.mmap_size_bytes);
    if (!reopen_dm) {
        return std::unexpected(reopen_dm.error());
    }
    disk_manager_ = std::move(*reopen_dm);
    wal_manager_ = std::make_unique<transaction::WALManager>(
        disk_manager_.get(), config_.sync_on_commit, config_.group_commit_linger_us);
    buffer_pool_ = std::make_unique<storage::BufferPool>(
        disk_manager_.get(), config_.buffer_pool_size, wal_manager_.get());
    txn_manager_ = std::make_unique<transaction::TransactionManager>(
        buffer_pool_.get(), wal_manager_.get());
    if (auto rr = txn_manager_->recover(); !rr) {
        return std::unexpected(rr.error());
    }
    catalog_ = std::make_unique<query::Catalog>(buffer_pool_.get(), txn_manager_.get());
    if (auto lr = catalog_->load(); !lr) {
        return std::unexpected(lr.error());
    }
    txn_manager_->set_free_pages_callback(
        [bp = buffer_pool_.get(), cat = catalog_.get()](std::span<const PageID> pages) {
            bp->reclaim_pages(pages);
            (void)cat->save(nullptr);
        });
    stats_catalog_ = std::make_unique<query::StatsCatalog>();
    const std::filesystem::path temp_dir =
        config_.temp_dir.empty() ? db_path_.parent_path() : config_.temp_dir;
    query_engine_ = std::make_unique<query::QueryEngine>(
        buffer_pool_.get(), catalog_.get(), txn_manager_.get(), stats_catalog_.get(),
        config_.work_mem_bytes, temp_dir);
    (void)query_engine_->load_stats_from_storage();
    catalog_epoch_.fetch_add(1, std::memory_order_release);

    QueryResult result{};
    result.affected_rows = total_rows;
    result.message = "VACUUM FULL completed (" + std::to_string(dumps.size()) + " tables, " +
                     std::to_string(total_rows) + " live rows)";
    return result;
}

Result<QueryResult> Database::exec_fast_point_lookup_on_session(
    Session& session, const query::CompiledSelectPlan& plan, const Value& bound_key)
{
    std::shared_lock<std::shared_mutex> lock(schema_latch_);
    if (plan.catalog_epoch != catalog_epoch_.load(std::memory_order_acquire)) {
        return make_error(ErrorCode::TxAborted, "Compiled plan invalidated by schema change");
    }
    return query_engine_->exec_fast_point_lookup(plan, bound_key, session.active_txn_);
}

Result<QueryResult> Database::execute_on_session(Session& session, std::string_view sql)
{
    const auto start = std::chrono::steady_clock::now();
    if (auto cached_stmt = session.lookup_parse_cache_locked(sql)) {
        if (auto auth_res = auth::authorize_statement(session.principal(), *cached_stmt);
            !auth_res) {
            return std::unexpected(auth_res.error());
        }
        auto res = execute_statement_on_session(session, *cached_stmt, nullptr);
        if (!res) {
            return std::unexpected(res.error());
        }
        const auto end = std::chrono::steady_clock::now();
        res->elapsed_ms = std::chrono::duration<double, std::milli>(end - start).count();
        return res;
    }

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

    if (stmts->size() == 1 && sql.size() <= 512) {
        auto cached_ptr = std::make_shared<query::Statement>(std::move((*stmts)[0]));
        session.insert_parse_cache_locked(sql, cached_ptr);
        auto res = execute_statement_on_session(session, *cached_ptr, nullptr);
        if (!res) {
            return std::unexpected(res.error());
        }
        const auto end = std::chrono::steady_clock::now();
        res->elapsed_ms = std::chrono::duration<double, std::milli>(end - start).count();
        return res;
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
    const bool is_ddl_stmt =
        std::holds_alternative<query::CreateTableStmt>(stmt) ||
        std::holds_alternative<query::DropTableStmt>(stmt) ||
        std::holds_alternative<query::DropIndexStmt>(stmt) ||
        std::holds_alternative<query::AlterTableStmt>(stmt) ||
        std::holds_alternative<query::CreateIndexStmt>(stmt) ||
        std::holds_alternative<query::CreateViewStmt>(stmt) ||
        std::holds_alternative<query::DropViewStmt>(stmt) ||
        std::holds_alternative<query::CreateTriggerStmt>(stmt) ||
        std::holds_alternative<query::DropTriggerStmt>(stmt);
    const bool is_ddl_or_vacuum =
        is_ddl_stmt ||
        std::holds_alternative<query::VacuumStmt>(stmt) ||
        std::holds_alternative<query::AnalyzeStmt>(stmt) ||
        std::holds_alternative<query::BackupStmt>(stmt) ||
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

    if (const auto* backup_stmt = std::get_if<query::BackupStmt>(&stmt)) {
        if (session.active_txn_ != nullptr) {
            return make_error(ErrorCode::InvalidArgument,
                              "BACKUP TO cannot run inside a transaction");
        }
        exclusive_lk.unlock();
        if (auto br = backup_to(backup_stmt->dest_path); !br) {
            return std::unexpected(br.error());
        }
        QueryResult r{};
        r.message = "Backup written to " + backup_stmt->dest_path;
        return r;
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
        session.close_txn_cursors_locked();
        const bool need_reload_on_abort = session.active_txn_->touched_catalog;
        auto res = txn_manager_->commit(*session.active_txn_);
        session.active_txn_ = nullptr;
        if (!res) {
            if (need_reload_on_abort) {
                (void)catalog_->reload();
                (void)query_engine_->load_stats_from_storage();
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
        session.close_txn_cursors_locked();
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
            (void)query_engine_->load_stats_from_storage();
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

    if (const auto* vac = std::get_if<query::VacuumStmt>(&stmt)) {
        if (vac->full) {
            return vacuum_full_locked(session, *vac);
        }
        return query_engine_->execute_statement(stmt, nullptr, params);
    }

    // Read-only SELECT: if in an explicit txn, run inside it; otherwise take a snapshot.
    const bool is_read_only = std::holds_alternative<query::SelectStmt>(stmt);
    if (session.active_txn_ != nullptr || is_read_only) {
        auto res = query_engine_->execute_statement(stmt, session.active_txn_, params);
        if (res && is_ddl_stmt) {
            catalog_epoch_.fetch_add(1, std::memory_order_acq_rel);
        }
        if (res && std::holds_alternative<query::AnalyzeStmt>(stmt) &&
            session.active_txn_ != nullptr) {
            session.active_txn_->touched_catalog = true;
        }
        return res;
    }

    // Auto-commit implicit transaction for standalone DDL/DML statements.
    auto implicit_txn = txn_manager_->begin(session.isolation_level_);
    if (!implicit_txn) {
        return std::unexpected(implicit_txn.error());
    }
    if (std::holds_alternative<query::AnalyzeStmt>(stmt)) {
        (*implicit_txn)->touched_catalog = true;
    }
    auto res = query_engine_->execute_statement(stmt, *implicit_txn, params);
    if (!res) {
        const bool need_reload = (*implicit_txn)->touched_catalog;
        (void)txn_manager_->abort(**implicit_txn);
        if (need_reload) {
            (void)catalog_->reload();
            (void)query_engine_->load_stats_from_storage();
        }
        return std::unexpected(res.error());
    }
    if (auto c = txn_manager_->commit(**implicit_txn); !c) {
        if (std::holds_alternative<query::AnalyzeStmt>(stmt)) {
            (void)query_engine_->load_stats_from_storage();
        }
        return std::unexpected(c.error());
    }
    if (is_ddl_stmt) {
        catalog_epoch_.fetch_add(1, std::memory_order_acq_rel);
    }
    return res;
}

Result<OpenCursorInfo> Database::open_cursor_on_session(
    Session& session, std::shared_ptr<query::Statement> stmt, const std::vector<Value>* params,
    uint32_t batch_size)
{
    const auto start = std::chrono::steady_clock::now();
    const uint32_t eff_batch = (batch_size == 0) ? 1000u : batch_size;

    const auto* select_stmt = std::get_if<query::SelectStmt>(stmt.get());
    if (select_stmt == nullptr) {
        return make_error(ErrorCode::InvalidArgument,
                          "Streaming cursors only support SELECT statements");
    }
    if (session.open_cursors_.size() >= Session::MAX_OPEN_CURSORS) {
        return make_error(ErrorCode::InvalidArgument,
                          "Maximum open cursors limit (" +
                              std::to_string(Session::MAX_OPEN_CURSORS) + ") exceeded");
    }

    std::shared_lock<std::shared_mutex> shared_lk(schema_latch_);
    const uint64_t epoch = catalog_epoch_.load(std::memory_order_acquire);

    auto built = query_engine_->build_select_executor(*select_stmt, session.active_txn_, params);
    if (!built) {
        return std::unexpected(built.error());
    }

    Session::CursorEntry entry{};
    entry.stmt = std::move(stmt);
    entry.columns = built->plan->output_columns();
    entry.built = std::move(*built);
    entry.catalog_epoch = epoch;
    entry.bound_to_explicit_txn = (session.active_txn_ != nullptr);

    CursorBatch batch{};
    batch.columns = entry.columns;
    batch.used_index = entry.built.used_index;
    batch.rows.reserve(std::min<std::size_t>(eff_batch, 1024));

    while (batch.rows.size() < eff_batch) {
        auto row = entry.built.plan->next();
        if (!row) {
            return std::unexpected(row.error());
        }
        if (!row->has_value()) {
            entry.exhausted = true;
            break;
        }
        batch.rows.push_back(std::move(**row));
    }

    if (!entry.exhausted) {
        auto peek_row = entry.built.plan->next();
        if (!peek_row) {
            return std::unexpected(peek_row.error());
        }
        if (peek_row->has_value()) {
            entry.prefetched_row = std::move(**peek_row);
            batch.has_more = true;
        } else {
            entry.exhausted = true;
            batch.has_more = false;
        }
    }

    const auto end = std::chrono::steady_clock::now();
    batch.elapsed_ms = std::chrono::duration<double, std::milli>(end - start).count();

    OpenCursorInfo info{};
    if (batch.has_more) {
        info.cursor_id = session.next_cursor_id_++;
        session.open_cursors_.emplace(info.cursor_id, std::move(entry));
    } else {
        info.cursor_id = 0; // auto-closed on EOF
    }
    info.initial_batch = std::move(batch);
    return info;
}

Result<CursorBatch> Database::fetch_cursor_on_session(Session& session, uint64_t cursor_id,
                                                      uint32_t batch_size)
{
    const auto start = std::chrono::steady_clock::now();
    const uint32_t eff_batch = (batch_size == 0) ? 1000u : batch_size;

    auto it = session.open_cursors_.find(cursor_id);
    if (it == session.open_cursors_.end()) {
        return make_error(ErrorCode::InvalidArgument,
                          "Unknown or closed cursor id: " + std::to_string(cursor_id));
    }

    std::shared_lock<std::shared_mutex> shared_lk(schema_latch_);
    const uint64_t cur_epoch = catalog_epoch_.load(std::memory_order_acquire);
    if (it->second.catalog_epoch != cur_epoch) {
        session.open_cursors_.erase(it);
        return make_error(ErrorCode::TxAborted,
                          "Cursor invalidated by concurrent schema change");
    }

    CursorBatch batch{};
    batch.columns = it->second.columns;
    batch.used_index = it->second.built.used_index;
    batch.rows.reserve(std::min<std::size_t>(eff_batch, 1024));

    if (it->second.prefetched_row.has_value() && batch.rows.size() < eff_batch) {
        batch.rows.push_back(std::move(*it->second.prefetched_row));
        it->second.prefetched_row.reset();
    }

    while (batch.rows.size() < eff_batch && !it->second.exhausted) {
        auto row = it->second.built.plan->next();
        if (!row) {
            session.open_cursors_.erase(it);
            return std::unexpected(row.error());
        }
        if (!row->has_value()) {
            it->second.exhausted = true;
            break;
        }
        batch.rows.push_back(std::move(**row));
    }

    if (!it->second.exhausted) {
        auto peek_row = it->second.built.plan->next();
        if (!peek_row) {
            session.open_cursors_.erase(it);
            return std::unexpected(peek_row.error());
        }
        if (peek_row->has_value()) {
            it->second.prefetched_row = std::move(**peek_row);
            batch.has_more = true;
        } else {
            it->second.exhausted = true;
            batch.has_more = false;
        }
    }

    if (!batch.has_more) {
        session.open_cursors_.erase(it);
    }

    const auto end = std::chrono::steady_clock::now();
    batch.elapsed_ms = std::chrono::duration<double, std::milli>(end - start).count();
    return batch;
}

Result<void> Database::close_cursor_on_session(Session& session, uint64_t cursor_id)
{
    if (cursor_id == 0) {
        return {};
    }
    session.open_cursors_.erase(cursor_id);
    return {};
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

Result<void> Database::backup_to(const std::filesystem::path& dest_path)
{
    if (dest_path.empty()) {
        return make_error(ErrorCode::InvalidArgument, "Backup destination path cannot be empty");
    }
    std::error_code ec;
    const auto src_canon = std::filesystem::weakly_canonical(db_path_, ec);
    const auto dst_canon = std::filesystem::weakly_canonical(dest_path, ec);
    if (!src_canon.empty() && !dst_canon.empty() && src_canon == dst_canon) {
        return make_error(ErrorCode::InvalidArgument,
                          "Backup destination cannot be the active database file");
    }

    std::unique_lock<std::shared_mutex> lock(schema_latch_);
    if (auto ck = txn_manager_->checkpoint(); !ck) {
        return std::unexpected(ck.error());
    }
    if (auto fl = buffer_pool_->flush_all(); !fl) {
        return std::unexpected(fl.error());
    }
    if (auto wf = wal_manager_->flush_all(); !wf) {
        return std::unexpected(wf.error());
    }

    if (dest_path.has_parent_path()) {
        std::filesystem::create_directories(dest_path.parent_path(), ec);
    }

    const std::filesystem::path tmp_path = dest_path.string() + ".tmp";
    std::filesystem::remove(tmp_path, ec);
    ec.clear();
    std::filesystem::copy_file(db_path_, tmp_path,
                               std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
        std::filesystem::remove(tmp_path, ec);
        return make_error(ErrorCode::IOError, "Failed to copy database file for backup: " + ec.message());
    }

#if !defined(_WIN32)
    if (const int fd = ::open(tmp_path.c_str(), O_RDONLY); fd >= 0) {
        (void)::fsync(fd);
        ::close(fd);
    }
#endif

    ec.clear();
    std::filesystem::rename(tmp_path, dest_path, ec);
    if (ec) {
        std::error_code rm_ec;
        std::filesystem::remove(tmp_path, rm_ec);
        return make_error(ErrorCode::IOError, "Failed to finalize backup file: " + ec.message());
    }

    std::error_code wal_ec;
    std::filesystem::remove(std::filesystem::path(dest_path.string() + ".wal"), wal_ec);
    return {};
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

} // namespace tdb
