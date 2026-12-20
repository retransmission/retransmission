// This file Copyright (C) 2013-2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <bit>
#include <cerrno>
#include <cstddef> // size_t
#include <cstdint> // int64_t
#include <cstdlib>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <libtransmission/benc.h>
#include <libtransmission/crypto-utils.h> // tr_rand_buffer(), tr_rand_int()
#include <libtransmission/error.h>
#include <libtransmission/file-utils.h>
#include <libtransmission/quark.h>
#include <libtransmission/shared-string.h>
#include <libtransmission/tr-strbuf.h>
#include <libtransmission/variant.h>

#include "test-fixtures.h"

using VariantTest = ::tr::test::TransmissionTest;
using namespace std::literals;

namespace
{

template<class... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};

template<class... Ts>
Overloaded(Ts...) -> Overloaded<Ts...>;

[[nodiscard]] std::vector<tr::shared_string> makeTestKeys(std::string_view const prefix, size_t const count)
{
    auto keys = std::vector<tr::shared_string>{};
    keys.reserve(count);
    auto buf = std::array<char, 64U>{};
    for (size_t i = 0U; i < count; ++i) {
        auto const res = fmt::format_to_n(std::data(buf), std::size(buf), "{}{:x}", prefix, i);
        keys.emplace_back(std::string_view{ std::data(buf), res.out });
    }
    return keys;
}

} // namespace

#ifndef _WIN32
#define STACK_SMASH_DEPTH (1 * 1000 * 1000)
#else
#define STACK_SMASH_DEPTH (100 * 1000)
#endif

TEST_F(VariantTest, getType)
{
    auto v = tr_variant{};

    v = 30;
    auto i = v.value_if<int64_t>();
    ASSERT_TRUE(i);
    EXPECT_EQ(30, *i);
    auto d = v.value_if<double>();
    ASSERT_TRUE(d);
    EXPECT_EQ(30, static_cast<int>(*d));
    EXPECT_FALSE(v.holds_alternative<bool>());
    EXPECT_FALSE(v.holds_alternative<std::string_view>());

    auto strkey = "foo"sv;
    v = tr_variant{ strkey };
    EXPECT_FALSE(v.holds_alternative<bool>());
    auto sv = v.value_if<std::string_view>();
    ASSERT_TRUE(sv);
    EXPECT_EQ(strkey, *sv);
    EXPECT_NE(std::data(strkey), std::data(*sv));
    EXPECT_EQ(std::size(strkey), std::size(*sv));

    strkey = "anything"sv;
    v = tr_variant::unmanaged_string(strkey);
    sv = v.value_if<std::string_view>();
    ASSERT_TRUE(sv);
    EXPECT_EQ(strkey, *sv);
    EXPECT_EQ(std::data(strkey), std::data(*sv)); // literally the same memory
    EXPECT_EQ(std::size(strkey), std::size(*sv));

    strkey = "true"sv;
    v = tr_variant{ strkey };
    auto b = v.value_if<bool>();
    ASSERT_TRUE(b);
    EXPECT_TRUE(*b);
    sv = v.value_if<std::string_view>();
    ASSERT_TRUE(sv);
    EXPECT_EQ(strkey, *sv);

    strkey = "false"sv;
    v = tr_variant{ strkey };
    b = v.value_if<bool>();
    ASSERT_TRUE(b);
    EXPECT_FALSE(*b);
    sv = v.value_if<std::string_view>();
    ASSERT_TRUE(sv);
    EXPECT_EQ(strkey, *sv);
}

template<typename T>
using VariantIntTest = ::testing::Test;
using TestTypes = ::testing::Types<int8_t, uint8_t, int16_t, uint16_t, int32_t, uint32_t, int64_t, uint64_t>;
TYPED_TEST_SUITE(VariantIntTest, TestTypes);

TYPED_TEST(VariantIntTest, getIntTypes)
{
    auto v = tr_variant{};
    auto const test = [&v](auto const expected) {
        v = expected;
        if (std::cmp_greater_equal(expected, std::numeric_limits<TypeParam>::lowest()) &&
            std::cmp_less_equal(expected, std::numeric_limits<TypeParam>::max())) {
            EXPECT_EQ(expected, v.value_if<TypeParam>());
        } else {
            EXPECT_EQ(std::nullopt, v.value_if<TypeParam>());
        }
    };

    test(0);
    test(-1);
    test(30);
    test(std::numeric_limits<int8_t>::lowest());
    test(std::numeric_limits<int8_t>::lowest() - int16_t{ 1 });
    test(std::numeric_limits<int8_t>::max());
    test(std::numeric_limits<int8_t>::max() + int16_t{ 1 });
    test(std::numeric_limits<int16_t>::lowest());
    test(std::numeric_limits<int16_t>::lowest() - int32_t{ 1 });
    test(std::numeric_limits<int16_t>::max());
    test(std::numeric_limits<int16_t>::max() + int32_t{ 1 });
    test(std::numeric_limits<int32_t>::lowest());
    test(std::numeric_limits<int32_t>::lowest() - int64_t{ 1 });
    test(std::numeric_limits<int32_t>::max());
    test(std::numeric_limits<int32_t>::max() + int64_t{ 1 });
    test(std::numeric_limits<int64_t>::lowest());
    test(std::numeric_limits<int64_t>::max());
    test(std::numeric_limits<uint8_t>::max());
    test(std::numeric_limits<uint8_t>::max() + uint16_t{ 1 });
    test(std::numeric_limits<uint16_t>::max());
    test(std::numeric_limits<uint16_t>::max() + uint32_t{ 1 });
    test(std::numeric_limits<uint32_t>::max());
    test(std::numeric_limits<uint32_t>::max() + uint64_t{ 1 });
}

TEST_F(VariantTest, cloneTakesOwnershipOfStrings)
{
    auto const is_equal_string = [](std::string_view const a, std::string_view const b) {
        return a == b;
    };

    auto const is_same_address = [](std::string_view const a, std::string_view const b) {
        return std::data(a) == std::data(b);
    };

    // set up `src` to hold an unmanaged string
    auto constexpr Original = "this is the string"sv;
    auto const src = tr_variant::unmanaged_string(Original);
    auto src_sv = src.value_if<std::string_view>().value_or(""sv);

    // test that `src` holds an unmanaged string
    EXPECT_TRUE(is_equal_string(Original, src_sv));
    EXPECT_TRUE(is_same_address(Original, src_sv));

    auto const tgt = src.clone();

    // test that `tgt` holds its own copy of `Original`.
    auto const actual = tgt.value_if<std::string_view>().value_or(""sv);
    EXPECT_TRUE(is_equal_string(Original, actual));
    EXPECT_FALSE(is_same_address(Original, actual));
}

TEST_F(VariantTest, parseInt)
{
    static auto constexpr Benc = "i64e"sv;
    static auto constexpr ExpectVal = int64_t{ 64 };

    auto benc = Benc;
    auto const value = tr::benc::impl::ParseInt(&benc);
    ASSERT_TRUE(value);
    EXPECT_EQ(ExpectVal, *value);
    EXPECT_EQ(std::data(Benc) + std::size(Benc), std::data(benc));
}

TEST_F(VariantTest, parseIntWithMissingEnd)
{
    static auto constexpr Benc = "i64"sv;

    auto benc = Benc;
    EXPECT_FALSE(tr::benc::impl::ParseInt(&benc));
    EXPECT_EQ(std::data(Benc), std::data(benc));
}

TEST_F(VariantTest, parseIntEmptyBuffer)
{
    static auto constexpr Benc = ""sv;

    auto benc = Benc;
    EXPECT_FALSE(tr::benc::impl::ParseInt(&benc));
    EXPECT_EQ(std::data(Benc), std::data(benc));
}

TEST_F(VariantTest, parseIntWithBadDigits)
{
    static auto constexpr Benc = "i6z4e"sv;

    auto benc = Benc;
    EXPECT_FALSE(tr::benc::impl::ParseInt(&benc));
    EXPECT_EQ(std::data(Benc), std::data(benc));
}

TEST_F(VariantTest, parseNegativeInt)
{
    static auto constexpr Benc = "i-3e"sv;
    static auto constexpr Expected = int64_t{ -3 };

    auto benc = Benc;
    auto const value = tr::benc::impl::ParseInt(&benc);
    ASSERT_TRUE(value);
    EXPECT_EQ(Expected, *value);
    EXPECT_EQ(std::data(Benc) + std::size(Benc), std::data(benc));
}

TEST_F(VariantTest, parseNegativeWithLeadingZero)
{
    static auto constexpr Benc = "i-03e"sv;

    auto benc = Benc;
    EXPECT_FALSE(tr::benc::impl::ParseInt(&benc));
    EXPECT_EQ(std::data(Benc), std::data(benc));
}

TEST_F(VariantTest, parseIntZero)
{
    static auto constexpr Benc = "i0e"sv;
    static auto constexpr Expected = int64_t{ 0 };

    auto benc = Benc;
    auto const value = tr::benc::impl::ParseInt(&benc);
    ASSERT_TRUE(value);
    EXPECT_EQ(Expected, *value);
    EXPECT_EQ(std::data(Benc) + std::size(Benc), std::data(benc));
}

TEST_F(VariantTest, parseIntWithLeadingZero)
{
    static auto constexpr Benc = "i04e"sv;

    auto benc = Benc;
    EXPECT_FALSE(tr::benc::impl::ParseInt(&benc));
    EXPECT_EQ(std::data(Benc), std::data(benc));
}

