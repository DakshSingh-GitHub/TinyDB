#include "tinydb/common/serializer.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <limits>

namespace tinydb {

namespace {

constexpr std::array<std::array<uint32_t, 256>, 8> make_crc32_tables() noexcept
{
    std::array<std::array<uint32_t, 256>, 8> tables{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) {
            if ((c & 1U) != 0U) {
                c = 0xEDB88320U ^ (c >> 1U);
            } else {
                c >>= 1U;
            }
        }
        tables[0][i] = c;
    }
    for (std::size_t t = 1; t < 8; ++t) {
        for (uint32_t i = 0; i < 256; ++i) {
            const uint32_t prev = tables[t - 1][i];
            tables[t][i] = (prev >> 8U) ^ tables[0][prev & 0xFFU];
        }
    }
    return tables;
}

inline constexpr auto kCrc32Tables = make_crc32_tables();

inline uint32_t crc32_update(uint32_t crc, const std::byte* ptr, std::size_t len) noexcept
{
    while (len >= 8) {
        uint32_t lo = 0;
        uint32_t hi = 0;
        std::memcpy(&lo, ptr, sizeof(uint32_t));
        std::memcpy(&hi, ptr + 4, sizeof(uint32_t));
        if constexpr (std::endian::native == std::endian::big) {
            lo = std::byteswap(lo);
            hi = std::byteswap(hi);
        }
        crc ^= lo;
        crc = kCrc32Tables[7][crc & 0xFFU] ^
              kCrc32Tables[6][(crc >> 8U) & 0xFFU] ^
              kCrc32Tables[5][(crc >> 16U) & 0xFFU] ^
              kCrc32Tables[4][(crc >> 24U) & 0xFFU] ^
              kCrc32Tables[3][hi & 0xFFU] ^
              kCrc32Tables[2][(hi >> 8U) & 0xFFU] ^
              kCrc32Tables[1][(hi >> 16U) & 0xFFU] ^
              kCrc32Tables[0][(hi >> 24U) & 0xFFU];
        ptr += 8;
        len -= 8;
    }
    while (len > 0) {
        const auto byte_val = static_cast<uint8_t>(*ptr++);
        crc = kCrc32Tables[0][(crc ^ byte_val) & 0xFFU] ^ (crc >> 8U);
        --len;
    }
    return crc;
}

} // namespace

uint32_t compute_crc32(std::span<const std::byte> data) noexcept
{
    return crc32_update(0xFFFFFFFFU, data.data(), data.size()) ^ 0xFFFFFFFFU;
}

uint32_t compute_page_crc32_masked(std::span<const std::byte, PAGE_SIZE> page,
                                   std::size_t checksum_offset) noexcept
{
    static constexpr std::array<std::byte, 8> kZero8{};
    uint32_t crc = 0xFFFFFFFFU;
    crc = crc32_update(crc, kZero8.data(), 8);
    if (checksum_offset >= 8 && checksum_offset + 2 <= PAGE_SIZE) {
        crc = crc32_update(crc, page.data() + 8, checksum_offset - 8);
        crc = crc32_update(crc, kZero8.data(), 2);
        crc = crc32_update(crc, page.data() + checksum_offset + 2,
                           PAGE_SIZE - (checksum_offset + 2));
    } else {
        crc = crc32_update(crc, page.data() + 8, PAGE_SIZE - 8);
    }
    return crc ^ 0xFFFFFFFFU;
}

Result<void> BinaryWriter::write_u8(uint8_t value) noexcept
{
    if (remaining() < 1) {
        return make_error(ErrorCode::OutOfMemory, "BinaryWriter buffer overflow writing u8");
    }
    buffer_[offset_++] = static_cast<std::byte>(value);
    return {};
}

Result<void> BinaryWriter::write_u16(uint16_t value) noexcept
{
    if (remaining() < 2) {
        return make_error(ErrorCode::OutOfMemory, "BinaryWriter buffer overflow writing u16");
    }
    buffer_[offset_++] = static_cast<std::byte>(value & 0xFFU);
    buffer_[offset_++] = static_cast<std::byte>((value >> 8U) & 0xFFU);
    return {};
}

