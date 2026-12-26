#include "tinydb/storage/disk_manager.hpp"

#include <array>
#include <cerrno>
#include <cstring>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace tinydb::storage {

namespace {

#if defined(_WIN32)

using NativeHandle = void*;
constexpr NativeHandle kInvalidNativeHandle = nullptr;

bool is_handle_valid(NativeHandle h) noexcept
{
    return h != nullptr && h != INVALID_HANDLE_VALUE;
}

std::string win_error_message(const std::string& prefix)
{
    const DWORD err = ::GetLastError();
    return prefix + " (Win32 error " + std::to_string(err) + ")";
}

void close_locked_handle(NativeHandle h) noexcept
{
    if (is_handle_valid(h)) {
        OVERLAPPED ov{};
        ::UnlockFileEx(h, 0, MAXDWORD, MAXDWORD, &ov);
        ::CloseHandle(h);
    }
}

Result<void> lock_file_handle(NativeHandle h, const std::filesystem::path& path, const char* label,
                              bool read_only)
{
    OVERLAPPED ov{};
    const DWORD flags =
        LOCKFILE_FAIL_IMMEDIATELY | (read_only ? 0u : LOCKFILE_EXCLUSIVE_LOCK);
    if (!::LockFileEx(h, flags, 0, MAXDWORD, MAXDWORD, &ov)) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_LOCK_VIOLATION) {
            return make_error(ErrorCode::IOError,
                              std::string(label) + " is already locked: " + path.string());
        }
        return make_error(ErrorCode::IOError,
                          win_error_message("Failed to lock " + std::string(label) + " " +
                                            path.string()));
    }
    return {};
}

Result<void> pwrite_all(NativeHandle h, const std::byte* data, std::size_t size, uint64_t offset)
{
    std::size_t written = 0;
    while (written < size) {
        const uint64_t pos = offset + written;
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(pos & 0xFFFFFFFFULL);
        ov.OffsetHigh = static_cast<DWORD>((pos >> 32U) & 0xFFFFFFFFULL);
        const DWORD chunk =
            static_cast<DWORD>(std::min<std::size_t>(size - written, 0x7FFFFFFFU));
        DWORD n = 0;
        if (!::WriteFile(h, data + written, chunk, &n, &ov)) {
            return make_error(ErrorCode::IOError, win_error_message("WriteFile failed"));
        }
        written += static_cast<std::size_t>(n);
    }
    return {};
}

Result<void> pread_all(NativeHandle h, std::byte* out, std::size_t size, uint64_t offset)
{
    std::size_t total = 0;
    while (total < size) {
        const uint64_t pos = offset + total;
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(pos & 0xFFFFFFFFULL);
        ov.OffsetHigh = static_cast<DWORD>((pos >> 32U) & 0xFFFFFFFFULL);
        const DWORD chunk =
            static_cast<DWORD>(std::min<std::size_t>(size - total, 0x7FFFFFFFU));
        DWORD n = 0;
        if (!::ReadFile(h, out + total, chunk, &n, &ov)) {
            return make_error(ErrorCode::IOError, win_error_message("ReadFile failed"));
        }
        if (n == 0) {
            return make_error(ErrorCode::IOError, "Unexpected EOF during ReadFile");
        }
        total += static_cast<std::size_t>(n);
    }
    return {};
}

Result<uint64_t> query_file_size(NativeHandle h, const char* label)
{
    LARGE_INTEGER sz{};
    if (!::GetFileSizeEx(h, &sz)) {
        return make_error(ErrorCode::IOError,
                          win_error_message(std::string("GetFileSizeEx failed on ") + label));
    }
    return static_cast<uint64_t>(sz.QuadPart);
}

Result<void> sync_handle(NativeHandle h, const char* label)
{
    if (!::FlushFileBuffers(h)) {
        return make_error(ErrorCode::IOError,
                          win_error_message(std::string("FlushFileBuffers failed on ") + label));
    }
    return {};
}

Result<void> truncate_handle(NativeHandle h, uint64_t size)
{
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(size);
    if (!::SetFilePointerEx(h, li, nullptr, FILE_BEGIN) || !::SetEndOfFile(h)) {
        return make_error(ErrorCode::IOError, win_error_message("SetEndOfFile failed on wal file"));
    }
    return sync_handle(h, "wal file");
}

#else

using NativeHandle = int;
constexpr NativeHandle kInvalidNativeHandle = -1;