TEST_F(VariantTest, str)
{
    using namespace tr::benc::impl;

    // string len is designed to overflow
    auto benc = "99999999999999999999:boat"sv;
    auto inout = benc;
    auto value = ParseString(&inout);
    EXPECT_FALSE(value);
    EXPECT_EQ(benc, inout);

    // good string
    inout = benc = "4:boat";
    value = ParseString(&inout);
    ASSERT_TRUE(value);
    EXPECT_EQ("boat"sv, *value);
    EXPECT_EQ(std::data(benc) + std::size(benc), std::data(inout));

    // string goes past end of buffer
    inout = benc = "4:boa"sv;
    value = ParseString(&inout);
    EXPECT_FALSE(value);
    EXPECT_EQ(benc, inout);

    // empty string
    inout = benc = "0:"sv;
    value = ParseString(&inout);
    ASSERT_TRUE(value);
    EXPECT_EQ(""sv, *value);
    EXPECT_EQ(std::data(benc) + std::size(benc), std::data(inout));

    // short string
    inout = benc = "3:boat";
    value = ParseString(&inout);
    ASSERT_TRUE(value);
    EXPECT_EQ("boa"sv, *value);
    EXPECT_EQ(std::data(benc) + benc.find('t'), std::data(inout));
}

TEST_F(VariantTest, parse)
{
    auto serde = tr_variant_serde::benc();
    serde.inplace();

    auto benc = "i64e"sv;
    auto var = serde.parse(benc).value_or(tr_variant{});
    auto i = var.value_if<int64_t>();
    ASSERT_TRUE(i);
    EXPECT_EQ(64, *i);
    EXPECT_EQ(std::data(benc) + std::size(benc), serde.end());
    var.clear();

    benc = "li64ei32ei16ee"sv;
    var = serde.parse(benc).value_or(tr_variant{});
    auto* l = var.get_if<tr_variant::Vector>();
    ASSERT_NE(l, nullptr);
    EXPECT_EQ(std::data(benc) + std::size(benc), serde.end());
    ASSERT_EQ(3, std::size(*l));
    i = (*l)[0].value_if<int64_t>();
    ASSERT_TRUE(i);
    EXPECT_EQ(64, *i);
    i = (*l)[1].value_if<int64_t>();
    ASSERT_TRUE(i);
    EXPECT_EQ(32, *i);
    i = (*l)[2].value_if<int64_t>();
    ASSERT_TRUE(i);
    EXPECT_EQ(16, *i);
    EXPECT_EQ(benc, serde.to_string(var));
    var.clear();

    benc = "lllee"sv;
    var = serde.parse(benc).value_or(tr_variant{});
    EXPECT_FALSE(var.has_value());
    EXPECT_EQ(std::data(benc) + std::size(benc), serde.end());
    var.clear();

    benc = "le"sv;
    var = serde.parse(benc).value_or(tr_variant{});
    EXPECT_TRUE(var.holds_alternative<tr_variant::Vector>());
    EXPECT_EQ(std::data(benc) + std::size(benc), serde.end());
    EXPECT_EQ(benc, serde.to_string(var));
    var.clear();

    benc = "d20:"sv;
    var = serde.parse(benc).value_or(tr_variant{});
    EXPECT_FALSE(var.has_value());
    EXPECT_EQ(std::data(benc) + 1U, serde.end());
}

TEST_F(VariantTest, bencParseAndReencode)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, bool>>({
        { "llleee"sv, true },
        { "d3:cow3:moo4:spam4:eggse"sv, true },
        { "d4:spaml1:a1:bee"sv, true },
        { "d5:greenli1ei2ei3ee4:spamd1:ai123e3:keyi214eee"sv, true },
        { "d9:publisher3:bob17:publisher-webpage15:www.example.com18:publisher.location4:homee"sv, true },
        { "d8:completei1e8:intervali1800e12:min intervali1800e5:peers0:e"sv, true },
        { "d1:ai0e1:be"sv, false }, // odd number of children
        { ""sv, false },
        { " "sv, false },
    });

    auto serde = tr_variant_serde::benc();
    serde.inplace();

    for (auto const& [benc, is_good] : Tests) {
        auto var = serde.parse(benc);
        EXPECT_EQ(is_good, var.has_value());
        if (var) {
            EXPECT_EQ(benc.data() + benc.size(), serde.end());
            EXPECT_EQ(benc, serde.to_string(*var));
        }
    }
}

TEST_F(VariantTest, bencSortWhenSerializing)
{
    static auto constexpr In = "lld1:bi32e1:ai64eeee"sv;
    static auto constexpr ExpectedOut = "lld1:ai64e1:bi32eeee"sv;

    auto serde = tr_variant_serde::benc();
    auto var = serde.inplace().parse(In);
    EXPECT_TRUE(var.has_value());
    EXPECT_EQ(std::data(In) + std::size(In), serde.end());
    EXPECT_EQ(ExpectedOut, serde.to_string(*var));
}

TEST_F(VariantTest, bencSerializesRealsAsStrings)
{
    auto const serde = tr_variant_serde::benc();
    EXPECT_EQ("8:0.250000"sv, serde.to_string(tr_variant{ 0.25 }));

    // 1e300 in fixed notation: 301 integer digits, the point, 6 decimals
    auto const big = serde.to_string(tr_variant{ 1e300 });
    EXPECT_TRUE(big.starts_with("308:1000"sv)) << big;
    EXPECT_EQ(std::size("308:"sv) + 308U, std::size(big));
}

TEST_F(VariantTest, bencMalformedTooManyEndings)
{
    static auto constexpr In = "leee"sv;
    static auto constexpr ExpectedOut = "le"sv;

    auto serde = tr_variant_serde::benc();
    auto var = serde.inplace().parse(In);
    EXPECT_TRUE(var.has_value());
    EXPECT_EQ(std::data(In) + std::size(ExpectedOut), serde.end());
    EXPECT_EQ(ExpectedOut, serde.to_string(*var));
}

TEST_F(VariantTest, bencMalformedNoEnding)
{
    static auto constexpr In = "l1:a1:b1:c"sv;

    auto serde = tr_variant_serde::benc();
    auto const var = serde.inplace().parse(In);
    EXPECT_FALSE(var.has_value());
}

TEST_F(VariantTest, bencMalformedIncompleteString)
{
    static auto constexpr In = "1:"sv;

    auto serde = tr_variant_serde::benc();
    auto const var = serde.inplace().parse(In);
    EXPECT_FALSE(var.has_value());
}

TEST_F(VariantTest, bencToJson)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, std::string_view>>(
        { { "i6e"sv, "6"sv },
          { "d5:helloi1e5:worldi2ee"sv, R"({"hello":1,"world":2})"sv },
          { "d5:helloi1e5:worldi2e3:fooli1ei2ei3eee"sv, R"({"foo":[1,2,3],"hello":1,"world":2})"sv },
          { "d5:helloi1e5:worldi2e3:fooli1ei2ei3ed1:ai0eeee"sv, R"({"foo":[1,2,3,{"a":0}],"hello":1,"world":2})"sv },
          { "d4:argsd6:statusle7:status2lee6:result7:successe"sv,
            R"({"args":{"status":[],"status2":[]},"result":"success"})"sv } });

    auto benc_serde = tr_variant_serde::benc();
    auto json_serde = tr_variant_serde::json();
    benc_serde.inplace();
    json_serde.compact();

    for (auto const& [benc, expected] : Tests) {
        auto top = benc_serde.parse(benc).value_or(tr_variant{});
        EXPECT_EQ(expected, json_serde.to_string(top));
    }
}

TEST_F(VariantTest, mapMergeKeepsExistingNestedMapUnchanged)
{
    auto serde = tr_variant_serde::json();
    serde.compact();
    serde.inplace();

    auto const src = serde.parse(R"({"dup_key":{"src_only":2}})"sv).value_or(tr_variant{});
    auto tgt = serde.parse(R"({"dup_key":{"tgt_only":1}})"sv).value_or(tr_variant{});
    auto const* const src_map = src.get_if<tr_variant::Map>();
    auto* const tgt_map = tgt.get_if<tr_variant::Map>();
    ASSERT_NE(nullptr, src_map);
    ASSERT_NE(nullptr, tgt_map);
    tgt_map->merge(*src_map);
    EXPECT_EQ(R"({"dup_key":{"tgt_only":1}})"sv, serde.to_string(tgt));
}

TEST_F(VariantTest, mapMergePreservesTargetEntries)
{
    auto serde = tr_variant_serde::json();
    serde.compact();

    auto const key_dup = tr::shared_string{ "dup_key"sv };
    auto const key_src = tr::shared_string{ "src_key"sv };
    auto map_src = tr_variant::Map{};
    map_src.try_emplace(key_dup, 2);
    map_src.try_emplace(key_src, 3);

    auto map_tgt = tr_variant::Map{};
    map_tgt.try_emplace(key_dup, 1);

    map_tgt.merge(map_src);

    EXPECT_EQ(R"({"dup_key":1,"src_key":3})"sv, serde.to_string(tr_variant{ std::move(map_tgt) }));
}

TEST_F(VariantTest, mapMergeMovePreservesTargetEntries)
{
    auto serde = tr_variant_serde::json();
    serde.compact();

    auto const key_dup = tr::shared_string{ "dup_key"sv };
    auto const key_src = tr::shared_string{ "src_key"sv };
    auto map_src = tr_variant::Map{};
    map_src.try_emplace(key_dup, 2);
    map_src.try_emplace(key_src, 3);

    auto map_tgt = tr_variant::Map{};
    map_tgt.try_emplace(key_dup, 1);

    map_tgt.merge(std::move(map_src));

    EXPECT_EQ(R"({"dup_key":1,"src_key":3})"sv, serde.to_string(tr_variant{ std::move(map_tgt) }));
}

