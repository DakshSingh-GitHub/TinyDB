include(GoogleTest)

add_executable(tdb_unit_tests
    unit/auth_test.cpp
    unit/bplus_tree_test.cpp
    unit/buffer_pool_test.cpp
    unit/concurrency_mvcc_test.cpp
    unit/disk_manager_test.cpp
    unit/executor_test.cpp
    unit/fts_test.cpp
    unit/optimizer_test.cpp
    unit/parser_test.cpp
    unit/remote_cli_test.cpp
    unit/serialization_test.cpp
    unit/slotted_page_test.cpp
    unit/version_test.cpp
    unit/wal_txn_test.cpp
    ${CMAKE_SOURCE_DIR}/src/cli/pg_proxy.cpp
    ${CMAKE_SOURCE_DIR}/src/cli/remote_client.cpp
)

target_link_libraries(tdb_unit_tests
    PRIVATE
        tdb_core
        GTest::gtest_main
)
tdb_enable_warnings(tdb_unit_tests)
tdb_enable_sanitizers(tdb_unit_tests)
gtest_discover_tests(tdb_unit_tests)

add_executable(tdb_integration_tests
    integration/auth_integration_test.cpp
    integration/mvcc_integration_test.cpp
    integration/sql_integration_test.cpp
)

target_compile_definitions(tdb_integration_tests
    PRIVATE
        TDB_CLI_PATH="$<TARGET_FILE:tdb>"
)

target_link_libraries(tdb_integration_tests
    PRIVATE
        tdb_core
        GTest::gtest_main
)
tdb_enable_warnings(tdb_integration_tests)
tdb_enable_sanitizers(tdb_integration_tests)
gtest_discover_tests(tdb_integration_tests)

add_executable(tdb_recovery_tests
    recovery/fuzz_crash_test.cpp
    recovery/recovery_test.cpp
)

target_link_libraries(tdb_recovery_tests
    PRIVATE
        tdb_core
        GTest::gtest_main
)
tdb_enable_warnings(tdb_recovery_tests)
tdb_enable_sanitizers(tdb_recovery_tests)
gtest_discover_tests(tdb_recovery_tests)