bool is_handle_valid(NativeHandle fd) noexcept
{
    return fd >= 0;
}

std::string errno_message(const std::string& prefix)
{
    return prefix + ": " + std::strerror(errno);
}

void close_locked_handle(NativeHandle fd) noexcept
{
    if (fd >= 0) {
        ::flock(fd, LOCK_UN);
        ::close(fd);
    }
}

Result<void> lock_file_handle(NativeHandle fd, const std::filesystem::path& path, const char* label,
                              bool read_only)
{
    const int op = (read_only ? LOCK_SH : LOCK_EX) | LOCK_NB;
    while (::flock(fd, op) < 0) {
        if (errno == EINTR) {
            continue;
        }
        if (errno == EWOULDBLOCK) {
            return make_error(ErrorCode::IOError,
                              std::string(label) + " is already locked: " + path.string());
        }
        return make_error(ErrorCode::IOError,
                          errno_message("Failed to lock " + std::string(label) + " " +
                                        path.string()));
    }
    return {};
}

Result<void> pwrite_all(NativeHandle fd, const std::byte* data, std::size_t size, uint64_t offset)
{
    std::size_t written = 0;
    while (written < size) {
        const ssize_t n = ::pwrite(fd, data + written, size - written,
                                   static_cast<off_t>(offset + written));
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

Result<void> pread_all(NativeHandle fd, std::byte* out, std::size_t size, uint64_t offset)
{
    std::size_t total = 0;
    while (total < size) {
        const ssize_t n = ::pread(fd, out + total, size - total,
                                  static_cast<off_t>(offset + total));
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

Result<uint64_t> query_file_size(NativeHandle fd, const char* label)
{
    struct stat st{};
    if (::fstat(fd, &st) < 0) {
        return make_error(ErrorCode::IOError,
                          errno_message(std::string("fstat failed on ") + label));
    }
    return static_cast<uint64_t>(st.st_size);
}

Result<void> sync_handle(NativeHandle fd, const char* label)
{
    if (::fsync(fd) < 0) {
        return make_error(ErrorCode::IOError,
                          errno_message(std::string("fsync failed on ") + label));
    }
    return {};
}

Result<void> truncate_handle(NativeHandle fd, uint64_t size)
{
    if (::ftruncate(fd, static_cast<off_t>(size)) < 0) {
        return make_error(ErrorCode::IOError, errno_message("ftruncate failed on wal file"));
    }
    return sync_handle(fd, "wal file after truncate");
}

#endif

} // namespace

DiskManager::DiskManager(std::filesystem::path db_path, std::filesystem::path wal_path,
                         NativeHandle db_fd, NativeHandle wal_fd, PageID num_pages,
                         uint64_t wal_size, bool read_only)
    : db_path_(std::move(db_path))
    , wal_path_(std::move(wal_path))
    , db_fd_(db_fd)
    , wal_fd_(wal_fd)
    , read_only_(read_only)
    , num_pages_(num_pages)
    , wal_size_(wal_size)
{}

DiskManager::~DiskManager()
{
    close();
}

void DiskManager::close() noexcept
{
    std::scoped_lock lock(db_mutex_, wal_mutex_);
    close_locked_handle(db_fd_);
    db_fd_ = kInvalidNativeHandle;
    close_locked_handle(wal_fd_);
    wal_fd_ = kInvalidNativeHandle;
}

Result<std::unique_ptr<DiskManager>> DiskManager::open(const std::filesystem::path& db_path,
                                                       bool read_only)
{
    if (!read_only && db_path.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(db_path.parent_path(), ec);
        if (ec) {
            return make_error(ErrorCode::IOError,
                              "Failed to create parent directory: " + ec.message());
        }
    }

    std::filesystem::path wal_path = db_path;
    wal_path += ".wal";

    NativeHandle db_fd = kInvalidNativeHandle;
    NativeHandle wal_fd = kInvalidNativeHandle;

#if defined(_WIN32)
    const DWORD db_access = read_only ? GENERIC_READ : (GENERIC_READ | GENERIC_WRITE);
    const DWORD db_share = FILE_SHARE_READ | FILE_SHARE_WRITE;
    const DWORD db_disp = read_only ? OPEN_EXISTING : OPEN_ALWAYS;
    db_fd = ::CreateFileW(db_path.c_str(), db_access, db_share, nullptr, db_disp,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
    if (!is_handle_valid(db_fd)) {
        return make_error(ErrorCode::IOError,
                          win_error_message("Failed to open database file " + db_path.string()));
    }
#else
    const int db_flags = read_only ? O_RDONLY : (O_RDWR | O_CREAT);
    db_fd = ::open(db_path.c_str(), db_flags, 0644);
    if (!is_handle_valid(db_fd)) {
        return make_error(ErrorCode::IOError,
                          errno_message("Failed to open database file " + db_path.string()));
    }
#endif

    if (auto lock_res = lock_file_handle(db_fd, db_path, "Database file", read_only); !lock_res) {
        close_locked_handle(db_fd);
        return std::unexpected(lock_res.error());
    }

    uint64_t wal_bytes = 0;
    if (!read_only) {
#if defined(_WIN32)
        wal_fd = ::CreateFileW(wal_path.c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (!is_handle_valid(wal_fd)) {
            close_locked_handle(db_fd);
            return make_error(ErrorCode::IOError,
                              win_error_message("Failed to open WAL file " + wal_path.string()));
        }
#else
        wal_fd = ::open(wal_path.c_str(), O_RDWR | O_CREAT, 0644);
        if (!is_handle_valid(wal_fd)) {
            const int err = errno;
            close_locked_handle(db_fd);
            return make_error(ErrorCode::IOError,
                              "Failed to open WAL file " + wal_path.string() + ": " +
                                  std::strerror(err));
        }
#endif
        if (auto lock_res = lock_file_handle(wal_fd, wal_path, "WAL file", false); !lock_res) {
            close_locked_handle(db_fd);
            close_locked_handle(wal_fd);
            return std::unexpected(lock_res.error());
        }
        auto wal_sz = query_file_size(wal_fd, "wal file");
        if (!wal_sz) {
            close_locked_handle(db_fd);
            close_locked_handle(wal_fd);
            return std::unexpected(wal_sz.error());
        }
        wal_bytes = *wal_sz;
    } else if (std::filesystem::exists(wal_path)) {
#if defined(_WIN32)
        wal_fd = ::CreateFileW(wal_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
#else
        wal_fd = ::open(wal_path.c_str(), O_RDONLY);
#endif
        if (is_handle_valid(wal_fd)) {
            if (auto lock_res = lock_file_handle(wal_fd, wal_path, "WAL file", true); !lock_res) {
                close_locked_handle(db_fd);
                close_locked_handle(wal_fd);
                return std::unexpected(lock_res.error());
            }
            if (auto wal_sz = query_file_size(wal_fd, "wal file"); wal_sz) {
                wal_bytes = *wal_sz;
            }
        }
    }

    auto db_sz = query_file_size(db_fd, "db file");
    if (!db_sz) {
        close_locked_handle(db_fd);
        close_locked_handle(wal_fd);
        return std::unexpected(db_sz.error());
    }

    const uint64_t db_bytes = *db_sz;
    if (db_bytes % PAGE_SIZE != 0) {
        close_locked_handle(db_fd);
        close_locked_handle(wal_fd);
        return make_error(ErrorCode::CorruptPage,
                          "Database file size is not a multiple of PAGE_SIZE");
    }

    const auto num_pages = static_cast<PageID>(db_bytes / PAGE_SIZE);
    return std::unique_ptr<DiskManager>(new DiskManager(
        db_path, std::move(wal_path), db_fd, wal_fd, num_pages, wal_bytes, read_only));
}

Result<void> DiskManager::read_page(PageID page_id, std::span<std::byte, PAGE_SIZE> out)
{
    std::lock_guard lock(db_mutex_);
    if (!is_handle_valid(db_fd_)) {
        return make_error(ErrorCode::IOError, "Database file is closed");
    }
    if (page_id >= num_pages_) {
        return make_error(ErrorCode::InvalidArgument,
                          "read_page out of range: page_id=" + std::to_string(page_id) +
                              ", num_pages=" + std::to_string(num_pages_));
    }
    const uint64_t offset = static_cast<uint64_t>(page_id) * static_cast<uint64_t>(PAGE_SIZE);
    if (auto res = pread_all(db_fd_, out.data(), PAGE_SIZE, offset); !res) {
        return res;
    }
    pages_read_.fetch_add(1, std::memory_order_relaxed);
    return {};
}

Result<void> DiskManager::write_page(PageID page_id, std::span<const std::byte, PAGE_SIZE> data)
{
    if (read_only_) {
        return make_error(ErrorCode::PermissionDenied, "Database is opened in read-only mode");
    }
    std::lock_guard lock(db_mutex_);
    if (!is_handle_valid(db_fd_)) {
        return make_error(ErrorCode::IOError, "Database file is closed");
    }
    if (page_id > num_pages_) {
        return make_error(ErrorCode::InvalidArgument,
                          "write_page beyond end of file: page_id=" + std::to_string(page_id));
    }
    const uint64_t offset = static_cast<uint64_t>(page_id) * static_cast<uint64_t>(PAGE_SIZE);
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
    if (read_only_) {
        return make_error(ErrorCode::PermissionDenied, "Database is opened in read-only mode");
    }
    std::lock_guard lock(db_mutex_);
    if (!is_handle_valid(db_fd_)) {
        return make_error(ErrorCode::IOError, "Database file is closed");
    }
    const PageID new_id = num_pages_;
    static constexpr std::array<std::byte, PAGE_SIZE> kZeroPage{};
    const uint64_t offset = static_cast<uint64_t>(new_id) * static_cast<uint64_t>(PAGE_SIZE);
    if (auto res = pwrite_all(db_fd_, kZeroPage.data(), PAGE_SIZE, offset); !res) {
        return std::unexpected(res.error());
    }
    ++num_pages_;
    pages_written_.fetch_add(1, std::memory_order_relaxed);
    return new_id;
}

Result<void> DiskManager::ensure_page_exists(PageID page_id)
{
    if (read_only_) {
        return make_error(ErrorCode::PermissionDenied, "Database is opened in read-only mode");
    }
    std::lock_guard lock(db_mutex_);
    if (!is_handle_valid(db_fd_)) {
        return make_error(ErrorCode::IOError, "Database file is closed");
    }
    static constexpr std::array<std::byte, PAGE_SIZE> kZeroPage{};
    while (num_pages_ <= page_id) {
        const uint64_t offset =
            static_cast<uint64_t>(num_pages_) * static_cast<uint64_t>(PAGE_SIZE);
        if (auto res = pwrite_all(db_fd_, kZeroPage.data(), PAGE_SIZE, offset); !res) {
            return res;
        }
        ++num_pages_;
    }
    return {};
}

Result<void> DiskManager::sync()
{
    if (read_only_) {
        return {};
    }
    std::lock_guard lock(db_mutex_);
    if (!is_handle_valid(db_fd_)) {
        return make_error(ErrorCode::IOError, "Database file is closed");
    }
    return sync_handle(db_fd_, "db file");
}

Result<uint64_t> DiskManager::append_wal(std::span<const std::byte> data)
{
    if (read_only_) {
        return make_error(ErrorCode::PermissionDenied, "Database is opened in read-only mode");
    }
    std::lock_guard lock(wal_mutex_);
    if (!is_handle_valid(wal_fd_)) {
        return make_error(ErrorCode::IOError, "WAL file is closed");
    }
    if (!data.empty()) {
        if (auto res = pwrite_all(wal_fd_, data.data(), data.size(), wal_size_); !res) {
            return std::unexpected(res.error());
        }
        wal_size_ += data.size();
    }
    return wal_size_;
}

Result<std::vector<std::byte>> DiskManager::read_wal()
{
    std::lock_guard lock(wal_mutex_);
    if (!is_handle_valid(wal_fd_)) {
        if (read_only_) {
            return std::vector<std::byte>{};
        }
        return make_error(ErrorCode::IOError, "WAL file is closed");
    }
    auto sz_res = query_file_size(wal_fd_, "wal file");
    if (!sz_res) {
        return std::unexpected(sz_res.error());
    }
    const auto sz = static_cast<std::size_t>(*sz_res);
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
    if (read_only_) {
        return {};
    }
    std::lock_guard lock(wal_mutex_);
    if (!is_handle_valid(wal_fd_)) {
        return make_error(ErrorCode::IOError, "WAL file is closed");
    }
    return sync_handle(wal_fd_, "wal file");
}

Result<void> DiskManager::truncate_wal(uint64_t size)
{
    if (read_only_) {
        return make_error(ErrorCode::PermissionDenied, "Database is opened in read-only mode");
    }
    std::lock_guard lock(wal_mutex_);
    if (!is_handle_valid(wal_fd_)) {
        return make_error(ErrorCode::IOError, "WAL file is closed");
    }
    if (auto res = truncate_handle(wal_fd_, size); !res) {
        return res;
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