TEST_F(VariantTest, mapCloneReturnsDeepCopy)
{
    auto serde = tr_variant_serde::json();
    serde.compact();

    auto const key_outer = tr::shared_string{ "outer"sv };
    auto const key_inner = tr::shared_string{ "inner"sv };

    auto original = tr_variant::Map{};
    auto nested = tr_variant::make_map();
    auto* nested_map = nested.get_if<tr_variant::Map>();
    ASSERT_NE(nullptr, nested_map);
    nested_map->try_emplace(key_inner, 1);
    original.try_emplace(key_outer, std::move(nested));

    auto copy = original.clone();
    auto* copy_outer = copy.find_if<tr_variant::Map>(key_outer);
    ASSERT_NE(nullptr, copy_outer);
    copy_outer->insert_or_assign(key_inner, 2);

    auto* original_outer = original.find_if<tr_variant::Map>(key_outer);
    ASSERT_NE(nullptr, original_outer);

    EXPECT_EQ(R"({"outer":{"inner":1}})"sv, serde.to_string(tr_variant{ original.clone() }));
    EXPECT_EQ(R"({"outer":{"inner":2}})"sv, serde.to_string(tr_variant{ copy.clone() }));
}

TEST_F(VariantTest, variantCloneReturnsDeepCopy)
{
    auto serde = tr_variant_serde::json();
    serde.compact();

    auto const key_outer = tr::shared_string{ "outer"sv };
    auto const key_inner = tr::shared_string{ "inner"sv };

    auto original = tr_variant::make_map();
    auto* original_map = original.get_if<tr_variant::Map>();
    ASSERT_NE(nullptr, original_map);

    auto nested = tr_variant::make_map();
    auto* nested_map = nested.get_if<tr_variant::Map>();
    ASSERT_NE(nullptr, nested_map);
    nested_map->try_emplace(key_inner, 1);
    original_map->try_emplace(key_outer, std::move(nested));

    auto copy = original.clone();
    auto* copy_map = copy.get_if<tr_variant::Map>();
    ASSERT_NE(nullptr, copy_map);
    auto* copy_outer = copy_map->find_if<tr_variant::Map>(key_outer);
    ASSERT_NE(nullptr, copy_outer);
    copy_outer->insert_or_assign(key_inner, 2);

    auto* original_outer = original_map->find_if<tr_variant::Map>(key_outer);
    ASSERT_NE(nullptr, original_outer);

    EXPECT_EQ(R"({"outer":{"inner":1}})"sv, serde.to_string(original));
    EXPECT_EQ(R"({"outer":{"inner":2}})"sv, serde.to_string(copy));
}

TEST_F(VariantTest, variantConstructor)
{
    auto const var_none = tr_variant{};
    auto const var_null = tr_variant{ nullptr };
    auto const var_true = tr_variant{ true };
    auto const var_false = tr_variant{ false };
    auto const var_int = tr_variant{ 123 };
    auto const var_real = tr_variant{ 4.5 };
    auto const var_sv = tr_variant{ "foo"sv };
    auto const var_s = tr_variant{ "foo"s };
    auto const var_char_ptr = tr_variant{ "foo" };
    auto const var_char_nullptr = tr_variant{ static_cast<char const*>(nullptr) };

    EXPECT_EQ(var_none.index(), tr_variant::NoneIndex);
    EXPECT_EQ(var_null.index(), tr_variant::NullIndex);
    EXPECT_EQ(var_true.index(), tr_variant::BoolIndex);
    EXPECT_EQ(var_false.index(), tr_variant::BoolIndex);
    EXPECT_EQ(var_int.index(), tr_variant::IntIndex);
    EXPECT_EQ(var_real.index(), tr_variant::DoubleIndex);
    EXPECT_EQ(var_sv.index(), tr_variant::StringIndex);
    EXPECT_EQ(var_s.index(), tr_variant::StringIndex);
    EXPECT_EQ(var_char_ptr.index(), tr_variant::StringIndex);
    EXPECT_EQ(var_char_nullptr.index(), tr_variant::StringIndex);
}

TEST_F(VariantTest, variantAssingmentOperator)
{
    auto var = tr_variant{};

    var = nullptr;
    EXPECT_EQ(var.index(), tr_variant::NullIndex);

    var = true;
    EXPECT_EQ(var.index(), tr_variant::BoolIndex);

    var = false;
    EXPECT_EQ(var.index(), tr_variant::BoolIndex);

    var = 123;
    EXPECT_EQ(var.index(), tr_variant::IntIndex);

    var = 4.5;
    EXPECT_EQ(var.index(), tr_variant::DoubleIndex);

    var = "foo"sv;
    EXPECT_EQ(var.index(), tr_variant::StringIndex);

    var = "foo"s;
    EXPECT_EQ(var.index(), tr_variant::StringIndex);

    var = "foo";
    EXPECT_EQ(var.index(), tr_variant::StringIndex);

    var = static_cast<char const*>(nullptr);
    EXPECT_EQ(var.index(), tr_variant::StringIndex);
}

TEST_F(VariantTest, assignmentFromOwnString)
{
    // too long for the small-string buffer, so the old string is on the heap
    auto const expected = std::string(64, 'x');

    auto var = tr_variant{ expected };
    var = *var.value_if<std::string_view>();
    EXPECT_EQ(expected, var.value_if<std::string_view>().value_or(""sv));

    var = std::data(*var.value_if<std::string_view>());
    EXPECT_EQ(expected, var.value_if<std::string_view>().value_or(""sv));
}

TEST_F(VariantTest, cloneCopiesEveryType)
{
    auto const variants = std::to_array<std::pair<tr_variant, std::string_view>>({
        { tr_variant{ true }, "true" },
        { tr_variant{ int64_t{ 123 } }, "123" },
        { tr_variant{ 4.5 }, "4.5" },
        { tr_variant{ "foo"sv }, R"("foo")"sv },
        { tr_variant{ nullptr }, "null"sv },
        { tr_variant::make_map(0U), "{}"sv },
        { tr_variant::make_vector(), "[]"sv },
    });

    auto serde = tr_variant_serde::json();
    serde.compact();

    for (auto const& [var, expected] : variants) {
        EXPECT_EQ(expected, serde.to_string(var.clone()));
    }
}

TEST_F(VariantTest, jsonWritesUtf8Strings)
{
    auto serde = tr_variant_serde::json();
    serde.compact();

    auto const utf8 = "Letöltések 🤔"sv;
    EXPECT_EQ(R"("Letöltések 🤔")"sv, serde.to_string(tr_variant::unmanaged_string(utf8)));
    EXPECT_EQ(R"("")"sv, serde.to_string(tr_variant::unmanaged_string(std::string_view{})));
    EXPECT_EQ(R"("before\u0000after")"sv, serde.to_string(tr_variant::make_raw("before\0after", 12U)));

    auto const serialize_key = [&serde](std::string_view const key) {
        auto var = tr_variant::make_map(1U);
        var.get_if<tr_variant::Map>()->try_emplace(key, 1);
        return serde.to_string(var);
    };
    EXPECT_EQ(R"({"valid":1})"sv, serialize_key("valid"sv));
    EXPECT_EQ(R"({"before\u0000after":1})"sv, serialize_key(std::string_view{ "before\0after", 12U }));
}

TEST_F(VariantTest, jsonDuplicateKeysUseLastValue)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, std::string_view>>({
        { R"({"x":1,"x":2})", R"({"x":2})" },
        { R"({"x":[1],"x":[2,3]})", R"({"x":[2,3]})" },
        { R"({"x":{"a":1},"x":{"b":2}})", R"({"x":{"b":2}})" },
        { R"({"x":[1],"x":2})", R"({"x":2})" },
        { R"({"x":1,"x":[2]})", R"({"x":[2]})" },
        { R"({"x":[1],"x":{"a":2}})", R"({"x":{"a":2}})" },
        { R"({"x":{"a":1},"x":[2]})", R"({"x":[2]})" },
        { R"({"x":[1],"x":null})", R"({"x":null})" },
        { R"({"x":null,"x":[1]})", R"({"x":[1]})" },
    });

    auto serde = tr_variant_serde::json().compact();
    for (auto const& [input, expected] : Tests) {
        auto var = serde.parse(input);
        ASSERT_TRUE(var) << serde.error_;
        EXPECT_EQ(expected, serde.to_string(*var)) << input;
    }
}

TEST_F(VariantTest, jsonWritesNonFiniteRealsAsNull)
{
    auto vec = tr_variant::Vector{};
    vec.emplace_back(1.5);
    vec.emplace_back(std::numeric_limits<double>::infinity());
    vec.emplace_back(-std::numeric_limits<double>::infinity());
    vec.emplace_back(std::numeric_limits<double>::quiet_NaN());
    vec.emplace_back(std::numeric_limits<double>::signaling_NaN());

    auto serde = tr_variant_serde::json().compact();
    EXPECT_EQ("[1.5,null,null,null,null]"sv, serde.to_string(tr_variant{ std::move(vec) }));
}

