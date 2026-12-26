#include <gtest/gtest.h>

#include <memory>
#include <vector>

#include "tinydb/query/optimizer.hpp"
#include "tinydb/query/parser.hpp"
#include "tinydb/query/statistics.hpp"

namespace tinydb::query {

namespace {

TableInfo make_sample_table()
{
    TableInfo t{};
    t.name = "items";
    t.columns = {
        ColumnDef{"id", DataType::INT64, false, true, "", std::nullopt},
        ColumnDef{"val", DataType::INT64, true, false, "", std::nullopt},
        ColumnDef{"name", DataType::VARCHAR, true, false, "", std::nullopt},
    };
    IndexInfo pk{};
    pk.name = "__pk_items";
    pk.table_name = "items";
    pk.column_name = "id";
    pk.column_index = 0;
    pk.key_type = DataType::INT64;
    pk.is_unique = true;
    t.indexes.push_back(std::move(pk));
    return t;
}

void populate_sample_stats(StatsCatalog& sc)
{
    TableStats ts{};
    ts.table_name = "items";
    ts.row_count = 10000;
    ts.page_count = 100;

    ColumnStats id_cs{};
    id_cs.column_name = "id";
    id_cs.null_count = 0;
    id_cs.ndv = 10000;
    id_cs.min_val = Value{int64_t{1}};
    id_cs.max_val = Value{int64_t{10000}};
    for (int64_t b = 1; b <= 10; ++b) {
        id_cs.histogram_bounds.push_back(Value{b * 1000});
    }
    ts.columns["id"] = id_cs;

    ColumnStats val_cs{};
    val_cs.column_name = "val";
    val_cs.null_count = 1000;
    val_cs.ndv = 100;
    val_cs.min_val = Value{int64_t{0}};
    val_cs.max_val = Value{int64_t{99}};
    ts.columns["val"] = val_cs;

    sc.put_table_stats(std::move(ts));
}

} // namespace

TEST(OptimizerTest, SelectivityEstimationUsesHistogramAndNdv)
{
    auto tbl = make_sample_table();
    StatsCatalog stats;
    populate_sample_stats(stats);
    Optimizer opt(&stats);

    auto parse_where = [](std::string_view sql) -> SelectStmt {
        auto res = Parser::parse_single(sql);
        EXPECT_TRUE(res.has_value());
        return std::move(std::get<SelectStmt>(*res));
    };

    auto eq = parse_where("SELECT id FROM items WHERE id = 500;");
    EXPECT_NEAR(opt.estimate_selectivity(tbl, eq.where_clause.get()), 1e-4, 1e-6);

    auto oor = parse_where("SELECT id FROM items WHERE id = 999999;");
    EXPECT_NEAR(opt.estimate_selectivity(tbl, oor.where_clause.get()), 1e-4, 1e-6);

    auto range = parse_where("SELECT id FROM items WHERE id <= 3000;");
    const double rs = opt.estimate_selectivity(tbl, range.where_clause.get());
    EXPECT_GT(rs, 0.15);
    EXPECT_LT(rs, 0.45);

    auto isn = parse_where("SELECT id FROM items WHERE val IS NULL;");
    EXPECT_NEAR(opt.estimate_selectivity(tbl, isn.where_clause.get()), 0.10, 1e-4);

    auto is_nn = parse_where("SELECT id FROM items WHERE val IS NOT NULL;");
    EXPECT_NEAR(opt.estimate_selectivity(tbl, is_nn.where_clause.get()), 0.90, 1e-4);

    auto like_pfx = parse_where("SELECT id FROM items WHERE name LIKE 'abc%';");
    EXPECT_NEAR(opt.estimate_selectivity(tbl, like_pfx.where_clause.get()), 0.10, 1e-4);

    auto like_wild = parse_where("SELECT id FROM items WHERE name LIKE '%abc%';");
    EXPECT_NEAR(opt.estimate_selectivity(tbl, like_wild.where_clause.get()), 0.25, 1e-4);
}

TEST(OptimizerTest, ScanChoiceCrossesOverBetweenSeqIndexAndIndexOnly)
{
    auto tbl = make_sample_table();
    StatsCatalog stats;
    populate_sample_stats(stats);
    Optimizer opt(&stats);

    auto parse_sel = [](std::string_view sql) -> SelectStmt {
        auto res = Parser::parse_single(sql);
        EXPECT_TRUE(res.has_value());
        return std::move(std::get<SelectStmt>(*res));
    };

    // Covering point lookup -> IndexOnlyScan
    auto cov_pt = parse_sel("SELECT id FROM items WHERE id = 5;");
    auto c1 = opt.choose_scan(tbl, cov_pt.where_clause.get(), &cov_pt.select_list,
                              &cov_pt.order_by, cov_pt.limit, false);
    EXPECT_EQ(c1.strategy, ScanStrategy::INDEX_ONLY_SCAN);

    // Non-covering point lookup -> IndexScan
    auto pt = parse_sel("SELECT id, name FROM items WHERE id = 5;");
    auto c2 = opt.choose_scan(tbl, pt.where_clause.get(), &pt.select_list,
                              &pt.order_by, pt.limit, false);
    EXPECT_EQ(c2.strategy, ScanStrategy::INDEX_SCAN);

    // Unselective full range -> SeqScan
    auto wide = parse_sel("SELECT id, name FROM items WHERE id > 0;");
    auto c3 = opt.choose_scan(tbl, wide.where_clause.get(), &wide.select_list,
                              &wide.order_by, wide.limit, false);
    EXPECT_EQ(c3.strategy, ScanStrategy::SEQ_SCAN);

    // Ordered LIMIT on NOT NULL indexed column -> IndexScan DESC without Sort
    auto ord = parse_sel("SELECT id, name FROM items ORDER BY id DESC LIMIT 5;");
    auto c4 = opt.choose_scan(tbl, ord.where_clause.get(), &ord.select_list,
                              &ord.order_by, ord.limit, false);
    EXPECT_NE(c4.strategy, ScanStrategy::SEQ_SCAN);
    EXPECT_TRUE(c4.descending);
    EXPECT_TRUE(c4.order_by_satisfied);
}

TEST(OptimizerTest, JoinChoiceAndDpOrdering)
{
    StatsCatalog stats;
    Optimizer opt(&stats);

    TableInfo left{};
    left.name = "a";
    left.columns = {ColumnDef{"id", DataType::INT64, false, true, "a", std::nullopt}};
    TableInfo right{};
    right.name = "b";
    right.columns = {ColumnDef{"a_id", DataType::INT64, false, false, "b", std::nullopt}};

    auto parsed = Parser::parse_single("SELECT a.id FROM a JOIN b ON a.id = b.a_id;");
    ASSERT_TRUE(parsed.has_value());
    const auto& sel = std::get<SelectStmt>(*parsed);

    auto j1 = opt.choose_join(JoinType::INNER, left, 50.0, right, 5000.0,
                              sel.joins[0].on_condition.get());
    EXPECT_EQ(j1.strategy, JoinStrategy::HASH_JOIN);
    EXPECT_TRUE(j1.swap_build_probe);

    auto j2 = opt.choose_join(JoinType::LEFT, left, 50.0, right, 5000.0,
                              sel.joins[0].on_condition.get());
    EXPECT_EQ(j2.strategy, JoinStrategy::HASH_JOIN);
    EXPECT_FALSE(j2.swap_build_probe);

    // DP join ordering: A (10000), B (10), C (100) connected A-B, B-C
    std::vector<JoinNode> nodes = {
        {0, 10000.0, 100.0},
        {1, 10.0, 1.0},
        {2, 100.0, 2.0},
    };
    std::vector<JoinEdge> edges = {
        {0, 1, 0.01, true},
        {1, 2, 0.01, true},
    };
    auto order = opt.order_inner_joins_dp(nodes, edges);
    ASSERT_EQ(order.size(), 3U);
    // The two tiny tables (B, C) should be joined before the huge table (A).
    EXPECT_NE(order[0], 0U);
    EXPECT_NE(order[1], 0U);
    EXPECT_EQ(order[2], 0U);
}

TEST(OptimizerTest, HistogramJsonRoundTrip)
{
    std::vector<Value> ints = {Value{int64_t{10}}, Value{int64_t{25}}, Value{int64_t{50}}};
    const std::string json = StatsCatalog::encode_histogram_json(ints);
    EXPECT_EQ(json, "[\"10\",\"25\",\"50\"]");
    auto decoded = StatsCatalog::decode_histogram_json(json, DataType::INT64);
    ASSERT_EQ(decoded.size(), 3U);
    EXPECT_EQ(std::get<int64_t>(decoded[0]), 10);
    EXPECT_EQ(std::get<int64_t>(decoded[1]), 25);
    EXPECT_EQ(std::get<int64_t>(decoded[2]), 50);
}

} // namespace tinydb::query
