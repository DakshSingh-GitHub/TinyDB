#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "tdb/database.hpp"

using namespace tdb;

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

void print_metrics(const std::string& title, const std::vector<BenchMetrics>& results)
{
    std::cout << "\n" << title << "\n"
              << "------------------------------------------------------------------------------------\n"
              << std::left << std::setw(42) << "Workload" << std::right << std::setw(8) << "Ops"
              << std::setw(13) << "Throughput" << std::setw(11) << "p50 (µs)" << std::setw(10)
              << "p99 (µs)" << "\n"
              << "------------------------------------------------------------------------------------\n";
    for (const auto& m : results) {
        std::cout << std::left << std::setw(42) << m.name << std::right << std::setw(8) << m.ops
                  << std::setw(10) << std::fixed << std::setprecision(0) << m.ops_per_sec
                  << "/s" << std::setw(11) << std::setprecision(1) << m.p50_us << std::setw(10)
                  << std::setprecision(1) << m.p99_us << "\n";
    }
    std::cout
        << "------------------------------------------------------------------------------------\n";
}

void remove_db_files(const std::filesystem::path& db_path)
{
    std::error_code ec;
    std::filesystem::remove(db_path, ec);
    std::filesystem::remove(std::filesystem::path(db_path.string() + ".wal"), ec);
}

void write_json(const std::filesystem::path& json_path, const std::vector<BenchMetrics>& results)
{
    std::ofstream out(json_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        std::cerr << "Warning: failed to write JSON report to " << json_path << "\n";
        return;
    }
    out << "[\n";
    for (std::size_t i = 0; i < results.size(); ++i) {
        const auto& m = results[i];
        out << "  {\"name\":\"" << m.name << "\",\"ops\":" << m.ops
            << ",\"total_ms\":" << std::fixed << std::setprecision(3) << m.total_ms
            << ",\"ops_per_sec\":" << std::setprecision(1) << m.ops_per_sec
            << ",\"p50_us\":" << m.p50_us << ",\"p99_us\":" << m.p99_us << "}"
            << (i + 1 < results.size() ? "," : "") << "\n";
    }
    out << "]\n";
}

