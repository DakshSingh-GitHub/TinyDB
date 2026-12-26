#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>
#include <vector>

#include "tinydb/common/config.hpp"
#include "tinydb/common/crypto.hpp"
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
        const std::filesystem::path& db_path, bool read_only = false,
        std::string_view encryption_key = {}, std::size_t mmap_size_bytes = 0);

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
    [[nodiscard]] bool is_read_only() const noexcept { return read_only_; }
    [[nodiscard]] bool is_encrypted() const noexcept { return encrypted_; }
    [[nodiscard]] std::size_t mapped_bytes() const noexcept { return mapped_bytes_; }

    void close() noexcept;

private:
#if defined(_WIN32)
    using NativeHandle = void*;
    static constexpr NativeHandle kInvalidHandle = nullptr;
#else
    using NativeHandle = int;
    static constexpr NativeHandle kInvalidHandle = -1;
#endif

    DiskManager(std::filesystem::path db_path, std::filesystem::path wal_path, NativeHandle db_fd,
                NativeHandle wal_fd, PageID num_pages, uint64_t wal_size, bool read_only,
                bool encrypted, crypto::Aes256Key enc_key, const std::byte* mmap_base,
                std::size_t mapped_bytes, NativeHandle mmap_handle = kInvalidHandle);

    void unmap_locked() noexcept;

    std::filesystem::path db_path_;
    std::filesystem::path wal_path_;
    NativeHandle db_fd_{kInvalidHandle};
    NativeHandle wal_fd_{kInvalidHandle};
    NativeHandle mmap_handle_{kInvalidHandle};
    const std::byte* mmap_base_{nullptr};
    std::size_t mapped_bytes_{0};
    bool read_only_{false};
    bool encrypted_{false};
    crypto::Aes256Key enc_key_{};

    mutable std::mutex db_mutex_;
    mutable std::mutex wal_mutex_;

    PageID num_pages_{0};
    uint64_t wal_size_{0};
    std::atomic<uint64_t> pages_read_{0};
    std::atomic<uint64_t> pages_written_{0};
};

} // namespace tinydb::storage
