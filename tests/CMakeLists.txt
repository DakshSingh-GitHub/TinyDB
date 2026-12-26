include(GoogleTest)

add_executable(tinydb_unit_tests
    unit/auth_test.cpp
    unit/bplus_tree_test.cpp
    unit/buffer_pool_test.cpp
    unit/concurrency_mvcc_test.cpp
    unit/disk_manager_test.cpp
    unit/executor_test.cpp
    unit/optimizer_test.cpp
    unit/parser_test.cpp
    unit/serialization_test.cpp
    unit/slotted_page_test.cpp
    unit/version_test.cpp
    unit/wal_txn_test.cpp
)

target_link_libraries(tinydb_unit_tests
    PRIVATE
        tinydb_core
        GTest::gtest_main
)
tinydb_enable_warnings(tinydb_unit_tests)
tinydb_enable_sanitizers(tinydb_unit_tests)
gtest_discover_tests(tinydb_unit_tests)

add_executable(tinydb_integration_tests
    integration/auth_integration_test.cpp
    integration/mvcc_integration_test.cpp
    integration/sql_integration_test.cpp
)

target_compile_definitions(tinydb_integration_tests
    PRIVATE
        TINYDB_CLI_PATH="$<TARGET_FILE:tinydb>"
)

target_link_libraries(tinydb_integration_tests
    PRIVATE
        tinydb_core
        GTest::gtest_main
)
tinydb_enable_warnings(tinydb_integration_tests)
tinydb_enable_sanitizers(tinydb_integration_tests)
gtest_discover_tests(tinydb_integration_tests)

add_executable(tinydb_recovery_tests
    recovery/recovery_test.cpp
)

target_link_libraries(tinydb_recovery_tests
    PRIVATE
        tinydb_core
        GTest::gtest_main
)
tinydb_enable_warnings(tinydb_recovery_tests)
tinydb_enable_sanitizers(tinydb_recovery_tests)
gtest_discover_tests(tinydb_recovery_tests)
