add_executable(tinydb_unit_tests
    unit/version_test.cpp
)

target_link_libraries(tinydb_unit_tests
    PRIVATE
        tinydb::tinydb
        GTest::gtest_main
)

tinydb_enable_warnings(tinydb_unit_tests)
tinydb_enable_sanitizers(tinydb_unit_tests)

include(GoogleTest)
gtest_discover_tests(tinydb_unit_tests)
