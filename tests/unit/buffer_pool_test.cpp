#include <atomic>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <sys/file.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <gtest/gtest.h>

#include "tinydb/storage/buffer_pool.hpp"
#include "tinydb/storage/disk_manager.hpp"
#include "tinydb/storage/slotted_page.hpp"

using namespace tinydb;
using namespace tinydb::storage;

namespace {

class MockLogFlusher : public LogFlusher {
public:
    Result<void> flush_to(LSN target_lsn) override
    {
        if (target_lsn > max_flushed_lsn) {
            max_flushed_lsn = target_lsn;
        }
        ++flush_calls;
        return {};
    }

    LSN max_flushed_lsn{0};
    int flush_calls{0};
};

std::filesystem::path temp_db_path(const std::string& name)
{
    auto p = std::filesystem::temp_directory_path() / ("tinydb_test_" + name + ".db");
    std::filesystem::remove(p);
    std::filesystem::remove(std::filesystem::path(p.string() + ".wal"));
    return p;
}

} // namespace

TEST(BufferPool, PinningEvictionAndWalRule)
{
    const auto path = temp_db_path("bpm_evict");
    auto dm = DiskManager::open(path);
    ASSERT_TRUE(dm.has_value());

    MockLogFlusher flusher;
    BufferPool pool(dm->get(), 3, &flusher);

    // Allocate 3 pages and keep them pinned.
    PageID p0{}, p1{}, p2{};
    auto g0 = pool.new_page(p0);
    auto g1 = pool.new_page(p1);
    auto g2 = pool.new_page(p2);
    ASSERT_TRUE(g0.has_value() && g1.has_value() && g2.has_value());
    EXPECT_EQ(pool.pinned_count(), 3U);

    // All frames pinned => allocating a 4th fails with OutOfMemory.
    PageID p3{};
    auto fail = pool.new_page(p3);
    ASSERT_FALSE(fail.has_value());
    EXPECT_EQ(fail.error().code, ErrorCode::OutOfMemory);

    // Write page headers with LSNs.
    {
        SlottedPage sp0(g0->data());
        sp0.init(p0);
        sp0.set_lsn(10);

        SlottedPage sp1(g1->data());
        sp1.init(p1);
        sp1.set_lsn(25);

        SlottedPage sp2(g2->data());
        sp2.init(p2);
        sp2.set_lsn(40);
    }

    // Drop g0 so it can be evicted.
    g0->drop();
    EXPECT_EQ(pool.pinned_count(), 2U);

    auto g3 = pool.new_page(p3);
    ASSERT_TRUE(g3.has_value());
    EXPECT_EQ(pool.eviction_count(), 1U);
    // Evicting dirty p0 must have triggered WAL flush up to p0's LSN (10).
    EXPECT_GE(flusher.max_flushed_lsn, 10U);
    EXPECT_GE(flusher.flush_calls, 1);

    g1->drop();
    g2->drop();
    g3->drop();
    ASSERT_TRUE(pool.flush_all().has_value());
    EXPECT_GE(flusher.max_flushed_lsn, 40U);

    // Re-read p0 from disk and verify persistence.
    auto r0 = pool.fetch_page_read(p0);
    ASSERT_TRUE(r0.has_value());
    ConstSlottedPage csp0(r0->data());
    EXPECT_EQ(csp0.page_id(), p0);
    EXPECT_EQ(csp0.lsn(), 10U);

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(DiskManager, ExclusiveFlockPreventsConcurrentOpenAndReleasesOnClose)
{
    const auto path = temp_db_path("flock_test");
    const auto wal_path = std::filesystem::path(path.string() + ".wal");

    auto dm1 = DiskManager::open(path);
    ASSERT_TRUE(dm1.has_value()) << dm1.error().message;

    // Second open while dm1 is active must fail with IOError.
    auto dm2 = DiskManager::open(path);
    ASSERT_FALSE(dm2.has_value());
    EXPECT_EQ(dm2.error().code, ErrorCode::IOError);

    // Closing dm1 releases the lock so reopening succeeds.
    (*dm1)->close();
    auto dm3 = DiskManager::open(path);
    ASSERT_TRUE(dm3.has_value()) << dm3.error().message;
    dm3->reset();

    // Locking the .wal file externally must also cause DiskManager::open() to fail with IOError
    // and not leak the .db lock.
    const int ext_wal_fd = ::open(wal_path.c_str(), O_RDWR | O_CREAT, 0644);
    ASSERT_GE(ext_wal_fd, 0);
    ASSERT_EQ(::flock(ext_wal_fd, LOCK_EX | LOCK_NB), 0);

    auto dm4 = DiskManager::open(path);
    ASSERT_FALSE(dm4.has_value());
    EXPECT_EQ(dm4.error().code, ErrorCode::IOError);

    ::flock(ext_wal_fd, LOCK_UN);
    ::close(ext_wal_fd);

    auto dm5 = DiskManager::open(path);
    ASSERT_TRUE(dm5.has_value()) << dm5.error().message;
    dm5->reset();

    std::filesystem::remove(path);
    std::filesystem::remove(wal_path);
}

TEST(BufferPool, ShardedConcurrentReadsAndEvictionStress)
{
    const auto path = temp_db_path("sharded_stress");
    auto dm = DiskManager::open(path);
    ASSERT_TRUE(dm.has_value());

    BufferPool pool(dm->get(), 64);
    EXPECT_GT(pool.shard_count(), 1U);

    constexpr int kNumPages = 256;
    std::vector<PageID> pids;
    pids.reserve(kNumPages);
    for (int i = 0; i < kNumPages; ++i) {
        PageID pid = INVALID_PAGE_ID;
        auto g = pool.new_page(pid);
        ASSERT_TRUE(g.has_value());
        SlottedPage sp(g->data());
        sp.init(pid);
        std::string payload = "page_" + std::to_string(i);
        ASSERT_TRUE(sp.insert_tuple(std::span<const std::byte>(
                                        reinterpret_cast<const std::byte*>(payload.data()),
                                        payload.size()))
                        .has_value());
        pids.push_back(pid);
    }
    ASSERT_TRUE(pool.flush_all().has_value());

    std::atomic<int> failures{0};
    constexpr int kThreads = 8;
    constexpr int kReadsPerThread = 2000;
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            uint64_t seed = 10007ULL * static_cast<uint64_t>(t + 1);
            for (int i = 0; i < kReadsPerThread; ++i) {
                seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
                const auto idx = static_cast<std::size_t>((seed >> 33U) % kNumPages);
                auto g = pool.fetch_page_read(pids[idx]);
                if (!g) {
                    failures.fetch_add(1);
                    continue;
                }
                ConstSlottedPage csp(g->data());
                if (csp.page_id() != pids[idx]) {
                    failures.fetch_add(1);
                }
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    EXPECT_EQ(failures.load(), 0);
    EXPECT_EQ(pool.pinned_count(), 0U);

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}