TEST_F(VariantTest, jsonPrettyPrints)
{
    auto vec = tr_variant::Vector{};
    vec.emplace_back(1);
    vec.emplace_back(true);

    auto map = tr_variant::Map{};
    map.try_emplace("z"sv, nullptr);
    map.try_emplace("a"sv, std::move(vec));
    map.try_emplace("empty"sv, tr_variant::make_map());

    static auto constexpr Expected = R"json({
    "a": [
        1,
        true
    ],
    "empty": {},
    "z": null
})json"sv;
    EXPECT_EQ(Expected, tr_variant_serde::json().to_string(tr_variant{ std::move(map) }));
}

TEST_F(VariantTest, jsonParsesLargeNumbersWithCorrectRounding)
{
    auto serde = tr_variant_serde::json();
    auto var = serde.parse("340282366920938463463374607431768211455"sv);
    ASSERT_TRUE(var) << serde.error_;
    auto const val = var->value_if<double>();
    ASSERT_TRUE(val);
    EXPECT_EQ(0x47F0000000000000U, std::bit_cast<uint64_t>(*val));
}

TEST_F(VariantTest, cloneCopiesVectorValues)
{
    auto serde = tr_variant_serde::json();
    serde.compact();
    auto const src = serde.parse(R"([{"a":1},"x"])"sv).value_or(tr_variant{});
    EXPECT_EQ(R"([{"a":1},"x"])"sv, serde.to_string(src.clone()));
}

TEST_F(VariantTest, stackSmashBenc)
{
    // set up a nested list of list of lists.
    static int constexpr Depth = STACK_SMASH_DEPTH;
    std::string const in = std::string(Depth, 'l') + std::string(Depth, 'e');

    // test that parsing fails without crashing
    auto serde = tr_variant_serde::benc();
    auto var = serde.inplace().parse(in);
    EXPECT_FALSE(var.has_value());
    EXPECT_TRUE(serde.error_);
    EXPECT_EQ(E2BIG, serde.error_.code());
}

TEST_F(VariantTest, stackSmashJson)
{
    auto serde = tr_variant_serde::json();
    serde.inplace();

    // set up a nested array of arrays of arrays.
    static auto constexpr Depth = STACK_SMASH_DEPTH;
    auto const in = std::string(Depth, '[') + std::string(Depth, ']');

    // test that parsing fails without crashing
    auto var = serde.inplace().parse(in);
    EXPECT_FALSE(var.has_value());
    EXPECT_TRUE(serde.error_);
    EXPECT_EQ(E2BIG, serde.error_.code());
}

TEST_F(VariantTest, jsonRejectsBomAndNonUtf8Encodings)
{
    auto const inputs = std::array{
        std::string{ "\xef\xbb\xbf{}" },
        std::string{ "\xff\xfe{\0}\0", 6U },
        std::string{ "\xfe\xff\0{\0}", 6U },
        std::string{ "\xff\xfe\0\0{\0\0\0}\0\0\0", 12U },
        std::string{ "\0\0\xfe\xff\0\0\0{\0\0\0}", 12U },
        std::string{ "{\0}\0", 4U },
    };

    auto serde = tr_variant_serde::json();
    for (auto const& input : inputs) {
        auto var = serde.parse(input);
        EXPECT_FALSE(var);
        EXPECT_EQ(EILSEQ, serde.error_.code());
    }
}

TEST_F(VariantTest, valueIfCanReadBoolsAndIntsInterchangeably)
{
    auto const key1 = tr::shared_string{ "key1"sv };
    auto const key2 = tr::shared_string{ "key2"sv };
    auto const key3 = tr::shared_string{ "key3"sv };
    auto const key4 = tr::shared_string{ "key4"sv };

    auto top = tr_variant::make_map(4U);
    auto* map = top.get_if<tr_variant::Map>();
    map->try_emplace(key1, false);
    map->try_emplace(key2, 0);
    map->try_emplace(key3, true);
    map->try_emplace(key4, 1);

    // confirm we can read both bools and ints as bools
    auto b = map->value_if<bool>(key1);
    ASSERT_TRUE(b);
    EXPECT_FALSE(*b);
    b = map->value_if<bool>(key2);
    ASSERT_TRUE(b);
    EXPECT_FALSE(*b);
    b = map->value_if<bool>(key3);
    ASSERT_TRUE(b);
    EXPECT_TRUE(*b);
    b = map->value_if<bool>(key4);
    ASSERT_TRUE(b);
    EXPECT_TRUE(*b);

    // confirm we can read both bools and ints as ints
    auto i = map->value_if<int64_t>(key1);
    ASSERT_TRUE(i);
    EXPECT_EQ(0, *i);
    i = map->value_if<int64_t>(key2);
    ASSERT_TRUE(i);
    EXPECT_EQ(0, *i);
    i = map->value_if<int64_t>(key3);
    ASSERT_TRUE(i);
    EXPECT_NE(0, *i);
    i = map->value_if<int64_t>(key4);
    ASSERT_TRUE(i);
    EXPECT_NE(0, *i);
}

TEST_F(VariantTest, dictFindType)
{
    static auto constexpr ExpectedStr = "this-is-a-string"sv;
    static auto constexpr ExpectedBool = true;
    static auto constexpr ExpectedInt = 1234;
    static auto constexpr ExpectedReal = 0.3;

    auto const key_bool = tr::shared_string{ "this-is-a-bool"sv };
    auto const key_real = tr::shared_string{ "this-is-a-real"sv };
    auto const key_int = tr::shared_string{ "this-is-an-int"sv };
    auto const key_str = tr::shared_string{ "this-is-a-string"sv };
    auto const key_unknown = tr::shared_string{ "this-is-a-missing-entry"sv };

    // populate a dict
    auto top = tr_variant::make_map(4U);
    auto* map = top.get_if<tr_variant::Map>();
    map->try_emplace(key_bool, ExpectedBool);
    map->try_emplace(key_int, ExpectedInt);
    map->try_emplace(key_real, ExpectedReal);
    map->try_emplace(key_str, ExpectedStr);

    // look up the keys as strings
    EXPECT_FALSE(map->value_if<std::string_view>(key_bool));
    EXPECT_FALSE(map->value_if<std::string_view>(key_real));
    EXPECT_FALSE(map->value_if<std::string_view>(key_int));
    auto sv = map->value_if<std::string_view>(key_str);
    ASSERT_TRUE(sv);
    EXPECT_EQ(ExpectedStr, *sv);
    EXPECT_FALSE(map->value_if<std::string_view>(key_unknown));

    // look up the keys as bools
    EXPECT_FALSE(map->value_if<bool>(key_int));
    EXPECT_FALSE(map->value_if<bool>(key_real));
    EXPECT_FALSE(map->value_if<bool>(key_str));
    auto b = map->value_if<bool>(key_bool);
    ASSERT_TRUE(b);
    EXPECT_EQ(ExpectedBool, b);
    EXPECT_FALSE(map->value_if<bool>(key_unknown));

    // look up the keys as doubles
    EXPECT_FALSE(map->value_if<double>(key_bool));
    auto d = map->value_if<double>(key_int);
    ASSERT_TRUE(d);
    EXPECT_EQ(static_cast<double>(ExpectedInt), *d);
    EXPECT_FALSE(map->value_if<double>(key_str));
    d = map->value_if<double>(key_real);
    ASSERT_TRUE(d);
    EXPECT_EQ(ExpectedReal, *d);

    // look up the keys as ints
    auto i = map->value_if<int64_t>(key_bool);
    ASSERT_TRUE(i);
    EXPECT_EQ(ExpectedBool ? 1 : 0, *i);
    EXPECT_FALSE(map->value_if<int64_t>(key_real));
    EXPECT_FALSE(map->value_if<int64_t>(key_str));
    i = map->value_if<int64_t>(key_int);
    ASSERT_TRUE(i);
    EXPECT_EQ(ExpectedInt, *i);
}

TEST_F(VariantTest, mapContains)
{
    auto serde = tr_variant_serde::json();
    serde.inplace();
    serde.compact();

    // set up a map with some sample entries
    static auto constexpr Input = R"({
        "id": 42,
        "is_finished": true,
        "labels": ["a", "b"],
        "units": { "speed_units": ["KB/s", "MB/s", "GB/s", "TB/s"] },
        "upload_ratio": 4.2,
        "version": "5.0"
    })"sv;
    auto top = serde.parse(Input).value_or(tr_variant{});
    auto* const map = top.get_if<tr_variant::Map>();
    ASSERT_NE(nullptr, map);

    // test that contains() returns true for entries that exist
    EXPECT_TRUE(map->contains(TR_KEY_id));
    EXPECT_TRUE(map->contains(TR_KEY_is_finished));
    EXPECT_TRUE(map->contains(TR_KEY_labels));
    EXPECT_TRUE(map->contains(TR_KEY_units));
    EXPECT_TRUE(map->contains(TR_KEY_upload_ratio));
    EXPECT_TRUE(map->contains(TR_KEY_version));

    // test that contains() returns false for entries that never existed
    EXPECT_FALSE(map->contains(TR_KEY_umask));

    // test that contains() returns false for entries that were removed
    auto const key = TR_KEY_labels;
    EXPECT_TRUE(map->contains(key));
    EXPECT_EQ(1U, map->erase(key));
    EXPECT_FALSE(map->contains(key));
}

TEST_F(VariantTest, visitConstVariant)
{
    auto var = tr_variant::make_vector(1U);
    auto* vec = var.get_if<tr_variant::Vector>();
    ASSERT_NE(vec, nullptr);
    vec->emplace_back(int64_t{ 99 });

    auto const result = std::as_const(var).visit(
        Overloaded{ [](tr_variant::Vector const& values) -> int64_t {
                       EXPECT_EQ(1U, std::size(values));
                       return values[0].value_if<int64_t>().value_or(-1);
                   },
                    [](auto&&) -> int64_t {
                        ADD_FAILURE() << "unexpected alternative";
                        return -1;
                    } });

    EXPECT_EQ(99, result);
}

