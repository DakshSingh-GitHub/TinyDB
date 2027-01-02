#include "tdb/storage/disk_manager.hpp"

#include <array>
#include <cerrno>
#include <cstring>
#include <string_view>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace tdb::storage {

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
#if !defined(__EMSCRIPTEN__)
        ::flock(fd, LOCK_UN);
#endif
        ::close(fd);
    }
}

Result<void> lock_file_handle(NativeHandle fd, const std::filesystem::path& path, const char* label,
                              bool read_only)
{
#if defined(__EMSCRIPTEN__)
    (void)fd;
    (void)path;
    (void)label;
    (void)read_only;
    return {};
#else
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
#endif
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

constexpr std::size_t kEncHeaderSize = PAGE_SIZE; // 4096
constexpr uint16_t kEncVersion = 1;
constexpr uint16_t kEncCipherAes256Gcm = 1;
constexpr std::size_t kEncPageSlotSize =
    crypto::kGcmNonceSize + PAGE_SIZE + crypto::kGcmTagSize + 4; // 4128
constexpr std::size_t kEncWalFrameOverhead =
    4 + 4 + crypto::kGcmNonceSize + crypto::kGcmTagSize; // 36
// Immutable 16-byte on-disk format verification plaintext for encrypted .db headers.
constexpr std::string_view kKeyCheckPlaintext = "TINYDB_KEY_CHECK";

void write_u16_le(uint8_t* p, uint16_t v) noexcept
{
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
}

void write_u32_be(uint8_t* p, uint32_t v) noexcept
{
    p[0] = static_cast<uint8_t>((v >> 24) & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xffu);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xffu);
    p[3] = static_cast<uint8_t>(v & 0xffu);
}

uint32_t read_u32_be(const uint8_t* p) noexcept
{
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

void write_u32_le(uint8_t* p, uint32_t v) noexcept
{
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xffu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xffu);
}

void write_u64_le(uint8_t* p, uint64_t v) noexcept
{
    for (std::size_t i = 0; i < 8; ++i) {
        p[i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xffu);
    }
}

uint16_t read_u16_le(const uint8_t* p) noexcept
{
    return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
}

uint32_t read_u32_le(const uint8_t* p) noexcept
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

std::array<uint8_t, 8> make_page_aad(PageID page_id) noexcept
{
    std::array<uint8_t, 8> aad{};
    write_u32_le(aad.data(), page_id);
    aad[4] = 'T';
    aad[5] = 'D';
    aad[6] = 'B';
    aad[7] = 'P';
    return aad;
}

std::array<uint8_t, 12> make_wal_aad(uint64_t file_offset) noexcept
{
    std::array<uint8_t, 12> aad{};
    write_u64_le(aad.data(), file_offset);
    aad[8] = 'T';
    aad[9] = 'D';
    aad[10] = 'B';
    aad[11] = 'W';
    return aad;
}

void zero_key(crypto::Aes256Key& key) noexcept
{
    volatile uint8_t* p = key.data();
    for (std::size_t i = 0; i < key.size(); ++i) {
        p[i] = 0;
    }
}

Result<crypto::GcmNonce> random_nonce()
{
    auto bytes = crypto::random_bytes(crypto::kGcmNonceSize);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    crypto::GcmNonce nonce{};
    std::memcpy(nonce.data(), bytes->data(), crypto::kGcmNonceSize);
    return nonce;
}

Result<std::array<std::byte, kEncPageSlotSize>> encrypt_page_slot(
    const crypto::Aes256Key& key, PageID page_id, std::span<const std::byte, PAGE_SIZE> plain)
{
    auto nonce = random_nonce();
    if (!nonce) {
        return std::unexpected(nonce.error());
    }
    std::array<std::byte, kEncPageSlotSize> slot{};
    std::memcpy(slot.data(), nonce->data(), crypto::kGcmNonceSize);
    const auto aad = make_page_aad(page_id);
    const std::span<const uint8_t> pt(reinterpret_cast<const uint8_t*>(plain.data()), PAGE_SIZE);
    const std::span<uint8_t> ct(reinterpret_cast<uint8_t*>(slot.data() + crypto::kGcmNonceSize),
                                PAGE_SIZE);
    crypto::GcmTag tag{};
    crypto::aes256_gcm_encrypt(key, *nonce, aad, pt, ct, tag);
    std::memcpy(slot.data() + crypto::kGcmNonceSize + PAGE_SIZE, tag.data(), crypto::kGcmTagSize);
    // Trailing 4 bytes remain zero (reserved).
    return slot;
}

