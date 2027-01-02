#include "tdb/server/wire_server.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <limits>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#if defined(TDB_WITH_OPENSSL)
#include <openssl/err.h>
#include <openssl/ssl.h>
#endif

#include "tdb/common/auth.hpp"
#include "tdb/common/types.hpp"

namespace tdb::server {
namespace {

inline constexpr uint8_t kWireMagic = 0x54;
inline constexpr uint8_t kWireVersion = 0x01;
inline constexpr std::size_t kHeaderSize = 7;
inline constexpr std::size_t kMaxPayloadLen = 16 * 1024 * 1024;
inline constexpr std::size_t kMaxStreamBatchBytes = 4 * 1024 * 1024;

// Request opcodes
inline constexpr uint8_t kOpPing = 0x01;
inline constexpr uint8_t kOpQuery = 0x02;
inline constexpr uint8_t kOpCheckpoint = 0x03;
inline constexpr uint8_t kOpClose = 0x04;
inline constexpr uint8_t kOpAuth = 0x05;
inline constexpr uint8_t kOpSchemaInfo = 0x09;
inline constexpr uint8_t kOpDbUserUpsert = 0x0A;
inline constexpr uint8_t kOpDbUserSwitch = 0x0B;
inline constexpr uint8_t kOpDbUserList = 0x0C;
inline constexpr uint8_t kOpPrepareStmt = 0x0E;
inline constexpr uint8_t kOpExecPrepared = 0x0F;
inline constexpr uint8_t kOpCloseStmt = 0x10;
inline constexpr uint8_t kOpQueryStream = 0x11;
inline constexpr uint8_t kOpFetchBatch = 0x12;
inline constexpr uint8_t kOpCloseCursor = 0x13;

// Response opcodes
inline constexpr uint8_t kRespPong = 0x81;
inline constexpr uint8_t kRespResultSet = 0x82;
inline constexpr uint8_t kRespUpdateOk = 0x83;
inline constexpr uint8_t kRespAuthOk = 0x84;
inline constexpr uint8_t kRespSchemaInfo = 0x87;
inline constexpr uint8_t kRespDbUsersResponse = 0x88;
inline constexpr uint8_t kRespStmtPrepared = 0x89;
inline constexpr uint8_t kRespStmtClosed = 0x8A;
inline constexpr uint8_t kRespStreamOpened = 0x8B;
inline constexpr uint8_t kRespBatchData = 0x8C;
inline constexpr uint8_t kRespCursorClosed = 0x8D;
inline constexpr uint8_t kRespError = 0xFF;

void append_json_string(std::string& out, std::string_view sv)
{
    out.push_back('"');
    for (char c : sv) {
        const auto ch = static_cast<unsigned char>(c);
        switch (ch) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (ch < 0x20u) {
                static constexpr char kHex[] = "0123456789abcdef";
                out += "\\u00";
                out.push_back(kHex[(ch >> 4) & 0x0fu]);
                out.push_back(kHex[ch & 0x0fu]);
            } else {
                out.push_back(static_cast<char>(ch));
            }
            break;
        }
    }
    out.push_back('"');
}

void close_socket(int fd) noexcept
{
    if (fd >= 0) {
#if defined(_WIN32)
        ::closesocket(static_cast<SOCKET>(fd));
#else
        ::close(fd);
#endif
    }
}

void shutdown_socket(int fd) noexcept
{
    if (fd >= 0) {
#if defined(_WIN32)
        ::shutdown(static_cast<SOCKET>(fd), SD_BOTH);
#else
        ::shutdown(fd, SHUT_RDWR);
#endif
    }
}

bool read_exact_raw(int fd, uint8_t* dst, std::size_t n)
{
    std::size_t got = 0;
    while (got < n) {
#if defined(_WIN32)
        const int r = ::recv(static_cast<SOCKET>(fd), reinterpret_cast<char*>(dst + got),
                             static_cast<int>(n - got), 0);
#else
        const ssize_t r = ::recv(fd, dst + got, n - got, 0);
#endif
        if (r < 0) {
#if !defined(_WIN32)
            if (errno == EINTR) {
                continue;
            }
#endif
            return false;
        }
        if (r == 0) {
            return false;
        }
        got += static_cast<std::size_t>(r);
    }
    return true;
}

bool write_exact_raw(int fd, const uint8_t* src, std::size_t n)
{
    std::size_t sent = 0;
    while (sent < n) {
#if defined(_WIN32)
        const int r = ::send(static_cast<SOCKET>(fd), reinterpret_cast<const char*>(src + sent),
                             static_cast<int>(n - sent), 0);
#else
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags = MSG_NOSIGNAL;
#endif
        const ssize_t r = ::send(fd, src + sent, n - sent, flags);
#endif
        if (r < 0) {
#if !defined(_WIN32)
            if (errno == EINTR) {
                continue;
            }
#endif
            return false;
        }
        if (r == 0) {
            return false;
        }
        sent += static_cast<std::size_t>(r);
    }
    return true;
}

struct ClientTransport {
    int fd{-1};
#if defined(TDB_WITH_OPENSSL)
    SSL* ssl{nullptr};
#endif