TEST_F(VariantTest, visitsNodesDepthFirst)
{
    auto serde = tr_variant_serde::json();
    serde.compact();
    serde.inplace();

    // set up a test variant to be visited
    static auto constexpr Input = R"({
        "files": [
            { "name": "file1", "size": 5, "pieces": [1, 2] },
            { "name": "file2", "size": 7, "pieces": [] }
        ],
        "meta": { "active": true }
    })"sv;
    auto const var = serde.parse(Input).value_or(tr_variant{});

    // set up some containers that we'll populate during `var.visit()`
    auto visited_counts = std::map<size_t, size_t>{};
    auto flattened = tr_variant::Vector{};
    flattened.reserve(64U);

    // set up the visitor
    auto flatten = [&](tr_variant const& node, auto const& self) -> void {
        ++visited_counts[node.index()];

        node.visit([&](auto const& val) {
            using ValueType = std::remove_cvref_t<decltype(val)>;

            if constexpr (
                std::is_same_v<ValueType, bool> || //
                std::is_same_v<ValueType, double> || //
                std::is_same_v<ValueType, int64_t> || //
                std::is_same_v<ValueType, std::monostate> || //
                std::is_same_v<ValueType, std::nullptr_t> || //
                std::is_same_v<ValueType, std::string_view> || //
                std::is_same_v<ValueType, std::string>) {
                flattened.emplace_back(val);
            } else if constexpr (std::is_same_v<ValueType, tr_variant::Vector>) {
                for (auto const& child : val) {
                    self(child, self);
                }
            } else if constexpr (std::is_same_v<ValueType, tr_variant::Map>) {
                for (auto const& [key, child] : val) {
                    flattened.emplace_back(tr_variant::unmanaged_string(key.sv()));
                    self(child, self);
                }
            }
        });
    };

    flatten(var, flatten);

    // test that the nodes were visited depth-first
    auto const actual = serde.to_string({ std::move(flattened) });
    auto constexpr Expected =
        R"(["files","name","file1","size",5,"pieces",1,2,"name","file2","size",7,"pieces","meta","active",true])"sv;
    EXPECT_EQ(Expected, actual);

    // test that we visited the expected number of nodes.
    //
    // FIXME(ckerr): `serde.inplace()` doesn't work on JSON right now.
    // yyjson always copies strings unless given mutable JSON input.
    // That's why StringViewIndex is missing two counts here.
    auto const expected_visited_count = std::map<size_t, size_t>{
        { tr_variant::BoolIndex, 1U }, //
        { tr_variant::IntIndex, 4U }, //
        { tr_variant::MapIndex, 4U }, //
        { tr_variant::StringIndex, 2U }, //
        { tr_variant::VectorIndex, 3U }, //
    };
    EXPECT_EQ(expected_visited_count, visited_counts);
}

TEST_F(VariantTest, variantFromBufFuzz)
{
    auto benc_serde = tr_variant_serde::benc();
    auto json_serde = tr_variant_serde::json();
    auto buf = std::vector<char>{};

    for (size_t i = 0; i < 100000; ++i) {
        buf.resize(tr_rand_int(4096U));
        tr_rand_buffer(std::data(buf), std::size(buf));

        (void)benc_serde.inplace().parse(buf);
        (void)json_serde.inplace().parse(buf);
    }
}

TEST_F(VariantTest, serdeEnd)
{
    static auto constexpr TestsJson = std::array{
        std::tuple{ R"({ "json1": 1 }{ "json2": 2 })"sv, '{', 14U },
        std::tuple{ R"({ "json1": 1 })"sv, '\0', 14U },
        std::tuple{ std::string_view{ "{}\0", 3U }, '\0', 2U },
        std::tuple{ std::string_view{ "123\0", 4U }, '\0', 3U },
    };
    static auto constexpr TestsBenc = std::array{
        std::tuple{ "d5:benc1i1eed5:benc2i2ee"sv, 'd', 12U },
        std::tuple{ "d5:benc1i1ee"sv, '\0', 12U },
    };

    for (auto [in, c, pos] : TestsJson) {
        auto json_serde = tr_variant_serde::json().inplace();
        auto json_var = json_serde.parse(in).value_or(tr_variant{});
        EXPECT_TRUE(json_var.has_value()) << json_serde.error_;
        EXPECT_EQ(*json_serde.end(), c);
        EXPECT_EQ(json_serde.end() - std::data(in), pos);
    }

    for (auto [in, c, pos] : TestsBenc) {
        auto benc_serde = tr_variant_serde::benc().inplace();
        auto benc_var = benc_serde.parse(in).value_or(tr_variant{});
        EXPECT_TRUE(benc_var.holds_alternative<tr_variant::Map>()) << benc_serde.error_;
        EXPECT_EQ(*benc_serde.end(), c);
        EXPECT_EQ(benc_serde.end() - std::data(in), pos);
    }
}

TEST_F(VariantTest, serdeFileOpsIgnoreAnEarlierError)
{
    auto const sandbox = tr::test::Sandbox{};
    auto const missing = tr_pathbuf{ sandbox.path(), "/missing.json"sv };
    auto const filename = tr_pathbuf{ sandbox.path(), "/test.json"sv };

    // each call starts with `error_` still holding the failure before it
    auto serde = tr_variant_serde::json();
    EXPECT_FALSE(serde.parse_file(missing));
    EXPECT_TRUE(serde.to_file(tr_variant{ 1 }, filename)) << serde.error_;
    EXPECT_FALSE(serde.parse_file(missing));
    EXPECT_TRUE(serde.parse_file(filename)) << serde.error_;
}

TEST_F(VariantTest, serdeParseFileOptional)
{
    auto const sandbox = tr::test::Sandbox{};
    auto const missing = tr_pathbuf{ sandbox.path(), "/missing.json"sv };
    auto const filename = tr_pathbuf{ sandbox.path(), "/test.json"sv };
    auto serde = tr_variant_serde::json();

    // a missing file is not an error, and clears an earlier one
    EXPECT_FALSE(serde.parse_file(missing));
    EXPECT_TRUE(serde.error_);
    EXPECT_FALSE(serde.parse_file_optional(missing));
    EXPECT_FALSE(serde.error_) << serde.error_;

    // a file that exists is parsed
    EXPECT_TRUE(serde.to_file(tr_variant{ 1 }, filename)) << serde.error_;
    auto const var = serde.parse_file_optional(filename);
    ASSERT_TRUE(var) << serde.error_;
    EXPECT_EQ(1, var->value_if<int64_t>());

    // a file that exists but can't be parsed is an error
    EXPECT_TRUE(tr_file_save(filename.sv(), "{"sv));
    EXPECT_FALSE(serde.parse_file_optional(filename));
    EXPECT_TRUE(serde.error_);
}

TEST_F(VariantTest, largeMapInsertAndLookupPreservesOrder)
{
    static auto constexpr Count = size_t{ 100000U };
    auto const keys = makeTestKeys("lm_ins_"sv, Count + 1U);

    auto via_emplace = tr_variant::Map{};
    auto via_subscript = tr_variant::Map{};
    size_t insert_failures = 0U;
    for (size_t i = 0U; i < Count; ++i) {
        auto const& key = keys[i];
        auto const val = static_cast<int64_t>(i * 3U);

        auto const [slot, inserted] = via_emplace.try_emplace(key, val);
        if (!inserted || slot.value_if<int64_t>() != val) {
            ++insert_failures;
        }

        via_subscript[key] = val;
    }

    ASSERT_EQ(0U, insert_failures);
    ASSERT_EQ(Count, via_emplace.size());
    ASSERT_EQ(Count, via_subscript.size());

    auto const& const_emplace = std::as_const(via_emplace);
    size_t idx = 0U;
    size_t order_failures = 0U;
    for (auto const& [key, child] : const_emplace) {
        if (key != keys[idx] || child.value_if<int64_t>() != static_cast<int64_t>(idx * 3U)) {
            ++order_failures;
        }
        ++idx;
    }
    EXPECT_EQ(Count, idx);
    EXPECT_EQ(0U, order_failures);

    size_t lookup_failures = 0U;
    for (size_t i = 0U; i < Count; ++i) {
        auto const& key = keys[i];
        auto const expected = static_cast<int64_t>(i * 3U);

        auto const* const ptr = const_emplace.find_if<int64_t>(key);
        auto const sub_it = via_subscript.find(key.sv());
        if (!const_emplace.contains(key) || const_emplace.value_if<int64_t>(key) != expected || ptr == nullptr ||
            *ptr != expected || sub_it == via_subscript.end() || sub_it->second.value_if<int64_t>() != expected) {
            ++lookup_failures;
        }
    }
    EXPECT_EQ(0U, lookup_failures);

    EXPECT_FALSE(const_emplace.contains(keys[Count]));
    EXPECT_EQ(const_emplace.end(), const_emplace.find(keys[Count]));
    EXPECT_EQ(nullptr, const_emplace.find_if<int64_t>(keys[Count]));
    EXPECT_EQ(std::nullopt, const_emplace.value_if<int64_t>(keys[Count]));
}

