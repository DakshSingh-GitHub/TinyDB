#include "tinydb/storage/disk_manager.hpp"

#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tinydb::storage {

namespace {

std::string errno_message(const std::string& prefix)
{
    return prefix + ": " + std::strerror(errno);
}

Result<void> pwrite_all(int fd, const std::byte* data, std::size_t size, off_t offset)
{
    std::size_t written = 0;
    while (written < size) {
        const ssize_t n = ::pwrite(fd, data + written, size - written,
                                   offset + static_cast<off_t>(written));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return make_error(ErrorCode::IOError, errno_message("pwrite failed"));
        }
        written += static_cast<std::size_t>(n);
    }
    return {};
}

Result<void> pread_all(int fd, std::byte* out, std::size_t size, off_t offset)
{
    std::size_t total = 0;
    while (total < size) {
        const ssize_t n = ::pread(fd, out + total, size - total,
                                  offset + static_cast<off_t>(total));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return make_error(ErrorCode::IOError, errno_message("pread failed"));
        }
        if (n == 0) {
            return make_error(ErrorCode::IOError, "Unexpected EOF during pread");
        }
        total += static_cast<std::size_t>(n);
    }
    return {};
}

} // namespace

DiskManager::DiskManager(std::filesystem::path db_path, std::filesystem::path wal_path, int db_fd,
                         int wal_fd, PageID num_pages, uint64_t wal_size)
    : db_path_(std::move(db_path))
    , wal_path_(std::move(wal_path))
    , db_fd_(db_fd)
    , wal_fd_(wal_fd)
    , num_pages_(num_pages)
    , wal_size_(wal_size)
{}

DiskManager::~DiskManager()
{
    close();
}

void DiskManager::close() noexcept
{
    if (db_fd_ >= 0) {
        ::close(db_fd_);
        db_fd_ = -1;
    }
    if (wal_fd_ >= 0) {
        ::close(wal_fd_);
        wal_fd_ = -1;
    }
}

Result<std::unique_ptr<DiskManager>> DiskManager::open(const std::filesystem::path& db_path)
{
    if (db_path.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(db_path.parent_path(), ec);
        if (ec) {
            return make_error(ErrorCode::IOError,
                              "Failed to create parent directory: " + ec.message());
        }
    }

    std::filesystem::path wal_path = db_path;
    wal_path += ".wal";

    const int db_fd = ::open(db_path.c_str(), O_RDWR | O_CREAT, 0644);
    if (db_fd < 0) {
        return make_error(ErrorCode::IOError,
                          errno_message("Failed to open database file " + db_path.string()));
    }

    const int wal_fd = ::open(wal_path.c_str(), O_RDWR | O_CREAT, 0644);
    if (wal_fd < 0) {
        ::close(db_fd);
        return make_error(ErrorCode::IOError,
                          errno_message("Failed to open WAL file " + wal_path.string()));
    }

    struct stat db_st{};
    if (::fstat(db_fd, &db_st) < 0) {
        ::close(db_fd);
        ::close(wal_fd);
        return make_error(ErrorCode::IOError, errno_message("fstat failed on db file"));
    }

    struct stat wal_st{};
    if (::fstat(wal_fd, &wal_st) < 0) {
        ::close(db_fd);
        ::close(wal_fd);
        return make_error(ErrorCode::IOError, errno_message("fstat failed on wal file"));
    }

    const auto db_bytes = static_cast<uint64_t>(db_st.st_size);
    if (db_bytes % PAGE_SIZE != 0) {
        ::close(db_fd);
        ::close(wal_fd);
        return make_error(ErrorCode::CorruptPage,
                          "Database file size is not a multiple of PAGE_SIZE");
    }

    const auto num_pages = static_cast<PageID>(db_bytes / PAGE_SIZE);
    const auto wal_bytes = static_cast<uint64_t>(wal_st.st_size);

    return std::unique_ptr<DiskManager>(
        new DiskManager(db_path, std::move(wal_path), db_fd, wal_fd, num_pages, wal_bytes));
}

Result<void> DiskManager::read_page(PageID page_id, std::span<std::byte, PAGE_SIZE> out)
{
    std::lock_guard lock(db_mutex_);
    if (db_fd_ < 0) {
        return make_error(ErrorCode::IOError, "Database file is closed");
    }
    if (page_id >= num_pages_) {
        return make_error(ErrorCode::InvalidArgument,
                          "read_page out of range: page_id=" + std::to_string(page_id) +
                              ", num_pages=" + std::to_string(num_pages_));
    }
    const off_t offset = static_cast<off_t>(page_id) * static_cast<off_t>(PAGE_SIZE);
    if (auto res = pread_all(db_fd_, out.data(), PAGE_SIZE, offset); !res) {
        return res;
    }
    pages_read_.fetch_add(1, std::memory_order_relaxed);
    return {};
}