bool run_fast_suite(std::vector<BenchMetrics>& json_out)
{
    constexpr std::size_t kRowCount = 10000;
    constexpr std::size_t kLookupCount = 5000;
    constexpr std::size_t kRangeScanCount = 1000;
    constexpr std::size_t kUpdateCount = 2000;

    const auto db_path = std::filesystem::temp_directory_path() / "tdb_benchmark.db";
    remove_db_files(db_path);

    Config cfg{};
    cfg.buffer_pool_size = 512;
    cfg.sync_on_commit = false;

    auto db_res = Database::open(db_path, cfg);
    if (!db_res) {
        std::cerr << "Failed to open benchmark db: " << db_res.error().message << "\n";
        return false;
    }
    auto& db = **db_res;

    if (!db.execute("CREATE TABLE bench (id INT PRIMARY KEY, score INT NOT NULL, payload VARCHAR(64));")) {
        std::cerr << "Setup failed\n";
        return false;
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
                    return false;
                }
                lats.push_back(std::chrono::duration<double, std::micro>(op1 - op0).count());
            }
            (void)db.execute("COMMIT;");
        }
        const auto t_end = std::chrono::steady_clock::now();
        const double total_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
        all_metrics.push_back(compute_metrics("Sequential Inserts (10k rows, sync=false)", lats, total_ms));
    }

    // 2. Indexed Point Lookups (5,000)
    {
        std::mt19937_64 rng(12345);
        std::uniform_int_distribution<std::size_t> dist(1, kRowCount);
        std::vector<double> lats;
        lats.reserve(kLookupCount);
        const auto t_start = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < kLookupCount; ++i) {
            const std::size_t id = dist(rng);
            const auto op0 = std::chrono::steady_clock::now();
            auto r = db.execute("SELECT id, score FROM bench WHERE id = " + std::to_string(id) + ";");
            const auto op1 = std::chrono::steady_clock::now();
            if (!r || r->rows.size() != 1 || !r->used_index) {
                std::cerr << "Point lookup failed\n";
                return false;
            }
            lats.push_back(std::chrono::duration<double, std::micro>(op1 - op0).count());
        }
        const auto t_end = std::chrono::steady_clock::now();
        const double total_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
        all_metrics.push_back(compute_metrics("Indexed Point Lookups (5k)", lats, total_ms));
    }

    // 3. Indexed Range Scans (1,000 x 25 rows)
    {
        std::mt19937_64 rng(67890);
        std::uniform_int_distribution<std::size_t> dist(1, kRowCount - 25);
        std::vector<double> lats;
        lats.reserve(kRangeScanCount);
        const auto t_start = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < kRangeScanCount; ++i) {
            const std::size_t lo = dist(rng);
            const auto op0 = std::chrono::steady_clock::now();
            auto r = db.execute("SELECT id, score FROM bench WHERE id >= " + std::to_string(lo) +
                                " AND id <= " + std::to_string(lo + 24) + ";");
            const auto op1 = std::chrono::steady_clock::now();
            if (!r || r->rows.size() != 25 || !r->used_index) {
                std::cerr << "Range scan failed\n";
                return false;
            }
            lats.push_back(std::chrono::duration<double, std::micro>(op1 - op0).count());
        }
        const auto t_end = std::chrono::steady_clock::now();
        const double total_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
        all_metrics.push_back(compute_metrics("Indexed Range Scans (25 rows)", lats, total_ms));
    }

    // 4. Transactional Updates (2,000)
    {
        std::mt19937_64 rng(54321);
        std::uniform_int_distribution<std::size_t> dist(1, kRowCount);
        std::vector<double> lats;
        lats.reserve(kUpdateCount);
        const auto t_start = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < kUpdateCount; ++i) {
            const std::size_t id = dist(rng);
            const auto op0 = std::chrono::steady_clock::now();
            auto r = db.execute("UPDATE bench SET score = score + 1 WHERE id = " +
                                std::to_string(id) + ";");
            const auto op1 = std::chrono::steady_clock::now();
            if (!r || r->affected_rows != 1) {
                std::cerr << "Update failed\n";
                return false;
            }
            lats.push_back(std::chrono::duration<double, std::micro>(op1 - op0).count());
        }
        const auto t_end = std::chrono::steady_clock::now();
        const double total_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
        all_metrics.push_back(compute_metrics("Transactional Point Updates (2k)", lats, total_ms));
    }

    print_metrics("TDB Fast Engine Benchmarks (sync_on_commit = false)", all_metrics);
    json_out.insert(json_out.end(), all_metrics.begin(), all_metrics.end());

    // 5. Concurrent 8-thread reads
    {
        constexpr std::size_t kThreads = 8;
        constexpr std::size_t kOpsPerThread = 2000;
        std::vector<std::thread> threads;
        threads.reserve(kThreads);
        const auto t_start = std::chrono::steady_clock::now();
        for (std::size_t t = 0; t < kThreads; ++t) {
            threads.emplace_back([&, t]() {
                auto sess = db.create_session();
                std::mt19937_64 rng(9001 + t);
                std::uniform_int_distribution<std::size_t> dist(1, kRowCount);
                for (std::size_t i = 0; i < kOpsPerThread; ++i) {
                    const std::size_t id = dist(rng);
                    auto r = sess->execute("SELECT id, score FROM bench WHERE id = " +
                                           std::to_string(id) + ";");
                    if (!r || r->rows.size() != 1) {
                        std::cerr << "Concurrent read failed\n";
                        return;
                    }
                }
            });
        }
        for (auto& th : threads) th.join();
        const auto t_end = std::chrono::steady_clock::now();
        const double total_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
        const double total_ops = static_cast<double>(kThreads * kOpsPerThread);
        const double ops_s = total_ops / (total_ms / 1000.0);
        std::cout << "Concurrent Reads (8 threads, " << (kThreads * kOpsPerThread) << " ops): "
                  << std::fixed << std::setprecision(0) << ops_s << " ops/s ("
                  << std::setprecision(1) << total_ms << " ms)\n";
        json_out.push_back(BenchMetrics{"Concurrent Reads (8 threads)", kThreads * kOpsPerThread,
                                        total_ms, ops_s, 0.0, 0.0});
    }

    // 6. Vectorized 50k analytical aggregate
    {
        auto sess = db.create_session();
        if (!sess->execute("CREATE TABLE bench_agg (id INT, bucket INT, val INT, amt DOUBLE);")) {
            std::cerr << "Analytical bench table setup failed\n";
            return false;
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
            return false;
        }
        const double agg_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        std::cout << "50k Analytical Scan+Filter+GROUP BY (Vectorized): "
                  << std::fixed << std::setprecision(2) << agg_ms << " ms\n";
    }

    db_res->reset();
    remove_db_files(db_path);
    return true;
}

