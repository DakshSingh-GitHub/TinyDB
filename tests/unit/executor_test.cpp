#include <cstdint>
#include <limits>
#include <memory>

#include <gtest/gtest.h>

#include "tinydb/query/executor.hpp"

using namespace tinydb;
using namespace tinydb::query;

namespace {

ExprPtr lit_i64(int64_t v)
{
    return std::make_unique<Expr>(Expr{LiteralExpr{Value{v}}});
}

ExprPtr make_unary(UnaryOp op, ExprPtr operand)
{
    return std::make_unique<Expr>(Expr{UnaryExpr{op, std::move(operand)}});
}

ExprPtr make_binary(BinaryOp op, ExprPtr left, ExprPtr right)
{
    return std::make_unique<Expr>(Expr{BinaryExpr{op, std::move(left), std::move(right)}});
}

void expect_overflow(const Expr& expr)
{
    auto res = evaluate_expr(expr, nullptr, nullptr);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::InvalidArgument);
}

void expect_i64(const Expr& expr, int64_t expected)
{
    auto res = evaluate_expr(expr, nullptr, nullptr);
    ASSERT_TRUE(res.has_value()) << res.error().message;
    ASSERT_TRUE(std::holds_alternative<int64_t>(*res));
    EXPECT_EQ(std::get<int64_t>(*res), expected);
}

} // namespace

TEST(ExecutorExpr, SignedInt64OverflowReturnsInvalidArgument)
{
    constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
    constexpr int64_t kMin = std::numeric_limits<int64_t>::min();

    // Addition overflows
    expect_overflow(*make_binary(BinaryOp::ADD, lit_i64(kMax), lit_i64(1)));
    expect_overflow(*make_binary(BinaryOp::ADD, lit_i64(1), lit_i64(kMax)));
    expect_overflow(*make_binary(BinaryOp::ADD, lit_i64(kMin), lit_i64(-1)));
    expect_overflow(*make_binary(BinaryOp::ADD, lit_i64(-1), lit_i64(kMin)));

    // Subtraction overflows
    expect_overflow(*make_binary(BinaryOp::SUB, lit_i64(kMin), lit_i64(1)));
    expect_overflow(*make_binary(BinaryOp::SUB, lit_i64(kMax), lit_i64(-1)));
    expect_overflow(*make_binary(BinaryOp::SUB, lit_i64(0), lit_i64(kMin)));

    // Multiplication overflows
    expect_overflow(*make_binary(BinaryOp::MUL, lit_i64(kMax), lit_i64(2)));
    expect_overflow(*make_binary(BinaryOp::MUL, lit_i64(kMin), lit_i64(2)));
    expect_overflow(*make_binary(BinaryOp::MUL, lit_i64(kMin), lit_i64(-1)));
    expect_overflow(*make_binary(BinaryOp::MUL, lit_i64(-1), lit_i64(kMin)));

    // Unary negate overflow
    expect_overflow(*make_unary(UnaryOp::NEGATE, lit_i64(kMin)));

    // Division and modulo overflow (INT64_MIN / -1, INT64_MIN % -1)
    expect_overflow(*make_binary(BinaryOp::DIV, lit_i64(kMin), lit_i64(-1)));
    expect_overflow(*make_binary(BinaryOp::MOD, lit_i64(kMin), lit_i64(-1)));
}

TEST(ExecutorExpr, SignedInt64BoundaryValuesSucceed)
{
    constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
    constexpr int64_t kMin = std::numeric_limits<int64_t>::min();

    // Addition boundaries
    expect_i64(*make_binary(BinaryOp::ADD, lit_i64(kMax), lit_i64(0)), kMax);
    expect_i64(*make_binary(BinaryOp::ADD, lit_i64(kMax), lit_i64(-1)), kMax - 1);
    expect_i64(*make_binary(BinaryOp::ADD, lit_i64(kMin), lit_i64(kMax)), -1);

    // Subtraction boundaries
    expect_i64(*make_binary(BinaryOp::SUB, lit_i64(kMin), lit_i64(0)), kMin);
    expect_i64(*make_binary(BinaryOp::SUB, lit_i64(kMin), lit_i64(-1)), kMin + 1);
    expect_i64(*make_binary(BinaryOp::SUB, lit_i64(kMin), lit_i64(kMin)), 0);

    // Multiplication boundaries
    expect_i64(*make_binary(BinaryOp::MUL, lit_i64(kMax), lit_i64(1)), kMax);
    expect_i64(*make_binary(BinaryOp::MUL, lit_i64(kMax), lit_i64(-1)), -kMax);
    expect_i64(*make_binary(BinaryOp::MUL, lit_i64(kMin), lit_i64(1)), kMin);
    expect_i64(*make_binary(BinaryOp::MUL, lit_i64(kMin), lit_i64(0)), 0);

    // Unary negate boundaries
    expect_i64(*make_unary(UnaryOp::NEGATE, lit_i64(kMax)), -kMax);
    expect_i64(*make_unary(UnaryOp::NEGATE, lit_i64(kMin + 1)), kMax);
    expect_i64(*make_unary(UnaryOp::NEGATE, lit_i64(0)), 0);

    // Division and modulo boundaries
    expect_i64(*make_binary(BinaryOp::DIV, lit_i64(kMin), lit_i64(1)), kMin);
    expect_i64(*make_binary(BinaryOp::DIV, lit_i64(kMax), lit_i64(-1)), -kMax);
    expect_i64(*make_binary(BinaryOp::MOD, lit_i64(kMin), lit_i64(1)), 0);
    expect_i64(*make_binary(BinaryOp::MOD, lit_i64(kMax), lit_i64(-1)), 0);
}
