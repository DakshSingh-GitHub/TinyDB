#include "tinydb/common/types.hpp"

#include <cmath>
#include <iomanip>
#include <sstream>

namespace tinydb {

DataType value_type(const Value& value) noexcept
{
    if (std::holds_alternative<std::monostate>(value)) {
        return DataType::NULL_TYPE;
    }
    if (std::holds_alternative<int64_t>(value)) {
        return DataType::INT64;
    }
    if (std::holds_alternative<double>(value)) {
        return DataType::DOUBLE;
    }
    if (std::holds_alternative<std::string>(value)) {
        return DataType::VARCHAR;
    }
    return DataType::BOOL;
}

bool is_null(const Value& value) noexcept
{
    return std::holds_alternative<std::monostate>(value);
}

std::string value_to_string(const Value& value)
{
    if (std::holds_alternative<std::monostate>(value)) {
        return "NULL";
    }
    if (const auto* i = std::get_if<int64_t>(&value)) {
        return std::to_string(*i);
    }
    if (const auto* d = std::get_if<double>(&value)) {
        std::ostringstream oss;
        oss << std::setprecision(15) << *d;
        return oss.str();
    }
    if (const auto* s = std::get_if<std::string>(&value)) {
        return *s;
    }
    return std::get<bool>(value) ? "true" : "false";
}

std::string_view data_type_to_string(DataType type) noexcept
{
    switch (type) {
    case DataType::NULL_TYPE:
        return "NULL";
    case DataType::INT64:
        return "INT64";
    case DataType::DOUBLE:
        return "DOUBLE";
    case DataType::VARCHAR:
        return "VARCHAR";
    case DataType::BOOL:
        return "BOOL";
    }
    return "UNKNOWN";
}

namespace {

int compare_doubles(double a, double b) noexcept
{
    const bool a_nan = std::isnan(a);
    const bool b_nan = std::isnan(b);
    if (a_nan && b_nan) {
        return 0;
    }
    if (a_nan) {
        return -1;
    }
    if (b_nan) {
        return 1;
    }
    if (a < b) {
        return -1;
    }
    if (a > b) {
        return 1;
    }
    return 0;
}

} // namespace

std::optional<int> compare_values(const Value& lhs, const Value& rhs) noexcept
{
    if (is_null(lhs) || is_null(rhs)) {
        return std::nullopt;
    }

    const DataType lt = value_type(lhs);
    const DataType rt = value_type(rhs);

    if (lt == DataType::INT64 && rt == DataType::INT64) {
        const auto a = std::get<int64_t>(lhs);
        const auto b = std::get<int64_t>(rhs);
        return (a < b) ? -1 : (a > b ? 1 : 0);
    }
    if ((lt == DataType::INT64 || lt == DataType::DOUBLE) &&
        (rt == DataType::INT64 || rt == DataType::DOUBLE)) {
        const double a = (lt == DataType::INT64)
            ? static_cast<double>(std::get<int64_t>(lhs))
            : std::get<double>(lhs);
        const double b = (rt == DataType::INT64)
            ? static_cast<double>(std::get<int64_t>(rhs))
            : std::get<double>(rhs);
        return compare_doubles(a, b);
    }
    if (lt == DataType::VARCHAR && rt == DataType::VARCHAR) {
        const int cmp = std::get<std::string>(lhs).compare(std::get<std::string>(rhs));
        return (cmp < 0) ? -1 : (cmp > 0 ? 1 : 0);
    }
    if (lt == DataType::BOOL && rt == DataType::BOOL) {
        const auto a = std::get<bool>(lhs);
        const auto b = std::get<bool>(rhs);
        return (a == b) ? 0 : (a ? 1 : -1);
    }
    return std::nullopt;
}

int compare_keys(const Value& lhs, const Value& rhs) noexcept
{
    const bool ln = is_null(lhs);
    const bool rn = is_null(rhs);
    if (ln && rn) {
        return 0;
    }
    if (ln) {
        return -1;
    }
    if (rn) {
        return 1;
    }
    if (auto cmp = compare_values(lhs, rhs); cmp.has_value()) {
        return *cmp;
    }
    const auto lt = static_cast<uint8_t>(value_type(lhs));
    const auto rt = static_cast<uint8_t>(value_type(rhs));
    return (lt < rt) ? -1 : (lt > rt ? 1 : 0);
}

std::optional<Value> coerce_value(const Value& value, DataType target_type)
{
    if (is_null(value)) {
        return Value{std::monostate{}};
    }
    const DataType actual = value_type(value);
    if (actual == target_type) {
        return value;
    }
    if (actual == DataType::INT64 && target_type == DataType::DOUBLE) {
        return Value{static_cast<double>(std::get<int64_t>(value))};
    }
    return std::nullopt;
}

} // namespace tinydb
