#ifndef TINYDB_C_API_H
#define TINYDB_C_API_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
#if defined(TINYDB_SHARED_EXPORTS)
#define TINYDB_API __declspec(dllexport)
#else
#define TINYDB_API __declspec(dllimport)
#endif
#elif defined(__GNUC__) || defined(__clang__)
#define TINYDB_API __attribute__((visibility("default")))
#else
#define TINYDB_API
#endif

#define TINYDB_ABI_VERSION 5u

enum tinydb_data_type {
    TINYDB_TYPE_NULL = 0,
    TINYDB_TYPE_INT64 = 1,
    TINYDB_TYPE_DOUBLE = 2,
    TINYDB_TYPE_VARCHAR = 3,
    TINYDB_TYPE_BOOL = 4,
    TINYDB_TYPE_BLOB = 5,
    TINYDB_TYPE_TIMESTAMP = 6,
    TINYDB_TYPE_DATE = 7,
    TINYDB_TYPE_JSON = 8,
    TINYDB_TYPE_NUMERIC = 9,
    TINYDB_TYPE_UUID = 10
};

enum tinydb_error_code {
    TINYDB_ERR_IO = 0,
    TINYDB_ERR_CORRUPT_PAGE = 1,
    TINYDB_ERR_OUT_OF_MEMORY = 2,
    TINYDB_ERR_KEY_NOT_FOUND = 3,
    TINYDB_ERR_DUPLICATE_KEY = 4,
    TINYDB_ERR_SYNTAX = 5,
    TINYDB_ERR_SEMANTIC = 6,
    TINYDB_ERR_CONSTRAINT_VIOLATION = 7,
    TINYDB_ERR_TX_ABORTED = 8,
    TINYDB_ERR_DEADLOCK = 9,
    TINYDB_ERR_SERIALIZATION_FAILURE = 10,
    TINYDB_ERR_INVALID_ARGUMENT = 11,
    TINYDB_ERR_PERMISSION_DENIED = 12
};

typedef struct tinydb_handle tinydb_handle_t;
typedef struct tinydb_session tinydb_session_t;
typedef struct tinydb_cursor tinydb_cursor_t;

typedef struct tinydb_cell {
    int64_t int_val;
    double double_val;
    const char* str_val;
    size_t str_len;
    uint8_t type;
    uint8_t bool_val;
    uint8_t _pad[6];
} tinydb_cell_t;

typedef struct tinydb_result {
    const char* message;
    const char** columns;
    tinydb_cell_t* cells;
    uint64_t affected_rows;
    double elapsed_ms;
    size_t num_cols;
    size_t num_rows;
    int32_t ok;
    int32_t error_code;
    uint8_t used_index;
    uint8_t _pad[7];
} tinydb_result_t;

TINYDB_API uint32_t tinydb_abi_version(void);

/*
 * Opens or creates a TinyDB database at db_path.
 * Returns 0 on success and populates *out_handle.
 * Returns a non-zero status on failure and optionally allocates an error
 * string in *out_err (caller frees with tinydb_free_string).
 */
TINYDB_API int32_t tinydb_open(const char* db_path, tinydb_handle_t** out_handle, char** out_err);

/*
 * Opens or creates an AES-256-GCM encrypted TinyDB database at db_path.
 * If encryption_key is NULL or empty, behaves like tinydb_open.
 * Returns 0 on success and populates *out_handle.
 */
TINYDB_API int32_t tinydb_open_encrypted(const char* db_path,
                                         const char* encryption_key,
                                         tinydb_handle_t** out_handle,
                                         char** out_err);

/*
 * Executes one or more SQL statements against handle.
 * Returns a heap-allocated tinydb_result_t (caller frees with tinydb_free_result),
 * or NULL only on catastrophic out-of-memory.
 */
TINYDB_API tinydb_result_t* tinydb_exec(tinydb_handle_t* handle, const char* sql);

/*
 * Triggers a database checkpoint.
 * Returns 0 on success, non-zero on failure (with optional *out_err).
 */
TINYDB_API int32_t tinydb_checkpoint(tinydb_handle_t* handle, char** out_err);

/*
 * Returns 1 if handle currently has an active explicit transaction, 0 otherwise.
 */
TINYDB_API uint8_t tinydb_in_transaction(tinydb_handle_t* handle);

/*
 * Frees a tinydb_result_t returned by tinydb_exec. Safe to call with NULL.
 */
TINYDB_API void tinydb_free_result(tinydb_result_t* result);

/*
 * Frees a C string allocated by tinydb_open or tinydb_checkpoint. Safe to call with NULL.
 */
TINYDB_API void tinydb_free_string(char* str);

/*
 * Closes and frees a tinydb_handle_t returned by tinydb_open. Safe to call with NULL.
 */
TINYDB_API void tinydb_close(tinydb_handle_t* handle);

/*
 * Opens a new independent MVCC session on handle.
 * Returns 0 on success and populates *out_session.
 * Returns a non-zero status on failure and optionally allocates an error
 * string in *out_err (caller frees with tinydb_free_string).
 */
TINYDB_API int32_t tinydb_session_open(tinydb_handle_t* handle,
                                       tinydb_session_t** out_session,
                                       char** out_err);

/*
 * Executes one or more SQL statements against session.
 * Returns a heap-allocated tinydb_result_t (caller frees with tinydb_free_result),
 * or NULL only on catastrophic out-of-memory.
 */
