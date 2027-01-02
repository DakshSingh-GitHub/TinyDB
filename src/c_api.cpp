#include "tdb/c_api.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <variant>

#include "tdb/common/status.hpp"
#include "tdb/common/types.hpp"
#include "tdb/database.hpp"

struct tdb_handle {
    std::shared_ptr<tdb::Database> db;
};

struct tdb_session {
    std::shared_ptr<tdb::Database> db;
    std::unique_ptr<tdb::Session> session;
};

struct tdb_cursor {
    std::shared_ptr<tdb::Database> db;
    tdb::Session* session{nullptr};
    uint64_t cursor_id{0};
    std::vector<std::string> columns;
    std::vector<tdb::Tuple> pending_rows;
    std::size_t pending_pos{0};
    bool backend_has_more{false};
    bool used_index{false};
    double open_elapsed_ms{0.0};
    bool closed{false};
};

namespace {

static_assert(sizeof(void*) == 8 && sizeof(size_t) == 8,
              "TDB C ABI layout assertions assume 64-bit pointers and size_t");

static_assert(sizeof(tdb_cell_t) == 40, "Unexpected sizeof(tdb_cell_t)");
static_assert(alignof(tdb_cell_t) == 8, "Unexpected alignof(tdb_cell_t)");
static_assert(offsetof(tdb_cell_t, int_val) == 0, "Unexpected offsetof(int_val)");
static_assert(offsetof(tdb_cell_t, double_val) == 8, "Unexpected offsetof(double_val)");
static_assert(offsetof(tdb_cell_t, str_val) == 16, "Unexpected offsetof(str_val)");
static_assert(offsetof(tdb_cell_t, str_len) == 24, "Unexpected offsetof(str_len)");
static_assert(offsetof(tdb_cell_t, type) == 32, "Unexpected offsetof(type)");
static_assert(offsetof(tdb_cell_t, bool_val) == 33, "Unexpected offsetof(bool_val)");
static_assert(offsetof(tdb_cell_t, _pad) == 34, "Unexpected offsetof(_pad)");

static_assert(sizeof(tdb_result_t) == 72, "Unexpected sizeof(tdb_result_t)");
static_assert(alignof(tdb_result_t) == 8, "Unexpected alignof(tdb_result_t)");
static_assert(offsetof(tdb_result_t, message) == 0, "Unexpected offsetof(message)");
static_assert(offsetof(tdb_result_t, columns) == 8, "Unexpected offsetof(columns)");
static_assert(offsetof(tdb_result_t, cells) == 16, "Unexpected offsetof(cells)");
static_assert(offsetof(tdb_result_t, affected_rows) == 24, "Unexpected offsetof(affected_rows)");
static_assert(offsetof(tdb_result_t, elapsed_ms) == 32, "Unexpected offsetof(elapsed_ms)");
static_assert(offsetof(tdb_result_t, num_cols) == 40, "Unexpected offsetof(num_cols)");
static_assert(offsetof(tdb_result_t, num_rows) == 48, "Unexpected offsetof(num_rows)");
static_assert(offsetof(tdb_result_t, ok) == 56, "Unexpected offsetof(ok)");
static_assert(offsetof(tdb_result_t, error_code) == 60, "Unexpected offsetof(error_code)");
static_assert(offsetof(tdb_result_t, used_index) == 64, "Unexpected offsetof(used_index)");
static_assert(offsetof(tdb_result_t, _pad) == 65, "Unexpected offsetof(_pad)");

static_assert(static_cast<uint8_t>(tdb::DataType::NULL_TYPE) == TDB_TYPE_NULL);
static_assert(static_cast<uint8_t>(tdb::DataType::INT64) == TDB_TYPE_INT64);
static_assert(static_cast<uint8_t>(tdb::DataType::DOUBLE) == TDB_TYPE_DOUBLE);
static_assert(static_cast<uint8_t>(tdb::DataType::VARCHAR) == TDB_TYPE_VARCHAR);
static_assert(static_cast<uint8_t>(tdb::DataType::BOOL) == TDB_TYPE_BOOL);
static_assert(static_cast<uint8_t>(tdb::DataType::BLOB) == TDB_TYPE_BLOB);
static_assert(static_cast<uint8_t>(tdb::DataType::TIMESTAMP) == TDB_TYPE_TIMESTAMP);
static_assert(static_cast<uint8_t>(tdb::DataType::DATE) == TDB_TYPE_DATE);
static_assert(static_cast<uint8_t>(tdb::DataType::JSON) == TDB_TYPE_JSON);
static_assert(static_cast<uint8_t>(tdb::DataType::NUMERIC) == TDB_TYPE_NUMERIC);
static_assert(static_cast<uint8_t>(tdb::DataType::UUID) == TDB_TYPE_UUID);

static_assert(static_cast<int32_t>(tdb::ErrorCode::IOError) == TDB_ERR_IO);
static_assert(static_cast<int32_t>(tdb::ErrorCode::CorruptPage) == TDB_ERR_CORRUPT_PAGE);
static_assert(static_cast<int32_t>(tdb::ErrorCode::OutOfMemory) == TDB_ERR_OUT_OF_MEMORY);
static_assert(static_cast<int32_t>(tdb::ErrorCode::KeyNotFound) == TDB_ERR_KEY_NOT_FOUND);
static_assert(static_cast<int32_t>(tdb::ErrorCode::DuplicateKey) == TDB_ERR_DUPLICATE_KEY);
static_assert(static_cast<int32_t>(tdb::ErrorCode::SyntaxError) == TDB_ERR_SYNTAX);
static_assert(static_cast<int32_t>(tdb::ErrorCode::SemanticError) == TDB_ERR_SEMANTIC);
static_assert(static_cast<int32_t>(tdb::ErrorCode::ConstraintViolation) ==
              TDB_ERR_CONSTRAINT_VIOLATION);
static_assert(static_cast<int32_t>(tdb::ErrorCode::TxAborted) == TDB_ERR_TX_ABORTED);
static_assert(static_cast<int32_t>(tdb::ErrorCode::Deadlock) == TDB_ERR_DEADLOCK);
static_assert(static_cast<int32_t>(tdb::ErrorCode::SerializationFailure) ==
              TDB_ERR_SERIALIZATION_FAILURE);
static_assert(static_cast<int32_t>(tdb::ErrorCode::InvalidArgument) ==
              TDB_ERR_INVALID_ARGUMENT);
static_assert(static_cast<int32_t>(tdb::ErrorCode::PermissionDenied) ==
              TDB_ERR_PERMISSION_DENIED);

char* dup_string(std::string_view sv) noexcept
{
    if (sv.size() == std::numeric_limits<size_t>::max()) {
        return nullptr;
    }
    auto* buf = static_cast<char*>(std::malloc(sv.size() + 1));
    if (buf == nullptr) {
        return nullptr;
    }
    if (!sv.empty()) {
        std::memcpy(buf, sv.data(), sv.size());
    }
    buf[sv.size()] = '\0';
    return buf;
}

void write_out_err(char** out_err, std::string_view msg) noexcept
{
    if (out_err != nullptr) {
        *out_err = dup_string(msg);
    }
}

int32_t encode_status_error(tdb::ErrorCode code) noexcept
{
    return static_cast<int32_t>(code) + 1;
}

tdb_result_t* make_error_result(int32_t error_code, std::string_view message) noexcept
{
    auto* res = static_cast<tdb_result_t*>(std::calloc(1, sizeof(tdb_result_t)));
    if (res == nullptr) {
        return nullptr;
    }
    res->ok = 0;
    res->error_code = error_code;
    res->message = dup_string(message);
    return res;
}

tdb_result_t* marshal_query_result(const tdb::Result<tdb::QueryResult>& exec_res)
{
    if (!exec_res) {
        return make_error_result(static_cast<int32_t>(exec_res.error().code),
                                 exec_res.error().message);
    }

    const auto& qr = *exec_res;
    auto* out = static_cast<tdb_result_t*>(std::calloc(1, sizeof(tdb_result_t)));
    if (out == nullptr) {
        return nullptr;
    }

    // RAII guard ensures partial allocations are freed if an error occurs mid-copy.
    struct ResultGuard {
        tdb_result_t* ptr{nullptr};
        ~ResultGuard()
        {
            if (ptr != nullptr) {
                tdb_free_result(ptr);
            }
        }
    } guard{out};

    out->ok = 1;
    out->error_code = 0;
    out->affected_rows = qr.affected_rows;
    out->elapsed_ms = qr.elapsed_ms;
    out->used_index = qr.used_index ? 1u : 0u;
    out->num_cols = qr.columns.size();
    out->num_rows = qr.rows.size();

    out->message = dup_string(qr.message);
    if (out->message == nullptr) {
        return make_error_result(TDB_ERR_OUT_OF_MEMORY,
                                 "Failed to allocate result message");
    }

    if (out->num_cols > 0) {
        out->columns = static_cast<const char**>(std::calloc(out->num_cols, sizeof(char*)));
        if (out->columns == nullptr) {
            return make_error_result(TDB_ERR_OUT_OF_MEMORY,
                                     "Failed to allocate columns array");
        }
        for (size_t c = 0; c < out->num_cols; ++c) {
            out->columns[c] = dup_string(qr.columns[c]);
            if (out->columns[c] == nullptr) {
                return make_error_result(TDB_ERR_OUT_OF_MEMORY,
                                         "Failed to allocate column name");
            }
        }
    }

    if (out->num_rows > 0 && out->num_cols > 0) {
        if (out->num_rows > std::numeric_limits<size_t>::max() / out->num_cols) {
            return make_error_result(TDB_ERR_OUT_OF_MEMORY,
                                     "Result cell count overflow");
        }
        const size_t total_cells = out->num_rows * out->num_cols;
        out->cells = static_cast<tdb_cell_t*>(
            std::calloc(total_cells, sizeof(tdb_cell_t)));
        if (out->cells == nullptr) {
            return make_error_result(TDB_ERR_OUT_OF_MEMORY,
                                     "Failed to allocate result cells");
        }

        for (size_t r = 0; r < out->num_rows; ++r) {
            const auto& row = qr.rows[r];
            for (size_t c = 0; c < out->num_cols; ++c) {
                tdb_cell_t& cell = out->cells[r * out->num_cols + c];
                if (c >= row.size()) {
                    cell.type = TDB_TYPE_NULL;
                    continue;
                }
                const tdb::Value& val = row[c];
                if (std::holds_alternative<std::monostate>(val)) {
                    cell.type = TDB_TYPE_NULL;
                } else if (const auto* iv = std::get_if<int64_t>(&val)) {
                    cell.type = TDB_TYPE_INT64;
                    cell.int_val = *iv;
                } else if (const auto* dv = std::get_if<double>(&val)) {
                    cell.type = TDB_TYPE_DOUBLE;
                    cell.double_val = *dv;
                } else if (const auto* sv = std::get_if<std::string>(&val)) {
                    cell.type = TDB_TYPE_VARCHAR;
                    cell.str_len = sv->size();
                    cell.str_val = dup_string(*sv);
                    if (cell.str_val == nullptr) {
                        return make_error_result(TDB_ERR_OUT_OF_MEMORY,
                                                 "Failed to allocate string cell");
                    }
                } else if (const auto* bv = std::get_if<bool>(&val)) {
                    cell.type = TDB_TYPE_BOOL;
                    cell.bool_val = *bv ? 1u : 0u;
                } else if (const auto* bl = std::get_if<tdb::BlobValue>(&val)) {
                    cell.type = TDB_TYPE_BLOB;
                    cell.str_len = bl->data.size();
                    std::string_view blob_sv(reinterpret_cast<const char*>(bl->data.data()),
                                             bl->data.size());
                    cell.str_val = dup_string(blob_sv);
                    if (cell.str_val == nullptr) {
                        return make_error_result(TDB_ERR_OUT_OF_MEMORY,
                                                 "Failed to allocate blob cell");
                    }
                } else if (const auto* ts = std::get_if<tdb::TimestampValue>(&val)) {
                    cell.type = TDB_TYPE_TIMESTAMP;
                    cell.int_val = ts->micros_since_epoch;
                } else if (const auto* dt = std::get_if<tdb::DateValue>(&val)) {
                    cell.type = TDB_TYPE_DATE;
                    cell.int_val = static_cast<int64_t>(dt->days_since_epoch);
                } else if (const auto* jv = std::get_if<tdb::JsonValue>(&val)) {
                    cell.type = TDB_TYPE_JSON;
                    cell.str_len = jv->json.size();
                    cell.str_val = dup_string(jv->json);
                    if (cell.str_val == nullptr) {
                        return make_error_result(TDB_ERR_OUT_OF_MEMORY,
                                                 "Failed to allocate json cell");
                    }
                } else if (const auto* nv = std::get_if<tdb::NumericValue>(&val)) {
                    cell.type = TDB_TYPE_NUMERIC;
                    const std::string ns = tdb::format_numeric(*nv);
                    cell.str_len = ns.size();
                    cell.str_val = dup_string(ns);
                    if (cell.str_val == nullptr) {
                        return make_error_result(TDB_ERR_OUT_OF_MEMORY,
                                                 "Failed to allocate numeric cell");
                    }
                } else if (const auto* uv = std::get_if<tdb::UuidValue>(&val)) {
                    cell.type = TDB_TYPE_UUID;
                    const std::string us = tdb::format_uuid(*uv);
                    cell.str_len = us.size();
                    cell.str_val = dup_string(us);
                    if (cell.str_val == nullptr) {
                        return make_error_result(TDB_ERR_OUT_OF_MEMORY,
                                                 "Failed to allocate uuid cell");
                    }
                } else {
                    cell.type = TDB_TYPE_NULL;
                }
            }
        }
    }

    guard.ptr = nullptr;
    return out;
}

tdb::Result<std::vector<tdb::Value>> marshal_cells_to_values(const tdb_cell_t* params,
                                                                   size_t num_params)
{
    std::vector<tdb::Value> bound;
    bound.reserve(num_params);
    for (size_t i = 0; i < num_params; ++i) {
        const tdb_cell_t& cell = params[i];
        switch (cell.type) {
        case TDB_TYPE_NULL:
            bound.emplace_back(std::monostate{});
            break;
        case TDB_TYPE_INT64:
            bound.emplace_back(cell.int_val);
            break;
        case TDB_TYPE_DOUBLE:
            bound.emplace_back(cell.double_val);
            break;
        case TDB_TYPE_VARCHAR:
            if (cell.str_len > 0 && cell.str_val == nullptr) {
                return tdb::make_error(tdb::ErrorCode::InvalidArgument,
                                          "VARCHAR param has NULL str_val with non-zero length");
            }
            bound.emplace_back(std::string(cell.str_val ? cell.str_val : "", cell.str_len));
            break;
        case TDB_TYPE_BOOL:
            bound.emplace_back(cell.bool_val != 0u);
            break;
        case TDB_TYPE_BLOB: {
            if (cell.str_len > 0 && cell.str_val == nullptr) {
                return tdb::make_error(tdb::ErrorCode::InvalidArgument,
                                          "BLOB param has NULL str_val with non-zero length");
            }
            tdb::BlobValue b;
            if (cell.str_len > 0) {
                const auto* raw = reinterpret_cast<const uint8_t*>(cell.str_val);
                b.data.assign(raw, raw + cell.str_len);
            }
            bound.emplace_back(std::move(b));
            break;
        }
        case TDB_TYPE_TIMESTAMP:
            bound.emplace_back(tdb::TimestampValue{cell.int_val});
            break;
        case TDB_TYPE_DATE:
            bound.emplace_back(tdb::DateValue{static_cast<int32_t>(cell.int_val)});
            break;
        case TDB_TYPE_JSON: {
            if (cell.str_len > 0 && cell.str_val == nullptr) {
                return tdb::make_error(tdb::ErrorCode::InvalidArgument,
                                          "JSON param has NULL str_val with non-zero length");
            }
            std::string j(cell.str_val ? cell.str_val : "", cell.str_len);
            if (!tdb::is_valid_json(j)) {
                return tdb::make_error(tdb::ErrorCode::InvalidArgument,
                                          "Invalid JSON parameter value");
            }
            bound.emplace_back(tdb::JsonValue{std::move(j)});
            break;
        }
        case TDB_TYPE_NUMERIC: {
            if (cell.str_len > 0 && cell.str_val == nullptr) {
                return tdb::make_error(tdb::ErrorCode::InvalidArgument,
                                          "NUMERIC param has NULL str_val with non-zero length");
            }
            std::string ns(cell.str_val ? cell.str_val : "", cell.str_len);
            auto parsed = tdb::parse_numeric(ns);
            if (!parsed.has_value()) {
                return tdb::make_error(tdb::ErrorCode::InvalidArgument,
                                          "Invalid NUMERIC parameter value: " + ns);
            }
            bound.emplace_back(*parsed);
            break;
        }
        case TDB_TYPE_UUID: {
            if (cell.str_len > 0 && cell.str_val == nullptr) {
                return tdb::make_error(tdb::ErrorCode::InvalidArgument,
                                          "UUID param has NULL str_val with non-zero length");
            }
            std::string us(cell.str_val ? cell.str_val : "", cell.str_len);
            auto parsed = tdb::parse_uuid(us);
            if (!parsed.has_value()) {
                return tdb::make_error(tdb::ErrorCode::InvalidArgument,
                                          "Invalid UUID parameter value: " + us);
            }
            bound.emplace_back(*parsed);
            break;
        }
        default:
            return tdb::make_error(tdb::ErrorCode::InvalidArgument,
                                      "Unknown parameter DataType tag");
        }
    }
    return bound;
}

} // namespace

