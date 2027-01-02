#ifndef TDB_C_API_H
#define TDB_C_API_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
#if defined(TDB_SHARED_EXPORTS)
#define TDB_API __declspec(dllexport)
#else
#define TDB_API __declspec(dllimport)
#endif
#elif defined(__GNUC__) || defined(__clang__)
#define TDB_API __attribute__((visibility("default")))
#else
#define TDB_API
#endif

#define TDB_ABI_VERSION 5u

enum tdb_data_type {
    TDB_TYPE_NULL = 0,
    TDB_TYPE_INT64 = 1,
    TDB_TYPE_DOUBLE = 2,
    TDB_TYPE_VARCHAR = 3,
    TDB_TYPE_BOOL = 4,
    TDB_TYPE_BLOB = 5,
    TDB_TYPE_TIMESTAMP = 6,
    TDB_TYPE_DATE = 7,
    TDB_TYPE_JSON = 8,
    TDB_TYPE_NUMERIC = 9,
    TDB_TYPE_UUID = 10
};

enum tdb_error_code {
    TDB_ERR_IO = 0,
    TDB_ERR_CORRUPT_PAGE = 1,
    TDB_ERR_OUT_OF_MEMORY = 2,
    TDB_ERR_KEY_NOT_FOUND = 3,
    TDB_ERR_DUPLICATE_KEY = 4,
    TDB_ERR_SYNTAX = 5,
    TDB_ERR_SEMANTIC = 6,
    TDB_ERR_CONSTRAINT_VIOLATION = 7,
    TDB_ERR_TX_ABORTED = 8,
    TDB_ERR_DEADLOCK = 9,
    TDB_ERR_SERIALIZATION_FAILURE = 10,
    TDB_ERR_INVALID_ARGUMENT = 11,
    TDB_ERR_PERMISSION_DENIED = 12
};

typedef struct tdb_handle tdb_handle_t;
typedef struct tdb_session tdb_session_t;
typedef struct tdb_cursor tdb_cursor_t;

typedef struct tdb_cell {
    int64_t int_val;
    double double_val;
    const char* str_val;
    size_t str_len;
    uint8_t type;
    uint8_t bool_val;
    uint8_t _pad[6];
} tdb_cell_t;

typedef struct tdb_result {
    const char* message;
    const char** columns;
    tdb_cell_t* cells;
    uint64_t affected_rows;
    double elapsed_ms;
    size_t num_cols;
    size_t num_rows;
    int32_t ok;
    int32_t error_code;
    uint8_t used_index;
    uint8_t _pad[7];
} tdb_result_t;

TDB_API uint32_t tdb_abi_version(void);

/*
 * Opens or creates a TDB database at db_path.
 * Returns 0 on success and populates *out_handle.
 * Returns a non-zero status on failure and optionally allocates an error
 * string in *out_err (caller frees with tdb_free_string).
 */
TDB_API int32_t tdb_open(const char* db_path, tdb_handle_t** out_handle, char** out_err);

/*
 * Opens or creates an AES-256-GCM encrypted TDB database at db_path.
 * If encryption_key is NULL or empty, behaves like tdb_open.
 * Returns 0 on success and populates *out_handle.
 */
TDB_API int32_t tdb_open_encrypted(const char* db_path,
                                         const char* encryption_key,
                                         tdb_handle_t** out_handle,
                                         char** out_err);

/*
 * Executes one or more SQL statements against handle.
 * Returns a heap-allocated tdb_result_t (caller frees with tdb_free_result),
 * or NULL only on catastrophic out-of-memory.
 */
TDB_API tdb_result_t* tdb_exec(tdb_handle_t* handle, const char* sql);

/*
 * Triggers a database checkpoint.
 * Returns 0 on success, non-zero on failure (with optional *out_err).
 */
TDB_API int32_t tdb_checkpoint(tdb_handle_t* handle, char** out_err);

/*
 * Returns 1 if handle currently has an active explicit transaction, 0 otherwise.
 */
TDB_API uint8_t tdb_in_transaction(tdb_handle_t* handle);

/*
 * Frees a tdb_result_t returned by tdb_exec. Safe to call with NULL.
 */
TDB_API void tdb_free_result(tdb_result_t* result);

/*
 * Frees a C string allocated by tdb_open or tdb_checkpoint. Safe to call with NULL.
 */
TDB_API void tdb_free_string(char* str);

/*
 * Closes and frees a tdb_handle_t returned by tdb_open. Safe to call with NULL.
 */
TDB_API void tdb_close(tdb_handle_t* handle);

/*
 * Opens a new independent MVCC session on handle.
 * Returns 0 on success and populates *out_session.
 * Returns a non-zero status on failure and optionally allocates an error
 * string in *out_err (caller frees with tdb_free_string).
 */
TDB_API int32_t tdb_session_open(tdb_handle_t* handle,
                                       tdb_session_t** out_session,
                                       char** out_err);

/*
 * Executes one or more SQL statements against session.
 * Returns a heap-allocated tdb_result_t (caller frees with tdb_free_result),
 * or NULL only on catastrophic out-of-memory.
 */
TDB_API tdb_result_t* tdb_session_exec(tdb_session_t* session, const char* sql);

/*
 * Returns 1 if session currently has an active explicit transaction, 0 otherwise.
 */
TDB_API uint8_t tdb_session_in_transaction(tdb_session_t* session);

