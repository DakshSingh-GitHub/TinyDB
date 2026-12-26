#include "tinydb/query/statistics.hpp"

#include <charconv>
#include <iomanip>
#include <mutex>
#include <sstream>

#include "tinydb/query/catalog.hpp"

namespace tinydb::query {

namespace {

void append_json_escaped(std::string& out, std::string_view sv)
{
    out.push_back('"');
    for (const char c : sv) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default: {
            const unsigned char uc = static_cast<unsigned char>(c);
            if (uc < 0x20U) {
                static constexpr char kHex[] = "0123456789abcdef";
                out += "\\u00";
                out.push_back(kHex[(uc >> 4) & 0x0FU]);
                out.push_back(kHex[uc & 0x0FU]);
            } else {
                out.push_back(c);
            }
            break;
        }
        }
    }
    out.push_back('"');
}

std::string serialize_bound_string(const Value& val)
{
    if (const auto* iv = std::get_if<int64_t>(&val)) {
        return std::to_string(*iv);
    }
    if (const auto* dv = std::get_if<double>(&val)) {
        std::ostringstream oss;
        oss << std::setprecision(17) << *dv;
        return oss.str();
    }
    if (const auto* ts = std::get_if<TimestampValue>(&val)) {
        return std::to_string(ts->micros_since_epoch);
    }
    if (const auto* dt = std::get_if<DateValue>(&val)) {
        return std::to_string(dt->days_since_epoch);
    }
    return value_to_string(val);
}

std::optional<Value> deserialize_bound_string(std::string_view s, DataType col_type)
{
    switch (col_type) {
    case DataType::INT64: {
        int64_t v = 0;
        const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
        if (ec != std::errc{} || ptr != s.data() + s.size()) {
            return std::nullopt;
        }
        return Value{v};
    }
    case DataType::DOUBLE: {
        try {
            std::string tmp(s);
            std::size_t idx = 0;
            const double d = std::stod(tmp, &idx);
            if (idx != tmp.size()) {
                return std::nullopt;
            }
            return Value{d};
        } catch (...) {
            return std::nullopt;
        }
    }
    case DataType::VARCHAR:
        return Value{std::string(s)};
    case DataType::TIMESTAMP: {
        int64_t micros = 0;
        const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), micros);
        if (ec == std::errc{} && ptr == s.data() + s.size()) {
            return Value{TimestampValue{micros}};
        }
        if (auto parsed = parse_timestamp(s); parsed.has_value()) {
            return Value{*parsed};
        }
        return std::nullopt;
    }
    case DataType::DATE: {
        int32_t days = 0;
        const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), days);
        if (ec == std::errc{} && ptr == s.data() + s.size()) {
            return Value{DateValue{days}};
        }
        if (auto parsed = parse_date(s); parsed.has_value()) {
            return Value{*parsed};
        }
        return std::nullopt;
    }
    default:
        return std::nullopt;
    }
}

int hex_val(char c) noexcept
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::optional<std::string> parse_json_string(std::string_view json, std::size_t& pos)
{
    if (pos >= json.size() || json[pos] != '"') {
        return std::nullopt;
    }
    ++pos;
    std::string out;
    while (pos < json.size()) {
        const char ch = json[pos++];
        if (ch == '"') {
            return out;
        }
        if (ch == '\\') {
            if (pos >= json.size()) {
                return std::nullopt;
            }
            const char esc = json[pos++];
            switch (esc) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': {
                if (pos + 4 > json.size()) {
                    return std::nullopt;
                }
                uint32_t code = 0;
                for (int i = 0; i < 4; ++i) {
                    const int hv = hex_val(json[pos++]);
                    if (hv < 0) return std::nullopt;
                    code = (code << 4) | static_cast<uint32_t>(hv);
                }
                if (code <= 0x7FU) {
                    out.push_back(static_cast<char>(code));
                } else if (code <= 0x7FFU) {
                    out.push_back(static_cast<char>(0xC0U | (code >> 6)));
                    out.push_back(static_cast<char>(0x80U | (code & 0x3FU)));
                } else {
                    out.push_back(static_cast<char>(0xE0U | (code >> 12)));
                    out.push_back(static_cast<char>(0x80U | ((code >> 6) & 0x3FU)));
                    out.push_back(static_cast<char>(0x80U | (code & 0x3FU)));
                }
                break;
            }
            default:
                return std::nullopt;
            }
        } else {
            out.push_back(ch);
        }
    }
    return std::nullopt;
}

void skip_ws(std::string_view s, std::size_t& pos) noexcept
{
    while (pos < s.size() &&
           (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) {
        ++pos;
    }
}

} // namespace

std::optional<TableStats> StatsCatalog::get_table_stats(std::string_view table_name) const
{
    std::shared_lock<std::shared_mutex> lock(mutex_);
    auto it = tables_.find(to_lower_ascii(table_name));
    if (it == tables_.end()) {
        return std::nullopt;
    }
    return it->second;
}

void StatsCatalog::put_table_stats(TableStats stats)
{
    std::string key = to_lower_ascii(stats.table_name);
    stats.table_name = key;
    std::unique_lock<std::shared_mutex> lock(mutex_);
    tables_[std::move(key)] = std::move(stats);
}

void StatsCatalog::erase_table_stats(std::string_view table_name)
{
    std::unique_lock<std::shared_mutex> lock(mutex_);
    tables_.erase(to_lower_ascii(table_name));
}

void StatsCatalog::clear()
{
    std::unique_lock<std::shared_mutex> lock(mutex_);
    tables_.clear();
}

std::string StatsCatalog::encode_histogram_json(const std::vector<Value>& bounds)
{
    std::string out = "[";
    for (std::size_t i = 0; i < bounds.size(); ++i) {
        if (i > 0) {
            out.push_back(',');
        }
        append_json_escaped(out, serialize_bound_string(bounds[i]));
    }
    out.push_back(']');
    return out;
}

std::vector<Value> StatsCatalog::decode_histogram_json(std::string_view json, DataType col_type)
{
    std::vector<Value> out;
    if (col_type == DataType::BLOB || col_type == DataType::JSON || col_type == DataType::BOOL ||
        col_type == DataType::NULL_TYPE) {
        return out;
    }

    std::size_t pos = 0;
    skip_ws(json, pos);
    if (pos >= json.size() || json[pos] != '[') {
        return out;
    }
    ++pos;
    skip_ws(json, pos);
    if (pos < json.size() && json[pos] == ']') {
        return out;
    }
    while (pos < json.size() && out.size() < MAX_HISTOGRAM_BUCKETS) {
        skip_ws(json, pos);
        auto str = parse_json_string(json, pos);
        if (!str.has_value()) {
            return {};
        }
        auto val = deserialize_bound_string(*str, col_type);
        if (!val.has_value()) {
            return {};
        }
        out.push_back(std::move(*val));
        skip_ws(json, pos);
        if (pos >= json.size()) {
            return {};
        }
        if (json[pos] == ']') {
            break;
        }
        if (json[pos] != ',') {
            return {};
        }
        ++pos;
    }
    return out;
}

} // namespace tinydb::query
