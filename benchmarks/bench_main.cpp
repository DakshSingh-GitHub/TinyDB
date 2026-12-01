#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <random>
#include <string>
#include <vector>

#include "tinydb/database.hpp"

using namespace tinydb;

namespace {

struct BenchMetrics {
    std::string name;
    std::size_t ops{0};
    double total_ms{0.0};
    double ops_per_sec{0.0};
    double p50_us{0.0};
    double p99_us{0.0};
};

BenchMetrics compute_metrics(std::string name, std::vector<double>& latencies_us, double total_ms)
{
    std::sort(latencies_us.begin(), latencies_us.end());
    const std::size_t n = latencies_us.size();
    const double p50 = n > 0 ? latencies_us[n / 2] : 0.0;
    const double p99 = n > 0 ? latencies_us[(n * 99) / 100] : 0.0;
    const double ops_per_sec =
        total_ms > 0.0 ? (static_cast<double>(n) / (total_ms / 1000.0)) : 0.0;
    return BenchMetrics{std::move(name), n, total_ms, ops_per_sec, p50, p99};
}

void print_metrics(const std::vector<BenchMetrics>& results)
{
    std::cout << "\nTinyDB Benchmark Results\n"
              << "--------------------------------------------------------------------------------\n"
              << std::left << std::setw(32) << "Workload" << std::right << std::setw(10) << "Ops"
              << std::setw(14) << "Throughput" << std::setw(12) << "p50 (µs)" << std::setw(12)
              << "p99 (µs)" << "\n"
              << "--------------------------------------------------------------------------------\n";
    for (const auto& m : results) {
        std::cout << std::left << std::setw(32) << m.name << std::right << std::setw(10) << m.ops
                  << std::setw(11) << std::fixed << std::setprecision(0) << m.ops_per_sec
                  << "/s" << std::setw(12) << std::setprecision(1) << m.p50_us << std::setw(12)
                  << std::setprecision(1) << m.p99_us << "\n";
    }
    std::cout
        << "--------------------------------------------------------------------------------\n";
}

} // namespace