TEST_F(VariantTest, largeMapParseBencAndJson)
{
    static auto constexpr Count = size_t{ 2000U };

    auto keys = std::vector<std::string>{};
    keys.reserve(Count);

    auto benc_buf = fmt::memory_buffer{};
    auto json_buf = fmt::memory_buffer{};
    benc_buf.push_back('d');
    json_buf.push_back('{');

    for (size_t i = 0U; i < Count; ++i) {
        auto key_str = fmt::format("lm_{:x}", i);

        if (i == 0U) {
            fmt::format_to(fmt::appender(benc_buf), "{}:{}d4:nesti-7ee", std::size(key_str), key_str);
            fmt::format_to(fmt::appender(json_buf), R"("{}":{{"nest":-7}})", key_str);
        } else {
            fmt::format_to(fmt::appender(benc_buf), "{}:{}i{}e", std::size(key_str), key_str, i);
            fmt::format_to(fmt::appender(json_buf), R"(,"{}":{})", key_str, i);
        }
        keys.push_back(std::move(key_str));
    }

    benc_buf.push_back('e');
    json_buf.push_back('}');

    static auto constexpr NestKey = "nest"sv;

    auto benc_serde = tr_variant_serde::benc().inplace();
    auto const benc_var = benc_serde.parse(std::string_view{ std::data(benc_buf), std::size(benc_buf) });
    ASSERT_TRUE(benc_var) << benc_serde.error_;

    auto json_serde = tr_variant_serde::json();
    auto const json_var = json_serde.parse(std::string_view{ std::data(json_buf), std::size(json_buf) });
    ASSERT_TRUE(json_var) << json_serde.error_;

    for (auto const* const top : { &*benc_var, &*json_var }) {
        auto const* const map = top->get_if<tr_variant::Map>();
        ASSERT_NE(nullptr, map);
        ASSERT_EQ(Count, map->size());

        auto const* const nested = map->find_if<tr_variant::Map>(keys[0]);
        ASSERT_NE(nullptr, nested);
        EXPECT_EQ(-7, nested->value_if<int64_t>(NestKey));

        size_t idx = 0U;
        for (auto const& [key, child] : *map) {
            ASSERT_EQ(keys[idx], key.sv());
            if (idx > 0U) {
                ASSERT_EQ(static_cast<int64_t>(idx), child.value_if<int64_t>());
            }
            ++idx;
        }
        EXPECT_EQ(Count, idx);
    }
}

TEST_F(VariantTest, mapDuplicateKeysAcrossThreshold)
{
    static auto constexpr Count = size_t{ 200U };
    auto const keys = makeTestKeys("dup_thr_"sv, Count);

    // try_emplace keeps the first value across small -> indexed transitions
    {
        auto map = tr_variant::Map{};
        for (size_t i = 0U; i < 16U; ++i) {
            auto [slot, inserted] = map.try_emplace(keys[i], static_cast<int64_t>(i));
            EXPECT_TRUE(inserted);
            EXPECT_EQ(static_cast<int64_t>(i), slot.value_if<int64_t>());
        }

        auto unmoved = tr_variant{ "keep_me"sv };
        auto [dup_small, dup_small_inserted] = map.try_emplace(keys[5U], std::move(unmoved));
        EXPECT_FALSE(dup_small_inserted);
        EXPECT_EQ(5, dup_small.value_if<int64_t>());
        EXPECT_EQ("keep_me"sv, unmoved.value_if<std::string_view>());

        for (size_t i = 16U; i < Count; ++i) {
            auto [slot, inserted] = map.try_emplace(keys[i], static_cast<int64_t>(i));
            EXPECT_TRUE(inserted);
            EXPECT_EQ(static_cast<int64_t>(i), slot.value_if<int64_t>());
        }

        for (
            size_t const probe : { size_t{ 0U }, size_t{ 15U }, size_t{ 95U }, size_t{ 96U }, size_t{ 97U }, size_t{ 150U } }) {
            auto keep = tr_variant{ "still_intact"sv };
            auto [slot, inserted] = map.try_emplace(keys[probe], std::move(keep));
            EXPECT_FALSE(inserted);
            EXPECT_EQ(static_cast<int64_t>(probe), slot.value_if<int64_t>());
            EXPECT_EQ("still_intact"sv, keep.value_if<std::string_view>());
        }
        EXPECT_EQ(Count, map.size());
    }

    // operator[] and insert_or_assign overwrite in place without changing insertion order
    {
        auto map = tr_variant::Map{};
        for (size_t i = 0U; i < Count; ++i) {
            auto [slot, inserted] = map.insert_or_assign(keys[i], static_cast<int64_t>(i));
            EXPECT_TRUE(inserted);
            EXPECT_EQ(static_cast<int64_t>(i), slot.value_if<int64_t>());
        }

        auto [over0, ins0] = map.insert_or_assign(keys[3U], int64_t{ 3000 });
        EXPECT_FALSE(ins0);
        EXPECT_EQ(3000, over0.value_if<int64_t>());

        auto [over96, ins96] = map.insert_or_assign(keys[96U].sv(), int64_t{ 96000 });
        EXPECT_FALSE(ins96);
        EXPECT_EQ(96000, over96.value_if<int64_t>());

        map[keys[0U]] = int64_t{ 9999 };
        map[keys[97U].sv()] = int64_t{ 97000 };
        map[keys[199U]] = int64_t{ 199000 };

        ASSERT_EQ(Count, map.size());
        size_t idx = 0U;
        for (auto const& [key, child] : map) {
            ASSERT_EQ(keys[idx], key);
            ++idx;
        }
        EXPECT_EQ(9999, map.value_if<int64_t>(keys[0U]));
        EXPECT_EQ(3000, map.value_if<int64_t>(keys[3U]));
        EXPECT_EQ(96000, map.value_if<int64_t>(keys[96U]));
        EXPECT_EQ(97000, map.value_if<int64_t>(keys[97U]));
        EXPECT_EQ(199000, map.value_if<int64_t>(keys[199U]));
    }

    // bencode and JSON parsing keep last-value-wins and first-seen insertion order across threshold
    {
        static auto constexpr ParseCount = size_t{ 160U };
        auto parse_keys = std::vector<std::string>{};
        parse_keys.reserve(ParseCount);

        auto benc = std::string{ "d" };
        auto json = std::string{ "{" };
        for (size_t i = 0U; i < ParseCount; ++i) {
            auto k = fmt::format("dk_{}", i);
            benc += (i == 0U) ? fmt::format("{}:{}li1ei2ee", std::size(k), k) : fmt::format("{}:{}i{}e", std::size(k), k, i);
            if (i > 0U) {
                json.push_back(',');
            }
            json += (i == 0U) ? fmt::format(R"("{}":[1,2])", k) : fmt::format(R"("{}":{})", k, i);
            parse_keys.push_back(std::move(k));
        }

        // Repeat keys originally inserted before, at, and after the threshold
        for (size_t const dup : { size_t{ 0U }, size_t{ 10U }, size_t{ 95U }, size_t{ 96U }, size_t{ 97U }, size_t{ 140U } }) {
            auto const k = fmt::format("dk_{}", dup);
            auto const replacement = static_cast<int64_t>(dup + 5000U);
            benc += fmt::format("{}:{}i{}e", std::size(k), k, replacement);
            json += fmt::format(R"(,"{}":{})", k, replacement);
        }
        benc.push_back('e');
        json.push_back('}');

        auto const benc_var = tr_variant_serde::benc().parse(benc);
        auto const json_var = tr_variant_serde::json().parse(json);
        ASSERT_TRUE(benc_var);
        ASSERT_TRUE(json_var);

        for (auto const* const top : { &*benc_var, &*json_var }) {
            auto const* const map = top->get_if<tr_variant::Map>();
            ASSERT_NE(nullptr, map);
            ASSERT_EQ(ParseCount, map->size());

            size_t idx = 0U;
            for (auto const& [key, child] : *map) {
                ASSERT_EQ(parse_keys[idx], key.sv());
                auto const is_dup = idx == 0U || idx == 10U || idx == 95U || idx == 96U || idx == 97U || idx == 140U;
                auto const expected = static_cast<int64_t>(is_dup ? idx + 5000U : idx);
                EXPECT_EQ(expected, child.value_if<int64_t>());
                ++idx;
            }
        }
    }
}

