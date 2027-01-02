#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>

#include "tdb/common/status.hpp"
#include "tdb/database.hpp"

namespace tdb::server {

struct WireServerConfig {
    std::string host{"127.0.0.1"};
    uint16_t port{9090};
    std::size_t max_connections{64};
    uint32_t socket_timeout_ms{30000};
    std::string encryption_key{};
    bool require_auth{false};
    bool allow_insecure_no_auth{false};
    bool require_tls{false};
    std::string tls_cert_path{};
    std::string tls_key_path{};
};

[[nodiscard]] bool is_loopback_host(std::string_view host) noexcept;

/**
 * Single-binary native C++23 TCP server speaking the exact 7-byte TDB Binary Wire Protocol v1
 * ([0x54][0x01][opCode][i32_be len][payload], MAX_PAYLOAD_LENGTH = 16 MiB).
 */
class WireServer {
public:
    WireServer(std::shared_ptr<Database> db, WireServerConfig config);
    ~WireServer();

    WireServer(const WireServer&) = delete;
    WireServer& operator=(const WireServer&) = delete;
    WireServer(WireServer&&) = delete;
    WireServer& operator=(WireServer&&) = delete;

    [[nodiscard]] Result<void> start();
    void stop();
    [[nodiscard]] uint16_t bound_port() const noexcept { return bound_port_.load(); }
    [[nodiscard]] bool is_running() const noexcept { return running_.load(); }
    [[nodiscard]] std::size_t active_connections() const noexcept {
        return active_connections_.load();
    }

private:
    void accept_loop();
    void handle_client(int client_fd);

    std::shared_ptr<Database> db_;
    WireServerConfig config_;
    std::atomic<bool> running_{false};
    std::atomic<uint16_t> bound_port_{0};
    std::atomic<std::size_t> active_connections_{0};
    int listen_fd_{-1};
    [[maybe_unused]] void* ssl_ctx_{nullptr};
    bool effective_require_auth_{false};
    std::mutex clients_mutex_;
    std::set<int> client_fds_;
    std::thread accept_thread_;
};

} // namespace tdb::server