Result<void> DiskManager::write_page(PageID page_id, std::span<const std::byte, PAGE_SIZE> data)
{
    std::lock_guard lock(db_mutex_);
    if (db_fd_ < 0) {
        return make_error(ErrorCode::IOError, "Database file is closed");
    }
    if (page_id > num_pages_) {
        return make_error(ErrorCode::InvalidArgument,
                          "write_page beyond end of file: page_id=" + std::to_string(page_id));
    }
    const off_t offset = static_cast<off_t>(page_id) * static_cast<off_t>(PAGE_SIZE);
    if (auto res = pwrite_all(db_fd_, data.data(), PAGE_SIZE, offset); !res) {
        return res;
    }
    if (page_id == num_pages_) {
        ++num_pages_;
    }
    pages_written_.fetch_add(1, std::memory_order_relaxed);
    return {};
}

Result<PageID> DiskManager::allocate_page()
{
    std::lock_guard lock(db_mutex_);
    if (db_fd_ < 0) {
        return make_error(ErrorCode::IOError, "Database file is closed");
    }
    const PageID new_id = num_pages_;
    static constexpr std::array<std::byte, PAGE_SIZE> kZeroPage{};
    const off_t offset = static_cast<off_t>(new_id) * static_cast<off_t>(PAGE_SIZE);
    if (auto res = pwrite_all(db_fd_, kZeroPage.data(), PAGE_SIZE, offset); !res) {
        return std::unexpected(res.error());
    }
    ++num_pages_;
    pages_written_.fetch_add(1, std::memory_order_relaxed);
    return new_id;
}

Result<void> DiskManager::ensure_page_exists(PageID page_id)
{
    std::lock_guard lock(db_mutex_);
    if (db_fd_ < 0) {
        return make_error(ErrorCode::IOError, "Database file is closed");
    }
    static constexpr std::array<std::byte, PAGE_SIZE> kZeroPage{};
    while (num_pages_ <= page_id) {
        const off_t offset = static_cast<off_t>(num_pages_) * static_cast<off_t>(PAGE_SIZE);
        if (auto res = pwrite_all(db_fd_, kZeroPage.data(), PAGE_SIZE, offset); !res) {
            return res;
        }
        ++num_pages_;
    }
    return {};
}

Result<void> DiskManager::sync()
{
    std::lock_guard lock(db_mutex_);
    if (db_fd_ < 0) {
        return make_error(ErrorCode::IOError, "Database file is closed");
    }
    if (::fsync(db_fd_) < 0) {
        return make_error(ErrorCode::IOError, errno_message("fsync failed on db file"));
    }
    return {};
}

Result<uint64_t> DiskManager::append_wal(std::span<const std::byte> data)
{
    std::lock_guard lock(wal_mutex_);
    if (wal_fd_ < 0) {
        return make_error(ErrorCode::IOError, "WAL file is closed");
    }
    if (!data.empty()) {
        if (auto res = pwrite_all(wal_fd_, data.data(), data.size(), static_cast<off_t>(wal_size_));
            !res) {
            return std::unexpected(res.error());
        }
        wal_size_ += data.size();
    }
    return wal_size_;
}

Result<std::vector<std::byte>> DiskManager::read_wal()
{
    std::lock_guard lock(wal_mutex_);
    if (wal_fd_ < 0) {
        return make_error(ErrorCode::IOError, "WAL file is closed");
    }
    struct stat st{};
    if (::fstat(wal_fd_, &st) < 0) {
        return make_error(ErrorCode::IOError, errno_message("fstat failed on wal file"));
    }
    const auto sz = static_cast<std::size_t>(st.st_size);
    wal_size_ = sz;
    std::vector<std::byte> buf(sz);
    if (sz > 0) {
        if (auto res = pread_all(wal_fd_, buf.data(), sz, 0); !res) {
            return std::unexpected(res.error());
        }
    }
    return buf;
}

Result<void> DiskManager::sync_wal()
{
    std::lock_guard lock(wal_mutex_);
    if (wal_fd_ < 0) {
        return make_error(ErrorCode::IOError, "WAL file is closed");
    }
    if (::fsync(wal_fd_) < 0) {
        return make_error(ErrorCode::IOError, errno_message("fsync failed on wal file"));
    }
    return {};
}

Result<void> DiskManager::truncate_wal(uint64_t size)
{
    std::lock_guard lock(wal_mutex_);
    if (wal_fd_ < 0) {
        return make_error(ErrorCode::IOError, "WAL file is closed");
    }
    if (::ftruncate(wal_fd_, static_cast<off_t>(size)) < 0) {
        return make_error(ErrorCode::IOError, errno_message("ftruncate failed on wal file"));
    }
    if (::fsync(wal_fd_) < 0) {
        return make_error(ErrorCode::IOError, errno_message("fsync failed after truncate_wal"));
    }
    wal_size_ = size;
    return {};
}

PageID DiskManager::num_pages() const noexcept
{
    std::lock_guard lock(db_mutex_);
    return num_pages_;
}

uint64_t DiskManager::wal_size() const noexcept
{
    std::lock_guard lock(wal_mutex_);
    return wal_size_;
}

} // namespace tinydb::storage
