#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "tdb/database.hpp"

namespace tdb {
namespace {

std::filesystem::path temp_fuzz_path(const std::string& name)
{
    return std::filesystem::temp_directory_path() / (name + ".db");
}

void cleanup_db(const std::filesystem::path& p)
{
    std::error_code ec;
    std::filesystem::remove(p, ec);
    std::filesystem::remove(std::filesystem::path(p.string() + ".wal"), ec);
}

void verify_model(Database& db,
                  const std::map<int64_t, std::pair<int64_t, std::string>>& model,
                  const std::string& context)
{
    auto res = db.execute("SELECT id, val, tag FROM fuzz_t ORDER BY id ASC;");
    ASSERT_TRUE(res.has_value()) << context << ": " << res.error().message;
    ASSERT_EQ(res->rows.size(), model.size()) << context;
    std::size_t idx = 0;
    for (const auto& [expected_id, pair] : model) {
        const auto& row = res->rows[idx++];
        ASSERT_EQ(std::get<int64_t>(row[0]), expected_id) << context;
        ASSERT_EQ(std::get<int64_t>(row[1]), pair.first) << context;
        ASSERT_EQ(std::get<std::string>(row[2]), pair.second) << context;
    }
}

TEST(FuzzCrashTest, DeterministicSqlFuzzModelCheck)
{
    const auto path = temp_fuzz_path("tdb_phase10_sql_fuzz");
    cleanup_db(path);

    {
        Config cfg{};
        cfg.buffer_pool_size = 64;
        cfg.sync_on_commit = false;
        auto db_res = Database::open(path, cfg);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        Database& db = **db_res;

        ASSERT_TRUE(db.execute("CREATE TABLE fuzz_t (id INT PRIMARY KEY, val INT, tag VARCHAR(64));")
                        .has_value());
        ASSERT_TRUE(db.execute("CREATE INDEX idx_fuzz_val ON fuzz_t (val);").has_value());

        std::mt19937_64 rng(0x54444231ULL);
        std::uniform_int_distribution<int64_t> id_dist(1, 80);
        std::uniform_int_distribution<int64_t> val_dist(-500, 500);
        std::uniform_int_distribution<int> op_dist(0, 99);

        std::map<int64_t, std::pair<int64_t, std::string>> model;

        auto apply_dml = [&](std::map<int64_t, std::pair<int64_t, std::string>>& target,
                             int kind, int64_t id, int64_t val, const std::string& tag) {
            if (kind == 0) {
                auto r = db.execute("INSERT INTO fuzz_t VALUES (" + std::to_string(id) + ", " +
                                    std::to_string(val) + ", '" + tag + "');");
                if (target.contains(id)) {
                    EXPECT_FALSE(r.has_value());
                } else {
                    ASSERT_TRUE(r.has_value()) << r.error().message;
                    target[id] = {val, tag};
                }
            } else if (kind == 1) {
                auto r = db.execute("UPDATE fuzz_t SET val = " + std::to_string(val) +
                                    ", tag = '" + tag + "' WHERE id = " + std::to_string(id) + ";");
                ASSERT_TRUE(r.has_value()) << r.error().message;
                if (target.contains(id)) {
                    EXPECT_EQ(r->affected_rows, 1u);
                    target[id] = {val, tag};
                } else {
                    EXPECT_EQ(r->affected_rows, 0u);
                }
            } else {
                auto r = db.execute("DELETE FROM fuzz_t WHERE id = " + std::to_string(id) + ";");
                ASSERT_TRUE(r.has_value()) << r.error().message;
                if (target.contains(id)) {
                    EXPECT_EQ(r->affected_rows, 1u);
                    target.erase(id);
                } else {
                    EXPECT_EQ(r->affected_rows, 0u);
                }
            }
        };

        for (int step = 0; step < 500; ++step) {
            const int roll = op_dist(rng);
            const int64_t id = id_dist(rng);
            const int64_t val = val_dist(rng);
            const std::string tag = "t" + std::to_string(step);

            if (roll < 55) {
                apply_dml(model, roll % 3, id, val, tag);
            } else if (roll < 70) {
                // Multi-op transaction COMMIT
                auto staging = model;
                ASSERT_TRUE(db.execute("BEGIN;").has_value());
                for (int k = 0; k < 3; ++k) {
                    apply_dml(staging, static_cast<int>(rng() % 3), id_dist(rng), val_dist(rng),
                              tag + "_" + std::to_string(k));
                }
                ASSERT_TRUE(db.execute("COMMIT;").has_value());
                model = std::move(staging);
            } else if (roll < 82) {
                // Multi-op transaction ROLLBACK
                auto staging = model;
                ASSERT_TRUE(db.execute("BEGIN;").has_value());
                for (int k = 0; k < 3; ++k) {
                    apply_dml(staging, static_cast<int>(rng() % 3), id_dist(rng), val_dist(rng),
                              tag + "_rb_" + std::to_string(k));
                }
                ASSERT_TRUE(db.execute("ROLLBACK;").has_value());
            } else if (roll < 92) {
                // SAVEPOINT + ROLLBACK TO + COMMIT
                auto staging = model;
                ASSERT_TRUE(db.execute("BEGIN;").has_value());
                apply_dml(staging, static_cast<int>(rng() % 3), id_dist(rng), val_dist(rng),
                          tag + "_keep");
                auto sp_saved = staging;
                ASSERT_TRUE(db.execute("SAVEPOINT sp1;").has_value());
                apply_dml(staging, static_cast<int>(rng() % 3), id_dist(rng), val_dist(rng),
                          tag + "_drop");
                ASSERT_TRUE(db.execute("ROLLBACK TO sp1;").has_value());
                ASSERT_TRUE(db.execute("COMMIT;").has_value());
                model = std::move(sp_saved);
            } else if (roll < 98) {
                // Filtered SELECT sanity check
                const auto q = db.execute("SELECT id, val FROM fuzz_t WHERE val >= " +
                                          std::to_string(val) + " ORDER BY id ASC LIMIT 10;");
                ASSERT_TRUE(q.has_value()) << q.error().message;
            } else {
                ASSERT_TRUE(db.execute("VACUUM;").has_value());
            }

            if (step % 10 == 0 || step == 499) {
                verify_model(db, model, "step=" + std::to_string(step));
            }
        }
    }

    cleanup_db(path);
}

TEST(FuzzCrashTest, TornWalCrashRecoveryUnencryptedAndEncrypted)
{
    for (const std::string& enc_key : {std::string(""), std::string("fuzz-secret-key")}) {
        const std::string label = enc_key.empty() ? "plain" : "encrypted";
        const auto base_db = temp_fuzz_path("tdb_phase10_torn_" + label);
        const auto base_wal = std::filesystem::path(base_db.string() + ".wal");
        cleanup_db(base_db);

        {
            Config cfg{};
            cfg.buffer_pool_size = 32;
            cfg.sync_on_commit = true;
            cfg.encryption_key = enc_key;
            auto db_res = Database::open(base_db, cfg);
            ASSERT_TRUE(db_res.has_value()) << label << ": " << db_res.error().message;
            Database& db = **db_res;

            ASSERT_TRUE(db.execute("CREATE TABLE crash_t (id INT PRIMARY KEY, v VARCHAR(64));")
                            .has_value());
            for (int i = 1; i <= 30; ++i) {
                ASSERT_TRUE(db.execute("INSERT INTO crash_t VALUES (" + std::to_string(i) +
                                       ", 'committed_" + std::to_string(i) + "');")
                                .has_value());
            }
            ASSERT_TRUE(db.execute("BEGIN;").has_value());
            ASSERT_TRUE(db.execute("INSERT INTO crash_t VALUES (999, 'uncommitted');").has_value());
            // Flush WAL so uncommitted bytes exist on disk, then simulate abrupt crash.
            ASSERT_TRUE(db.wal_manager()->flush_all().has_value());
            db.simulate_crash();
        }

        ASSERT_TRUE(std::filesystem::exists(base_wal)) << label;
        const auto wal_size = std::filesystem::file_size(base_wal);
        ASSERT_GT(wal_size, 32u) << label;

        // Test 10 deterministic torn-tail truncation points.
        for (int t = 1; t <= 10; ++t) {
            const auto copy_db =
                temp_fuzz_path("tdb_phase10_torn_" + label + "_c" + std::to_string(t));
            const auto copy_wal = std::filesystem::path(copy_db.string() + ".wal");
            cleanup_db(copy_db);

            std::filesystem::copy_file(base_db, copy_db,
                                       std::filesystem::copy_options::overwrite_existing);
            const auto cut = (wal_size * static_cast<std::uintmax_t>(t)) / 10u;
            {
                std::ifstream in(base_wal, std::ios::binary);
                std::vector<char> buf(static_cast<std::size_t>(cut));
                in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
                std::ofstream out(copy_wal, std::ios::binary | std::ios::trunc);
                out.write(buf.data(), in.gcount());
            }

            Config rcfg{};
            rcfg.buffer_pool_size = 32;
            rcfg.sync_on_commit = true;
            rcfg.encryption_key = enc_key;
            auto reopened = Database::open(copy_db, rcfg);
            ASSERT_TRUE(reopened.has_value())
                << label << " cut=" << cut << "/" << wal_size << ": " << reopened.error().message;
            Database& rdb = **reopened;

            if (t == 10) {
                ASSERT_TRUE(rdb.table_schema("crash_t").has_value()) << label;
            }
            if (!rdb.table_schema("crash_t").has_value()) {
                // WAL was truncated before CREATE TABLE catalog record persisted — valid rollback.
                reopened->reset();
                cleanup_db(copy_db);
                continue;
            }

            // Uncommitted row 999 must never be visible.
            auto bad = rdb.execute("SELECT id FROM crash_t WHERE id = 999;");
            ASSERT_TRUE(bad.has_value()) << label << " cut=" << cut << ": " << bad.error().message;
            EXPECT_EQ(bad->rows.size(), 0u) << label << " cut=" << cut;

            // Verify table scan & COUNT agree cleanly.
            auto all = rdb.execute("SELECT id FROM crash_t ORDER BY id ASC;");
            ASSERT_TRUE(all.has_value()) << label << " cut=" << cut << ": " << all.error().message;
            if (t == 10) {
                EXPECT_EQ(all->rows.size(), 30u) << label;
            }
            for (const auto& row : all->rows) {
                const int64_t id = std::get<int64_t>(row[0]);
                EXPECT_GE(id, 1);
                EXPECT_LE(id, 30);
                auto pk = rdb.execute("SELECT id FROM crash_t WHERE id = " + std::to_string(id) + ";");
                ASSERT_TRUE(pk.has_value()) << label;
                EXPECT_EQ(pk->rows.size(), 1u) << label << " missing PK id=" << id;
            }

            reopened->reset();
            cleanup_db(copy_db);
        }

        cleanup_db(base_db);
    }
}

} // namespace
} // namespace tdb