TEST_F(VariantTest, mapEraseAcrossThresholdPreservesOrderAndIndex)
{
    static auto constexpr Count = size_t{ 600U };
    auto const keys = makeTestKeys("erase_thr_"sv, Count + 200U);

    auto map = tr_variant::Map{};
    auto expected = std::vector<std::pair<tr::shared_string, int64_t>>{};
    expected.reserve(Count);

    for (size_t i = 0U; i < Count; ++i) {
        auto const& key = keys[i];
        auto const val = static_cast<int64_t>(i);
        map.try_emplace(key, val);
        expected.emplace_back(key, val);
    }

    auto const verify_matches = [&] {
        ASSERT_EQ(std::size(expected), map.size());
        size_t idx = 0U;
        for (auto const& [key, child] : map) {
            ASSERT_EQ(expected[idx].first, key);
            ASSERT_EQ(expected[idx].second, child.value_if<int64_t>());
            auto const found = map.find(key);
            ASSERT_NE(map.end(), found);
            ASSERT_EQ(static_cast<ptrdiff_t>(idx), found - map.begin());
            ++idx;
        }
    };

    auto const erase_at = [&](size_t const pos) {
        auto const key = expected[pos].first;
        expected.erase(std::begin(expected) + static_cast<ptrdiff_t>(pos));
        EXPECT_EQ(1U, (pos & 1U) != 0U ? map.erase(key.sv()) : map.erase(key));
        EXPECT_EQ(0U, map.erase(key.sv()));
        EXPECT_FALSE(map.contains(key));
        EXPECT_EQ(map.end(), map.find(key.sv()));
    };

    EXPECT_EQ(0U, map.erase(keys[Count + 99U].sv()));

    // Erase at the back, near the back, at the front, and in the middle
    erase_at(std::size(expected) - 1U);
    erase_at(std::size(expected) - 2U);
    erase_at(std::size(expected) - 5U);
    verify_matches();

    erase_at(0U);
    erase_at(0U);
    erase_at(std::size(expected) / 2U);
    verify_matches();

    // Drain every other element, then drain completely past the shrink threshold to empty
    for (size_t pos = std::size(expected); pos > 0U; --pos) {
        if ((pos % 2U) == 0U) {
            erase_at(pos - 1U);
        }
    }
    verify_matches();

    while (!std::empty(expected)) {
        erase_at(std::size(expected) / 3U);
        if ((std::size(expected) % 15U) == 0U) {
            verify_matches();
        }
    }
    EXPECT_TRUE(map.empty());

    // Re-populate back past the threshold after draining to empty
    for (size_t i = 0U; i < 150U; ++i) {
        auto const& key = keys[Count + i];
        map.try_emplace(key, static_cast<int64_t>(i));
        expected.emplace_back(key, static_cast<int64_t>(i));
    }
    verify_matches();
}

TEST_F(VariantTest, mapReplaceKeyPreservesIteratorsBelowAndAboveThreshold)
{
    auto const orig_keys = makeTestKeys("rep_old_"sv, 305U);
    auto const new_keys = makeTestKeys("rep_new_"sv, 305U);

    for (size_t const count : { size_t{ 12U }, size_t{ 96U }, size_t{ 97U }, size_t{ 300U } }) {
        auto map = tr_variant::Map{};
        for (size_t i = 0U; i < count; ++i) {
            map.try_emplace(orig_keys[i], static_cast<int64_t>(i * 10U));
        }

        // Reject missing old_key, colliding new_key, and self-replacement
        EXPECT_FALSE(map.replace_key(orig_keys[count + 1U], orig_keys[count + 2U]));
        EXPECT_FALSE(map.replace_key(orig_keys[0U], orig_keys[1U]));
        EXPECT_FALSE(map.replace_key(orig_keys[0U], orig_keys[0U]));

        auto value_addrs = std::vector<tr_variant const*>{};
        value_addrs.reserve(count);
        for (auto const& [key, val] : map) {
            (void)key;
            value_addrs.push_back(&val);
        }

        // Replace every key in place during a range-for loop without invalidating iterators
        size_t idx = 0U;
        for (auto& [old_key, val] : map) {
            auto const& orig_key = orig_keys[idx];
            auto const& new_key = new_keys[idx];
            ASSERT_EQ(orig_key, old_key);
            EXPECT_TRUE(map.replace_key(old_key, new_key));
            EXPECT_EQ(new_key, old_key);
            EXPECT_EQ(value_addrs[idx], &val);
            ++idx;
        }
        EXPECT_EQ(count, idx);

        idx = 0U;
        for (auto const& [key, val] : map) {
            auto const& orig_key = orig_keys[idx];
            auto const& new_key = new_keys[idx];
            EXPECT_EQ(new_key, key);
            EXPECT_EQ(value_addrs[idx], &val);
            EXPECT_FALSE(map.contains(orig_key));
            EXPECT_TRUE(map.contains(new_key));
            EXPECT_EQ(static_cast<int64_t>(idx * 10U), map.value_if<int64_t>(new_key));
            ++idx;
        }
    }
}

TEST_F(VariantTest, mapMergeCloneAndMoveAcrossThreshold)
{
    static_assert(sizeof(tr_variant::Map::Key) == sizeof(void*));
    static_assert(sizeof(tr_variant::Map) == sizeof(std::vector<std::pair<tr_variant::Map::Key, tr_variant>>) + sizeof(void*));

    auto const keys = makeTestKeys("mcm_"sv, 1000U);

    auto const make_counted_map = [&keys](size_t const start, size_t const count, int64_t const tag) {
        auto m = tr_variant::Map{};
        for (size_t i = 0U; i < count; ++i) {
            auto nested = tr_variant::make_map(1U);
            nested.get_if<tr_variant::Map>()->try_emplace(TR_KEY_id, tag + static_cast<int64_t>(start + i));
            m.try_emplace(keys[start + i], std::move(nested));
        }
        return m;
    };

    auto const nested_id = [](tr_variant::Map const& map, tr::shared_string const& key) -> std::optional<int64_t> {
        auto const* const nested = map.find_if<tr_variant::Map>(key);
        return nested != nullptr ? nested->value_if<int64_t>(TR_KEY_id) : std::nullopt;
    };

    // const& merge: small -> large crossing threshold, keeping target entries on collision
    {
        auto tgt = make_counted_map(0U, 20U, 1000);
        auto const src = make_counted_map(10U, 120U, 9000);
        tgt.merge(src);
        tgt.merge(tgt);

        ASSERT_EQ(130U, tgt.size());
        size_t idx = 0U;
        for (auto const& [key, child] : tgt) {
            ASSERT_EQ(keys[idx], key);
            auto const* const nested = child.get_if<tr_variant::Map>();
            ASSERT_NE(nullptr, nested);
            auto const expected_id = (idx < 20U ? 1000 : 9000) + static_cast<int64_t>(idx);
            EXPECT_EQ(expected_id, nested->value_if<int64_t>(TR_KEY_id));
            auto const found = tgt.find(key);
            ASSERT_NE(tgt.end(), found);
            EXPECT_EQ(&child, &found->second);
            ++idx;
        }

        // const& merge into an empty map
        auto into_empty_copy = tr_variant::Map{};
        into_empty_copy.merge(tgt);
        ASSERT_EQ(130U, into_empty_copy.size());
        EXPECT_EQ(1005, nested_id(into_empty_copy, keys[5U]));
        EXPECT_EQ(9050, nested_id(into_empty_copy, keys[50U]));
    }

    // rvalue merge: into empty map, small -> large crossing threshold, and into populated large map
    {
        static_assert(noexcept(std::declval<tr_variant::Map&>().find(TR_KEY_id)));
        static_assert(noexcept(std::declval<tr_variant::Map const&>().find(TR_KEY_id)));
        static_assert(noexcept(std::declval<tr_variant::Map const&>().contains(TR_KEY_id)));
        static_assert(noexcept(std::declval<tr_variant::Map&>().find_if<int64_t>(TR_KEY_id)));
        static_assert(noexcept(std::declval<tr_variant::Map const&>().find_if<int64_t>(TR_KEY_id)));
        static_assert(noexcept(std::declval<tr_variant::Map const&>().value_if<int64_t>(TR_KEY_id)));
        static_assert(noexcept(std::declval<tr_variant::Map&>().replace_key(TR_KEY_id, TR_KEY_tag)));

        auto small_tgt = make_counted_map(0U, 20U, 1500);
        small_tgt.merge(make_counted_map(10U, 120U, 5000));
        ASSERT_EQ(130U, small_tgt.size());
        for (size_t i = 0U; i < 130U; ++i) {
            auto const* const nested = small_tgt.find_if<tr_variant::Map>(keys[i]);
            ASSERT_NE(nullptr, nested);
            auto const expected_id = (i < 20U ? 1500 : 5000) + static_cast<int64_t>(i);
            EXPECT_EQ(expected_id, nested->value_if<int64_t>(TR_KEY_id));
        }

        auto into_empty = tr_variant::Map{};
        into_empty.merge(make_counted_map(0U, 100U, 2000));
        ASSERT_EQ(100U, into_empty.size());
        for (size_t i = 0U; i < 100U; ++i) {
            auto const* const nested = into_empty.find_if<tr_variant::Map>(keys[i]);
            ASSERT_NE(nullptr, nested);
            EXPECT_EQ(2000 + static_cast<int64_t>(i), nested->value_if<int64_t>(TR_KEY_id));
        }

        into_empty.merge(make_counted_map(50U, 100U, 7000));
        ASSERT_EQ(150U, into_empty.size());
        for (size_t i = 0U; i < 150U; ++i) {
            auto const* const nested = into_empty.find_if<tr_variant::Map>(keys[i]);
            ASSERT_NE(nullptr, nested);
            auto const expected_id = (i < 100U ? 2000 : 7000) + static_cast<int64_t>(i);
            EXPECT_EQ(expected_id, nested->value_if<int64_t>(TR_KEY_id));
        }
    }

    // clone, reserve, move construction, and move assignment on an indexed map
    {
        auto original = make_counted_map(0U, 140U, 3000);
        original.reserve(512U);

        auto cloned = original.clone();
        ASSERT_EQ(140U, cloned.size());
        auto* const cloned_child = cloned.find_if<tr_variant::Map>(keys[5U]);
        ASSERT_NE(nullptr, cloned_child);
        cloned_child->insert_or_assign(TR_KEY_id, int64_t{ -1 });
        EXPECT_EQ(3005, nested_id(original, keys[5U]));
        EXPECT_EQ(-1, nested_id(cloned, keys[5U]));
        EXPECT_EQ(1U, cloned.erase(keys[5U]));
        EXPECT_TRUE(original.contains(keys[5U]));

        auto move_constructed = tr_variant::Map{ std::move(original) };
        // NOLINTBEGIN(bugprone-use-after-move)
        EXPECT_TRUE(original.empty());
        EXPECT_EQ(original.end(), original.find(keys[0U]));
        original.try_emplace(keys[999U], int64_t{ 42 });
        EXPECT_EQ(42, original.value_if<int64_t>(keys[999U]));
        // NOLINTEND(bugprone-use-after-move)

        ASSERT_EQ(140U, move_constructed.size());
        EXPECT_EQ(3139, nested_id(move_constructed, keys[139U]));

        auto move_assigned = make_counted_map(500U, 110U, 4000);
        move_assigned = std::move(move_constructed);
        EXPECT_TRUE(move_constructed.empty()); // NOLINT(bugprone-use-after-move)
        ASSERT_EQ(140U, move_assigned.size());
        for (size_t i = 0U; i < 140U; ++i) {
            auto const* const nested = move_assigned.find_if<tr_variant::Map>(keys[i]);
            ASSERT_NE(nullptr, nested);
            EXPECT_EQ(3000 + static_cast<int64_t>(i), nested->value_if<int64_t>(TR_KEY_id));
        }

        // Child-into-ancestor move assignment and rvalue merge (`that` owned inside `this->vec_`)
        auto parent = make_counted_map(0U, 110U, 6000);
        parent.insert_or_assign(keys[7U], tr_variant{ make_counted_map(200U, 115U, 8000) });
        auto* const child_map = parent.find_if<tr_variant::Map>(keys[7U]);
        ASSERT_NE(nullptr, child_map);
        parent = std::move(*child_map);
        ASSERT_EQ(115U, parent.size());
        EXPECT_EQ(8200, nested_id(parent, keys[200U]));
        EXPECT_EQ(8314, nested_id(parent, keys[314U]));

        parent.insert_or_assign(keys[200U], tr_variant{ make_counted_map(400U, 110U, 9000) });
        auto* const merge_child = parent.find_if<tr_variant::Map>(keys[200U]);
        ASSERT_NE(nullptr, merge_child);
        parent.merge(std::move(*merge_child));
        ASSERT_EQ(225U, parent.size());
        EXPECT_EQ(9400, nested_id(parent, keys[400U]));
        EXPECT_EQ(9509, nested_id(parent, keys[509U]));
    }
}