    [[nodiscard]] bool read_exact(uint8_t* dst, std::size_t n) const
    {
#if defined(TDB_WITH_OPENSSL)
        if (ssl != nullptr) {
            std::size_t got = 0;
            while (got < n) {
                const int chunk = static_cast<int>(
                    std::min<std::size_t>(n - got, static_cast<std::size_t>(std::numeric_limits<int>::max())));
                const int r = ::SSL_read(ssl, dst + got, chunk);
                if (r <= 0) {
                    return false;
                }
                got += static_cast<std::size_t>(r);
            }
            return true;
        }
#endif
        return read_exact_raw(fd, dst, n);
    }

    [[nodiscard]] bool write_exact(const uint8_t* src, std::size_t n) const
    {
#if defined(TDB_WITH_OPENSSL)
        if (ssl != nullptr) {
            std::size_t sent = 0;
            while (sent < n) {
                const int chunk = static_cast<int>(
                    std::min<std::size_t>(n - sent, static_cast<std::size_t>(std::numeric_limits<int>::max())));
                const int r = ::SSL_write(ssl, src + sent, chunk);
                if (r <= 0) {
                    return false;
                }
                sent += static_cast<std::size_t>(r);
            }
            return true;
        }
#endif
        return write_exact_raw(fd, src, n);
    }

    void close_tls() noexcept
    {
#if defined(TDB_WITH_OPENSSL)
        if (ssl != nullptr) {
            (void)::SSL_shutdown(ssl);
            ::SSL_free(ssl);
            ssl = nullptr;
        }
#endif
    }
};

struct BeWriter {
    std::vector<uint8_t> buf;

    void u8(uint8_t v) { buf.push_back(v); }
    void i32(int32_t v)
    {
        const auto u = static_cast<uint32_t>(v);
        buf.push_back(static_cast<uint8_t>((u >> 24) & 0xffu));
        buf.push_back(static_cast<uint8_t>((u >> 16) & 0xffu));
        buf.push_back(static_cast<uint8_t>((u >> 8) & 0xffu));
        buf.push_back(static_cast<uint8_t>(u & 0xffu));
    }
    void i64(int64_t v)
    {
        const auto u = static_cast<uint64_t>(v);
        for (int i = 7; i >= 0; --i) {
            buf.push_back(static_cast<uint8_t>((u >> (i * 8)) & 0xffu));
        }
    }
    void f64(double v) { i64(std::bit_cast<int64_t>(v)); }
    void bytes(const uint8_t* p, std::size_t n)
    {
        i32(static_cast<int32_t>(n));
        if (n > 0) {
            buf.insert(buf.end(), p, p + n);
        }
    }
    void str(std::string_view sv)
    {
        bytes(reinterpret_cast<const uint8_t*>(sv.data()), sv.size());
    }
    void value(const Value& val)
    {
        if (std::holds_alternative<std::monostate>(val)) {
            u8(static_cast<uint8_t>(DataType::NULL_TYPE));
        } else if (const auto* iv = std::get_if<int64_t>(&val)) {
            u8(static_cast<uint8_t>(DataType::INT64));
            i64(*iv);
        } else if (const auto* dv = std::get_if<double>(&val)) {
            u8(static_cast<uint8_t>(DataType::DOUBLE));
            f64(*dv);
        } else if (const auto* sv = std::get_if<std::string>(&val)) {
            u8(static_cast<uint8_t>(DataType::VARCHAR));
            str(*sv);
        } else if (const auto* bv = std::get_if<bool>(&val)) {
            u8(static_cast<uint8_t>(DataType::BOOL));
            u8(*bv ? 1u : 0u);
        } else if (const auto* bl = std::get_if<BlobValue>(&val)) {
            u8(static_cast<uint8_t>(DataType::BLOB));
            bytes(bl->data.data(), bl->data.size());
        } else if (const auto* ts = std::get_if<TimestampValue>(&val)) {
            u8(static_cast<uint8_t>(DataType::TIMESTAMP));
            i64(ts->micros_since_epoch);
        } else if (const auto* dt = std::get_if<DateValue>(&val)) {
            u8(static_cast<uint8_t>(DataType::DATE));
            i32(dt->days_since_epoch);
        } else if (const auto* jv = std::get_if<JsonValue>(&val)) {
            u8(static_cast<uint8_t>(DataType::JSON));
            str(jv->json);
        } else if (const auto* nv = std::get_if<NumericValue>(&val)) {
            u8(static_cast<uint8_t>(DataType::NUMERIC));
            str(format_numeric(*nv));
        } else if (const auto* uv = std::get_if<UuidValue>(&val)) {
            u8(static_cast<uint8_t>(DataType::UUID));
            bytes(uv->bytes.data(), uv->bytes.size());
        } else {
            u8(static_cast<uint8_t>(DataType::NULL_TYPE));
        }
    }
};

struct BeReader {
    const uint8_t* p{nullptr};
    std::size_t n{0};
    std::size_t pos{0};

    [[nodiscard]] std::size_t rem() const noexcept { return (pos <= n) ? (n - pos) : 0; }

    [[nodiscard]] bool u8(uint8_t& out) noexcept
    {
        if (rem() < 1) {
            return false;
        }
        out = p[pos++];
        return true;
    }