Result<void> BinaryWriter::write_u32(uint32_t value) noexcept
{
    if (remaining() < 4) {
        return make_error(ErrorCode::OutOfMemory, "BinaryWriter buffer overflow writing u32");
    }
    for (int i = 0; i < 4; ++i) {
        buffer_[offset_++] = static_cast<std::byte>((value >> (i * 8)) & 0xFFU);
    }
    return {};
}

Result<void> BinaryWriter::write_u64(uint64_t value) noexcept
{
    if (remaining() < 8) {
        return make_error(ErrorCode::OutOfMemory, "BinaryWriter buffer overflow writing u64");
    }
    for (int i = 0; i < 8; ++i) {
        buffer_[offset_++] = static_cast<std::byte>((value >> (i * 8)) & 0xFFU);
    }
    return {};
}

Result<void> BinaryWriter::write_i64(int64_t value) noexcept
{
    return write_u64(static_cast<uint64_t>(value));
}

Result<void> BinaryWriter::write_f64(double value) noexcept
{
    return write_u64(std::bit_cast<uint64_t>(value));
}

Result<void> BinaryWriter::write_bool(bool value) noexcept
{
    return write_u8(value ? 1U : 0U);
}

Result<void> BinaryWriter::write_bytes(std::span<const std::byte> data) noexcept
{
    if (remaining() < data.size()) {
        return make_error(ErrorCode::OutOfMemory, "BinaryWriter buffer overflow writing bytes");
    }
    if (!data.empty()) {
        std::memcpy(buffer_.data() + offset_, data.data(), data.size());
        offset_ += data.size();
    }
    return {};
}

Result<void> BinaryWriter::write_string(std::string_view value) noexcept
{
    if (value.size() > std::numeric_limits<uint32_t>::max()) {
        return make_error(ErrorCode::InvalidArgument, "String exceeds maximum encodable length");
    }
    if (remaining() < 4 + value.size()) {
        return make_error(ErrorCode::OutOfMemory, "BinaryWriter buffer overflow writing string");
    }
    auto res = write_u32(static_cast<uint32_t>(value.size()));
    if (!res) {
        return res;
    }
    if (!value.empty()) {
        std::memcpy(buffer_.data() + offset_, value.data(), value.size());
        offset_ += value.size();
    }
    return {};
}

Result<void> BinaryWriter::write_rid(RID rid) noexcept
{
    if (auto res = write_u32(rid.page_id); !res) {
        return res;
    }
    return write_u16(rid.slot_id);
}

Result<void> BinaryWriter::write_value(const Value& value) noexcept
{
    const DataType type = value_type(value);
    if (auto res = write_u8(static_cast<uint8_t>(type)); !res) {
        return res;
    }
    switch (type) {
    case DataType::NULL_TYPE:
        return {};
    case DataType::INT64:
        return write_i64(std::get<int64_t>(value));
    case DataType::DOUBLE:
        return write_f64(std::get<double>(value));
    case DataType::VARCHAR:
        return write_string(std::get<std::string>(value));
    case DataType::BOOL:
        return write_bool(std::get<bool>(value));
    case DataType::BLOB: {
        const auto& data = std::get<BlobValue>(value).data;
        if (data.size() > std::numeric_limits<uint32_t>::max()) {
            return make_error(ErrorCode::InvalidArgument, "BLOB exceeds maximum encodable length");
        }
        if (auto res = write_u32(static_cast<uint32_t>(data.size())); !res) {
            return res;
        }
        if (!data.empty()) {
            return write_bytes(std::span<const std::byte>(
                reinterpret_cast<const std::byte*>(data.data()), data.size()));
        }
        return {};
    }
    case DataType::TIMESTAMP:
        return write_i64(std::get<TimestampValue>(value).micros_since_epoch);
    case DataType::DATE:
        return write_u32(static_cast<uint32_t>(std::get<DateValue>(value).days_since_epoch));
    case DataType::JSON:
        return write_string(std::get<JsonValue>(value).json);
    case DataType::NUMERIC: {
        const auto& nv = std::get<NumericValue>(value);
        if (auto r = write_i64(nv.hi); !r) return r;
        if (auto r = write_u64(nv.lo); !r) return r;
        return write_u8(nv.scale);
    }
    case DataType::UUID: {
        const auto& uv = std::get<UuidValue>(value);
        return write_bytes(std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(uv.bytes.data()), 16));
    }
    }
    return make_error(ErrorCode::InvalidArgument, "Unknown Value type");
}