bool run_durable_suite(std::vector<BenchMetrics>& json_out)
{
    std::vector<BenchMetrics> dur_metrics;

    // 1. Durable Single-Thread Commits (sync=true, 500 single-row txns)
    {
        const auto p = std::filesystem::temp_directory_path() / "tdb_bench_dur_single.db";
        remove_db_files(p);
        Config cfg{};
        cfg.buffer_pool_size = 512;
        cfg.sync_on_commit = true;
        auto db_res = Database::open(p, cfg);
        if (!db_res) return false;
        auto& db = **db_res;
        if (!db.execute("CREATE TABLE d1 (id INT PRIMARY KEY, v VARCHAR(64));")) return false;
        constexpr std::size_t kTxns = 500;
        std::vector<double> lats;
        lats.reserve(kTxns);
        const auto t0 = std::chrono::steady_clock::now();
        for (std::size_t i = 1; i <= kTxns; ++i) {
            const auto op0 = std::chrono::steady_clock::now();
            auto r = db.execute("INSERT INTO d1 VALUES (" + std::to_string(i) + ", 'durable_" +
                                std::to_string(i) + "');");
            const auto op1 = std::chrono::steady_clock::now();
            if (!r) return false;
            lats.push_back(std::chrono::duration<double, std::micro>(op1 - op0).count());
        }
        const auto t1 = std::chrono::steady_clock::now();
        dur_metrics.push_back(compute_metrics(
            "Durable Single-Row Commits (sync=true)", lats,
            std::chrono::duration<double, std::milli>(t1 - t0).count()));
        db_res->reset();
        remove_db_files(p);
    }

    // 2. Durable Batched Inserts (sync=true, 10k rows in 100-row txns)
    {
        const auto p = std::filesystem::temp_directory_path() / "tdb_bench_dur_batch.db";
        remove_db_files(p);
        Config cfg{};
        cfg.buffer_pool_size = 512;
        cfg.sync_on_commit = true;
        auto db_res = Database::open(p, cfg);
        if (!db_res) return false;
        auto& db = **db_res;
        if (!db.execute("CREATE TABLE d2 (id INT PRIMARY KEY, score INT, v VARCHAR(64));"))
            return false;
        constexpr std::size_t kRows = 10000;
        constexpr std::size_t kBatch = 100;
        std::vector<double> lats;
        lats.reserve(kRows);
        const auto t0 = std::chrono::steady_clock::now();
        for (std::size_t base = 0; base < kRows; base += kBatch) {
            (void)db.execute("BEGIN;");
            for (std::size_t j = 0; j < kBatch && base + j < kRows; ++j) {
                const std::size_t id = base + j + 1;
                const auto op0 = std::chrono::steady_clock::now();
                auto r = db.execute("INSERT INTO d2 VALUES (" + std::to_string(id) + ", " +
                                    std::to_string(id % 1000) + ", 'batch_" + std::to_string(id) +
                                    "');");
                const auto op1 = std::chrono::steady_clock::now();
                if (!r) return false;
                lats.push_back(std::chrono::duration<double, std::micro>(op1 - op0).count());
            }
            if (!db.execute("COMMIT;")) return false;
        }
        const auto t1 = std::chrono::steady_clock::now();
        dur_metrics.push_back(compute_metrics(
            "Durable Batched Inserts (10k, sync=true)", lats,
            std::chrono::duration<double, std::milli>(t1 - t0).count()));
        db_res->reset();
        remove_db_files(p);
    }

    // 3 & 4. Durable Group Commit (8 writer threads, 200 txns/thread, linger 0 vs 500 us)
    auto run_group_commit = [&](uint32_t linger_us, const std::string& label) -> bool {
        const auto p = std::filesystem::temp_directory_path() /
                       ("tdb_bench_gc_" + std::to_string(linger_us) + ".db");
        remove_db_files(p);
        Config cfg{};
        cfg.buffer_pool_size = 512;
        cfg.sync_on_commit = true;
        cfg.group_commit_linger_us = linger_us;
        auto db_res = Database::open(p, cfg);
        if (!db_res) return false;
        auto& db = **db_res;
        if (!db.execute("CREATE TABLE gc (id INT PRIMARY KEY, v VARCHAR(32));")) return false;

        constexpr std::size_t kThreads = 8;
        constexpr std::size_t kTxnsPerThread = 200;
        std::vector<std::vector<double>> per_thread_lats(kThreads);
        std::vector<std::thread> threads;
        threads.reserve(kThreads);

        const auto t0 = std::chrono::steady_clock::now();
        for (std::size_t t = 0; t < kThreads; ++t) {
            per_thread_lats[t].reserve(kTxnsPerThread);
            threads.emplace_back([&, t]() {
                auto sess = db.create_session();
                for (std::size_t i = 0; i < kTxnsPerThread; ++i) {
                    const std::size_t id = t * 10000 + i + 1;
                    const auto op0 = std::chrono::steady_clock::now();
                    auto r = sess->execute("INSERT INTO gc VALUES (" + std::to_string(id) +
                                           ", 'g');");
                    const auto op1 = std::chrono::steady_clock::now();
                    if (!r) {
                        std::cerr << "Group commit insert failed: " << r.error().message << "\n";
                        return;
                    }
                    per_thread_lats[t].push_back(
                        std::chrono::duration<double, std::micro>(op1 - op0).count());
                }
            });
        }
        for (auto& th : threads) th.join();
        const auto t1 = std::chrono::steady_clock::now();

        std::vector<double> all_lats;
        all_lats.reserve(kThreads * kTxnsPerThread);
        for (const auto& v : per_thread_lats) {
            all_lats.insert(all_lats.end(), v.begin(), v.end());
        }
        dur_metrics.push_back(compute_metrics(
            label, all_lats, std::chrono::duration<double, std::milli>(t1 - t0).count()));
        db_res->reset();
        remove_db_files(p);
        return true;
    };

    if (!run_group_commit(0, "Group Commit 8T (linger=0us, sync=true)")) return false;
    if (!run_group_commit(500, "Group Commit 8T (linger=500us, sync=true)")) return false;

    // 5. AES-256-GCM Encrypted Inserts (10k batched, sync=false) & PK Lookups (5k)
    {
        const auto p = std::filesystem::temp_directory_path() / "tdb_bench_enc_fast.db";
        remove_db_files(p);
        Config cfg{};
        cfg.buffer_pool_size = 512;
        cfg.sync_on_commit = false;
        cfg.encryption_key = "bench-aes-256-gcm-key";
        auto db_res = Database::open(p, cfg);
        if (!db_res) return false;
        auto& db = **db_res;
        if (!db.execute("CREATE TABLE e1 (id INT PRIMARY KEY, score INT, v VARCHAR(64));"))
            return false;
        constexpr std::size_t kRows = 10000;
        constexpr std::size_t kBatch = 100;
        std::vector<double> ins_lats;
        ins_lats.reserve(kRows);
        const auto t0 = std::chrono::steady_clock::now();
        for (std::size_t base = 0; base < kRows; base += kBatch) {
            (void)db.execute("BEGIN;");
            for (std::size_t j = 0; j < kBatch && base + j < kRows; ++j) {
                const std::size_t id = base + j + 1;
                const auto op0 = std::chrono::steady_clock::now();
                auto r = db.execute("INSERT INTO e1 VALUES (" + std::to_string(id) + ", " +
                                    std::to_string(id % 1000) + ", 'enc_" + std::to_string(id) +
                                    "');");
                const auto op1 = std::chrono::steady_clock::now();
                if (!r) return false;
                ins_lats.push_back(std::chrono::duration<double, std::micro>(op1 - op0).count());
            }
            (void)db.execute("COMMIT;");
        }
        const auto t1 = std::chrono::steady_clock::now();
        dur_metrics.push_back(compute_metrics(
            "AES-256-GCM Inserts (10k, sync=false)", ins_lats,
            std::chrono::duration<double, std::milli>(t1 - t0).count()));

        std::mt19937_64 rng(12345);
        std::uniform_int_distribution<std::size_t> dist(1, kRows);
        std::vector<double> pk_lats;
        pk_lats.reserve(5000);
        const auto p0 = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < 5000; ++i) {
            const auto op0 = std::chrono::steady_clock::now();
            auto r = db.execute("SELECT id, score FROM e1 WHERE id = " +
                                std::to_string(dist(rng)) + ";");
            const auto op1 = std::chrono::steady_clock::now();
            if (!r || r->rows.size() != 1) return false;
            pk_lats.push_back(std::chrono::duration<double, std::micro>(op1 - op0).count());
        }
        const auto p1 = std::chrono::steady_clock::now();
        dur_metrics.push_back(compute_metrics(
            "AES-256-GCM PK Lookups (5k, sync=false)", pk_lats,
            std::chrono::duration<double, std::milli>(p1 - p0).count()));
        db_res->reset();
        remove_db_files(p);
    }

    // 6. AES-256-GCM Encrypted Durable Commits (500 txns, sync=true)
    {
        const auto p = std::filesystem::temp_directory_path() / "tdb_bench_enc_dur.db";
        remove_db_files(p);
        Config cfg{};
        cfg.buffer_pool_size = 512;
        cfg.sync_on_commit = true;
        cfg.encryption_key = "bench-aes-256-gcm-key";
        auto db_res = Database::open(p, cfg);
        if (!db_res) return false;
        auto& db = **db_res;
        if (!db.execute("CREATE TABLE e2 (id INT PRIMARY KEY, v VARCHAR(64));")) return false;
        constexpr std::size_t kTxns = 500;
        std::vector<double> lats;
        lats.reserve(kTxns);
        const auto t0 = std::chrono::steady_clock::now();
        for (std::size_t i = 1; i <= kTxns; ++i) {
            const auto op0 = std::chrono::steady_clock::now();
            auto r = db.execute("INSERT INTO e2 VALUES (" + std::to_string(i) + ", 'encdur_" +
                                std::to_string(i) + "');");
            const auto op1 = std::chrono::steady_clock::now();
            if (!r) return false;
            lats.push_back(std::chrono::duration<double, std::micro>(op1 - op0).count());
        }
        const auto t1 = std::chrono::steady_clock::now();
        dur_metrics.push_back(compute_metrics(
            "AES-256-GCM Durable Commits (500, sync)", lats,
            std::chrono::duration<double, std::milli>(t1 - t0).count()));
        db_res->reset();
        remove_db_files(p);
    }

    print_metrics("TDB Durability & Encryption Benchmarks (sync_on_commit = true / AES-256-GCM)",
                  dur_metrics);
    json_out.insert(json_out.end(), dur_metrics.begin(), dur_metrics.end());
    return true;
}

} // namespace

int main(int argc, char** argv)
{
    bool run_fast = false;
    bool run_durable = false;
    std::optional<std::filesystem::path> json_path;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--fast") {
            run_fast = true;
        } else if (arg == "--durable") {
            run_durable = true;
        } else if (arg == "--all") {
            run_fast = true;
            run_durable = true;
        } else if (arg == "--json" && i + 1 < argc) {
            json_path = std::filesystem::path(argv[++i]);
        } else {
            std::cerr << "Usage: tdb_bench [--fast | --durable | --all] [--json <path>]\n";
            return 1;
        }
    }
    if (!run_fast && !run_durable) {
        run_fast = true;
    }

    std::vector<BenchMetrics> json_results;
    if (run_fast && !run_fast_suite(json_results)) {
        return 1;
    }
    if (run_durable && !run_durable_suite(json_results)) {
        return 1;
    }
    if (json_path.has_value()) {
        write_json(*json_path, json_results);
    }
    return 0;
}
