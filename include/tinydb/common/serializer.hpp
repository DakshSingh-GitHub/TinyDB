#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "tinydb/common/config.hpp"
#include "tinydb/common/status.hpp"
#include "tinydb/common/types.hpp"

namespace tinydb {

class BinaryWriter {
public:
    explicit BinaryWriter(std::span<std::byte> buffer) noexcept : buffer_(buffer) {}

    [[nodiscard]] Result<void> write_u8(uint8_t value) noexcept;
    [[nodiscard]] Result<void> write_u16(uint16_t value) noexcept;
    [[nodiscard]] Result<void> write_u32(uint32_t value) noexcept;
    [[nodiscard]] Result<void> write_u64(uint64_t value) noexcept;
    [[nodiscard]] Result<void> write_i64(int64_t value) noexcept;
    [[nodiscard]] Result<void> write_f64(double value) noexcept;
    [[nodiscard]] Result<void> write_bool(bool value) noexcept;
    [[nodiscard]] Result<void> write_bytes(std::span<const std::byte> data) noexcept;
    [[nodiscard]] Result<void> write_string(std::string_view value) noexcept;
    [[nodiscard]] Result<void> write_rid(RID rid) noexcept;
    [[nodiscard]] Result<void> write_value(const Value& value) noexcept;
    [[nodiscard]] Result<void> write_tuple(const Tuple& tuple) noexcept;

    [[nodiscard]] std::size_t position() const noexcept { return offset_; }
    [[nodiscard]] std::size_t remaining() const noexcept { return buffer_.size() - offset_; }
    [[nodiscard]] std::span<const std::byte> written() const noexcept
    {
        return buffer_.first(offset_);
    }

private:
    std::span<std::byte> buffer_;
    std::size_t offset_{0};
};

class BinaryReader {
public:
    explicit BinaryReader(std::span<const std::byte> buffer) noexcept : buffer_(buffer) {}

    [[nodiscard]] Result<uint8_t> read_u8() noexcept;
    [[nodiscard]] Result<uint16_t> read_u16() noexcept;
    [[nodiscard]] Result<uint32_t> read_u32() noexcept;
    [[nodiscard]] Result<uint64_t> read_u64() noexcept;
    [[nodiscard]] Result<int64_t> read_i64() noexcept;
    [[nodiscard]] Result<double> read_f64() noexcept;
    [[nodiscard]] Result<bool> read_bool() noexcept;
    [[nodiscard]] Result<std::span<const std::byte>> read_bytes(std::size_t count) noexcept;
    [[nodiscard]] Result<std::string> read_string();
    [[nodiscard]] Result<RID> read_rid() noexcept;
    [[nodiscard]] Result<Value> read_value();
    [[nodiscard]] Result<void> read_value_into(Value& out);
    [[nodiscard]] Result<Tuple> read_tuple();
    [[nodiscard]] Result<void> read_tuple_into(Tuple& out);

    [[nodiscard]] std::size_t position() const noexcept { return offset_; }
    [[nodiscard]] std::size_t remaining() const noexcept { return buffer_.size() - offset_; }

private:
    std::span<const std::byte> buffer_;
    std::size_t offset_{0};
};

[[nodiscard]] std::size_t serialized_value_size(const Value& value) noexcept;
[[nodiscard]] std::size_t serialized_tuple_size(const Tuple& tuple) noexcept;
[[nodiscard]] Result<std::vector<std::byte>> serialize_tuple(const Tuple& tuple);
[[nodiscard]] Result<Tuple> deserialize_tuple(std::span<const std::byte> data);
[[nodiscard]] Result<void> deserialize_tuple_into(std::span<const std::byte> data, Tuple& out);

// Standard IEEE 802.3 CRC32 checksum (Slice-by-8 accelerated).
[[nodiscard]] uint32_t compute_crc32(std::span<const std::byte> data) noexcept;

// Zero-copy IEEE 802.3 CRC32 over a PAGE_SIZE page treating bytes [0..8) (LSN)
// and [checksum_offset..checksum_offset+2) as zero bytes without copying the page.
[[nodiscard]] uint32_t compute_page_crc32_masked(
    std::span<const std::byte, PAGE_SIZE> page, std::size_t checksum_offset) noexcept;

} // namespace tinydb
