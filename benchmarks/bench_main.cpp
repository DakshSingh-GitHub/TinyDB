#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <random>
#include <string>
#include <thread>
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

    // 5. Concurrent 8-thread read benchmark (measures BufferPool sharding)
    {
        constexpr std::size_t kThreads = 8;
        constexpr std::size_t kOpsPerThread = 2000;
        std::vector<std::thread> threads;
        std::vector<double> thread_ms(kThreads, 0.0);
        threads.reserve(kThreads);
        const auto t_start = std::chrono::steady_clock::now();
        for (std::size_t t = 0; t < kThreads; ++t) {
            threads.emplace_back([&, t]() {
                auto sess = db.create_session();
                std::mt19937_64 rng(9001 + t);
                std::uniform_int_distribution<std::size_t> dist(1, kRowCount);
                const auto s0 = std::chrono::steady_clock::now();
                for (std::size_t i = 0; i < kOpsPerThread; ++i) {
                    const std::size_t id = dist(rng);
                    auto r = sess->execute("SELECT id, score FROM bench WHERE id = " +
                                          std::to_string(id) + ";");
                    if (!r || r->rows.size() != 1) {
                        std::cerr << "Concurrent read failed\n";
                        return;
                    }
                }
                const auto s1 = std::chrono::steady_clock::now();
                thread_ms[t] = std::chrono::duration<double, std::milli>(s1 - s0).count();
            });
        }
        for (auto& th : threads) th.join();
        const auto t_end = std::chrono::steady_clock::now();
        const double total_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
        const double total_ops = static_cast<double>(kThreads * kOpsPerThread);
        std::cout << "Concurrent Reads (8 threads, " << (kThreads * kOpsPerThread) << " ops): "
                  << std::fixed << std::setprecision(0)
                  << (total_ops / (total_ms / 1000.0)) << " ops/s ("
                  << std::setprecision(1) << total_ms << " ms)\n";
    }

    // 6. PreparedStatement Benchmarks
    {
        auto sess = db.create_session();
        std::vector<BenchMetrics> prep_metrics;
        if (!sess->execute("CREATE TABLE bench_prep (id INT PRIMARY KEY, score INT NOT NULL, payload VARCHAR(64));")) {
            std::cerr << "Prepared bench table setup failed\n";
            return 1;
        }
        auto p_ins = sess->prepare("INSERT INTO bench_prep VALUES (?, ?, ?);");
        auto p_sel = sess->prepare("SELECT id, score FROM bench_prep WHERE id = ?;");
        auto p_rng = sess->prepare("SELECT id, score FROM bench_prep WHERE id >= ? AND id <= ?;");
        auto p_upd = sess->prepare("UPDATE bench_prep SET score = score + 1 WHERE id = ?;");
        if (!p_ins || !p_sel || !p_rng || !p_upd) {
            std::cerr << "Failed to prepare benchmark statements\n";
            return 1;
        }

        // 6a. Prepared inserts (10k batched)
        {
            std::vector<double> lats;
            lats.reserve(kRowCount);
            const auto t_start = std::chrono::steady_clock::now();
            constexpr std::size_t kBatch = 100;
            for (std::size_t base = 0; base < kRowCount; base += kBatch) {
                (void)sess->execute("BEGIN;");
                for (std::size_t j = 0; j < kBatch && base + j < kRowCount; ++j) {
                    const int64_t id = static_cast<int64_t>(base + j + 1);
                    const std::array<Value, 3> params{
                        id, static_cast<int64_t>((id * 37) % 10000),
                        std::string("row_payload_") + std::to_string(id)};
                    const auto op0 = std::chrono::steady_clock::now();
                    auto r = sess->execute_prepared(p_ins->id, params);
                    const auto op1 = std::chrono::steady_clock::now();
                    if (!r) {
                        std::cerr << "Prepared insert failed: " << r.error().message << "\n";
                        return 1;
                    }
                    lats.push_back(std::chrono::duration<double, std::micro>(op1 - op0).count());
                }
                (void)sess->execute("COMMIT;");
            }
            const auto t_end = std::chrono::steady_clock::now();
            const double total_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
            prep_metrics.push_back(compute_metrics("Prepared Inserts (10k rows)", lats, total_ms));
        }

        // 6b. Prepared PK point lookups (5k)
        {
            std::mt19937_64 rng(12345);
            std::uniform_int_distribution<int64_t> dist(1, static_cast<int64_t>(kRowCount));
            std::vector<double> lats;
            lats.reserve(kLookupCount);
            const auto t_start = std::chrono::steady_clock::now();
            for (std::size_t i = 0; i < kLookupCount; ++i) {
                const std::array<Value, 1> params{dist(rng)};
                const auto op0 = std::chrono::steady_clock::now();
                auto r = sess->execute_prepared(p_sel->id, params);
                const auto op1 = std::chrono::steady_clock::now();
                if (!r || r->rows.size() != 1 || !r->used_index) {
                    std::cerr << "Prepared point lookup failed\n";
                    return 1;
                }
                lats.push_back(std::chrono::duration<double, std::micro>(op1 - op0).count());
            }
            const auto t_end = std::chrono::steady_clock::now();
            const double total_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
            prep_metrics.push_back(compute_metrics("Prepared Point Lookups (5k)", lats, total_ms));
        }

        // 6c. Prepared range scans (1k x 25 rows)
        {
            std::mt19937_64 rng(67890);
            std::uniform_int_distribution<int64_t> dist(1, static_cast<int64_t>(kRowCount - 25));
            std::vector<double> lats;
            lats.reserve(kRangeScanCount);
            const auto t_start = std::chrono::steady_clock::now();
            for (std::size_t i = 0; i < kRangeScanCount; ++i) {
                const int64_t lo = dist(rng);
                const std::array<Value, 2> params{lo, lo + 24};
                const auto op0 = std::chrono::steady_clock::now();
                auto r = sess->execute_prepared(p_rng->id, params);
                const auto op1 = std::chrono::steady_clock::now();
                if (!r || r->rows.size() != 25 || !r->used_index) {
                    std::cerr << "Prepared range scan failed\n";
                    return 1;
                }
                lats.push_back(std::chrono::duration<double, std::micro>(op1 - op0).count());
            }
            const auto t_end = std::chrono::steady_clock::now();
            const double total_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
            prep_metrics.push_back(compute_metrics("Prepared Range Scans (25 rows)", lats, total_ms));
        }

        // 6d. Prepared point updates (2k)
        {
            std::mt19937_64 rng(54321);
            std::uniform_int_distribution<int64_t> dist(1, static_cast<int64_t>(kRowCount));
            std::vector<double> lats;
            lats.reserve(kUpdateCount);
            const auto t_start = std::chrono::steady_clock::now();
            for (std::size_t i = 0; i < kUpdateCount; ++i) {
                const std::array<Value, 1> params{dist(rng)};
                const auto op0 = std::chrono::steady_clock::now();
                auto r = sess->execute_prepared(p_upd->id, params);
                const auto op1 = std::chrono::steady_clock::now();
                if (!r || r->affected_rows != 1) {
                    std::cerr << "Prepared update failed\n";
                    return 1;
                }
                lats.push_back(std::chrono::duration<double, std::micro>(op1 - op0).count());
            }
            const auto t_end = std::chrono::steady_clock::now();
            const double total_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
            prep_metrics.push_back(compute_metrics("Prepared Point Updates (2k)", lats, total_ms));
        }

        std::cout << "\nPreparedStatement Benchmarks:";
        print_metrics(prep_metrics);
    }

    // 7. 50,000-row Analytical Scan + Filter + GROUP BY Aggregate Benchmark (Vectorized ColumnBatch)
    {
        auto sess = db.create_session();
        if (!sess->execute("CREATE TABLE bench_agg (id INT, bucket INT, val INT, amt DOUBLE);")) {
            std::cerr << "Analytical bench table setup failed\n";
            return 1;
        }
        constexpr std::size_t kAggRows = 50000;
        constexpr std::size_t kBatch = 500;
        for (std::size_t base = 0; base < kAggRows; base += kBatch) {
            (void)sess->execute("BEGIN;");
            auto p_ins = sess->prepare("INSERT INTO bench_agg VALUES (?, ?, ?, ?);");
            for (std::size_t j = 0; j < kBatch && base + j < kAggRows; ++j) {
                const int64_t id = static_cast<int64_t>(base + j + 1);
                const std::array<Value, 4> params{
                    id, id % 16, (id * 17) % 1000, static_cast<double>((id * 31) % 5000) * 0.25};
                (void)sess->execute_prepared(p_ins->id, params);
            }
            (void)sess->close_prepared(p_ins->id);
            (void)sess->execute("COMMIT;");
        }

        const auto t0 = std::chrono::steady_clock::now();
        auto agg_res = sess->execute(
            "SELECT bucket, COUNT(*), SUM(val), AVG(amt), MIN(val), MAX(val) "
            "FROM bench_agg WHERE val >= 200 AND amt < 1000.0 GROUP BY bucket;");
        const auto t1 = std::chrono::steady_clock::now();
        if (!agg_res || agg_res->rows.size() != 16) {
            std::cerr << "Analytical benchmark query failed\n";
            return 1;
        }
        const double agg_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        std::cout << "50k Analytical Scan+Filter+GROUP BY (Vectorized): "
                  << std::fixed << std::setprecision(2) << agg_ms << " ms\n";
    }

    db_res->reset();
    std::filesystem::remove(db_path);
    std::filesystem::remove(std::filesystem::path(db_path.string() + ".wal"));
    return 0;
}