int main()
{
    constexpr std::size_t kRowCount = 10000;
    constexpr std::size_t kLookupCount = 5000;
    constexpr std::size_t kRangeScanCount = 1000;
    constexpr std::size_t kUpdateCount = 2000;

    const auto db_path = std::filesystem::temp_directory_path() / "tinydb_benchmark.db";
    std::filesystem::remove(db_path);
    std::filesystem::remove(std::filesystem::path(db_path.string() + ".wal"));

    Config cfg{};
    cfg.buffer_pool_size = 512;
    cfg.sync_on_commit = false; // Measure engine throughput without per-op disk fsync stall

    auto db_res = Database::open(db_path, cfg);
    if (!db_res) {
        std::cerr << "Failed to open benchmark db: " << db_res.error().message << "\n";
        return 1;
    }
    auto& db = **db_res;

    auto init_res = db.execute(
        "CREATE TABLE bench (id INT PRIMARY KEY, score INT NOT NULL, payload VARCHAR(64));");
    if (!init_res) {
        std::cerr << "Setup failed: " << init_res.error().message << "\n";
        return 1;
    }

    std::vector<BenchMetrics> all_metrics;

    // 1. Sequential Inserts (10,000 rows in batched transactions of 100)
    {
        std::vector<double> lats;
        lats.reserve(kRowCount);
        const auto t_start = std::chrono::steady_clock::now();

        constexpr std::size_t kBatch = 100;
        for (std::size_t base = 0; base < kRowCount; base += kBatch) {
            (void)db.execute("BEGIN;");
            for (std::size_t j = 0; j < kBatch && base + j < kRowCount; ++j) {
                const std::size_t id = base + j + 1;
                const std::string sql = "INSERT INTO bench VALUES (" + std::to_string(id) + ", " +
                                        std::to_string((id * 37) % 10000) + ", 'row_payload_" +
                                        std::to_string(id) + "');";
                const auto op0 = std::chrono::steady_clock::now();
                auto r = db.execute(sql);
                const auto op1 = std::chrono::steady_clock::now();
                if (!r) {
                    std::cerr << "Insert failed: " << r.error().message << "\n";
                    return 1;
                }
                lats.push_back(std::chrono::duration<double, std::micro>(op1 - op0).count());
            }
            (void)db.execute("COMMIT;");
        }

        const auto t_end = std::chrono::steady_clock::now();
        const double total_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
        all_metrics.push_back(compute_metrics("Sequential Inserts (10k rows)", lats, total_ms));
    }

    // 2. Indexed Point Lookups (5,000 random primary key lookups)
    {
        std::mt19937_64 rng(12345);
        std::uniform_int_distribution<std::size_t> dist(1, kRowCount);
        std::vector<double> lats;
        lats.reserve(kLookupCount);

        const auto t_start = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < kLookupCount; ++i) {
            const std::size_t id = dist(rng);
            const std::string sql = "SELECT id, score FROM bench WHERE id = " + std::to_string(id) + ";";
            const auto op0 = std::chrono::steady_clock::now();
            auto r = db.execute(sql);
            const auto op1 = std::chrono::steady_clock::now();
            if (!r || r->rows.size() != 1 || !r->used_index) {
                std::cerr << "Point lookup failed at id=" << id << "\n";
                return 1;
            }
            lats.push_back(std::chrono::duration<double, std::micro>(op1 - op0).count());
        }
        const auto t_end = std::chrono::steady_clock::now();
        const double total_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
        all_metrics.push_back(compute_metrics("Indexed Point Lookups (5k)", lats, total_ms));
    }

    // 3. Indexed Range Scans (1,000 scans of 25-row windows)
    {
        std::mt19937_64 rng(67890);
        std::uniform_int_distribution<std::size_t> dist(1, kRowCount - 25);
        std::vector<double> lats;
        lats.reserve(kRangeScanCount);

        const auto t_start = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < kRangeScanCount; ++i) {
            const std::size_t lo = dist(rng);
            const std::size_t hi = lo + 24;
            const std::string sql = "SELECT id, score FROM bench WHERE id >= " +
                                    std::to_string(lo) + " AND id <= " + std::to_string(hi) + ";";
            const auto op0 = std::chrono::steady_clock::now();
            auto r = db.execute(sql);
            const auto op1 = std::chrono::steady_clock::now();
            if (!r || r->rows.size() != 25 || !r->used_index) {
                std::cerr << "Range scan failed\n";
                return 1;
            }
            lats.push_back(std::chrono::duration<double, std::micro>(op1 - op0).count());
        }
        const auto t_end = std::chrono::steady_clock::now();
        const double total_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
        all_metrics.push_back(compute_metrics("Indexed Range Scans (25 rows)", lats, total_ms));
    }

    // 4. Transactional Updates (2,000 indexed point updates)
    {
        std::mt19937_64 rng(54321);
        std::uniform_int_distribution<std::size_t> dist(1, kRowCount);
        std::vector<double> lats;
        lats.reserve(kUpdateCount);

        const auto t_start = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < kUpdateCount; ++i) {
            const std::size_t id = dist(rng);
            const std::string sql = "UPDATE bench SET score = score + 1 WHERE id = " +
                                    std::to_string(id) + ";";
            const auto op0 = std::chrono::steady_clock::now();
            auto r = db.execute(sql);
            const auto op1 = std::chrono::steady_clock::now();
            if (!r || r->affected_rows != 1) {
                std::cerr << "Update failed\n";
                return 1;
            }
            lats.push_back(std::chrono::duration<double, std::micro>(op1 - op0).count());
        }
        const auto t_end = std::chrono::steady_clock::now();
        const double total_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
        all_metrics.push_back(compute_metrics("Transactional Point Updates (2k)", lats, total_ms));
    }

    print_metrics(all_metrics);

    db_res->reset();
    std::filesystem::remove(db_path);
    std::filesystem::remove(std::filesystem::path(db_path.string() + ".wal"));
    return 0;
}