Result<void> decrypt_page_slot(const crypto::Aes256Key& key, PageID page_id,
                               const std::array<std::byte, kEncPageSlotSize>& slot,
                               std::span<std::byte, PAGE_SIZE> out)
{
    crypto::GcmNonce nonce{};
    std::memcpy(nonce.data(), slot.data(), crypto::kGcmNonceSize);
    crypto::GcmTag tag{};
    std::memcpy(tag.data(), slot.data() + crypto::kGcmNonceSize + PAGE_SIZE, crypto::kGcmTagSize);
    const auto aad = make_page_aad(page_id);
    const std::span<const uint8_t> ct(
        reinterpret_cast<const uint8_t*>(slot.data() + crypto::kGcmNonceSize), PAGE_SIZE);
    const std::span<uint8_t> pt(reinterpret_cast<uint8_t*>(out.data()), PAGE_SIZE);
    if (!crypto::aes256_gcm_decrypt(key, nonce, aad, ct, tag, pt)) {
        return make_error(ErrorCode::CorruptPage,
                          "AES-256-GCM authentication failed for page " + std::to_string(page_id));
    }
    return {};
}

} // namespace

DiskManager::DiskManager(std::filesystem::path db_path, std::filesystem::path wal_path,
                         NativeHandle db_fd, NativeHandle wal_fd, PageID num_pages,
                         uint64_t wal_size, bool read_only, bool encrypted,
                         crypto::Aes256Key enc_key, const std::byte* mmap_base,
                         std::size_t mapped_bytes, NativeHandle mmap_handle)
    : db_path_(std::move(db_path))
    , wal_path_(std::move(wal_path))
    , db_fd_(db_fd)
    , wal_fd_(wal_fd)
    , mmap_handle_(mmap_handle)
    , mmap_base_(mmap_base)
    , mapped_bytes_(mapped_bytes)
    , read_only_(read_only)
    , encrypted_(encrypted)
    , enc_key_(enc_key)
    , num_pages_(num_pages)
    , wal_size_(wal_size)
{}

void DiskManager::unmap_locked() noexcept
{
    if (mmap_base_ != nullptr) {
#if defined(_WIN32)
        ::UnmapViewOfFile(mmap_base_);
        if (is_handle_valid(mmap_handle_)) {
            ::CloseHandle(mmap_handle_);
            mmap_handle_ = kInvalidHandle;
        }
#elif !defined(__EMSCRIPTEN__)
        ::munmap(const_cast<std::byte*>(mmap_base_), mapped_bytes_);
        (void)mmap_handle_;
#else
        (void)mmap_handle_;
#endif
        mmap_base_ = nullptr;
        mapped_bytes_ = 0;
    }
}

DiskManager::~DiskManager()
{
    close();
}

void DiskManager::close() noexcept
{
    std::scoped_lock lock(db_mutex_, wal_mutex_);
    unmap_locked();
    close_locked_handle(db_fd_);
    db_fd_ = kInvalidNativeHandle;
    close_locked_handle(wal_fd_);
    wal_fd_ = kInvalidNativeHandle;
    zero_key(enc_key_);
}