Result<void> BinaryWriter::write_tuple(const Tuple& tuple) noexcept
{
    if (tuple.size() > std::numeric_limits<uint16_t>::max()) {
        return make_error(ErrorCode::InvalidArgument, "Tuple column count exceeds u16");
    }
    if (auto res = write_u16(static_cast<uint16_t>(tuple.size())); !res) {
        return res;
    }
    for (const auto& val : tuple) {
        if (auto res = write_value(val); !res) {
            return res;
        }
    }
    return {};
}

Result<uint8_t> BinaryReader::read_u8() noexcept
{
    if (remaining() < 1) {
        return make_error(ErrorCode::CorruptPage, "BinaryReader unexpected EOF reading u8");
    }
    return static_cast<uint8_t>(buffer_[offset_++]);
}

Result<uint16_t> BinaryReader::read_u16() noexcept
{
    if (remaining() < 2) {
        return make_error(ErrorCode::CorruptPage, "BinaryReader unexpected EOF reading u16");
    }
    const auto b0 = static_cast<uint16_t>(static_cast<uint8_t>(buffer_[offset_++]));
    const auto b1 = static_cast<uint16_t>(static_cast<uint8_t>(buffer_[offset_++]));
    return static_cast<uint16_t>(b0 | (b1 << 8U));
}

Result<uint32_t> BinaryReader::read_u32() noexcept
{
    if (remaining() < 4) {
        return make_error(ErrorCode::CorruptPage, "BinaryReader unexpected EOF reading u32");
    }
    uint32_t result = 0;
    for (int i = 0; i < 4; ++i) {
        result |= static_cast<uint32_t>(static_cast<uint8_t>(buffer_[offset_++])) << (i * 8);
    }
    return result;
}

Result<uint64_t> BinaryReader::read_u64() noexcept
{
    if (remaining() < 8) {
        return make_error(ErrorCode::CorruptPage, "BinaryReader unexpected EOF reading u64");
    }
    uint64_t result = 0;
    for (int i = 0; i < 8; ++i) {
        result |= static_cast<uint64_t>(static_cast<uint8_t>(buffer_[offset_++])) << (i * 8);
    }
    return result;
}

Result<int64_t> BinaryReader::read_i64() noexcept
{
    auto val = read_u64();
    if (!val) {
        return std::unexpected(val.error());
    }
    return static_cast<int64_t>(*val);
}

Result<double> BinaryReader::read_f64() noexcept
{
    auto val = read_u64();
    if (!val) {
        return std::unexpected(val.error());
    }
    return std::bit_cast<double>(*val);
}

Result<bool> BinaryReader::read_bool() noexcept
{
    auto val = read_u8();
    if (!val) {
        return std::unexpected(val.error());
    }
    if (*val > 1U) {
        return make_error(ErrorCode::CorruptPage, "Invalid boolean byte in stream");
    }
    return *val == 1U;
}

Result<std::span<const std::byte>> BinaryReader::read_bytes(std::size_t count) noexcept
{
    if (remaining() < count) {
        return make_error(ErrorCode::CorruptPage, "BinaryReader unexpected EOF reading bytes");
    }
    auto slice = buffer_.subspan(offset_, count);
    offset_ += count;
    return slice;
}

Result<std::string> BinaryReader::read_string()
{
    auto len = read_u32();
    if (!len) {
        return std::unexpected(len.error());
    }
    if (remaining() < *len) {
        return make_error(ErrorCode::CorruptPage, "BinaryReader unexpected EOF reading string");
    }
    std::string out(*len, '\0');
    if (*len > 0) {
        std::memcpy(out.data(), buffer_.data() + offset_, *len);
        offset_ += *len;
    }
    return out;
}

Result<RID> BinaryReader::read_rid() noexcept
{
    auto pid = read_u32();
    if (!pid) {
        return std::unexpected(pid.error());
    }
    auto sid = read_u16();
    if (!sid) {
        return std::unexpected(sid.error());
    }
    return RID{*pid, *sid};
}