    [[nodiscard]] bool i32(int32_t& out) noexcept
    {
        if (rem() < 4) {
            return false;
        }
        const uint32_t u = (static_cast<uint32_t>(p[pos]) << 24) |
                           (static_cast<uint32_t>(p[pos + 1]) << 16) |
                           (static_cast<uint32_t>(p[pos + 2]) << 8) |
                           static_cast<uint32_t>(p[pos + 3]);
        pos += 4;
        out = static_cast<int32_t>(u);
        return true;
    }

    [[nodiscard]] bool i64(int64_t& out) noexcept
    {
        if (rem() < 8) {
            return false;
        }
        uint64_t u = 0;
        for (int i = 0; i < 8; ++i) {
            u = (u << 8) | p[pos + static_cast<std::size_t>(i)];
        }
        pos += 8;
        out = static_cast<int64_t>(u);
        return true;
    }

    [[nodiscard]] bool f64(double& out) noexcept
    {
        int64_t bits = 0;
        if (!i64(bits)) {
            return false;
        }
        out = std::bit_cast<double>(bits);
        return true;
    }

    [[nodiscard]] bool str(std::string& out)
    {
        int32_t len = 0;
        if (!i32(len) || len < 0 || static_cast<std::size_t>(len) > rem()) {
            return false;
        }
        out.assign(reinterpret_cast<const char*>(p + pos), static_cast<std::size_t>(len));
        pos += static_cast<std::size_t>(len);
        return true;
    }

