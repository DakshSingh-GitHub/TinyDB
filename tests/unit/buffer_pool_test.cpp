#include <filesystem>
#include <string>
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
