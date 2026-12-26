#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "tinydb/common/config.hpp"
#include "tinydb/common/serializer.hpp"
#include "tinydb/common/status.hpp"
#include "tinydb/common/types.hpp"

using namespace tinydb;

TEST(Serializer, PrimitivesRoundTrip)
{
    std::array<std::byte, 128> buf{};
    BinaryWriter writer(buf);

    ASSERT_TRUE(writer.write_u8(0xAB).has_value());
    ASSERT_TRUE(writer.write_u16(0x1234).has_value());
    ASSERT_TRUE(writer.write_u32(0xDEADBEEFU).has_value());
    ASSERT_TRUE(writer.write_u64(0x0123456789ABCDEFULL).has_value());
    ASSERT_TRUE(writer.write_i64(-9876543210123LL).has_value());
    ASSERT_TRUE(writer.write_f64(3.141592653589793).has_value());
    ASSERT_TRUE(writer.write_bool(true).has_value());
    ASSERT_TRUE(writer.write_bool(false).has_value());
    ASSERT_TRUE(writer.write_string("hello tinydb").has_value());
    ASSERT_TRUE(writer.write_rid(RID{42, 7}).has_value());

    BinaryReader reader(writer.written());
    EXPECT_EQ(*reader.read_u8(), 0xAB);
    EXPECT_EQ(*reader.read_u16(), 0x1234);
    EXPECT_EQ(*reader.read_u32(), 0xDEADBEEFU);
    EXPECT_EQ(*reader.read_u64(), 0x0123456789ABCDEFULL);
    EXPECT_EQ(*reader.read_i64(), -9876543210123LL);
    EXPECT_DOUBLE_EQ(*reader.read_f64(), 3.141592653589793);
    EXPECT_TRUE(*reader.read_bool());
    EXPECT_FALSE(*reader.read_bool());
    EXPECT_EQ(*reader.read_string(), "hello tinydb");
    const auto rid = *reader.read_rid();
    EXPECT_EQ(rid.page_id, 42U);
    EXPECT_EQ(rid.slot_id, 7U);
    EXPECT_EQ(reader.remaining(), 0U);
}

TEST(Serializer, TupleRoundTrip)
{
    Tuple original{
        int64_t{42},
        double{-12.75},
        std::string{"TinyDB SQL Engine"},
        true,
        std::monostate{},
        std::string{""},
        std::numeric_limits<int64_t>::min(),
    };

    auto encoded = serialize_tuple(original);
    ASSERT_TRUE(encoded.has_value());
    EXPECT_EQ(encoded->size(), serialized_tuple_size(original));

    auto decoded = deserialize_tuple(*encoded);
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(*decoded, original);
}

TEST(Serializer, BoundsCheckErrors)
{
    std::array<std::byte, 3> tiny_buf{};
    BinaryWriter writer(tiny_buf);
    auto res = writer.write_u32(123U);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::OutOfMemory);

    BinaryReader reader(tiny_buf);
    auto r = reader.read_u32();
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().code, ErrorCode::CorruptPage);
}

TEST(Serializer, Crc32DeterministicAndKnownVector)
{
    const std::string input = "123456789";
    std::vector<std::byte> bytes(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        bytes[i] = static_cast<std::byte>(input[i]);
    }
    EXPECT_EQ(compute_crc32(bytes), 0xCBF43926U);
}

TEST(SerializerTest, SliceBy8Crc32MatchesKnownVectorsAndMaskedPageCrc)
{
    const auto naive_crc32 = [](std::span<const std::byte> data) -> uint32_t {
        uint32_t crc = 0xFFFFFFFFU;
        for (std::byte b : data) {
            crc ^= static_cast<uint8_t>(b);
            for (int k = 0; k < 8; ++k) {
                crc = (crc & 1U) ? (0xEDB88320U ^ (crc >> 1U)) : (crc >> 1U);
            }
        }
        return crc ^ 0xFFFFFFFFU;
    };

    const std::string vec = "123456789";
    std::vector<std::byte> vec_bytes(vec.size());
    for (std::size_t i = 0; i < vec.size(); ++i) {
        vec_bytes[i] = static_cast<std::byte>(vec[i]);
    }
    EXPECT_EQ(compute_crc32(vec_bytes), 0xCBF43926U);

    for (std::size_t len = 0; len <= 64; ++len) {
        std::vector<std::byte> buf(len);
        for (std::size_t i = 0; i < len; ++i) {
            buf[i] = static_cast<std::byte>((i * 37U + 13U) & 0xFFU);
        }
        EXPECT_EQ(compute_crc32(buf), naive_crc32(buf)) << "len=" << len;
    }

    std::array<std::byte, PAGE_SIZE> page{};
    for (std::size_t i = 0; i < PAGE_SIZE; ++i) {
        page[i] = static_cast<std::byte>((i * 73U + 29U) & 0xFFU);
    }
    EXPECT_EQ(compute_crc32(page), naive_crc32(page));

    for (std::size_t offset : {std::size_t{26}, std::size_t{30}}) {
        std::array<std::byte, PAGE_SIZE> masked = page;
        for (std::size_t i = 0; i < 8; ++i) masked[i] = std::byte{0};
        masked[offset] = std::byte{0};
        masked[offset + 1] = std::byte{0};
        EXPECT_EQ(compute_page_crc32_masked(page, offset), naive_crc32(masked))
            << "offset=" << offset;
    }
}

TEST(Types, ComparisonsAndCoercion)
{
    EXPECT_EQ(compare_values(int64_t{5}, double{5.0}), 0);
    EXPECT_EQ(compare_values(int64_t{4}, double{4.5}), -1);
    EXPECT_EQ(compare_values(std::monostate{}, int64_t{1}), std::nullopt);
    EXPECT_LT(compare_keys(std::monostate{}, int64_t{-100}), 0);

    auto coerced = coerce_value(int64_t{7}, DataType::DOUBLE);
    ASSERT_TRUE(coerced.has_value());
    EXPECT_DOUBLE_EQ(std::get<double>(*coerced), 7.0);
}

