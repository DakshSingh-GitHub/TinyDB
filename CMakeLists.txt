cmake_minimum_required(VERSION 3.24)

project(TinyDB VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(CTest)
include(GNUInstallDirs)

option(TINYDB_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(TINYDB_BUILD_BENCHMARKS "Build TinyDB benchmarks" ON)
option(TINYDB_BUILD_EXAMPLES "Build TinyDB examples" ON)

add_library(tinydb_core STATIC
    src/common/auth.cpp
    src/common/crypto.cpp
    src/common/serializer.cpp
    src/common/types.cpp
    src/database.cpp
    src/index/bplus_tree.cpp
    src/index/fts_index.cpp
    src/query/catalog.cpp
    src/query/executor.cpp
    src/query/lexer.cpp
    src/query/optimizer.cpp
    src/query/parser.cpp
    src/query/statistics.cpp
    src/query/vectorized.cpp
    src/server/wire_server.cpp
    src/storage/arc_replacer.cpp
    src/storage/buffer_pool.cpp
    src/storage/deserializer.cpp
    src/storage/disk_manager.cpp
    src/storage/serializer.cpp
    src/storage/slotted_page.cpp
    src/transaction/lock_manager.cpp
    src/transaction/mvcc.cpp
    src/transaction/transaction_manager.cpp
    src/transaction/wal_manager.cpp
    src/version.cpp
)
add_library(tinydb::core ALIAS tinydb_core)
add_library(tinydb::tinydb ALIAS tinydb_core)

target_compile_features(tinydb_core PUBLIC cxx_std_23)
set_target_properties(tinydb_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(tinydb_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

function(tinydb_enable_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive-)
    else()
        target_compile_options(${target} PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Wconversion
            -Wshadow
        )
    endif()
endfunction()

function(tinydb_enable_sanitizers target)
    if(NOT TINYDB_ENABLE_SANITIZERS)
        return()
    endif()

    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(${target} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(${target} PRIVATE -fsanitize=address,undefined)
    else()
        message(WARNING "TINYDB_ENABLE_SANITIZERS is not supported by ${CMAKE_CXX_COMPILER_ID}")
    endif()
endfunction()

tinydb_enable_warnings(tinydb_core)
tinydb_enable_sanitizers(tinydb_core)

add_library(tinydb_shared SHARED src/c_api.cpp)
target_link_libraries(tinydb_shared PRIVATE tinydb_core)
target_compile_definitions(tinydb_shared PRIVATE TINYDB_SHARED_EXPORTS)
set_target_properties(tinydb_shared PROPERTIES OUTPUT_NAME "tinydb")
tinydb_enable_warnings(tinydb_shared)
tinydb_enable_sanitizers(tinydb_shared)

add_executable(tinydb main.cpp)
target_link_libraries(tinydb PRIVATE tinydb_core)
tinydb_enable_warnings(tinydb)
tinydb_enable_sanitizers(tinydb)

install(TARGETS tinydb RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES docs/tinydb.1 DESTINATION ${CMAKE_INSTALL_MANDIR}/man1)

if(TINYDB_BUILD_BENCHMARKS)
    add_executable(tinydb_bench benchmarks/bench_main.cpp)
    target_link_libraries(tinydb_bench PRIVATE tinydb_core)
    tinydb_enable_warnings(tinydb_bench)
    tinydb_enable_sanitizers(tinydb_bench)
endif()

if(TINYDB_BUILD_EXAMPLES)
    add_executable(tinydb_quickstart examples/quickstart.cpp)
    target_link_libraries(tinydb_quickstart PRIVATE tinydb_core)
    tinydb_enable_warnings(tinydb_quickstart)
    tinydb_enable_sanitizers(tinydb_quickstart)
endif()

if(BUILD_TESTING)
    include(FetchContent)

    FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG v1.15.2
        GIT_SHALLOW TRUE
    )
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)

    add_subdirectory(tests)
endif()