extern "C" {

uint32_t tdb_abi_version(void)
{
    return TDB_ABI_VERSION;
}

int32_t tdb_open(const char* db_path, tdb_handle_t** out_handle, char** out_err)
{
    return tdb_open_encrypted(db_path, nullptr, out_handle, out_err);
}

int32_t tdb_open_encrypted(const char* db_path,
                              const char* encryption_key,
                              tdb_handle_t** out_handle,
                              char** out_err)
{
    try {
        if (out_err != nullptr) {
            *out_err = nullptr;
        }
        if (out_handle == nullptr) {
            write_out_err(out_err, "out_handle must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }
        *out_handle = nullptr;

        if (db_path == nullptr || db_path[0] == '\0') {
            write_out_err(out_err, "db_path must not be NULL or empty");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }

        tdb::Config cfg{};
        if (encryption_key != nullptr && encryption_key[0] != '\0') {
            cfg.encryption_key = encryption_key;
        }

        auto db_res = tdb::Database::open(std::filesystem::path(db_path), std::move(cfg));
        if (!db_res) {
            write_out_err(out_err, db_res.error().message);
            return encode_status_error(db_res.error().code);
        }

        auto handle = std::make_unique<tdb_handle>();
        handle->db = std::shared_ptr<tdb::Database>(std::move(*db_res));
        *out_handle = handle.release();
        return 0;
    } catch (const std::bad_alloc&) {
        write_out_err(out_err, "Out of memory opening TDB database");
        return encode_status_error(tdb::ErrorCode::OutOfMemory);
    } catch (const std::exception& e) {
        write_out_err(out_err, e.what());
        return encode_status_error(tdb::ErrorCode::IOError);
    } catch (...) {
        write_out_err(out_err, "Unknown native exception in tdb_open_encrypted");
        return encode_status_error(tdb::ErrorCode::IOError);
    }
}

tdb_result_t* tdb_exec(tdb_handle_t* handle, const char* sql)
{
    try {
        if (handle == nullptr || handle->db == nullptr) {
            return make_error_result(TDB_ERR_INVALID_ARGUMENT,
                                     "handle must not be NULL");
        }
        if (sql == nullptr) {
            return make_error_result(TDB_ERR_INVALID_ARGUMENT,
                                     "sql must not be NULL");
        }

        return marshal_query_result(handle->db->execute(std::string_view(sql)));
    } catch (const std::bad_alloc&) {
        return make_error_result(TDB_ERR_OUT_OF_MEMORY,
                                 "Out of memory executing SQL statement");
    } catch (const std::exception& e) {
        return make_error_result(TDB_ERR_IO, e.what());
    } catch (...) {
        return make_error_result(TDB_ERR_IO,
                                 "Unknown native exception in tdb_exec");
    }
}

int32_t tdb_checkpoint(tdb_handle_t* handle, char** out_err)
{
    try {
        if (out_err != nullptr) {
            *out_err = nullptr;
        }
        if (handle == nullptr || handle->db == nullptr) {
            write_out_err(out_err, "handle must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }

        auto res = handle->db->checkpoint();
        if (!res) {
            write_out_err(out_err, res.error().message);
            return encode_status_error(res.error().code);
        }
        return 0;
    } catch (const std::bad_alloc&) {
        write_out_err(out_err, "Out of memory during checkpoint");
        return encode_status_error(tdb::ErrorCode::OutOfMemory);
    } catch (const std::exception& e) {
        write_out_err(out_err, e.what());
        return encode_status_error(tdb::ErrorCode::IOError);
    } catch (...) {
        write_out_err(out_err, "Unknown native exception in tdb_checkpoint");
        return encode_status_error(tdb::ErrorCode::IOError);
    }
}

uint8_t tdb_in_transaction(tdb_handle_t* handle)
{
    try {
        if (handle == nullptr || handle->db == nullptr) {
            return 0u;
        }
        return handle->db->in_transaction() ? 1u : 0u;
    } catch (...) {
        return 0u;
    }
}

void tdb_free_result(tdb_result_t* result)
{
    try {
        if (result == nullptr) {
            return;
        }
        if (result->message != nullptr) {
            std::free(const_cast<char*>(result->message));
        }
        if (result->columns != nullptr) {
            for (size_t c = 0; c < result->num_cols; ++c) {
                if (result->columns[c] != nullptr) {
                    std::free(const_cast<char*>(result->columns[c]));
                }
            }
            std::free(const_cast<char**>(result->columns));
        }
        if (result->cells != nullptr) {
            const size_t total_cells = result->num_rows * result->num_cols;
            for (size_t i = 0; i < total_cells; ++i) {
                if (result->cells[i].str_val != nullptr) {
                    std::free(const_cast<char*>(result->cells[i].str_val));
                }
            }
            std::free(result->cells);
        }
        std::free(result);
    } catch (...) {
        // Never allow exceptions to unwind across the C ABI boundary.
    }
}

void tdb_free_string(char* str)
{
    try {
        if (str != nullptr) {
            std::free(str);
        }
    } catch (...) {
        // Never allow exceptions to unwind across the C ABI boundary.
    }
}

void tdb_close(tdb_handle_t* handle)
{
    try {
        delete handle;
    } catch (...) {
        // Never allow exceptions to unwind across the C ABI boundary.
    }
}

int32_t tdb_session_open(tdb_handle_t* handle,
                            tdb_session_t** out_session,
                            char** out_err)
{
    try {
        if (out_err != nullptr) {
            *out_err = nullptr;
        }
        if (out_session == nullptr) {
            write_out_err(out_err, "out_session must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }
        *out_session = nullptr;

        if (handle == nullptr || handle->db == nullptr) {
            write_out_err(out_err, "handle must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }

        auto session_obj = handle->db->create_session();
        if (session_obj == nullptr) {
            write_out_err(out_err, "Failed to create TDB session");
            return encode_status_error(tdb::ErrorCode::OutOfMemory);
        }

        auto wrapper = std::make_unique<tdb_session>();
        wrapper->db = handle->db;
        wrapper->session = std::move(session_obj);
        *out_session = wrapper.release();
        return 0;
    } catch (const std::bad_alloc&) {
        write_out_err(out_err, "Out of memory opening TDB session");
        return encode_status_error(tdb::ErrorCode::OutOfMemory);
    } catch (const std::exception& e) {
        write_out_err(out_err, e.what());
        return encode_status_error(tdb::ErrorCode::IOError);
    } catch (...) {
        write_out_err(out_err, "Unknown native exception in tdb_session_open");
        return encode_status_error(tdb::ErrorCode::IOError);
    }
}

tdb_result_t* tdb_session_exec(tdb_session_t* session, const char* sql)
{
    try {
        if (session == nullptr || session->session == nullptr) {
            return make_error_result(TDB_ERR_INVALID_ARGUMENT,
                                     "session must not be NULL");
        }
        if (sql == nullptr) {
            return make_error_result(TDB_ERR_INVALID_ARGUMENT,
                                     "sql must not be NULL");
        }
        return marshal_query_result(session->session->execute(std::string_view(sql)));
    } catch (const std::bad_alloc&) {
        return make_error_result(TDB_ERR_OUT_OF_MEMORY,
                                 "Out of memory executing SQL statement");
    } catch (const std::exception& e) {
        return make_error_result(TDB_ERR_IO, e.what());
    } catch (...) {
        return make_error_result(TDB_ERR_IO,
                                 "Unknown native exception in tdb_session_exec");
    }
}

uint8_t tdb_session_in_transaction(tdb_session_t* session)
{
    try {
        if (session == nullptr || session->session == nullptr) {
            return 0u;
        }
        return session->session->in_transaction() ? 1u : 0u;
    } catch (...) {
        return 0u;
    }
}

int32_t tdb_session_prepare(tdb_session_t* session,
                               const char* sql,
                               uint64_t* out_stmt_id,
                               uint32_t* out_param_count,
                               char** out_err)
{
    try {
        if (out_err != nullptr) {
            *out_err = nullptr;
        }
        if (out_stmt_id != nullptr) {
            *out_stmt_id = 0;
        }
        if (out_param_count != nullptr) {
            *out_param_count = 0;
        }
        if (session == nullptr || session->session == nullptr) {
            write_out_err(out_err, "session must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }
        if (sql == nullptr || out_stmt_id == nullptr) {
            write_out_err(out_err, "sql and out_stmt_id must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }
        auto res = session->session->prepare(std::string_view(sql));
        if (!res) {
            write_out_err(out_err, res.error().message);
            return encode_status_error(res.error().code);
        }
        *out_stmt_id = res->id;
        if (out_param_count != nullptr) {
            *out_param_count = res->param_count;
        }
        return 0;
    } catch (const std::bad_alloc&) {
        write_out_err(out_err, "Out of memory preparing SQL statement");
        return encode_status_error(tdb::ErrorCode::OutOfMemory);
    } catch (const std::exception& e) {
        write_out_err(out_err, e.what());
        return encode_status_error(tdb::ErrorCode::IOError);
    } catch (...) {
        write_out_err(out_err, "Unknown native exception in tdb_session_prepare");
        return encode_status_error(tdb::ErrorCode::IOError);
    }
}

tdb_result_t* tdb_session_exec_prepared(tdb_session_t* session,
                                              uint64_t stmt_id,
                                              const tdb_cell_t* params,
                                              size_t num_params)
{
    try {
        if (session == nullptr || session->session == nullptr) {
            return make_error_result(TDB_ERR_INVALID_ARGUMENT,
                                     "session must not be NULL");
        }
        if (num_params > 0 && params == nullptr) {
            return make_error_result(TDB_ERR_INVALID_ARGUMENT,
                                     "params must not be NULL when num_params > 0");
        }
        std::vector<tdb::Value> bound;
        bound.reserve(num_params);
        for (size_t i = 0; i < num_params; ++i) {
            const tdb_cell_t& cell = params[i];
            switch (cell.type) {
            case TDB_TYPE_NULL:
                bound.emplace_back(std::monostate{});
                break;
            case TDB_TYPE_INT64:
                bound.emplace_back(cell.int_val);
                break;
            case TDB_TYPE_DOUBLE:
                bound.emplace_back(cell.double_val);
                break;
            case TDB_TYPE_VARCHAR:
                if (cell.str_len > 0 && cell.str_val == nullptr) {
                    return make_error_result(TDB_ERR_INVALID_ARGUMENT,
                                             "VARCHAR param has NULL str_val with non-zero length");
                }
                bound.emplace_back(std::string(cell.str_val ? cell.str_val : "", cell.str_len));
                break;
            case TDB_TYPE_BOOL:
                bound.emplace_back(cell.bool_val != 0u);
                break;
            case TDB_TYPE_BLOB: {
                if (cell.str_len > 0 && cell.str_val == nullptr) {
                    return make_error_result(TDB_ERR_INVALID_ARGUMENT,
                                             "BLOB param has NULL str_val with non-zero length");
                }
                tdb::BlobValue b;
                if (cell.str_len > 0) {
                    const auto* raw = reinterpret_cast<const uint8_t*>(cell.str_val);
                    b.data.assign(raw, raw + cell.str_len);
                }
                bound.emplace_back(std::move(b));
                break;
            }
            case TDB_TYPE_TIMESTAMP:
                bound.emplace_back(tdb::TimestampValue{cell.int_val});
                break;
            case TDB_TYPE_DATE:
                bound.emplace_back(tdb::DateValue{static_cast<int32_t>(cell.int_val)});
                break;
            case TDB_TYPE_JSON: {
                if (cell.str_len > 0 && cell.str_val == nullptr) {
                    return make_error_result(TDB_ERR_INVALID_ARGUMENT,
                                             "JSON param has NULL str_val with non-zero length");
                }
                std::string j(cell.str_val ? cell.str_val : "", cell.str_len);
                if (!tdb::is_valid_json(j)) {
                    return make_error_result(TDB_ERR_INVALID_ARGUMENT,
                                             "Invalid JSON parameter value");
                }
                bound.emplace_back(tdb::JsonValue{std::move(j)});
                break;
            }
            case TDB_TYPE_NUMERIC: {
                if (cell.str_len > 0 && cell.str_val == nullptr) {
                    return make_error_result(TDB_ERR_INVALID_ARGUMENT,
                                             "NUMERIC param has NULL str_val with non-zero length");
                }
                std::string ns(cell.str_val ? cell.str_val : "", cell.str_len);
                auto parsed = tdb::parse_numeric(ns);
                if (!parsed.has_value()) {
                    return make_error_result(TDB_ERR_INVALID_ARGUMENT,
                                             "Invalid NUMERIC parameter value: " + ns);
                }
                bound.emplace_back(*parsed);
                break;
            }
            case TDB_TYPE_UUID: {
                if (cell.str_len > 0 && cell.str_val == nullptr) {
                    return make_error_result(TDB_ERR_INVALID_ARGUMENT,
                                             "UUID param has NULL str_val with non-zero length");
                }
                std::string us(cell.str_val ? cell.str_val : "", cell.str_len);
                auto parsed = tdb::parse_uuid(us);
                if (!parsed.has_value()) {
                    return make_error_result(TDB_ERR_INVALID_ARGUMENT,
                                             "Invalid UUID parameter value: " + us);
                }
                bound.emplace_back(*parsed);
                break;
            }
            default:
                return make_error_result(TDB_ERR_INVALID_ARGUMENT,
                                         "Unknown parameter DataType tag");
            }
        }
        return marshal_query_result(session->session->execute_prepared(stmt_id, bound));
    } catch (const std::bad_alloc&) {
        return make_error_result(TDB_ERR_OUT_OF_MEMORY,
                                 "Out of memory executing prepared statement");
    } catch (const std::exception& e) {
        return make_error_result(TDB_ERR_IO, e.what());
    } catch (...) {
        return make_error_result(TDB_ERR_IO,
                                 "Unknown native exception in tdb_session_exec_prepared");
    }
}

int32_t tdb_session_close_prepared(tdb_session_t* session,
                                      uint64_t stmt_id,
                                      char** out_err)
{
    try {
        if (out_err != nullptr) {
            *out_err = nullptr;
        }
        if (session == nullptr || session->session == nullptr) {
            write_out_err(out_err, "session must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }
        auto res = session->session->close_prepared(stmt_id);
        if (!res) {
            write_out_err(out_err, res.error().message);
            return encode_status_error(res.error().code);
        }
        return 0;
    } catch (const std::exception& e) {
        write_out_err(out_err, e.what());
        return encode_status_error(tdb::ErrorCode::IOError);
    } catch (...) {
        write_out_err(out_err, "Unknown native exception in tdb_session_close_prepared");
        return encode_status_error(tdb::ErrorCode::IOError);
    }
}

int32_t tdb_cursor_open(tdb_session_t* session,
                           const char* sql,
                           tdb_cursor_t** out_cursor,
                           char** out_err)
{
    try {
        if (out_err != nullptr) {
            *out_err = nullptr;
        }
        if (out_cursor == nullptr) {
            write_out_err(out_err, "out_cursor must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }
        *out_cursor = nullptr;
        if (session == nullptr || session->session == nullptr || session->db == nullptr) {
            write_out_err(out_err, "session must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }
        if (sql == nullptr) {
            write_out_err(out_err, "sql must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }

        auto opened = session->session->open_cursor(std::string_view(sql), 1000u);
        if (!opened) {
            write_out_err(out_err, opened.error().message);
            return encode_status_error(opened.error().code);
        }

        auto cur = std::make_unique<tdb_cursor>();
        cur->db = session->db;
        cur->session = session->session.get();
        cur->cursor_id = opened->cursor_id;
        cur->columns = std::move(opened->initial_batch.columns);
        cur->pending_rows = std::move(opened->initial_batch.rows);
        cur->pending_pos = 0;
        cur->backend_has_more = opened->initial_batch.has_more;
        cur->used_index = opened->initial_batch.used_index;
        cur->open_elapsed_ms = opened->initial_batch.elapsed_ms;
        *out_cursor = cur.release();
        return 0;
    } catch (const std::bad_alloc&) {
        write_out_err(out_err, "Out of memory opening cursor");
        return encode_status_error(tdb::ErrorCode::OutOfMemory);
    } catch (const std::exception& e) {
        write_out_err(out_err, e.what());
        return encode_status_error(tdb::ErrorCode::IOError);
    } catch (...) {
        write_out_err(out_err, "Unknown native exception in tdb_cursor_open");
        return encode_status_error(tdb::ErrorCode::IOError);
    }
}

int32_t tdb_cursor_open_prepared(tdb_session_t* session,
                                    uint64_t stmt_id,
                                    const tdb_cell_t* params,
                                    size_t num_params,
                                    tdb_cursor_t** out_cursor,
                                    char** out_err)
{
    try {
        if (out_err != nullptr) {
            *out_err = nullptr;
        }
        if (out_cursor == nullptr) {
            write_out_err(out_err, "out_cursor must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }
        *out_cursor = nullptr;
        if (session == nullptr || session->session == nullptr || session->db == nullptr) {
            write_out_err(out_err, "session must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }
        if (num_params > 0 && params == nullptr) {
            write_out_err(out_err, "params must not be NULL when num_params > 0");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }
        auto bound = marshal_cells_to_values(params, num_params);
        if (!bound) {
            write_out_err(out_err, bound.error().message);
            return encode_status_error(bound.error().code);
        }
        auto opened = session->session->open_cursor_prepared(stmt_id, *bound, 1000u);
        if (!opened) {
            write_out_err(out_err, opened.error().message);
            return encode_status_error(opened.error().code);
        }
        auto cur = std::make_unique<tdb_cursor>();
        cur->db = session->db;
        cur->session = session->session.get();
        cur->cursor_id = opened->cursor_id;
        cur->columns = std::move(opened->initial_batch.columns);
        cur->pending_rows = std::move(opened->initial_batch.rows);
        cur->pending_pos = 0;
        cur->backend_has_more = opened->initial_batch.has_more;
        cur->used_index = opened->initial_batch.used_index;
        cur->open_elapsed_ms = opened->initial_batch.elapsed_ms;
        *out_cursor = cur.release();
        return 0;
    } catch (const std::bad_alloc&) {
        write_out_err(out_err, "Out of memory opening prepared cursor");
        return encode_status_error(tdb::ErrorCode::OutOfMemory);
    } catch (const std::exception& e) {
        write_out_err(out_err, e.what());
        return encode_status_error(tdb::ErrorCode::IOError);
    } catch (...) {
        write_out_err(out_err, "Unknown native exception in tdb_cursor_open_prepared");
        return encode_status_error(tdb::ErrorCode::IOError);
    }
}

tdb_result_t* tdb_cursor_fetch(tdb_cursor_t* cursor,
                                     uint32_t max_rows,
                                     uint8_t* out_has_more)
{
    try {
        if (out_has_more != nullptr) {
            *out_has_more = 0u;
        }
        if (cursor == nullptr || cursor->closed || cursor->session == nullptr) {
            return make_error_result(TDB_ERR_INVALID_ARGUMENT,
                                     "cursor must not be NULL or closed");
        }
        const uint32_t eff_max = (max_rows == 0u) ? 1000u : max_rows;
        tdb::QueryResult qr{};
        qr.columns = cursor->columns;
        qr.used_index = cursor->used_index;
        qr.elapsed_ms = cursor->open_elapsed_ms;
        cursor->open_elapsed_ms = 0.0;

        while (qr.rows.size() < eff_max && cursor->pending_pos < cursor->pending_rows.size()) {
            qr.rows.push_back(std::move(cursor->pending_rows[cursor->pending_pos++]));
        }
        if (cursor->pending_pos >= cursor->pending_rows.size()) {
            cursor->pending_rows.clear();
            cursor->pending_pos = 0;
        }

        while (qr.rows.size() < eff_max && cursor->backend_has_more) {
            const uint32_t need = static_cast<uint32_t>(eff_max - qr.rows.size());
            auto fetched = cursor->session->fetch_cursor(cursor->cursor_id, need);
            if (!fetched) {
                cursor->backend_has_more = false;
                return make_error_result(static_cast<int32_t>(fetched.error().code),
                                         fetched.error().message);
            }
            qr.elapsed_ms += fetched->elapsed_ms;
            cursor->backend_has_more = fetched->has_more;
            for (auto& r : fetched->rows) {
                if (qr.rows.size() < eff_max) {
                    qr.rows.push_back(std::move(r));
                } else {
                    cursor->pending_rows.push_back(std::move(r));
                }
            }
            if (fetched->rows.empty() && !fetched->has_more) {
                break;
            }
        }

        qr.affected_rows = qr.rows.size();
        const bool has_more =
            (cursor->pending_pos < cursor->pending_rows.size()) || cursor->backend_has_more;
        if (out_has_more != nullptr) {
            *out_has_more = has_more ? 1u : 0u;
        }
        return marshal_query_result(qr);
    } catch (const std::bad_alloc&) {
        return make_error_result(TDB_ERR_OUT_OF_MEMORY, "Out of memory fetching cursor batch");
    } catch (const std::exception& e) {
        return make_error_result(TDB_ERR_IO, e.what());
    } catch (...) {
        return make_error_result(TDB_ERR_IO, "Unknown native exception in tdb_cursor_fetch");
    }
}

void tdb_cursor_close(tdb_cursor_t* cursor)
{
    try {
        if (cursor == nullptr) {
            return;
        }
        if (!cursor->closed && cursor->session != nullptr && cursor->cursor_id != 0) {
            (void)cursor->session->close_cursor(cursor->cursor_id);
        }
        cursor->closed = true;
        delete cursor;
    } catch (...) {
        // Never allow exceptions to unwind across the C ABI boundary.
    }
}

void tdb_session_close(tdb_session_t* session)
{
    try {
        delete session;
    } catch (...) {
        // Never allow exceptions to unwind across the C ABI boundary.
    }
}

namespace {

void append_json_string(std::string& out, std::string_view sv)
{
    out.push_back('"');
    for (const char c : sv) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (static_cast<unsigned char>(c) < 0x20u) {
                static constexpr char kHex[] = "0123456789abcdef";
                out += "\\u00";
                out.push_back(kHex[(static_cast<unsigned char>(c) >> 4) & 0x0fu]);
                out.push_back(kHex[static_cast<unsigned char>(c) & 0x0fu]);
            } else {
                out.push_back(c);
            }
            break;
        }
    }
    out.push_back('"');
}

} // namespace

int32_t tdb_schema_json(tdb_handle_t* handle, char** out_json, char** out_err)
{
    try {
        if (out_err != nullptr) {
            *out_err = nullptr;
        }
        if (out_json == nullptr) {
            write_out_err(out_err, "out_json must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }
        *out_json = nullptr;
        if (handle == nullptr || handle->db == nullptr) {
            write_out_err(out_err, "handle must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }

        const auto table_names = handle->db->list_tables();
        std::vector<tdb::TableInfo> tables;
        tables.reserve(table_names.size());
        for (const auto& name : table_names) {
            if (tdb::auth::is_internal_table(name)) {
                continue;
            }
            if (auto info = handle->db->table_schema(name); info.has_value()) {
                tables.push_back(std::move(*info));
            }
        }

        std::string json;
        json.reserve(512);
        json += "{\"tables\":[";
        for (std::size_t ti = 0; ti < tables.size(); ++ti) {
            if (ti > 0) {
                json.push_back(',');
            }
            const auto& t = tables[ti];
            json += "{\"name\":";
            append_json_string(json, t.name);
            json += ",\"columns\":[";
            for (std::size_t ci = 0; ci < t.columns.size(); ++ci) {
                if (ci > 0) {
                    json.push_back(',');
                }
                const auto& col = t.columns[ci];
                const bool indexed = (t.find_index_for_column(ci) != nullptr);
                json += "{\"name\":";
                append_json_string(json, col.name);
                json += ",\"typeTag\":";
                json += std::to_string(static_cast<unsigned>(static_cast<uint8_t>(col.type)));
                json += ",\"nullable\":";
                json += col.nullable ? "true" : "false";
                json += ",\"primaryKey\":";
                json += col.primary_key ? "true" : "false";
                json += ",\"indexed\":";
                json += indexed ? "true" : "false";
                json.push_back('}');
            }
            json += "]}";
        }
        json += "],\"indexes\":[";
        bool first_idx = true;
        for (const auto& t : tables) {
            for (const auto& idx : t.indexes) {
                if (!first_idx) {
                    json.push_back(',');
                }
                first_idx = false;
                json += "{\"name\":";
                append_json_string(json, idx.name);
                json += ",\"tableName\":";
                append_json_string(json, idx.table_name);
                json += ",\"columnName\":";
                append_json_string(json, idx.column_name);
                json += ",\"keyTypeTag\":";
                json += std::to_string(static_cast<unsigned>(static_cast<uint8_t>(idx.key_type)));
                json += ",\"unique\":";
                json += idx.is_unique ? "true" : "false";
                json.push_back('}');
            }
        }
        json += "],\"views\":[";
        if (auto* cat = handle->db->catalog(); cat != nullptr) {
            const auto views = cat->list_views();
            for (std::size_t vi = 0; vi < views.size(); ++vi) {
                if (vi > 0) {
                    json.push_back(',');
                }
                json += "{\"name\":";
                append_json_string(json, views[vi].name);
                json += ",\"definition\":";
                append_json_string(json, views[vi].select_sql);
                json += ",\"sql\":";
                append_json_string(json, views[vi].select_sql);
                json.push_back('}');
            }
        }
        json += "]}";

        char* dup = dup_string(json);
        if (dup == nullptr) {
            write_out_err(out_err, "Out of memory allocating schema JSON");
            return encode_status_error(tdb::ErrorCode::OutOfMemory);
        }
        *out_json = dup;
        return 0;
    } catch (const std::bad_alloc&) {
        write_out_err(out_err, "Out of memory building schema JSON");
        return encode_status_error(tdb::ErrorCode::OutOfMemory);
    } catch (const std::exception& e) {
        write_out_err(out_err, e.what());
        return encode_status_error(tdb::ErrorCode::IOError);
    } catch (...) {
        write_out_err(out_err, "Unknown native exception in tdb_schema_json");
        return encode_status_error(tdb::ErrorCode::IOError);
    }
}

int32_t tdb_session_upsert_user(tdb_session_t* session,
                                   const char* username,
                                   const char* password,
                                   const char* role,
                                   const char* allowed_tables_csv,
                                   char** out_err)
{
    try {
        if (out_err != nullptr) {
            *out_err = nullptr;
        }
        if (session == nullptr || session->db == nullptr || session->session == nullptr) {
            write_out_err(out_err, "session must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }
        if (username == nullptr || password == nullptr || role == nullptr) {
            write_out_err(out_err, "username, password, and role must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }

        const auto parsed_role = tdb::auth::parse_user_role(role);
        if (!parsed_role.has_value()) {
            write_out_err(out_err, "Invalid user role; expected admin, editor, or viewer");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }

        std::vector<std::string> allowed_tables;
        if (allowed_tables_csv != nullptr && allowed_tables_csv[0] != '\0') {
            allowed_tables = tdb::auth::parse_allowed_tables(allowed_tables_csv);
        }

        auto res = session->db->upsert_user(*session->session, username, password, *parsed_role,
                                            std::move(allowed_tables));
        if (!res) {
            write_out_err(out_err, res.error().message);
            return encode_status_error(res.error().code);
        }
        return 0;
    } catch (const std::bad_alloc&) {
        write_out_err(out_err, "Out of memory creating database user");
        return encode_status_error(tdb::ErrorCode::OutOfMemory);
    } catch (const std::exception& e) {
        write_out_err(out_err, e.what());
        return encode_status_error(tdb::ErrorCode::IOError);
    } catch (...) {
        write_out_err(out_err, "Unknown native exception in tdb_session_upsert_user");
        return encode_status_error(tdb::ErrorCode::IOError);
    }
}

int32_t tdb_session_authenticate(tdb_session_t* session,
                                    const char* username,
                                    const char* password,
                                    char** out_role,
                                    char** out_err)
{
    try {
        if (out_err != nullptr) {
            *out_err = nullptr;
        }
        if (out_role != nullptr) {
            *out_role = nullptr;
        }
        if (session == nullptr || session->db == nullptr || session->session == nullptr) {
            write_out_err(out_err, "session must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }
        if (username == nullptr || password == nullptr) {
            write_out_err(out_err, "username and password must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }

        auto res = session->session->authenticate(username, password);
        if (!res) {
            write_out_err(out_err, res.error().message);
            return encode_status_error(res.error().code);
        }

        if (out_role != nullptr) {
            const std::string_view role_sv =
                tdb::auth::role_to_string(session->session->principal().role);
            char* dup = dup_string(role_sv);
            if (dup == nullptr) {
                write_out_err(out_err, "Out of memory allocating role string");
                return encode_status_error(tdb::ErrorCode::OutOfMemory);
            }
            *out_role = dup;
        }
        return 0;
    } catch (const std::bad_alloc&) {
        write_out_err(out_err, "Out of memory authenticating database user");
        return encode_status_error(tdb::ErrorCode::OutOfMemory);
    } catch (const std::exception& e) {
        write_out_err(out_err, e.what());
        return encode_status_error(tdb::ErrorCode::IOError);
    } catch (...) {
        write_out_err(out_err, "Unknown native exception in tdb_session_authenticate");
        return encode_status_error(tdb::ErrorCode::IOError);
    }
}

int32_t tdb_session_set_parent_principal(tdb_session_t* session,
                                            const char* username,
                                            const char* role,
                                            char** out_err)
{
    try {
        if (out_err != nullptr) {
            *out_err = nullptr;
        }
        if (session == nullptr || session->db == nullptr || session->session == nullptr) {
            write_out_err(out_err, "session must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }
        if (username == nullptr || username[0] == '\0' || role == nullptr) {
            write_out_err(out_err, "username and role must not be NULL or empty");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }

        tdb::UserRole parsed_role = tdb::UserRole::ParentSuperuser;
        const std::string lower_role = tdb::auth::to_lower_ascii(role);
        if (lower_role == "parent_superuser" || lower_role == "system") {
            parsed_role = tdb::UserRole::ParentSuperuser;
        } else if (auto opt = tdb::auth::parse_user_role(lower_role); opt.has_value()) {
            parsed_role = *opt;
        } else {
            write_out_err(out_err, "Invalid parent role");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }

        session->session->set_principal(
            tdb::AuthPrincipal{std::string(username), parsed_role, {}, true});
        return 0;
    } catch (const std::exception& e) {
        write_out_err(out_err, e.what());
        return encode_status_error(tdb::ErrorCode::IOError);
    } catch (...) {
        write_out_err(out_err, "Unknown native exception in tdb_session_set_parent_principal");
        return encode_status_error(tdb::ErrorCode::IOError);
    }
}

int32_t tdb_session_list_users_json(tdb_session_t* session,
                                       char** out_json,
                                       char** out_err)
{
    try {
        if (out_err != nullptr) {
            *out_err = nullptr;
        }
        if (out_json == nullptr) {
            write_out_err(out_err, "out_json must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }
        *out_json = nullptr;
        if (session == nullptr || session->db == nullptr || session->session == nullptr) {
            write_out_err(out_err, "session must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }

        auto res = session->db->list_users(*session->session);
        if (!res) {
            write_out_err(out_err, res.error().message);
            return encode_status_error(res.error().code);
        }

        std::string json = "[";
        for (std::size_t i = 0; i < res->size(); ++i) {
            if (i > 0) {
                json.push_back(',');
            }
            const auto& u = (*res)[i];
            json += "{\"username\":";
            append_json_string(json, u.username);
            json += ",\"role\":";
            append_json_string(json, tdb::auth::role_to_string(u.role));
            json += ",\"allowedTables\":[";
            for (std::size_t j = 0; j < u.allowed_tables.size(); ++j) {
                if (j > 0) {
                    json.push_back(',');
                }
                append_json_string(json, u.allowed_tables[j]);
            }
            json += "]}";
        }
        json += "]";

        char* dup = dup_string(json);
        if (dup == nullptr) {
            write_out_err(out_err, "Out of memory allocating users JSON");
            return encode_status_error(tdb::ErrorCode::OutOfMemory);
        }
        *out_json = dup;
        return 0;
    } catch (const std::bad_alloc&) {
        write_out_err(out_err, "Out of memory listing database users");
        return encode_status_error(tdb::ErrorCode::OutOfMemory);
    } catch (const std::exception& e) {
        write_out_err(out_err, e.what());
        return encode_status_error(tdb::ErrorCode::IOError);
    } catch (...) {
        write_out_err(out_err, "Unknown native exception in tdb_session_list_users_json");
        return encode_status_error(tdb::ErrorCode::IOError);
    }
}

int32_t tdb_session_set_scoped_principal(tdb_session_t* session,
                                         const char* username,
                                         const char* role,
                                         const char* allowed_tables_csv,
                                         char** out_err)
{
    try {
        if (out_err != nullptr) {
            *out_err = nullptr;
        }
        if (session == nullptr || session->session == nullptr) {
            write_out_err(out_err, "session must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }
        if (username == nullptr || username[0] == '\0') {
            write_out_err(out_err, "username must not be NULL or empty");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }
        if (role == nullptr || role[0] == '\0') {
            write_out_err(out_err, "role must not be NULL or empty");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }
        const auto parsed_role = tdb::auth::parse_user_role(role);
        if (!parsed_role.has_value() ||
            (*parsed_role != tdb::UserRole::Admin && *parsed_role != tdb::UserRole::Editor &&
             *parsed_role != tdb::UserRole::Viewer)) {
            write_out_err(out_err, "role must be 'admin', 'editor', or 'viewer'");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }

        tdb::AuthPrincipal principal;
        principal.username = username;
        principal.role = *parsed_role;
        principal.is_parent = false;
        if (allowed_tables_csv != nullptr && allowed_tables_csv[0] != '\0') {
            for (auto& tbl : tdb::auth::parse_allowed_tables(allowed_tables_csv)) {
                principal.allowed_tables.insert(tdb::auth::to_lower_ascii(tbl));
            }
        }
        session->session->set_principal(std::move(principal));
        return 0;
    } catch (const std::bad_alloc&) {
        write_out_err(out_err, "Out of memory setting scoped principal");
        return encode_status_error(tdb::ErrorCode::OutOfMemory);
    } catch (const std::exception& e) {
        write_out_err(out_err, e.what());
        return encode_status_error(tdb::ErrorCode::IOError);
    } catch (...) {
        write_out_err(out_err, "Unknown native exception in tdb_session_set_scoped_principal");
        return encode_status_error(tdb::ErrorCode::IOError);
    }
}

int32_t tdb_backup_to(tdb_handle_t* handle, const char* dest_path, char** out_err)
{
    try {
        if (out_err != nullptr) {
            *out_err = nullptr;
        }
        if (handle == nullptr || handle->db == nullptr) {
            write_out_err(out_err, "handle must not be NULL");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }
        if (dest_path == nullptr || dest_path[0] == '\0') {
            write_out_err(out_err, "dest_path must not be NULL or empty");
            return encode_status_error(tdb::ErrorCode::InvalidArgument);
        }
        auto res = handle->db->backup_to(dest_path);
        if (!res) {
            write_out_err(out_err, res.error().message);
            return encode_status_error(res.error().code);
        }
        return 0;
    } catch (const std::bad_alloc&) {
        write_out_err(out_err, "Out of memory during backup");
        return encode_status_error(tdb::ErrorCode::OutOfMemory);
    } catch (const std::exception& e) {
        write_out_err(out_err, e.what());
        return encode_status_error(tdb::ErrorCode::IOError);
    } catch (...) {
        write_out_err(out_err, "Unknown native exception in tdb_backup_to");
        return encode_status_error(tdb::ErrorCode::IOError);
    }
}

} // extern "C"