TEST_F(VariantTest, heterogeneousStringViewLookupDoesNotPoolMisses)
{
    auto const baseline = tr::test::sharedStringPoolBaseline();

    static auto constexpr EmbeddedNulKey = "hetero\0nul\0key"sv;

    for (size_t const count : { size_t{ 16U }, size_t{ 160U } }) {
        {
            auto map = tr_variant::Map{};
            map.try_emplace(""sv, int64_t{ -1 });
            map.try_emplace(EmbeddedNulKey, int64_t{ -2 });
            for (size_t i = 0U; i < count; ++i) {
                auto const k = fmt::format("hetero_present_{}_{}", count, i);
                map.try_emplace(std::string_view{ k }, static_cast<int64_t>(i));
            }

            // Empty key is not pooled; EmbeddedNulKey + `count` novel keys are pooled.
            auto const expected_pool = baseline + count + 1U;
            ASSERT_EQ(expected_pool, tr::shared_string::pool_size());

            auto const& cmap = std::as_const(map);
            EXPECT_EQ(-1, cmap.value_if<int64_t>(""sv));
            EXPECT_EQ(-2, cmap.value_if<int64_t>(EmbeddedNulKey));
            EXPECT_TRUE(cmap.contains(""sv));
            EXPECT_TRUE(cmap.contains(EmbeddedNulKey));

            // Misses on find, contains, find_if, value_if, and erase must not intern into string_pool.
            for (size_t i = 0U; i < 128U; ++i) {
                auto const miss = fmt::format("hetero_never_pooled_miss_{}_{}", count, i);
                auto const miss_sv = std::string_view{ miss };
                EXPECT_EQ(map.end(), map.find(miss_sv));
                EXPECT_EQ(cmap.end(), cmap.find(miss_sv));
                EXPECT_FALSE(cmap.contains(miss_sv));
                EXPECT_EQ(nullptr, map.find_if<int64_t>(miss_sv));
                EXPECT_EQ(nullptr, cmap.find_if<int64_t>(miss_sv));
                EXPECT_EQ(std::nullopt, cmap.value_if<int64_t>(miss_sv));
                EXPECT_EQ(0U, map.erase(miss_sv));
            }
            EXPECT_EQ(expected_pool, tr::shared_string::pool_size());

            // Mutating methods on an existing key reuse its pooled string.
            auto const existing = fmt::format("hetero_present_{}_5", count);
            auto const [dup_slot, dup_inserted] = map.try_emplace(std::string_view{ existing }, int64_t{ 999 });
            EXPECT_FALSE(dup_inserted);
            EXPECT_EQ(5, dup_slot.value_if<int64_t>());
            map.insert_or_assign(std::string_view{ existing }, int64_t{ 555 });
            EXPECT_EQ(555, map[std::string_view{ existing }].value_if<int64_t>());
            EXPECT_EQ(expected_pool, tr::shared_string::pool_size());

            // Erasing a novel key releases its pooled string.
            EXPECT_EQ(1U, map.erase(std::string_view{ existing }));
            EXPECT_EQ(expected_pool - 1U, tr::shared_string::pool_size());
        }

        EXPECT_EQ(baseline, tr::shared_string::pool_size());
    }
}

TEST_F(VariantTest, mapInsertOrAssignAcceptsKeyViewingItsValue)
{
    // Short enough to live inside the string object, so moving the value out clobbers the viewed text.
    static auto constexpr Name = "short"sv;

    // Below, at, and past the size where a map gains its index.
    for (size_t const count : { size_t{ 95U }, size_t{ 96U }, size_t{ 97U } }) {
        auto map = tr_variant::Map{};
        for (auto const& key : makeTestKeys("alias_"sv, count)) {
            map.try_emplace(key, int64_t{ 1 });
        }

        auto value = tr_variant{ Name };
        auto const key = value.value_if<std::string_view>().value_or(""sv);
        EXPECT_TRUE(map.insert_or_assign(key, std::move(value)).second);
        EXPECT_EQ(Name, map.value_if<std::string_view>(Name));
    }
}

TEST_F(VariantTest, novelParsedKeysDrainFromPoolOnDestroy)
{
    auto const baseline = tr::test::sharedStringPoolBaseline();

    static auto constexpr NovelCount = size_t{ 4000U };
    static auto constexpr NulKey = "novel\0embedded\0nul"sv;

    auto benc_buf = fmt::memory_buffer{};
    auto json_buf = fmt::memory_buffer{};
    benc_buf.push_back('d');
    json_buf.push_back('{');

    // Empty key `""`, predefined static key `announce`, and embedded-NUL binary key.
    benc_buf.append("0:i-10e8:announce19:https://example.org"sv);
    fmt::format_to(fmt::appender(benc_buf), "{}:", std::size(NulKey));
    benc_buf.append(NulKey);
    benc_buf.append("i-20e"sv);

    json_buf.append(R"("":-10,"announce":"https://example.org","novel\u0000embedded\u0000nul":-20)"sv);

    for (size_t i = 0U; i < NovelCount; ++i) {
        auto const key = fmt::format("parsed_novel_key_{:06x}", i);
        fmt::format_to(fmt::appender(benc_buf), "{}:{}i{}e", std::size(key), key, i);
        fmt::format_to(fmt::appender(json_buf), R"(,"{}":{})", key, i);
    }

    benc_buf.push_back('e');
    json_buf.push_back('}');

    {
        auto benc_serde = tr_variant_serde::benc().inplace();
        auto const benc_var = benc_serde.parse(std::string_view{ std::data(benc_buf), std::size(benc_buf) });
        ASSERT_TRUE(benc_var) << benc_serde.error_;

        auto json_serde = tr_variant_serde::json();
        auto const json_var = json_serde.parse(std::string_view{ std::data(json_buf), std::size(json_buf) });
        ASSERT_TRUE(json_var) << json_serde.error_;

        // NovelCount novel keys + NulKey are newly pooled; "" is unpooled and "announce" reuses its pinned quark node.
        EXPECT_EQ(baseline + NovelCount + 1U, tr::shared_string::pool_size());

        for (auto const* const top : { &*benc_var, &*json_var }) {
            auto const* const map = top->get_if<tr_variant::Map>();
            ASSERT_NE(nullptr, map);
            EXPECT_EQ(NovelCount + 3U, map->size());
            EXPECT_EQ(-10, map->value_if<int64_t>(""sv));
            EXPECT_EQ(-10, map->value_if<int64_t>(TR_KEY_NONE));
            EXPECT_EQ("https://example.org"sv, map->value_if<std::string_view>(TR_KEY_announce));
            EXPECT_EQ(-20, map->value_if<int64_t>(NulKey));
            EXPECT_EQ(0, map->value_if<int64_t>("parsed_novel_key_000000"sv));
            EXPECT_EQ(
                static_cast<int64_t>(NovelCount - 1U),
                map->value_if<int64_t>(fmt::format("parsed_novel_key_{:06x}", NovelCount - 1U)));
        }

        // Non-string bencode key must still be rejected cleanly even though empty key "" is valid.
        EXPECT_FALSE(tr_variant_serde::benc().parse("di1ei2ee"sv));
    }

    EXPECT_EQ(baseline, tr::shared_string::pool_size());
    EXPECT_FALSE(tr_quark_lookup("parsed_novel_key_000000"sv).has_value());
}