TINYDB_API tinydb_result_t* tinydb_session_exec(tinydb_session_t* session, const char* sql);

/*
 * Returns 1 if session currently has an active explicit transaction, 0 otherwise.
 */
TINYDB_API uint8_t tinydb_session_in_transaction(tinydb_session_t* session);

/*
 * Prepares a single parameterized SQL statement (? or $1, $2, ...) on session.
 * Returns 0 on success and populates *out_stmt_id and optional *out_param_count.
 * Returns non-zero on failure with optional *out_err (caller frees with tinydb_free_string).
 */
TINYDB_API int32_t tinydb_session_prepare(tinydb_session_t* session,
                                          const char* sql,
                                          uint64_t* out_stmt_id,
                                          uint32_t* out_param_count,
                                          char** out_err);

/*
 * Executes a previously prepared statement with an array of bound tinydb_cell_t parameters.
 * Returns a heap-allocated tinydb_result_t (caller frees with tinydb_free_result).
 */
TINYDB_API tinydb_result_t* tinydb_session_exec_prepared(tinydb_session_t* session,
                                                         uint64_t stmt_id,
                                                         const tinydb_cell_t* params,
                                                         size_t num_params);

/*
 * Closes and frees a prepared statement on session.
 * Returns 0 on success, non-zero on failure with optional *out_err.
 */
TINYDB_API int32_t tinydb_session_close_prepared(tinydb_session_t* session,
                                                 uint64_t stmt_id,
                                                 char** out_err);

/*
 * Opens a pull-based streaming cursor for a SELECT statement on session.
 * Returns 0 on success and populates *out_cursor.
 */
TINYDB_API int32_t tinydb_cursor_open(tinydb_session_t* session,
                                      const char* sql,
                                      tinydb_cursor_t** out_cursor,
                                      char** out_err);

/*
 * Opens a pull-based streaming cursor for a prepared SELECT statement on session.
 * Returns 0 on success and populates *out_cursor.
 */
TINYDB_API int32_t tinydb_cursor_open_prepared(tinydb_session_t* session,
                                               uint64_t stmt_id,
                                               const tinydb_cell_t* params,
                                               size_t num_params,
                                               tinydb_cursor_t** out_cursor,
                                               char** out_err);

/*
 * Fetches up to max_rows rows into a newly allocated tinydb_result_t (caller frees with
 * tinydb_free_result). Sets *out_has_more = 1 if more rows remain, 0 at EOF.
 */
TINYDB_API tinydb_result_t* tinydb_cursor_fetch(tinydb_cursor_t* cursor,
                                                uint32_t max_rows,
                                                uint8_t* out_has_more);

/*
 * Closes and frees a tinydb_cursor_t. Safe to call with NULL.
 */
TINYDB_API void tinydb_cursor_close(tinydb_cursor_t* cursor);

/*
 * Closes and frees a tinydb_session_t returned by tinydb_session_open.
 * Any uncommitted transaction on the session is automatically aborted.
 * Safe to call with NULL.
 */
TINYDB_API void tinydb_session_close(tinydb_session_t* session);

/*
 * Serializes the database catalog schema (tables, columns, indexes, views) as a JSON string.
 * Returns 0 on success and allocates a UTF-8 JSON string in *out_json (caller frees with
 * tinydb_free_string). Returns non-zero on failure with optional *out_err.
 */
TINYDB_API int32_t tinydb_schema_json(tinydb_handle_t* handle,
                                      char** out_json,
                                      char** out_err);

/*
 * Creates or updates a database-scoped user in __tinydb_users using session as actor.
 * role must be "admin", "editor", or "viewer".
 * allowed_tables_csv may be NULL or empty for unrestricted access.
 * Returns 0 on success, non-zero on failure with optional *out_err.
 */
TINYDB_API int32_t tinydb_session_upsert_user(tinydb_session_t* session,
                                              const char* username,
                                              const char* password,
                                              const char* role,
                                              const char* allowed_tables_csv,
                                              char** out_err);

/*
 * Authenticates session as a database-scoped user from __tinydb_users.
 * On success returns 0 and allocates the user's role string in *out_role (caller frees
 * with tinydb_free_string). Returns non-zero on failure with optional *out_err.
 */
TINYDB_API int32_t tinydb_session_authenticate(tinydb_session_t* session,
                                               const char* username,
                                               const char* password,
                                               char** out_role,
                                               char** out_err);

/*
 * Sets session's active principal to a parent/server-level user (e.g. "tdb" / "parent_superuser").
 * Returns 0 on success, non-zero on failure with optional *out_err.
 */
TINYDB_API int32_t tinydb_session_set_parent_principal(tinydb_session_t* session,
                                                       const char* username,
                                                       const char* role,
                                                       char** out_err);

/*
 * Lists database-scoped users as a JSON array:
 * [{"username":"...","role":"...","allowedTables":["..."]}]
 * Returns 0 on success and allocates UTF-8 JSON in *out_json (caller frees with
 * tinydb_free_string). Returns non-zero on failure with optional *out_err.
 */
TINYDB_API int32_t tinydb_session_list_users_json(tinydb_session_t* session,
                                                  char** out_json,
                                                  char** out_err);

#ifdef __cplusplus
}
#endif

#endif /* TINYDB_C_API_H */