Result<Value> BinaryReader::read_value()
{
    auto tag = read_u8();
    if (!tag) {
        return std::unexpected(tag.error());
    }
    switch (static_cast<DataType>(*tag)) {
    case DataType::NULL_TYPE:
        return Value{std::monostate{}};
    case DataType::INT64: {
        auto v = read_i64();
        if (!v) {
            return std::unexpected(v.error());
        }
        return Value{*v};
    }
    case DataType::DOUBLE: {
        auto v = read_f64();
        if (!v) {
            return std::unexpected(v.error());
        }
        return Value{*v};
    }
    case DataType::VARCHAR: {
        auto v = read_string();
        if (!v) {
            return std::unexpected(v.error());
        }
        return Value{std::move(*v)};
    }
    case DataType::BOOL: {
        auto v = read_bool();
        if (!v) {
            return std::unexpected(v.error());
        }
        return Value{*v};
    }
    case DataType::BLOB: {
        auto len = read_u32();
        if (!len) {
            return std::unexpected(len.error());
        }
        auto bytes = read_bytes(*len);
        if (!bytes) {
            return std::unexpected(bytes.error());
        }
        BlobValue blob;
        if (*len > 0) {
            blob.data.resize(*len);
            std::memcpy(blob.data.data(), bytes->data(), *len);
        }
        return Value{std::move(blob)};
    }
    case DataType::TIMESTAMP: {
        auto v = read_i64();
        if (!v) {
            return std::unexpected(v.error());
        }
        return Value{TimestampValue{*v}};
    }
    case DataType::DATE: {
        auto v = read_u32();
        if (!v) {
            return std::unexpected(v.error());
        }
        return Value{DateValue{static_cast<int32_t>(*v)}};
    }
    case DataType::JSON: {
        auto v = read_string();
        if (!v) {
            return std::unexpected(v.error());
        }
        return Value{JsonValue{std::move(*v)}};
    }
    case DataType::NUMERIC: {
        auto hi = read_i64();
        auto lo = read_u64();
        auto scale = read_u8();
        if (!hi || !lo || !scale) {
            return make_error(ErrorCode::CorruptPage, "Corrupt NUMERIC value in stream");
        }
        return Value{NumericValue{*hi, *lo, *scale}};
    }
    case DataType::UUID: {
        auto bytes = read_bytes(16);
        if (!bytes) {
            return std::unexpected(bytes.error());
        }
        UuidValue uv{};
        std::memcpy(uv.bytes.data(), bytes->data(), 16);
        return Value{uv};
    }
    }
    return make_error(ErrorCode::CorruptPage, "Unknown Value type tag in stream");
}

Result<Tuple> BinaryReader::read_tuple()
{
    auto count = read_u16();
    if (!count) {
        return std::unexpected(count.error());
    }
    Tuple tuple;
    tuple.reserve(*count);
    for (uint16_t i = 0; i < *count; ++i) {
        auto val = read_value();
        if (!val) {
            return std::unexpected(val.error());
        }
        tuple.push_back(std::move(*val));
    }
    return tuple;
}

std::size_t serialized_value_size(const Value& value) noexcept
{
    const DataType type = value_type(value);
    switch (type) {
    case DataType::NULL_TYPE:
        return 1;
    case DataType::INT64:
    case DataType::DOUBLE:
        return 1 + 8;
    case DataType::VARCHAR:
        return 1 + 4 + std::get<std::string>(value).size();
    case DataType::BOOL:
        return 1 + 1;
    case DataType::BLOB:
        return 1 + 4 + std::get<BlobValue>(value).data.size();
    case DataType::TIMESTAMP:
        return 1 + 8;
    case DataType::DATE:
        return 1 + 4;
    case DataType::JSON:
        return 1 + 4 + std::get<JsonValue>(value).json.size();
    case DataType::NUMERIC:
        return 1 + 17;
    case DataType::UUID:
        return 1 + 16;
    }
    return 1;
}

std::size_t serialized_tuple_size(const Tuple& tuple) noexcept
{
    std::size_t total = 2; // u16 column count
    for (const auto& val : tuple) {
        total += serialized_value_size(val);
    }
    return total;
}

Result<std::vector<std::byte>> serialize_tuple(const Tuple& tuple)
{
    std::vector<std::byte> out(serialized_tuple_size(tuple));
    BinaryWriter writer(out);
    if (auto res = writer.write_tuple(tuple); !res) {
        return std::unexpected(res.error());
    }
    return out;
}