/*
 * Prepares a single parameterized SQL statement (? or $1, $2, ...) on session.
 * Returns 0 on success and populates *out_stmt_id and optional *out_param_count.
 * Returns non-zero on failure with optional *out_err (caller frees with tdb_free_string).
 */
TDB_API int32_t tdb_session_prepare(tdb_session_t* session,
                                          const char* sql,
                                          uint64_t* out_stmt_id,
                                          uint32_t* out_param_count,
                                          char** out_err);

/*
 * Executes a previously prepared statement with an array of bound tdb_cell_t parameters.
 * Returns a heap-allocated tdb_result_t (caller frees with tdb_free_result).
 */
TDB_API tdb_result_t* tdb_session_exec_prepared(tdb_session_t* session,
                                                         uint64_t stmt_id,
                                                         const tdb_cell_t* params,
                                                         size_t num_params);

/*
 * Closes and frees a prepared statement on session.
 * Returns 0 on success, non-zero on failure with optional *out_err.
 */
TDB_API int32_t tdb_session_close_prepared(tdb_session_t* session,
                                                 uint64_t stmt_id,
                                                 char** out_err);

/*
 * Opens a pull-based streaming cursor for a SELECT statement on session.
 * Returns 0 on success and populates *out_cursor.
 */
TDB_API int32_t tdb_cursor_open(tdb_session_t* session,
                                      const char* sql,
                                      tdb_cursor_t** out_cursor,
                                      char** out_err);

/*
 * Opens a pull-based streaming cursor for a prepared SELECT statement on session.
 * Returns 0 on success and populates *out_cursor.
 */
TDB_API int32_t tdb_cursor_open_prepared(tdb_session_t* session,
                                               uint64_t stmt_id,
                                               const tdb_cell_t* params,
                                               size_t num_params,
                                               tdb_cursor_t** out_cursor,
                                               char** out_err);

/*
 * Fetches up to max_rows rows into a newly allocated tdb_result_t (caller frees with
 * tdb_free_result). Sets *out_has_more = 1 if more rows remain, 0 at EOF.
 */
TDB_API tdb_result_t* tdb_cursor_fetch(tdb_cursor_t* cursor,
                                                uint32_t max_rows,
                                                uint8_t* out_has_more);

/*
 * Closes and frees a tdb_cursor_t. Safe to call with NULL.
 */
TDB_API void tdb_cursor_close(tdb_cursor_t* cursor);

/*
 * Closes and frees a tdb_session_t returned by tdb_session_open.
 * Any uncommitted transaction on the session is automatically aborted.
 * Safe to call with NULL.
 */
TDB_API void tdb_session_close(tdb_session_t* session);

/*
 * Serializes the database catalog schema (tables, columns, indexes, views) as a JSON string.
 * Returns 0 on success and allocates a UTF-8 JSON string in *out_json (caller frees with
 * tdb_free_string). Returns non-zero on failure with optional *out_err.
 */
TDB_API int32_t tdb_schema_json(tdb_handle_t* handle,
                                      char** out_json,
                                      char** out_err);

/*
 * Creates or updates a database-scoped user in __tdb_users using session as actor.
 * role must be "admin", "editor", or "viewer".
 * allowed_tables_csv may be NULL or empty for unrestricted access.
 * Returns 0 on success, non-zero on failure with optional *out_err.
 */
TDB_API int32_t tdb_session_upsert_user(tdb_session_t* session,
                                              const char* username,
                                              const char* password,
                                              const char* role,
                                              const char* allowed_tables_csv,
                                              char** out_err);

/*
 * Authenticates session as a database-scoped user from __tdb_users.
 * On success returns 0 and allocates the user's role string in *out_role (caller frees
 * with tdb_free_string). Returns non-zero on failure with optional *out_err.
 */
TDB_API int32_t tdb_session_authenticate(tdb_session_t* session,
                                               const char* username,
                                               const char* password,
                                               char** out_role,
                                               char** out_err);

/*
 * Sets session's active principal to a parent/server-level user (e.g. "tdb" / "parent_superuser").
 * Returns 0 on success, non-zero on failure with optional *out_err.
 */
TDB_API int32_t tdb_session_set_parent_principal(tdb_session_t* session,
                                                       const char* username,
                                                       const char* role,
                                                       char** out_err);

/*
 * Lists database-scoped users as a JSON array:
 * [{"username":"...","role":"...","allowedTables":["..."]}]
 * Returns 0 on success and allocates UTF-8 JSON in *out_json (caller frees with
 * tdb_free_string). Returns non-zero on failure with optional *out_err.
 */
TDB_API int32_t tdb_session_list_users_json(tdb_session_t* session,
                                                  char** out_json,
                                                  char** out_err);

/*
 * Sets session's active principal to an arbitrary role ("admin", "editor", "viewer")
 * with an optional comma-separated table allowlist (NULL or empty = all tables).
 * Enforced directly by the C++ AST authorizer on all subsequent queries and prepared statements.
 */
TDB_API int32_t tdb_session_set_scoped_principal(tdb_session_t* session,
                                                 const char* username,
                                                 const char* role,
                                                 const char* allowed_tables_csv,
                                                 char** out_err);

/*
 * Performs a consistent, checkpointed online hot backup of handle to dest_path.
 * Returns 0 on success, non-zero on failure with optional *out_err.
 */
TDB_API int32_t tdb_backup_to(tdb_handle_t* handle,
                              const char* dest_path,
                              char** out_err);

#ifdef __cplusplus
}
#endif

#endif /* TDB_C_API_H */