    [[nodiscard]] bool value(Value& out)
    {
        uint8_t tag = 0;
        if (!u8(tag)) {
            return false;
        }
        switch (static_cast<DataType>(tag)) {
        case DataType::NULL_TYPE:
            out = std::monostate{};
            return true;
        case DataType::INT64: {
            int64_t v = 0;
            if (!i64(v)) return false;
            out = v;
            return true;
        }
        case DataType::DOUBLE: {
            double v = 0.0;
            if (!f64(v)) return false;
            out = v;
            return true;
        }
        case DataType::VARCHAR: {
            std::string s;
            if (!str(s)) return false;
            out = std::move(s);
            return true;
        }
        case DataType::BOOL: {
            uint8_t b = 0;
            if (!u8(b)) return false;
            out = (b != 0u);
            return true;
        }
        case DataType::BLOB: {
            int32_t len = 0;
            if (!i32(len) || len < 0 || static_cast<std::size_t>(len) > rem()) {
                return false;
            }
            BlobValue bl;
            bl.data.assign(p + pos, p + pos + static_cast<std::size_t>(len));
            pos += static_cast<std::size_t>(len);
            out = std::move(bl);
            return true;
        }
        case DataType::TIMESTAMP: {
            int64_t v = 0;
            if (!i64(v)) return false;
            out = TimestampValue{v};
            return true;
        }
        case DataType::DATE: {
            int32_t v = 0;
            if (!i32(v)) return false;
            out = DateValue{v};
            return true;
        }
        case DataType::JSON: {
            std::string s;
            if (!str(s) || !is_valid_json(s)) return false;
            out = JsonValue{std::move(s)};
            return true;
        }
        case DataType::NUMERIC: {
            std::string s;
            if (!str(s)) return false;
            auto num = parse_numeric(s);
            if (!num.has_value()) return false;
            out = *num;
            return true;
        }
        case DataType::UUID: {
            int32_t len = 0;
            if (!i32(len) || len != 16 || static_cast<std::size_t>(len) > rem()) {
                return false;
            }
            UuidValue uv{};
            std::memcpy(uv.bytes.data(), p + pos, 16);
            pos += 16;
            out = uv;
            return true;
        }
        }
        return false;
    }
};

std::size_t estimate_row_wire_bytes(const Tuple& row) noexcept
{
    std::size_t total = 0;
    for (const Value& v : row) {
        total += 1;
        if (std::holds_alternative<int64_t>(v) || std::holds_alternative<double>(v) ||
            std::holds_alternative<TimestampValue>(v)) {
            total += 8;
        } else if (std::holds_alternative<DateValue>(v)) {
            total += 4;
        } else if (std::holds_alternative<bool>(v)) {
            total += 1;
        } else if (const auto* s = std::get_if<std::string>(&v)) {
            total += 4 + s->size();
        } else if (const auto* b = std::get_if<BlobValue>(&v)) {
            total += 4 + b->data.size();
        } else if (const auto* j = std::get_if<JsonValue>(&v)) {
            total += 4 + j->json.size();
        }
    }
    return total;
}

bool send_frame(const ClientTransport& tx, uint8_t opcode, const std::vector<uint8_t>& payload)
{
    if (payload.size() > kMaxPayloadLen) {
        return false;
    }
    const auto len = static_cast<uint32_t>(payload.size());
    const std::array<uint8_t, kHeaderSize> hdr = {
        kWireMagic,
        kWireVersion,
        opcode,
        static_cast<uint8_t>((len >> 24) & 0xffu),
        static_cast<uint8_t>((len >> 16) & 0xffu),
        static_cast<uint8_t>((len >> 8) & 0xffu),
        static_cast<uint8_t>(len & 0xffu),
    };
    if (!tx.write_exact(hdr.data(), hdr.size())) {
        return false;
    }
    if (!payload.empty()) {
        return tx.write_exact(payload.data(), payload.size());
    }
    return true;
}

bool send_error(const ClientTransport& tx, ErrorCode code, std::string_view message)
{
    BeWriter w;
    w.i32(static_cast<int32_t>(code));
    w.str(message);
    return send_frame(tx, kRespError, w.buf);
}

bool send_query_result(const ClientTransport& tx, const Result<QueryResult>& res)
{
    if (!res) {
        return send_error(tx, res.error().code, res.error().message);
    }
    const auto& qr = *res;
    if (!qr.columns.empty()) {
        BeWriter w;
        w.u8(qr.used_index ? 1u : 0u);
        w.f64(qr.elapsed_ms);
        w.i32(static_cast<int32_t>(qr.columns.size()));
        for (const auto& col : qr.columns) {
            w.str(col);
        }
        w.i32(static_cast<int32_t>(qr.rows.size()));
        for (const auto& row : qr.rows) {
            for (const auto& cell : row) {
                w.value(cell);
            }
        }
        return send_frame(tx, kRespResultSet, w.buf);
    }
    BeWriter w;
    w.i64(static_cast<int64_t>(qr.affected_rows));
    w.f64(qr.elapsed_ms);
    w.str(qr.message);
    return send_frame(tx, kRespUpdateOk, w.buf);
}

void apply_socket_options(int fd, uint32_t timeout_ms)
{
    int one = 1;
    (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#if !defined(_WIN32)
    if (timeout_ms > 0) {
        timeval tv{};
        tv.tv_sec = static_cast<long>(timeout_ms / 1000u);
        tv.tv_usec = static_cast<suseconds_t>((timeout_ms % 1000u) * 1000u);
        (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
#endif
}

struct PendingCursor {
    std::vector<Tuple> pending_rows;
    std::size_t pending_pos{0};
    bool backend_has_more{false};
};

} // namespace

bool is_loopback_host(std::string_view host) noexcept
{
    return host == "127.0.0.1" || host == "::1" || host == "localhost";
}

WireServer::WireServer(std::shared_ptr<Database> db, WireServerConfig config)
    : db_(std::move(db)), config_(std::move(config))
{}

WireServer::~WireServer()
{
    stop();
}

Result<void> WireServer::start()
{
    if (running_.load()) {
        return {};
    }
    if (db_ == nullptr) {
        return make_error(ErrorCode::InvalidArgument, "Database must not be null");
    }

    effective_require_auth_ =
        config_.require_auth ||
        (!is_loopback_host(config_.host) && !config_.allow_insecure_no_auth);

    const bool wants_tls = config_.require_tls || !config_.tls_cert_path.empty() ||
                           !config_.tls_key_path.empty();
    if (wants_tls) {
#if !defined(TDB_WITH_OPENSSL)
        return make_error(
            ErrorCode::InvalidArgument,
            "TLS requested but tdb was built without -DTDB_ENABLE_TLS=ON");
#else
        if (config_.tls_cert_path.empty() || config_.tls_key_path.empty()) {
            return make_error(ErrorCode::InvalidArgument,
                              "Both --tls-cert and --tls-key are required for TLS");
        }
        SSL_CTX* ctx = ::SSL_CTX_new(::TLS_server_method());
        if (ctx == nullptr) {
            return make_error(ErrorCode::IOError, "Failed to allocate OpenSSL SSL_CTX");
        }
        if (::SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) != 1 ||
            ::SSL_CTX_use_certificate_chain_file(ctx, config_.tls_cert_path.c_str()) != 1 ||
            ::SSL_CTX_use_PrivateKey_file(ctx, config_.tls_key_path.c_str(), SSL_FILETYPE_PEM) != 1 ||
            ::SSL_CTX_check_private_key(ctx) != 1) {
            ::SSL_CTX_free(ctx);
            return make_error(ErrorCode::InvalidArgument,
                              "Failed to configure TLS 1.3 certificate or private key");
        }
        ssl_ctx_ = ctx;
#endif
    }

    struct addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    const std::string port_str = std::to_string(config_.port);
    struct addrinfo* result = nullptr;
    const int gai = ::getaddrinfo(config_.host.c_str(), port_str.c_str(), &hints, &result);
    if (gai != 0 || result == nullptr) {
        return make_error(ErrorCode::IOError,
                          "Failed to resolve bind address '" + config_.host + "': " +
                              ::gai_strerror(gai));
    }

    int fd = -1;
    for (auto* rp = result; rp != nullptr; rp = rp->ai_next) {
        fd = static_cast<int>(::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol));
        if (fd < 0) {
            continue;
        }
        int reuse = 1;
        (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        if (::bind(fd, rp->ai_addr, rp->ai_addrlen) == 0 && ::listen(fd, 128) == 0) {
            break;
        }
        close_socket(fd);
        fd = -1;
    }
    ::freeaddrinfo(result);

    if (fd < 0) {
        return make_error(ErrorCode::IOError,
                          "Failed to bind/listen on " + config_.host + ":" + port_str + ": " +
                              std::strerror(errno));
    }

    struct sockaddr_storage ss {};
    socklen_t slen = sizeof(ss);
    if (::getsockname(fd, reinterpret_cast<struct sockaddr*>(&ss), &slen) == 0) {
        if (ss.ss_family == AF_INET) {
            bound_port_.store(ntohs(reinterpret_cast<const struct sockaddr_in*>(&ss)->sin_port));
        } else if (ss.ss_family == AF_INET6) {
            bound_port_.store(ntohs(reinterpret_cast<const struct sockaddr_in6*>(&ss)->sin6_port));
        }
    } else {
        bound_port_.store(config_.port);
    }

    listen_fd_ = fd;
    running_.store(true);
    accept_thread_ = std::thread(&WireServer::accept_loop, this);
    return {};
}

void WireServer::stop()
{
    if (!running_.exchange(false)) {
        return;
    }
    if (listen_fd_ >= 0) {
        shutdown_socket(listen_fd_);
        close_socket(listen_fd_);
        listen_fd_ = -1;
    }
    {
        std::lock_guard lock(clients_mutex_);
        for (int cfd : client_fds_) {
            shutdown_socket(cfd);
        }
    }
    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }
    // Wait briefly for detached client threads to unwind cleanly.
    for (int i = 0; i < 200 && active_connections_.load() > 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
#if defined(TDB_WITH_OPENSSL)
    if (ssl_ctx_ != nullptr) {
        ::SSL_CTX_free(static_cast<SSL_CTX*>(ssl_ctx_));
        ssl_ctx_ = nullptr;
    }
#endif
}

void WireServer::accept_loop()
{
    while (running_.load()) {
        struct sockaddr_storage client_addr {};
        socklen_t client_len = sizeof(client_addr);
        const int cfd = static_cast<int>(
            ::accept(listen_fd_, reinterpret_cast<struct sockaddr*>(&client_addr), &client_len));
        if (cfd < 0) {
            if (!running_.load()) {
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            continue;
        }

        if (active_connections_.load() >= config_.max_connections) {
            ClientTransport reject_tx{cfd};
            (void)send_error(reject_tx, ErrorCode::InvalidArgument, "Maximum connections exceeded");
            close_socket(cfd);
            continue;
        }

        active_connections_.fetch_add(1);
        {
            std::lock_guard lock(clients_mutex_);
            client_fds_.insert(cfd);
        }
        std::thread([this, cfd]() {
            handle_client(cfd);
            {
                std::lock_guard lock(clients_mutex_);
                client_fds_.erase(cfd);
            }
            close_socket(cfd);
            active_connections_.fetch_sub(1);
        }).detach();
    }
}

void WireServer::handle_client(int client_fd)
{
    apply_socket_options(client_fd, config_.socket_timeout_ms);
    ClientTransport tx{client_fd};
#if defined(TDB_WITH_OPENSSL)
    if (ssl_ctx_ != nullptr) {
        tx.ssl = ::SSL_new(static_cast<SSL_CTX*>(ssl_ctx_));
        if (tx.ssl == nullptr) {
            return;
        }
        ::SSL_set_fd(tx.ssl, client_fd);
        if (::SSL_accept(tx.ssl) != 1) {
            tx.close_tls();
            return;
        }
    }
    struct TlsGuard {
        ClientTransport& t;
        ~TlsGuard() { t.close_tls(); }
    } tls_guard{tx};
#endif

    auto session = db_->create_session();
    std::unordered_map<uint64_t, PendingCursor> cursors;
    bool authenticated = !effective_require_auth_;

    std::array<uint8_t, kHeaderSize> hdr{};
    while (running_.load()) {
        if (!tx.read_exact(hdr.data(), hdr.size())) {
            break;
        }
        if (hdr[0] != kWireMagic || hdr[1] != kWireVersion) {
            (void)send_error(tx, ErrorCode::InvalidArgument,
                             "Invalid wire protocol magic or version");
            break;
        }
        const uint8_t opcode = hdr[2];
        const uint32_t payload_len = (static_cast<uint32_t>(hdr[3]) << 24) |
                                     (static_cast<uint32_t>(hdr[4]) << 16) |
                                     (static_cast<uint32_t>(hdr[5]) << 8) |
                                     static_cast<uint32_t>(hdr[6]);
        if (payload_len > kMaxPayloadLen) {
            (void)send_error(tx, ErrorCode::InvalidArgument,
                             "Payload exceeds 16 MiB maximum");
            break;
        }

        std::vector<uint8_t> payload(payload_len);
        if (payload_len > 0 && !tx.read_exact(payload.data(), payload.size())) {
            break;
        }

        const bool is_public_op =
            (opcode == kOpPing || opcode == kOpAuth || opcode == kOpClose);
        if (!authenticated && !is_public_op) {
            if (!send_error(tx, ErrorCode::PermissionDenied, "Authentication required")) {
                return;
            }
            continue;
        }

        BeReader r{payload.data(), payload.size(), 0};
        switch (opcode) {
        case kOpPing:
            if (!send_frame(tx, kRespPong, {})) {
                return;
            }
            break;

        case kOpAuth: {
            std::string username;
            std::string password;
            if (!r.str(username) || !r.str(password) || r.rem() != 0) {
                if (!send_error(tx, ErrorCode::InvalidArgument, "Malformed AUTH frame")) return;
                break;
            }
            // 1. Check parent/device superuser credentials first.
            if (auto p_res = auth::authenticate_parent_user(username, password);
                p_res && p_res->has_value()) {
                session->set_principal(**p_res);
                authenticated = true;
                BeWriter w;
                w.str(auth::role_to_string((*p_res)->role));
                if (!send_frame(tx, kRespAuthOk, w.buf)) return;
                break;
            }
            // 2. Fallback to per-database __tinydb_users credentials.
            if (auto db_auth = session->authenticate(username, password); db_auth) {
                authenticated = true;
                BeWriter w;
                w.str(auth::role_to_string(session->principal_copy().role));
                if (!send_frame(tx, kRespAuthOk, w.buf)) return;
                break;
            }
            if (!send_error(tx, ErrorCode::PermissionDenied, "Invalid credentials")) return;
            break;
        }

        case kOpDbUserUpsert: {
            std::string username;
            std::string password;
            std::string role_str;
            std::string allowed_csv;
            if (!r.str(username) || !r.str(password) || !r.str(role_str) ||
                !r.str(allowed_csv) || r.rem() != 0) {
                if (!send_error(tx, ErrorCode::InvalidArgument, "Malformed DB_USER_UPSERT frame"))
                    return;
                break;
            }
            auto parsed_role = auth::parse_user_role(role_str);
            if (!parsed_role) {
                if (!send_error(tx, ErrorCode::InvalidArgument, "Invalid role: " + role_str))
                    return;
                break;
            }
            auto allowed_tables = auth::parse_allowed_tables(allowed_csv);
            auto up = db_->upsert_user(*session, username, password, *parsed_role,
                                       std::move(allowed_tables));
            if (!up) {
                if (!send_error(tx, up.error().code, up.error().message)) return;
                break;
            }
            BeWriter w;
            w.i64(1);
            w.f64(0.0);
            w.str("Saved database user '" + username + "' (" + role_str + ")");
            if (!send_frame(tx, kRespUpdateOk, w.buf)) return;
            break;
        }

        case kOpDbUserSwitch: {
            std::string username;
            std::string password;
            uint8_t reset_to_parent = 0;
            std::string parent_role;
            if (!r.str(username) || !r.str(password) || !r.u8(reset_to_parent) ||
                !r.str(parent_role) || r.rem() != 0) {
                if (!send_error(tx, ErrorCode::InvalidArgument, "Malformed DB_USER_SWITCH frame"))
                    return;
                break;
            }
            if (reset_to_parent != 0u) {
                if (effective_require_auth_) {
                    if (!send_error(tx, ErrorCode::PermissionDenied,
                                    "Parent re-authentication required via AUTH"))
                        return;
                    break;
                }
                const auto parsed_role =
                    parent_role.empty() ? std::optional<UserRole>{UserRole::ParentSuperuser}
                                        : auth::parse_user_role(parent_role);
                if (!parsed_role) {
                    if (!send_error(tx, ErrorCode::InvalidArgument, "Invalid parent role"))
                        return;
                    break;
                }
                AuthPrincipal p;
                p.username = username;
                p.role = *parsed_role;
                p.is_parent = true;
                session->set_principal(std::move(p));
                BeWriter w;
                w.str(auth::role_to_string(*parsed_role));
                if (!send_frame(tx, kRespAuthOk, w.buf)) return;
                break;
            }
            auto sw = session->authenticate(username, password);
            if (!sw) {
                if (!send_error(tx, sw.error().code, sw.error().message)) return;
                break;
            }
            BeWriter w;
            w.str(auth::role_to_string(session->principal_copy().role));
            if (!send_frame(tx, kRespAuthOk, w.buf)) return;
            break;
        }

        case kOpDbUserList: {
            if (r.rem() != 0) {
                if (!send_error(tx, ErrorCode::InvalidArgument, "Malformed DB_USER_LIST frame"))
                    return;
                break;
            }
            auto users = db_->list_users(*session);
            if (!users) {
                if (!send_error(tx, users.error().code, users.error().message)) return;
                break;
            }
            std::string json = "[";
            for (std::size_t i = 0; i < users->size(); ++i) {
                if (i > 0) json.push_back(',');
                const auto& u = (*users)[i];
                json += "{\"username\":";
                append_json_string(json, u.username);
                json += ",\"role\":";
                append_json_string(json, auth::role_to_string(u.role));
                json += ",\"allowedTables\":[";
                for (std::size_t j = 0; j < u.allowed_tables.size(); ++j) {
                    if (j > 0) json.push_back(',');
                    append_json_string(json, u.allowed_tables[j]);
                }
                json += "]}";
            }
            json += "]";
            BeWriter w;
            w.str(json);
            if (!send_frame(tx, kRespDbUsersResponse, w.buf)) return;
            break;
        }

        case kOpQuery: {
            std::string sql;
            if (!r.str(sql) || r.rem() != 0) {
                (void)send_error(tx, ErrorCode::InvalidArgument, "Malformed QUERY frame");
                break;
            }
            if (!send_query_result(tx, session->execute(sql))) {
                return;
            }
            break;
        }

        case kOpCheckpoint: {
            auto ck = session->checkpoint();
            if (!ck) {
                if (!send_error(tx, ck.error().code, ck.error().message)) return;
            } else {
                BeWriter w;
                w.i64(0);
                w.f64(0.0);
                w.str("Checkpoint completed");
                if (!send_frame(tx, kRespUpdateOk, w.buf)) return;
            }
            break;
        }

        case kOpClose: {
            BeWriter w;
            w.i64(0);
            w.f64(0.0);
            w.str("Session closed");
            (void)send_frame(tx, kRespUpdateOk, w.buf);
            return;
        }

        case kOpSchemaInfo: {
            const auto stats = db_->stats();
            const auto names = db_->list_tables();
            std::vector<TableInfo> tables;
            for (const auto& name : names) {
                if (auth::is_internal_table(name)) {
                    continue;
                }
                if (auto t = db_->table_schema(name); t.has_value()) {
                    tables.push_back(std::move(*t));
                }
            }
            std::error_code ec;
            const auto fsize = std::filesystem::is_regular_file(stats.db_path, ec)
                                   ? static_cast<int64_t>(std::filesystem::file_size(stats.db_path, ec))
                                   : 0LL;

            BeWriter w;
            w.str(stats.db_path.string());
            w.u8(0u);
            w.i64(fsize);
            w.i32(static_cast<int32_t>(tables.size()));
            std::size_t total_indexes = 0;
            for (const auto& t : tables) {
                w.str(t.name);
                w.i32(static_cast<int32_t>(t.columns.size()));
                for (std::size_t ci = 0; ci < t.columns.size(); ++ci) {
                    const auto& col = t.columns[ci];
                    w.str(col.name);
                    w.u8(static_cast<uint8_t>(col.type));
                    w.u8(col.nullable ? 1u : 0u);
                    w.u8(col.primary_key ? 1u : 0u);
                    w.u8(t.find_index_for_column(ci) != nullptr ? 1u : 0u);
                }
                total_indexes += t.indexes.size();
            }
            w.i32(static_cast<int32_t>(total_indexes));
            for (const auto& t : tables) {
                for (const auto& idx : t.indexes) {
                    w.str(idx.name);
                    w.str(idx.table_name);
                    w.str(idx.column_name);
                    w.u8(static_cast<uint8_t>(idx.key_type));
                    w.u8(idx.is_unique ? 1u : 0u);
                }
            }
            w.i32(0); // views
            if (!send_frame(tx, kRespSchemaInfo, w.buf)) return;
            break;
        }

        case kOpPrepareStmt: {
            std::string sql;
            if (!r.str(sql) || r.rem() != 0) {
                (void)send_error(tx, ErrorCode::InvalidArgument, "Malformed PREPARE_STMT frame");
                break;
            }
            auto prep = session->prepare(sql);
            if (!prep) {
                if (!send_error(tx, prep.error().code, prep.error().message)) return;
            } else {
                BeWriter w;
                w.i64(static_cast<int64_t>(prep->id));
                w.i32(static_cast<int32_t>(prep->param_count));
                if (!send_frame(tx, kRespStmtPrepared, w.buf)) return;
            }
            break;
        }

        case kOpExecPrepared: {
            int64_t stmt_id = 0;
            int32_t num_params = 0;
            if (!r.i64(stmt_id) || !r.i32(num_params) || num_params < 0) {
                (void)send_error(tx, ErrorCode::InvalidArgument, "Malformed EXEC_PREPARED frame");
                break;
            }
            std::vector<Value> params;
            params.reserve(static_cast<std::size_t>(num_params));
            bool ok = true;
            for (int32_t i = 0; i < num_params; ++i) {
                Value v;
                if (!r.value(v)) {
                    ok = false;
                    break;
                }
                params.push_back(std::move(v));
            }
            if (!ok || r.rem() != 0) {
                (void)send_error(tx, ErrorCode::InvalidArgument, "Malformed EXEC_PREPARED params");
                break;
            }
            if (!send_query_result(
                    tx, session->execute_prepared(static_cast<uint64_t>(stmt_id), params))) {
                return;
            }
            break;
        }

        case kOpCloseStmt: {
            int64_t stmt_id = 0;
            if (!r.i64(stmt_id) || r.rem() != 0) {
                (void)send_error(tx, ErrorCode::InvalidArgument, "Malformed CLOSE_STMT frame");
                break;
            }
            auto cr = session->close_prepared(static_cast<uint64_t>(stmt_id));
            if (!cr) {
                if (!send_error(tx, cr.error().code, cr.error().message)) return;
            } else {
                if (!send_frame(tx, kRespStmtClosed, {})) return;
            }
            break;
        }

        case kOpQueryStream: {
            std::string sql;
            int32_t raw_batch = 0;
            if (!r.str(sql) || !r.i32(raw_batch) || r.rem() != 0) {
                (void)send_error(tx, ErrorCode::InvalidArgument, "Malformed QUERY_STREAM frame");
                break;
            }
            const uint32_t batch_size = (raw_batch <= 0) ? 1000u : static_cast<uint32_t>(raw_batch);
            auto opened = session->open_cursor(sql, batch_size);
            if (!opened) {
                if (!send_error(tx, opened.error().code, opened.error().message)) return;
                break;
            }

            PendingCursor pc;
            pc.backend_has_more = opened->initial_batch.has_more;

            std::vector<Tuple> out_rows;
            std::size_t out_bytes = 0;
            for (std::size_t i = 0; i < opened->initial_batch.rows.size(); ++i) {
                auto& row = opened->initial_batch.rows[i];
                const std::size_t rb = estimate_row_wire_bytes(row);
                if (!out_rows.empty() && out_bytes + rb > kMaxStreamBatchBytes) {
                    for (std::size_t j = i; j < opened->initial_batch.rows.size(); ++j) {
                        pc.pending_rows.push_back(std::move(opened->initial_batch.rows[j]));
                    }
                    break;
                }
                out_bytes += rb;
                out_rows.push_back(std::move(row));
            }
            const bool has_more =
                (pc.pending_pos < pc.pending_rows.size()) || pc.backend_has_more;
            if (has_more) {
                cursors[opened->cursor_id] = std::move(pc);
            }

            BeWriter w;
            w.i64(static_cast<int64_t>(opened->cursor_id));
            w.u8(opened->initial_batch.used_index ? 1u : 0u);
            w.f64(opened->initial_batch.elapsed_ms);
            w.u8(has_more ? 1u : 0u);
            w.i32(static_cast<int32_t>(opened->initial_batch.columns.size()));
            for (const auto& col : opened->initial_batch.columns) {
                w.str(col);
            }
            w.i32(static_cast<int32_t>(out_rows.size()));
            for (const auto& row : out_rows) {
                for (const auto& cell : row) {
                    w.value(cell);
                }
            }
            if (!send_frame(tx, kRespStreamOpened, w.buf)) return;
            break;
        }

        case kOpFetchBatch: {
            int64_t cid_raw = 0;
            int32_t raw_batch = 0;
            if (!r.i64(cid_raw) || !r.i32(raw_batch) || r.rem() != 0) {
                (void)send_error(tx, ErrorCode::InvalidArgument, "Malformed FETCH_BATCH frame");
                break;
            }
            const auto cid = static_cast<uint64_t>(cid_raw);
            const uint32_t batch_size = (raw_batch <= 0) ? 1000u : static_cast<uint32_t>(raw_batch);
            auto it = cursors.find(cid);
            if (it == cursors.end()) {
                BeWriter w;
                w.u8(0u);
                w.i32(0);
                if (!send_frame(tx, kRespBatchData, w.buf)) return;
                break;
            }

            PendingCursor& pc = it->second;
            std::vector<Tuple> out_rows;
            std::size_t out_bytes = 0;
            bool capped = false;
            while (out_rows.size() < batch_size && pc.pending_pos < pc.pending_rows.size()) {
                auto& row = pc.pending_rows[pc.pending_pos];
                const std::size_t rb = estimate_row_wire_bytes(row);
                if (!out_rows.empty() && out_bytes + rb > kMaxStreamBatchBytes) {
                    capped = true;
                    break;
                }
                out_bytes += rb;
                out_rows.push_back(std::move(row));
                ++pc.pending_pos;
            }
            if (pc.pending_pos >= pc.pending_rows.size()) {
                pc.pending_rows.clear();
                pc.pending_pos = 0;
            }

            while (!capped && out_rows.size() < batch_size && pc.backend_has_more) {
                const uint32_t need = static_cast<uint32_t>(batch_size - out_rows.size());
                auto fetched = session->fetch_cursor(cid, need);
                if (!fetched) {
                    cursors.erase(it);
                    if (!send_error(tx, fetched.error().code, fetched.error().message)) return;
                    goto next_frame;
                }
                pc.backend_has_more = fetched->has_more;
                for (std::size_t i = 0; i < fetched->rows.size(); ++i) {
                    auto& row = fetched->rows[i];
                    const std::size_t rb = estimate_row_wire_bytes(row);
                    if (!capped && !out_rows.empty() && out_bytes + rb > kMaxStreamBatchBytes) {
                        capped = true;
                    }
                    if (!capped && out_rows.size() < batch_size) {
                        out_bytes += rb;
                        out_rows.push_back(std::move(row));
                    } else {
                        pc.pending_rows.push_back(std::move(row));
                    }
                }
                if (fetched->rows.empty() && !fetched->has_more) {
                    break;
                }
            }

            const bool has_more =
                (pc.pending_pos < pc.pending_rows.size()) || pc.backend_has_more;
            if (!has_more) {
                cursors.erase(it);
            }

            BeWriter w;
            w.u8(has_more ? 1u : 0u);
            w.i32(static_cast<int32_t>(out_rows.size()));
            for (const auto& row : out_rows) {
                for (const auto& cell : row) {
                    w.value(cell);
                }
            }
            if (!send_frame(tx, kRespBatchData, w.buf)) return;
            break;
        }

        case kOpCloseCursor: {
            int64_t cid_raw = 0;
            if (!r.i64(cid_raw) || r.rem() != 0) {
                (void)send_error(tx, ErrorCode::InvalidArgument, "Malformed CLOSE_CURSOR frame");
                break;
            }
            const auto cid = static_cast<uint64_t>(cid_raw);
            cursors.erase(cid);
            (void)session->close_cursor(cid);
            if (!send_frame(tx, kRespCursorClosed, {})) return;
            break;
        }

        default:
            (void)send_error(tx, ErrorCode::InvalidArgument,
                             "Unsupported opcode in native tdb serve");
            break;
        }
    next_frame:;
    }
}

} // namespace tdb::server