Result<void> BinaryReader::read_value_into(Value& out)
{
    auto tag = read_u8();
    if (!tag) {
        return std::unexpected(tag.error());
    }
    switch (static_cast<DataType>(*tag)) {
    case DataType::NULL_TYPE:
        out = std::monostate{};
        return {};
    case DataType::INT64: {
        auto v = read_i64();
        if (!v) return std::unexpected(v.error());
        out = *v;
        return {};
    }
    case DataType::DOUBLE: {
        auto v = read_f64();
        if (!v) return std::unexpected(v.error());
        out = *v;
        return {};
    }
    case DataType::VARCHAR: {
        auto len = read_u32();
        if (!len) return std::unexpected(len.error());
        if (remaining() < *len) {
            return make_error(ErrorCode::CorruptPage, "BinaryReader unexpected EOF reading string");
        }
        if (auto* existing = std::get_if<std::string>(&out)) {
            existing->resize(*len);
            if (*len > 0) {
                std::memcpy(existing->data(), buffer_.data() + offset_, *len);
                offset_ += *len;
            }
        } else {
            std::string s(*len, '\0');
            if (*len > 0) {
                std::memcpy(s.data(), buffer_.data() + offset_, *len);
                offset_ += *len;
            }
            out = std::move(s);
        }
        return {};
    }
    case DataType::BOOL: {
        auto v = read_bool();
        if (!v) return std::unexpected(v.error());
        out = *v;
        return {};
    }
    case DataType::BLOB: {
        auto len = read_u32();
        if (!len) return std::unexpected(len.error());
        auto bytes = read_bytes(*len);
        if (!bytes) return std::unexpected(bytes.error());
        if (auto* existing = std::get_if<BlobValue>(&out)) {
            existing->data.resize(*len);
            if (*len > 0) {
                std::memcpy(existing->data.data(), bytes->data(), *len);
            }
        } else {
            BlobValue blob;
            if (*len > 0) {
                blob.data.resize(*len);
                std::memcpy(blob.data.data(), bytes->data(), *len);
            }
            out = std::move(blob);
        }
        return {};
    }
    case DataType::TIMESTAMP: {
        auto v = read_i64();
        if (!v) return std::unexpected(v.error());
        out = TimestampValue{*v};
        return {};
    }
    case DataType::DATE: {
        auto v = read_u32();
        if (!v) return std::unexpected(v.error());
        out = DateValue{static_cast<int32_t>(*v)};
        return {};
    }
    case DataType::JSON: {
        auto len = read_u32();
        if (!len) return std::unexpected(len.error());
        if (remaining() < *len) {
            return make_error(ErrorCode::CorruptPage, "BinaryReader unexpected EOF reading string");
        }
        if (auto* existing = std::get_if<JsonValue>(&out)) {
            existing->json.resize(*len);
            if (*len > 0) {
                std::memcpy(existing->json.data(), buffer_.data() + offset_, *len);
                offset_ += *len;
            }
        } else {
            std::string s(*len, '\0');
            if (*len > 0) {
                std::memcpy(s.data(), buffer_.data() + offset_, *len);
                offset_ += *len;
            }
            out = JsonValue{std::move(s)};
        }
        return {};
    }
    case DataType::NUMERIC: {
        auto hi = read_i64();
        auto lo = read_u64();
        auto scale = read_u8();
        if (!hi || !lo || !scale) {
            return make_error(ErrorCode::CorruptPage, "Corrupt NUMERIC value in stream");
        }
        out = NumericValue{*hi, *lo, *scale};
        return {};
    }
    case DataType::UUID: {
        auto bytes = read_bytes(16);
        if (!bytes) return std::unexpected(bytes.error());
        UuidValue uv{};
        std::memcpy(uv.bytes.data(), bytes->data(), 16);
        out = uv;
        return {};
    }
    }
    return make_error(ErrorCode::CorruptPage, "Unknown Value type tag in stream");
}

Result<void> BinaryReader::read_tuple_into(Tuple& out)
{
    auto count = read_u16();
    if (!count) {
        return std::unexpected(count.error());
    }
    out.resize(*count);
    for (uint16_t i = 0; i < *count; ++i) {
        if (auto r = read_value_into(out[i]); !r) {
            return r;
        }
    }
    return {};
}

Result<Tuple> deserialize_tuple(std::span<const std::byte> data)
{
    BinaryReader reader(data);
    return reader.read_tuple();
}

Result<void> deserialize_tuple_into(std::span<const std::byte> data, Tuple& out)
{
    BinaryReader reader(data);
    return reader.read_tuple_into(out);
}

} // namespace tinydb
