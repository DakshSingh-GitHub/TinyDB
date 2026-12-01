#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

#include "tinydb/common/config.hpp"
#include "tinydb/common/status.hpp"
#include "tinydb/common/types.hpp"

namespace tinydb::storage {

class DiskManager {
public:
    ~DiskManager();

    DiskManager(const DiskManager&) = delete;
    DiskManager& operator=(const DiskManager&) = delete;
    DiskManager(DiskManager&&) = delete;
    DiskManager& operator=(DiskManager&&) = delete;

    [[nodiscard]] static Result<std::unique_ptr<DiskManager>> open(
        const std::filesystem::path& db_path);

    [[nodiscard]] Result<void> read_page(PageID page_id, std::span<std::byte, PAGE_SIZE> out);
    [[nodiscard]] Result<void> write_page(PageID page_id,
                                          std::span<const std::byte, PAGE_SIZE> data);
    [[nodiscard]] Result<PageID> allocate_page();
    [[nodiscard]] Result<void> ensure_page_exists(PageID page_id);
    [[nodiscard]] Result<void> sync();

    [[nodiscard]] Result<uint64_t> append_wal(std::span<const std::byte> data);
    [[nodiscard]] Result<std::vector<std::byte>> read_wal();
    [[nodiscard]] Result<void> sync_wal();
    [[nodiscard]] Result<void> truncate_wal(uint64_t size = 0);

    [[nodiscard]] PageID num_pages() const noexcept;
    [[nodiscard]] uint64_t wal_size() const noexcept;
    [[nodiscard]] uint64_t pages_read() const noexcept { return pages_read_.load(); }
    [[nodiscard]] uint64_t pages_written() const noexcept { return pages_written_.load(); }

    [[nodiscard]] const std::filesystem::path& db_path() const noexcept { return db_path_; }
    [[nodiscard]] const std::filesystem::path& wal_path() const noexcept { return wal_path_; }

    void close() noexcept;

private:
    DiskManager(std::filesystem::path db_path, std::filesystem::path wal_path, int db_fd,
                int wal_fd, PageID num_pages, uint64_t wal_size);

    std::filesystem::path db_path_;
    std::filesystem::path wal_path_;
    int db_fd_{-1};
    int wal_fd_{-1};

    mutable std::mutex db_mutex_;
    mutable std::mutex wal_mutex_;

    PageID num_pages_{0};
    uint64_t wal_size_{0};
    std::atomic<uint64_t> pages_read_{0};
    std::atomic<uint64_t> pages_written_{0};
};

} // namespace tinydb::storage
