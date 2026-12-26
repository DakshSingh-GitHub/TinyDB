#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

#include "tinydb/common/types.hpp"

namespace tinydb {

inline constexpr std::size_t PAGE_SIZE = 4096;
inline constexpr std::size_t DEFAULT_BUFFER_POOL_SIZE = 128;
inline constexpr PageID CATALOG_PAGE_ID = 0;

// File format header constants ("TDB1", "TDBE", "TWAL", "TWE1")
inline constexpr uint32_t DB_MAGIC = 0x54444231U;
inline constexpr uint32_t DB_ENC_MAGIC = 0x54444245U;
inline constexpr uint32_t WAL_MAGIC = 0x5457414CU;
inline constexpr uint32_t WAL_ENC_MAGIC = 0x54574531U;
inline constexpr uint16_t DB_FORMAT_VERSION_V1 = 1;
inline constexpr uint16_t DB_FORMAT_VERSION = 2;

struct Config {
    std::size_t buffer_pool_size{DEFAULT_BUFFER_POOL_SIZE};
    bool sync_on_commit{true};
    bool read_only{false};
    std::size_t work_mem_bytes{4 * 1024 * 1024};
    std::filesystem::path temp_dir{};
    std::string encryption_key{};
    uint32_t group_commit_linger_us{0};
    std::size_t mmap_size_bytes{0};
};

} // namespace tinydb