Result<std::unique_ptr<DiskManager>> DiskManager::open(const std::filesystem::path& db_path,
                                                       bool read_only,
                                                       std::string_view encryption_key,
                                                       std::size_t mmap_size_bytes)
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
    bool encrypted = false;
    crypto::Aes256Key derived_key{};
    PageID num_pages = 0;

    if (db_bytes == 0) {
        if (!encryption_key.empty()) {
            if (read_only) {
                close_locked_handle(db_fd);
                close_locked_handle(wal_fd);
                return make_error(ErrorCode::InvalidArgument,
                                  "Cannot initialize encrypted database in read-only mode");
            }
            auto salt = crypto::random_bytes(crypto::kPbkdf2SaltSize);
            auto vnonce = random_nonce();
            if (!salt || !vnonce) {
                close_locked_handle(db_fd);
                close_locked_handle(wal_fd);
                return make_error(ErrorCode::IOError, "Failed to generate encryption header salt/nonce");
            }
            const auto dk = crypto::pbkdf2_hmac_sha256(
                encryption_key, *salt, crypto::kPbkdf2Iterations, crypto::kAes256KeySize);
            std::memcpy(derived_key.data(), dk.data(), crypto::kAes256KeySize);

            std::array<uint8_t, kEncHeaderSize> hdr{};
            write_u32_be(hdr.data() + 0, DB_ENC_MAGIC);
            write_u16_le(hdr.data() + 4, kEncVersion);
            write_u16_le(hdr.data() + 6, kEncCipherAes256Gcm);
            write_u32_le(hdr.data() + 8, crypto::kPbkdf2Iterations);
            std::memcpy(hdr.data() + 12, salt->data(), crypto::kPbkdf2SaltSize);
            std::memcpy(hdr.data() + 28, vnonce->data(), crypto::kGcmNonceSize);

            const std::span<const uint8_t> pt(
                reinterpret_cast<const uint8_t*>(kKeyCheckPlaintext.data()),
                kKeyCheckPlaintext.size());
            const std::span<uint8_t> ct(hdr.data() + 40, kKeyCheckPlaintext.size());
            const std::span<const uint8_t> aad(hdr.data(), 28);
            crypto::GcmTag tag{};
            crypto::aes256_gcm_encrypt(derived_key, *vnonce, aad, pt, ct, tag);
            std::memcpy(hdr.data() + 56, tag.data(), crypto::kGcmTagSize);

            if (auto wres = pwrite_all(db_fd, reinterpret_cast<const std::byte*>(hdr.data()),
                                       hdr.size(), 0);
                !wres) {
                zero_key(derived_key);
                close_locked_handle(db_fd);
                close_locked_handle(wal_fd);
                return std::unexpected(wres.error());
            }
            if (auto sres = sync_handle(db_fd, "db file header"); !sres) {
                zero_key(derived_key);
                close_locked_handle(db_fd);
                close_locked_handle(wal_fd);
                return std::unexpected(sres.error());
            }
            encrypted = true;
            num_pages = 0;
        } else {
            encrypted = false;
            num_pages = 0;
        }
    } else {
        std::array<uint8_t, 4> magic_buf{};
        if (db_bytes >= 4) {
            if (auto rres = pread_all(db_fd, reinterpret_cast<std::byte*>(magic_buf.data()), 4, 0);
                !rres) {
                close_locked_handle(db_fd);
                close_locked_handle(wal_fd);
                return std::unexpected(rres.error());
            }
        }
        const uint32_t magic = (db_bytes >= 4) ? read_u32_be(magic_buf.data()) : 0u;
        if (magic == DB_ENC_MAGIC) {
            if (db_bytes < kEncHeaderSize) {
                close_locked_handle(db_fd);
                close_locked_handle(wal_fd);
                return make_error(ErrorCode::CorruptPage,
                                  "Encrypted database header is truncated");
            }
            if (encryption_key.empty()) {
                close_locked_handle(db_fd);
                close_locked_handle(wal_fd);
                return make_error(ErrorCode::PermissionDenied,
                                  "Database is encrypted; encryption key required");
            }
            std::array<uint8_t, kEncHeaderSize> hdr{};
            if (auto rres = pread_all(db_fd, reinterpret_cast<std::byte*>(hdr.data()), hdr.size(), 0);
                !rres) {
                close_locked_handle(db_fd);
                close_locked_handle(wal_fd);
                return std::unexpected(rres.error());
            }
            const uint16_t enc_version = read_u16_le(hdr.data() + 4);
            const uint16_t cipher_id = read_u16_le(hdr.data() + 6);
            const uint32_t kdf_iters = read_u32_le(hdr.data() + 8);
            if (enc_version != kEncVersion || cipher_id != kEncCipherAes256Gcm ||
                kdf_iters < 1000 || kdf_iters > 2'000'000) {
                close_locked_handle(db_fd);
                close_locked_handle(wal_fd);
                return make_error(ErrorCode::CorruptPage,
                                  "Unsupported or corrupted encryption header parameters");
            }

            const std::span<const uint8_t> salt(hdr.data() + 12, crypto::kPbkdf2SaltSize);
            const auto dk = crypto::pbkdf2_hmac_sha256(
                encryption_key, salt, kdf_iters, crypto::kAes256KeySize);
            std::memcpy(derived_key.data(), dk.data(), crypto::kAes256KeySize);

            crypto::GcmNonce vnonce{};
            std::memcpy(vnonce.data(), hdr.data() + 28, crypto::kGcmNonceSize);
            crypto::GcmTag vtag{};
            std::memcpy(vtag.data(), hdr.data() + 56, crypto::kGcmTagSize);
            std::array<uint8_t, 16> check_pt{};
            const std::span<const uint8_t> vct(hdr.data() + 40, check_pt.size());
            const std::span<const uint8_t> aad(hdr.data(), 28);
            const bool key_ok = crypto::aes256_gcm_decrypt(
                                    derived_key, vnonce, aad, vct, vtag, check_pt) &&
                                std::memcmp(check_pt.data(), kKeyCheckPlaintext.data(),
                                            kKeyCheckPlaintext.size()) == 0;
            if (!key_ok) {
                zero_key(derived_key);
                close_locked_handle(db_fd);
                close_locked_handle(wal_fd);
                return make_error(ErrorCode::PermissionDenied,
                                  "Invalid encryption key for database");
            }

            const uint64_t data_bytes = db_bytes - kEncHeaderSize;
            if (data_bytes % kEncPageSlotSize != 0) {
                zero_key(derived_key);
                close_locked_handle(db_fd);
                close_locked_handle(wal_fd);
                return make_error(ErrorCode::CorruptPage,
                                  "Encrypted database file size is not aligned to page slot size");
            }
            num_pages = static_cast<PageID>(data_bytes / kEncPageSlotSize);
            encrypted = true;
        } else {
            if (!encryption_key.empty()) {
                close_locked_handle(db_fd);
                close_locked_handle(wal_fd);
                return make_error(ErrorCode::InvalidArgument,
                                  "Cannot open unencrypted database with an encryption key");
            }
            if (db_bytes % PAGE_SIZE != 0) {
                close_locked_handle(db_fd);
                close_locked_handle(wal_fd);
                return make_error(ErrorCode::CorruptPage,
                                  "Database file size is not a multiple of PAGE_SIZE");
            }
            num_pages = static_cast<PageID>(db_bytes / PAGE_SIZE);
            encrypted = false;
        }
    }

    const std::byte* mmap_base = nullptr;
    std::size_t mapped_bytes = 0;
    NativeHandle mmap_handle = kInvalidHandle;
    if (!encrypted && mmap_size_bytes > 0 && num_pages > 0) {
        const uint64_t db_total_bytes = static_cast<uint64_t>(num_pages) * PAGE_SIZE;
        const std::size_t map_len =
            static_cast<std::size_t>(std::min<uint64_t>(db_total_bytes, mmap_size_bytes));
        if (map_len >= PAGE_SIZE) {
#if defined(_WIN32)
            const DWORD hi = static_cast<DWORD>((static_cast<uint64_t>(map_len) >> 32U) & 0xFFFFFFFFU);
            const DWORD lo = static_cast<DWORD>(static_cast<uint64_t>(map_len) & 0xFFFFFFFFU);
            HANDLE mapping = ::CreateFileMappingW(db_fd, nullptr, PAGE_READONLY, hi, lo, nullptr);
            if (mapping != nullptr) {
                void* view = ::MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, map_len);
                if (view != nullptr) {
                    mmap_handle = mapping;
                    mmap_base = static_cast<const std::byte*>(view);
                    mapped_bytes = map_len;
                } else {
                    ::CloseHandle(mapping);
                }
            }
#elif !defined(__EMSCRIPTEN__)
            void* view = ::mmap(nullptr, map_len, PROT_READ, MAP_SHARED, db_fd, 0);
            if (view != MAP_FAILED) {
                mmap_base = static_cast<const std::byte*>(view);
                mapped_bytes = map_len;
            }
#else
            (void)map_len;
#endif
        }
    }

    return std::unique_ptr<DiskManager>(new DiskManager(
        db_path, std::move(wal_path), db_fd, wal_fd, num_pages, wal_bytes, read_only,
        encrypted, derived_key, mmap_base, mapped_bytes, mmap_handle));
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
    if (encrypted_) {
        const uint64_t offset = kEncHeaderSize +
                                static_cast<uint64_t>(page_id) *
                                    static_cast<uint64_t>(kEncPageSlotSize);
        std::array<std::byte, kEncPageSlotSize> slot{};
        if (auto res = pread_all(db_fd_, slot.data(), slot.size(), offset); !res) {
            return res;
        }
        if (auto dec = decrypt_page_slot(enc_key_, page_id, slot, out); !dec) {
            return dec;
        }
    } else {
        const uint64_t offset = static_cast<uint64_t>(page_id) * static_cast<uint64_t>(PAGE_SIZE);
        if (mmap_base_ != nullptr && offset + PAGE_SIZE <= mapped_bytes_) {
            std::memcpy(out.data(), mmap_base_ + offset, PAGE_SIZE);
        } else if (auto res = pread_all(db_fd_, out.data(), PAGE_SIZE, offset); !res) {
            return res;
        }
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
    if (encrypted_) {
        auto slot = encrypt_page_slot(enc_key_, page_id, data);
        if (!slot) {
            return std::unexpected(slot.error());
        }
        const uint64_t offset = kEncHeaderSize +
                                static_cast<uint64_t>(page_id) *
                                    static_cast<uint64_t>(kEncPageSlotSize);
        if (auto res = pwrite_all(db_fd_, slot->data(), slot->size(), offset); !res) {
            return res;
        }
    } else {
        const uint64_t offset = static_cast<uint64_t>(page_id) * static_cast<uint64_t>(PAGE_SIZE);
        if (auto res = pwrite_all(db_fd_, data.data(), PAGE_SIZE, offset); !res) {
            return res;
        }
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
    if (encrypted_) {
        auto slot = encrypt_page_slot(enc_key_, new_id, kZeroPage);
        if (!slot) {
            return std::unexpected(slot.error());
        }
        const uint64_t offset = kEncHeaderSize +
                                static_cast<uint64_t>(new_id) *
                                    static_cast<uint64_t>(kEncPageSlotSize);
        if (auto res = pwrite_all(db_fd_, slot->data(), slot->size(), offset); !res) {
            return std::unexpected(res.error());
        }
    } else {
        const uint64_t offset = static_cast<uint64_t>(new_id) * static_cast<uint64_t>(PAGE_SIZE);
        if (auto res = pwrite_all(db_fd_, kZeroPage.data(), PAGE_SIZE, offset); !res) {
            return std::unexpected(res.error());
        }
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
        if (encrypted_) {
            auto slot = encrypt_page_slot(enc_key_, num_pages_, kZeroPage);
            if (!slot) {
                return std::unexpected(slot.error());
            }
            const uint64_t offset = kEncHeaderSize +
                                    static_cast<uint64_t>(num_pages_) *
                                        static_cast<uint64_t>(kEncPageSlotSize);
            if (auto res = pwrite_all(db_fd_, slot->data(), slot->size(), offset); !res) {
                return res;
            }
        } else {
            const uint64_t offset =
                static_cast<uint64_t>(num_pages_) * static_cast<uint64_t>(PAGE_SIZE);
            if (auto res = pwrite_all(db_fd_, kZeroPage.data(), PAGE_SIZE, offset); !res) {
                return res;
            }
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
        if (encrypted_) {
            auto nonce = random_nonce();
            if (!nonce) {
                return std::unexpected(nonce.error());
            }
            std::vector<std::byte> frame(kEncWalFrameOverhead + data.size());
            auto* raw = reinterpret_cast<uint8_t*>(frame.data());
            write_u32_be(raw + 0, WAL_ENC_MAGIC);
            write_u32_le(raw + 4, static_cast<uint32_t>(data.size()));
            std::memcpy(raw + 8, nonce->data(), crypto::kGcmNonceSize);

            const auto aad = make_wal_aad(wal_size_);
            const std::span<const uint8_t> pt(reinterpret_cast<const uint8_t*>(data.data()),
                                              data.size());
            const std::span<uint8_t> ct(raw + 8 + crypto::kGcmNonceSize, data.size());
            crypto::GcmTag tag{};
            crypto::aes256_gcm_encrypt(enc_key_, *nonce, aad, pt, ct, tag);
            std::memcpy(raw + 8 + crypto::kGcmNonceSize + data.size(), tag.data(),
                        crypto::kGcmTagSize);

            if (auto res = pwrite_all(wal_fd_, frame.data(), frame.size(), wal_size_); !res) {
                return std::unexpected(res.error());
            }
            wal_size_ += frame.size();
        } else {
            if (auto res = pwrite_all(wal_fd_, data.data(), data.size(), wal_size_); !res) {
                return std::unexpected(res.error());
            }
            wal_size_ += data.size();
        }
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
    if (!encrypted_) {
        return buf;
    }

    std::vector<std::byte> decrypted;
    std::size_t pos = 0;
    const auto* raw = reinterpret_cast<const uint8_t*>(buf.data());
    while (pos + kEncWalFrameOverhead <= sz) {
        const uint32_t magic = read_u32_be(raw + pos);
        const uint32_t payload_len = read_u32_le(raw + pos + 4);
        if (magic != WAL_ENC_MAGIC) {
            break; // Torn or corrupted tail frame.
        }
        if (static_cast<uint64_t>(pos) + kEncWalFrameOverhead + payload_len > sz) {
            break; // Truncated frame at EOF.
        }
        crypto::GcmNonce nonce{};
        std::memcpy(nonce.data(), raw + pos + 8, crypto::kGcmNonceSize);
        const std::span<const uint8_t> ct(raw + pos + 8 + crypto::kGcmNonceSize, payload_len);
        crypto::GcmTag tag{};
        std::memcpy(tag.data(), raw + pos + 8 + crypto::kGcmNonceSize + payload_len,
                    crypto::kGcmTagSize);
        const auto aad = make_wal_aad(static_cast<uint64_t>(pos));

        const std::size_t old_size = decrypted.size();
        decrypted.resize(old_size + payload_len);
        const std::span<uint8_t> pt(reinterpret_cast<uint8_t*>(decrypted.data() + old_size),
                                    payload_len);
        if (!crypto::aes256_gcm_decrypt(enc_key_, nonce, aad, ct, tag, pt)) {
            decrypted.resize(old_size);
            break; // Authentication failure on torn tail frame.
        }
        pos += kEncWalFrameOverhead + payload_len;
    }
    return decrypted;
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
#if defined(__linux__)
    if (::fdatasync(wal_fd_) != 0) {
        return make_error(ErrorCode::IOError, errno_message("fdatasync failed on wal file"));
    }
    return {};
#else
    return sync_handle(wal_fd_, "wal file");
#endif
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

} // namespace tdb::storage
