#include <gtest/gtest.h>

#include "tdb/index/fts_index.hpp"

namespace tdb::index {
namespace {

TEST(FtsIndexTest, StemmingAndStopWords)
{
    EXPECT_TRUE(FtsIndex::is_stop_word("the"));
    EXPECT_TRUE(FtsIndex::is_stop_word("and"));
    EXPECT_FALSE(FtsIndex::is_stop_word("database"));

    EXPECT_EQ(FtsIndex::stem("running"), "run");
    EXPECT_EQ(FtsIndex::stem("runs"), "run");
    EXPECT_EQ(FtsIndex::stem("databases"), "database");
    EXPECT_EQ(FtsIndex::stem("transactions"), "transact");
    EXPECT_EQ(FtsIndex::stem("sql"), "sql"); // short token preserved

    const auto analyzed = FtsIndex::analyze_tokens("The quick brown foxes are running");
    ASSERT_FALSE(analyzed.empty());
    for (const auto& tok : analyzed) {
        EXPECT_NE(tok, "the");
        EXPECT_NE(tok, "are");
    }

    // All-stop-word fallback keeps query non-empty
    const auto fallback = FtsIndex::analyze_tokens("to be");
    EXPECT_EQ(fallback.size(), 2u);
}

TEST(FtsIndexTest, PrefixPhraseAndNegationBm25)
{
    const std::unordered_map<std::string, std::size_t> df = {
        {"databas", 2}, {"database", 2}, {"datab*", 2}, {"acid", 1}, {"transact", 1}};

    // Prefix matching
    EXPECT_GT(FtsIndex::compute_bm25("Modern database engines", "datab*", 10, 3.0, df), 0.0);
    EXPECT_DOUBLE_EQ(FtsIndex::compute_bm25("Modern storage engines", "datab*", 10, 3.0, df), 0.0);

    // Exact phrase matching (case-insensitive, contiguous)
    EXPECT_GT(
        FtsIndex::compute_bm25("Supports ACID transactions cleanly", "\"acid transactions\"", 10, 4.0, df),
        0.0);
    EXPECT_DOUBLE_EQ(
        FtsIndex::compute_bm25("Transactions are strictly ACID", "\"acid transactions\"", 10, 4.0, df),
        0.0);

    // Negation (-term and NOT term)
    EXPECT_GT(FtsIndex::compute_bm25("relational database engine", "database -nosql", 10, 3.0, df),
              0.0);
    EXPECT_DOUBLE_EQ(
        FtsIndex::compute_bm25("nosql document database", "database -nosql", 10, 3.0, df), 0.0);
    EXPECT_DOUBLE_EQ(
        FtsIndex::compute_bm25("nosql document database", "database NOT nosql", 10, 3.0, df), 0.0);

    // Rare term scores strictly higher than common term
    const std::unordered_map<std::string, std::size_t> df_idf = {{"common", 9}, {"rare", 1}};
    const double s_common = FtsIndex::compute_bm25("common word doc", "common", 10, 3.0, df_idf);
    const double s_rare = FtsIndex::compute_bm25("rare word doc", "rare", 10, 3.0, df_idf);
    EXPECT_GT(s_rare, s_common);
}

} // namespace
} // namespace tdb::index
