#include "tinydb/c_api.h"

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

#include "tinydb/common/status.hpp"
#include "tinydb/common/types.hpp"
#include "tinydb/database.hpp"

struct tinydb_handle {
    std::shared_ptr<tinydb::Database> db;
};

struct tinydb_session {
    std::shared_ptr<tinydb::Database> db;
    std::unique_ptr<tinydb::Session> session;
};

namespace {

static_assert(sizeof(void*) == 8 && sizeof(size_t) == 8,
              "TinyDB C ABI layout assertions assume 64-bit pointers and size_t");

static_assert(sizeof(tinydb_cell_t) == 40, "Unexpected sizeof(tinydb_cell_t)");
static_assert(alignof(tinydb_cell_t) == 8, "Unexpected alignof(tinydb_cell_t)");
static_assert(offsetof(tinydb_cell_t, int_val) == 0, "Unexpected offsetof(int_val)");
static_assert(offsetof(tinydb_cell_t, double_val) == 8, "Unexpected offsetof(double_val)");
static_assert(offsetof(tinydb_cell_t, str_val) == 16, "Unexpected offsetof(str_val)");
static_assert(offsetof(tinydb_cell_t, str_len) == 24, "Unexpected offsetof(str_len)");
static_assert(offsetof(tinydb_cell_t, type) == 32, "Unexpected offsetof(type)");
static_assert(offsetof(tinydb_cell_t, bool_val) == 33, "Unexpected offsetof(bool_val)");
static_assert(offsetof(tinydb_cell_t, _pad) == 34, "Unexpected offsetof(_pad)");

static_assert(sizeof(tinydb_result_t) == 72, "Unexpected sizeof(tinydb_result_t)");
static_assert(alignof(tinydb_result_t) == 8, "Unexpected alignof(tinydb_result_t)");
static_assert(offsetof(tinydb_result_t, message) == 0, "Unexpected offsetof(message)");
static_assert(offsetof(tinydb_result_t, columns) == 8, "Unexpected offsetof(columns)");
static_assert(offsetof(tinydb_result_t, cells) == 16, "Unexpected offsetof(cells)");
static_assert(offsetof(tinydb_result_t, affected_rows) == 24, "Unexpected offsetof(affected_rows)");
static_assert(offsetof(tinydb_result_t, elapsed_ms) == 32, "Unexpected offsetof(elapsed_ms)");
static_assert(offsetof(tinydb_result_t, num_cols) == 40, "Unexpected offsetof(num_cols)");
static_assert(offsetof(tinydb_result_t, num_rows) == 48, "Unexpected offsetof(num_rows)");
static_assert(offsetof(tinydb_result_t, ok) == 56, "Unexpected offsetof(ok)");
static_assert(offsetof(tinydb_result_t, error_code) == 60, "Unexpected offsetof(error_code)");
static_assert(offsetof(tinydb_result_t, used_index) == 64, "Unexpected offsetof(used_index)");
static_assert(offsetof(tinydb_result_t, _pad) == 65, "Unexpected offsetof(_pad)");

static_assert(static_cast<uint8_t>(tinydb::DataType::NULL_TYPE) == TINYDB_TYPE_NULL);
static_assert(static_cast<uint8_t>(tinydb::DataType::INT64) == TINYDB_TYPE_INT64);
static_assert(static_cast<uint8_t>(tinydb::DataType::DOUBLE) == TINYDB_TYPE_DOUBLE);
static_assert(static_cast<uint8_t>(tinydb::DataType::VARCHAR) == TINYDB_TYPE_VARCHAR);
static_assert(static_cast<uint8_t>(tinydb::DataType::BOOL) == TINYDB_TYPE_BOOL);

static_assert(static_cast<int32_t>(tinydb::ErrorCode::IOError) == TINYDB_ERR_IO);
static_assert(static_cast<int32_t>(tinydb::ErrorCode::CorruptPage) == TINYDB_ERR_CORRUPT_PAGE);
static_assert(static_cast<int32_t>(tinydb::ErrorCode::OutOfMemory) == TINYDB_ERR_OUT_OF_MEMORY);
static_assert(static_cast<int32_t>(tinydb::ErrorCode::KeyNotFound) == TINYDB_ERR_KEY_NOT_FOUND);
static_assert(static_cast<int32_t>(tinydb::ErrorCode::DuplicateKey) == TINYDB_ERR_DUPLICATE_KEY);
static_assert(static_cast<int32_t>(tinydb::ErrorCode::SyntaxError) == TINYDB_ERR_SYNTAX);
static_assert(static_cast<int32_t>(tinydb::ErrorCode::SemanticError) == TINYDB_ERR_SEMANTIC);
static_assert(static_cast<int32_t>(tinydb::ErrorCode::ConstraintViolation) ==
              TINYDB_ERR_CONSTRAINT_VIOLATION);
static_assert(static_cast<int32_t>(tinydb::ErrorCode::TxAborted) == TINYDB_ERR_TX_ABORTED);
static_assert(static_cast<int32_t>(tinydb::ErrorCode::Deadlock) == TINYDB_ERR_DEADLOCK);
static_assert(static_cast<int32_t>(tinydb::ErrorCode::SerializationFailure) ==
              TINYDB_ERR_SERIALIZATION_FAILURE);
static_assert(static_cast<int32_t>(tinydb::ErrorCode::InvalidArgument) ==
              TINYDB_ERR_INVALID_ARGUMENT);
static_assert(static_cast<int32_t>(tinydb::ErrorCode::PermissionDenied) ==
              TINYDB_ERR_PERMISSION_DENIED);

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

int32_t encode_status_error(tinydb::ErrorCode code) noexcept
{
    return static_cast<int32_t>(code) + 1;
}

tinydb_result_t* make_error_result(int32_t error_code, std::string_view message) noexcept
{
    auto* res = static_cast<tinydb_result_t*>(std::calloc(1, sizeof(tinydb_result_t)));
    if (res == nullptr) {
        return nullptr;
    }
    res->ok = 0;
    res->error_code = error_code;
    res->message = dup_string(message);
    return res;
}

tinydb_result_t* marshal_query_result(const tinydb::Result<tinydb::QueryResult>& exec_res)
{
    if (!exec_res) {
        return make_error_result(static_cast<int32_t>(exec_res.error().code),
                                 exec_res.error().message);
    }

    const auto& qr = *exec_res;
    auto* out = static_cast<tinydb_result_t*>(std::calloc(1, sizeof(tinydb_result_t)));
    if (out == nullptr) {
        return nullptr;
    }

    // RAII guard ensures partial allocations are freed if an error occurs mid-copy.
    struct ResultGuard {
        tinydb_result_t* ptr{nullptr};
        ~ResultGuard()
        {
            if (ptr != nullptr) {
                tinydb_free_result(ptr);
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
        return make_error_result(TINYDB_ERR_OUT_OF_MEMORY,
                                 "Failed to allocate result message");
    }

    if (out->num_cols > 0) {
        out->columns = static_cast<const char**>(std::calloc(out->num_cols, sizeof(char*)));
        if (out->columns == nullptr) {
            return make_error_result(TINYDB_ERR_OUT_OF_MEMORY,
                                     "Failed to allocate columns array");
        }
        for (size_t c = 0; c < out->num_cols; ++c) {
            out->columns[c] = dup_string(qr.columns[c]);
            if (out->columns[c] == nullptr) {
                return make_error_result(TINYDB_ERR_OUT_OF_MEMORY,
                                         "Failed to allocate column name");
            }
        }
    }

    if (out->num_rows > 0 && out->num_cols > 0) {
        if (out->num_rows > std::numeric_limits<size_t>::max() / out->num_cols) {
            return make_error_result(TINYDB_ERR_OUT_OF_MEMORY,
                                     "Result cell count overflow");
        }
        const size_t total_cells = out->num_rows * out->num_cols;
        out->cells = static_cast<tinydb_cell_t*>(
            std::calloc(total_cells, sizeof(tinydb_cell_t)));
        if (out->cells == nullptr) {
            return make_error_result(TINYDB_ERR_OUT_OF_MEMORY,
                                     "Failed to allocate result cells");
        }

        for (size_t r = 0; r < out->num_rows; ++r) {
            const auto& row = qr.rows[r];
            for (size_t c = 0; c < out->num_cols; ++c) {
                tinydb_cell_t& cell = out->cells[r * out->num_cols + c];
                if (c >= row.size()) {
                    cell.type = TINYDB_TYPE_NULL;
                    continue;
                }
                const tinydb::Value& val = row[c];
                if (std::holds_alternative<std::monostate>(val)) {
                    cell.type = TINYDB_TYPE_NULL;
                } else if (const auto* iv = std::get_if<int64_t>(&val)) {
                    cell.type = TINYDB_TYPE_INT64;
                    cell.int_val = *iv;
                } else if (const auto* dv = std::get_if<double>(&val)) {
                    cell.type = TINYDB_TYPE_DOUBLE;
                    cell.double_val = *dv;
                } else if (const auto* sv = std::get_if<std::string>(&val)) {
                    cell.type = TINYDB_TYPE_VARCHAR;
                    cell.str_len = sv->size();
                    cell.str_val = dup_string(*sv);
                    if (cell.str_val == nullptr) {
                        return make_error_result(TINYDB_ERR_OUT_OF_MEMORY,
                                                 "Failed to allocate string cell");
                    }
                } else if (const auto* bv = std::get_if<bool>(&val)) {
                    cell.type = TINYDB_TYPE_BOOL;
                    cell.bool_val = *bv ? 1u : 0u;
                } else {
                    cell.type = TINYDB_TYPE_NULL;
                }
            }
        }
    }

    guard.ptr = nullptr;
    return out;
}

} // namespace

extern "C" {

uint32_t tinydb_abi_version(void)
{
    return TINYDB_ABI_VERSION;
}

int32_t tinydb_open(const char* db_path, tinydb_handle_t** out_handle, char** out_err)
{
    try {
        if (out_err != nullptr) {
            *out_err = nullptr;
        }
        if (out_handle == nullptr) {
            write_out_err(out_err, "out_handle must not be NULL");
            return encode_status_error(tinydb::ErrorCode::InvalidArgument);
        }
        *out_handle = nullptr;

        if (db_path == nullptr || db_path[0] == '\0') {
            write_out_err(out_err, "db_path must not be NULL or empty");
            return encode_status_error(tinydb::ErrorCode::InvalidArgument);
        }

        auto db_res = tinydb::Database::open(std::filesystem::path(db_path));
        if (!db_res) {
            write_out_err(out_err, db_res.error().message);
            return encode_status_error(db_res.error().code);
        }

        auto handle = std::make_unique<tinydb_handle>();
        handle->db = std::shared_ptr<tinydb::Database>(std::move(*db_res));
        *out_handle = handle.release();
        return 0;
    } catch (const std::bad_alloc&) {
        write_out_err(out_err, "Out of memory opening TinyDB database");
        return encode_status_error(tinydb::ErrorCode::OutOfMemory);
    } catch (const std::exception& e) {
        write_out_err(out_err, e.what());
        return encode_status_error(tinydb::ErrorCode::IOError);
    } catch (...) {
        write_out_err(out_err, "Unknown native exception in tinydb_open");
        return encode_status_error(tinydb::ErrorCode::IOError);
    }
}

tinydb_result_t* tinydb_exec(tinydb_handle_t* handle, const char* sql)
{
    try {
        if (handle == nullptr || handle->db == nullptr) {
            return make_error_result(TINYDB_ERR_INVALID_ARGUMENT,
                                     "handle must not be NULL");
        }
        if (sql == nullptr) {
            return make_error_result(TINYDB_ERR_INVALID_ARGUMENT,
                                     "sql must not be NULL");
        }

        return marshal_query_result(handle->db->execute(std::string_view(sql)));
    } catch (const std::bad_alloc&) {
        return make_error_result(TINYDB_ERR_OUT_OF_MEMORY,
                                 "Out of memory executing SQL statement");
    } catch (const std::exception& e) {
        return make_error_result(TINYDB_ERR_IO, e.what());
    } catch (...) {
        return make_error_result(TINYDB_ERR_IO,
                                 "Unknown native exception in tinydb_exec");
    }
}

int32_t tinydb_checkpoint(tinydb_handle_t* handle, char** out_err)
{
    try {
        if (out_err != nullptr) {
            *out_err = nullptr;
        }
        if (handle == nullptr || handle->db == nullptr) {
            write_out_err(out_err, "handle must not be NULL");
            return encode_status_error(tinydb::ErrorCode::InvalidArgument);
        }

        auto res = handle->db->checkpoint();
        if (!res) {
            write_out_err(out_err, res.error().message);
            return encode_status_error(res.error().code);
        }
        return 0;
    } catch (const std::bad_alloc&) {
        write_out_err(out_err, "Out of memory during checkpoint");
        return encode_status_error(tinydb::ErrorCode::OutOfMemory);
    } catch (const std::exception& e) {
        write_out_err(out_err, e.what());
        return encode_status_error(tinydb::ErrorCode::IOError);
    } catch (...) {
        write_out_err(out_err, "Unknown native exception in tinydb_checkpoint");
        return encode_status_error(tinydb::ErrorCode::IOError);
    }
}

uint8_t tinydb_in_transaction(tinydb_handle_t* handle)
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

void tinydb_free_result(tinydb_result_t* result)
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

void tinydb_free_string(char* str)
{
    try {
        if (str != nullptr) {
            std::free(str);
        }
    } catch (...) {
        // Never allow exceptions to unwind across the C ABI boundary.
    }
}

void tinydb_close(tinydb_handle_t* handle)
{
    try {
        delete handle;
    } catch (...) {
        // Never allow exceptions to unwind across the C ABI boundary.
    }
}

int32_t tinydb_session_open(tinydb_handle_t* handle,
                            tinydb_session_t** out_session,
                            char** out_err)
{
    try {
        if (out_err != nullptr) {
            *out_err = nullptr;
        }
        if (out_session == nullptr) {
            write_out_err(out_err, "out_session must not be NULL");
            return encode_status_error(tinydb::ErrorCode::InvalidArgument);
        }
        *out_session = nullptr;

        if (handle == nullptr || handle->db == nullptr) {
            write_out_err(out_err, "handle must not be NULL");
            return encode_status_error(tinydb::ErrorCode::InvalidArgument);
        }

        auto session_obj = handle->db->create_session();
        if (session_obj == nullptr) {
            write_out_err(out_err, "Failed to create TinyDB session");
            return encode_status_error(tinydb::ErrorCode::OutOfMemory);
        }

        auto wrapper = std::make_unique<tinydb_session>();
        wrapper->db = handle->db;
        wrapper->session = std::move(session_obj);
        *out_session = wrapper.release();
        return 0;
    } catch (const std::bad_alloc&) {
        write_out_err(out_err, "Out of memory opening TinyDB session");
        return encode_status_error(tinydb::ErrorCode::OutOfMemory);
    } catch (const std::exception& e) {
        write_out_err(out_err, e.what());
        return encode_status_error(tinydb::ErrorCode::IOError);
    } catch (...) {
        write_out_err(out_err, "Unknown native exception in tinydb_session_open");
        return encode_status_error(tinydb::ErrorCode::IOError);
    }
}

tinydb_result_t* tinydb_session_exec(tinydb_session_t* session, const char* sql)
{
    try {
        if (session == nullptr || session->session == nullptr) {
            return make_error_result(TINYDB_ERR_INVALID_ARGUMENT,
                                     "session must not be NULL");
        }
        if (sql == nullptr) {
            return make_error_result(TINYDB_ERR_INVALID_ARGUMENT,
                                     "sql must not be NULL");
        }
        return marshal_query_result(session->session->execute(std::string_view(sql)));
    } catch (const std::bad_alloc&) {
        return make_error_result(TINYDB_ERR_OUT_OF_MEMORY,
                                 "Out of memory executing SQL statement");
    } catch (const std::exception& e) {
        return make_error_result(TINYDB_ERR_IO, e.what());
    } catch (...) {
        return make_error_result(TINYDB_ERR_IO,
                                 "Unknown native exception in tinydb_session_exec");
    }
}

uint8_t tinydb_session_in_transaction(tinydb_session_t* session)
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

void tinydb_session_close(tinydb_session_t* session)
{
    try {
        delete session;
    } catch (...) {
        // Never allow exceptions to unwind across the C ABI boundary.
    }
}

} // extern "C"
