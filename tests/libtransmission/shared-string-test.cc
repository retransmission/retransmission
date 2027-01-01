// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <cstddef> // ptrdiff_t, size_t
#include <cstdint> // uint64_t
#include <cstring> // std::memcpy()
#include <functional> // std::hash
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility> // std::forward(), std::move()
#include <vector>

#include <fmt/format.h>

#include <libtransmission/shared-string.h>

#include "test-fixtures.h"

using namespace std::literals;

using SharedStringTest = ::tr::test::TransmissionTest;

using tr::shared_string;

namespace
{
// Other tests in this binary may hold pooled strings of their own,
// so assertions about the pool are relative to whatever is in it now.
[[nodiscard]] auto poolSize()
{
    return shared_string::pool_size();
}

template<typename... Args>
[[nodiscard]] std::string_view formatKey(std::array<char, 64U>& buf, fmt::format_string<Args...> const fmt_str, Args&&... args)
{
    auto const res = fmt::format_to_n(std::data(buf), std::size(buf), fmt_str, std::forward<Args>(args)...);
    return { std::data(buf), res.out };
}

[[nodiscard]] constexpr uint64_t murmurMix(uint64_t k, uint64_t const mul) noexcept
{
    auto constexpr Shift = 47U;
    k *= mul;
    k ^= k >> Shift;
    k *= mul;
    return k;
}

// Builds distinct 16-byte strings that all produce the same 64-bit MurmurHash2
// digest used by libstdc++'s std::hash<std::string_view> (seed 0xc70f6907).
// On other standard libraries they remain distinct binary keys with embedded NULs.
[[nodiscard]] std::vector<std::string> makeMurmur2CollidingKeys(size_t const count)
{
    static auto constexpr Seed = uint64_t{ 0xc70f6907ULL };
    static auto constexpr Mul = uint64_t{ 0xc6a4a7935bd1e995ULL };
    // Modular inverse of Mul mod 2^64; x ^= x >> 47 is its own inverse.
    static auto constexpr MulInv = uint64_t{ 0x5f7a0ea7e59b19bdULL };
    static auto constexpr KeyLen = uint64_t{ 16U };
    static auto constexpr H0 = Seed ^ (KeyLen * Mul);

    auto keys = std::vector<std::string>{};
    keys.reserve(count);
    for (size_t i = 0U; i < count; ++i) {
        uint64_t const k0 = uint64_t{ 0x0101010101010101ULL } + i;
        uint64_t const h1 = (H0 ^ murmurMix(k0, Mul)) * Mul;
        uint64_t const k1 = murmurMix(h1, MulInv);

        auto const words = std::array{ k0, k1 };
        auto& key = keys.emplace_back(sizeof(words), '\0');
        std::memcpy(std::data(key), std::data(words), sizeof(words));
    }
    return keys;
}
} // namespace

TEST_F(SharedStringTest, defaultIsEmpty)
{
    auto const str = shared_string{};
    EXPECT_TRUE(str.empty());
    EXPECT_EQ(""sv, str.sv());
    EXPECT_STREQ("", str.c_str());
}

TEST_F(SharedStringTest, emptyStringIsNotPooled)
{
    auto const baseline = poolSize();
    auto const from_sv = shared_string{ ""sv };
    auto const from_c_str = shared_string{ "" };
    auto const from_nullptr = shared_string{ static_cast<char const*>(nullptr) };

    EXPECT_EQ(baseline, poolSize());
    EXPECT_TRUE(from_sv.empty());
    EXPECT_EQ(shared_string{}, from_sv);
    EXPECT_EQ(from_sv, from_c_str);
    EXPECT_EQ(from_sv, from_nullptr);
}

TEST_F(SharedStringTest, equalTextSharesOneCopy)
{
    auto const baseline = poolSize();

    auto const a = shared_string{ "https://example.org/announce"sv };
    auto const b = shared_string{ "https://example.org/announce"sv };
    auto const c = shared_string{ "https://example.com/announce"sv };

    EXPECT_EQ(baseline + 2U, poolSize());
    EXPECT_EQ(a, b);
    EXPECT_EQ(std::data(a.sv()), std::data(b.sv())); // literally the same buffer
    EXPECT_NE(a, c);
}

TEST_F(SharedStringTest, poolDrainsWhenLastHandleGoesAway)
{
    auto const baseline = poolSize();

    {
        auto const outer = shared_string{ "keep-me"sv };
        EXPECT_EQ(baseline + 1U, poolSize());

        {
            auto const inner = shared_string{ "keep-me"sv };
            auto const other = shared_string{ "drop-me"sv };
            EXPECT_EQ(baseline + 2U, poolSize());
        }

        // `inner` shared `outer`'s copy, so only "drop-me" was freed
        EXPECT_EQ(baseline + 1U, poolSize());
    }

    EXPECT_EQ(baseline, poolSize());
}

TEST_F(SharedStringTest, copyAndMove)
{
    auto const baseline = poolSize();

    auto original = shared_string{ "value"sv };
    auto const copied = original; // NOLINT(performance-unnecessary-copy-initialization)
    EXPECT_EQ(baseline + 1U, poolSize());
    EXPECT_EQ(original, copied);

    // A move hands over the reference rather than taking another one
    auto const moved = std::move(original);
    EXPECT_EQ(baseline + 1U, poolSize());
    EXPECT_EQ(copied, moved);
}

TEST_F(SharedStringTest, assignmentReleasesPriorValue)
{
    auto const baseline = poolSize();

    auto str = shared_string{ "first"sv };
    EXPECT_EQ(baseline + 1U, poolSize());

    str = "second"sv;
    EXPECT_EQ(baseline + 1U, poolSize());
    EXPECT_EQ("second"sv, str.sv());

    str.clear();
    EXPECT_EQ(baseline, poolSize());
    EXPECT_TRUE(str.empty());
}

TEST_F(SharedStringTest, selfAssignmentKeepsValue)
{
    auto const baseline = poolSize();

    auto str = shared_string{ "value"sv };
    auto& alias = str;
    str = alias;

    EXPECT_EQ(baseline + 1U, poolSize());
    EXPECT_EQ("value"sv, str.sv());
}

TEST_F(SharedStringTest, orderingIsLexicographic)
{
    auto strs = std::vector<shared_string>{ shared_string{ "ccc"sv }, shared_string{ "aaa"sv }, shared_string{ "bbb"sv } };
    std::ranges::sort(strs);

    EXPECT_EQ("aaa"sv, strs[0].sv());
    EXPECT_EQ("bbb"sv, strs[1].sv());
    EXPECT_EQ("ccc"sv, strs[2].sv());

    EXPECT_LT(shared_string{ "aaa"sv }, shared_string{ "bbb"sv });
}

TEST_F(SharedStringTest, comparesWithStringView)
{
    auto const str = shared_string{ "value"sv };
    EXPECT_EQ("value"sv, str);
    EXPECT_NE("other"sv, str);
}

TEST_F(SharedStringTest, hashesAsItsText)
{
    static auto constexpr Text = "value"sv;

    // hashing the text, not the pooled address, is what lets a
    // shared_string key be looked up by an equal std::string_view
    EXPECT_EQ(std::hash<std::string_view>{}(Text), std::hash<shared_string>{}(shared_string{ Text }));
    EXPECT_EQ(std::hash<std::string_view>{}(""sv), std::hash<shared_string>{}(shared_string{}));

    auto set = std::unordered_set<shared_string>{};
    set.insert(shared_string{ Text });
    EXPECT_EQ(1U, set.count(shared_string{ Text }));
}

TEST_F(SharedStringTest, poolHashDependsOnlyOnText)
{
    for (auto const text : { ""sv, "alpha"sv, "embedded\0nul"sv, "https://tracker.example.org/announce"sv }) {
        EXPECT_EQ(shared_string::pool_hash(text), shared_string{ text }.pool_hash());
    }

    EXPECT_NE(shared_string::pool_hash("alpha"sv), shared_string::pool_hash("beta"sv));
}

TEST_F(SharedStringTest, cStrIsNulTerminated)
{
    auto const str = shared_string{ "abc"sv };
    auto const* const c_str = str.c_str();
    EXPECT_STREQ("abc", c_str);
    EXPECT_EQ('\0', c_str[std::size(str.sv())]);
}

TEST_F(SharedStringTest, longStringRoundTrips)
{
    // Everything else in this suite interns short literals, so this is
    // the only test that sizes a node past a few dozen characters.
    auto const text = std::string(1000U, 'x') + "-end";

    auto const str = shared_string{ text };
    EXPECT_EQ(text, str.sv());
    EXPECT_STREQ(text.c_str(), str.c_str());
    EXPECT_EQ(str, shared_string{ text });
}

TEST_F(SharedStringTest, embeddedNulRoundTrips)
{
    auto const text = "abc\0def"sv;

    auto const str = shared_string{ text };
    EXPECT_EQ(text, str.sv());

    // pooling keys on the whole span, not the leading C string
    EXPECT_NE(str, shared_string{ "abc"sv });

    // c_str() reads as a C string, so it stops at the embedded NUL
    EXPECT_STREQ("abc", str.c_str());
}

TEST_F(SharedStringTest, concurrentInternAndRelease)
{
    static auto constexpr NumThreads = size_t{ 8U };
    static auto constexpr NumRounds = size_t{ 2000U };
    static auto constexpr NumKeys = size_t{ 4U };

    auto const baseline = poolSize();

    auto threads = std::vector<std::thread>{};
    threads.reserve(NumThreads);
    for (size_t i = 0U; i < NumThreads; ++i) {
        threads.emplace_back([i] {
            auto buf = std::array<char, 64U>{};
            for (size_t round = 0U; round < NumRounds; ++round) {
                // Contend on a small key set so that the last reference to
                // a value is repeatedly dropped while others are interning it.
                auto const str = shared_string{ formatKey(buf, "key-{:d}", (i + round) % NumKeys) };
                EXPECT_FALSE(str.empty());
            }
        });
    }

    for (auto& thread : threads) {
        thread.join();
    }

    EXPECT_EQ(baseline, poolSize());
}

TEST_F(SharedStringTest, highChurnUniqueKeysDrainToBaseline)
{
    static auto constexpr BurstSize = size_t{ 20'000U };
    static auto constexpr StreamRounds = size_t{ 2'048U };

    auto const baseline = poolSize();
    auto live_buckets = size_t{};
    auto buf = std::array<char, 64U>{};

    // Grow shards across multiple rehashes, verify deduplication while live,
    // then drop all handles so shards shrink and drain back to baseline.
    {
        auto live = std::vector<shared_string>{};
        live.reserve(BurstSize);
        for (size_t i = 0U; i < BurstSize; ++i) {
            live.emplace_back(formatKey(buf, "burst-unique-key-{:08d}", i));
        }

        EXPECT_EQ(baseline + BurstSize, poolSize());
        live_buckets = tr::detail::string_pool_bucket_count();

        for (size_t i = 0U; i < BurstSize; i += 257U) {
            auto const expected = formatKey(buf, "burst-unique-key-{:08d}", i);
            auto const duplicate = shared_string{ expected };
            EXPECT_EQ(expected, live[i].sv());
            EXPECT_EQ(live[i], duplicate);
            EXPECT_EQ(std::data(live[i].sv()), std::data(duplicate.sv()));
        }
    }

    EXPECT_EQ(baseline, poolSize());
    EXPECT_LT(tr::detail::string_pool_bucket_count(), live_buckets / 2U);

    // Stream one-shot unique keys that enter and immediately leave the pool.
    for (size_t i = 0U; i < StreamRounds; ++i) {
        auto const key = formatKey(buf, "stream-ephemeral-key-{:08d}", i);
        auto const ephemeral = shared_string{ key };
        EXPECT_EQ(key, ephemeral.sv());
    }

    EXPECT_EQ(baseline, poolSize());
}

TEST_F(SharedStringTest, stdHashCollidingKeysPoolCleanly)
{
    static auto constexpr NumKeys = size_t{ 2'000U };

    auto const baseline = poolSize();
    auto const keys = makeMurmur2CollidingKeys(NumKeys);
#if defined(__GLIBCXX__) && SIZE_MAX == UINT64_MAX
    auto const expected_std_hash = std::hash<std::string_view>{}(keys.front());
#endif

    {
        auto pooled = std::vector<shared_string>{};
        pooled.reserve(NumKeys);
        for (auto const& key : keys) {
            pooled.emplace_back(key);
        }

        EXPECT_EQ(baseline + NumKeys, poolSize());

        for (size_t i = 0U; i < NumKeys; ++i) {
#if defined(__GLIBCXX__) && SIZE_MAX == UINT64_MAX
            EXPECT_EQ(expected_std_hash, std::hash<std::string_view>{}(keys[i]));
#endif
            EXPECT_EQ(keys[i], pooled[i].sv());
            auto const again = shared_string{ keys[i] };
            EXPECT_EQ(pooled[i], again);
            EXPECT_EQ(std::data(pooled[i].sv()), std::data(again.sv()));
        }
    }

    EXPECT_EQ(baseline, poolSize());
}

TEST_F(SharedStringTest, concurrentHotAndHighChurnStress)
{
    static auto constexpr NumChurnThreads = size_t{ 2U };
    static auto constexpr NumPeerThreads = size_t{ 6U };
    static auto constexpr NumThreads = NumChurnThreads + NumPeerThreads;
    static auto constexpr NumPinnedHot = size_t{ 16U };
    static auto constexpr NumUnpinnedHot = size_t{ 16U };
    static auto constexpr NumBatches = size_t{ 8U };
    static auto constexpr BatchUniqueKeys = size_t{ 2'048U };

    auto const baseline = poolSize();

    auto pinned_texts = std::vector<std::string>{};
    pinned_texts.reserve(NumPinnedHot);
    for (size_t i = 0U; i < NumPinnedHot; ++i) {
        pinned_texts.push_back(fmt::format("pinned-hot-schema-key-{:02d}", i));
    }

    auto unpinned_texts = std::vector<std::string>{};
    unpinned_texts.reserve(NumUnpinnedHot);
    for (size_t i = 0U; i < NumUnpinnedHot; ++i) {
        unpinned_texts.push_back(fmt::format("unpinned-contended-key-{:02d}", i));
    }

    {
        auto pinned = std::vector<shared_string>{};
        pinned.reserve(NumPinnedHot);
        for (auto const& text : pinned_texts) {
            pinned.emplace_back(text);
        }
        ASSERT_EQ(baseline + NumPinnedHot, poolSize());

        // Cross-thread handoff slots so handles created on one thread are
        // overwritten and destroyed on other threads.
        auto handoff_mutex = std::mutex{};
        auto handoff = std::vector<shared_string>(NumUnpinnedHot);

        auto start = std::barrier{ static_cast<std::ptrdiff_t>(NumThreads) };
        auto churn_sync = std::barrier{ static_cast<std::ptrdiff_t>(NumChurnThreads) };
        auto churn_done = std::atomic<bool>{ false };
        auto failures = std::atomic<size_t>{ 0U };
        auto threads = std::vector<std::thread>{};
        threads.reserve(NumThreads);

        // Churn threads burst and drain synchronized batches so every shard
        // grows and shrinks repeatedly while peer threads race on hot keys.
        for (size_t tid = 0U; tid < NumChurnThreads; ++tid) {
            threads.emplace_back([&, tid] {
                start.arrive_and_wait();

                auto buf = std::array<char, 64U>{};
                auto local_batch = std::vector<shared_string>{};
                local_batch.reserve(BatchUniqueKeys);

                for (size_t batch = 0U; batch < NumBatches; ++batch) {
                    for (size_t k = 0U; k < BatchUniqueKeys; ++k) {
                        auto const unique_text = formatKey(buf, "t{:d}-b{:d}-u{:04d}", tid, batch, k);
                        local_batch.emplace_back(unique_text);
                        if (local_batch.back().sv() != unique_text) {
                            failures.fetch_add(1U, std::memory_order_relaxed);
                        }
                    }

                    churn_sync.arrive_and_wait();
                    local_batch.clear();
                    churn_sync.arrive_and_wait();
                }

                if (tid == 0U) {
                    churn_done.store(true, std::memory_order_release);
                }
            });
        }

        for (size_t tid = NumChurnThreads; tid < NumThreads; ++tid) {
            threads.emplace_back([&, tid] {
                start.arrive_and_wait();

                for (size_t step = 0U; !churn_done.load(std::memory_order_acquire) || step < 512U; ++step) {
                    size_t const hot_idx = (tid + step) % NumPinnedHot;
                    auto const hot = shared_string{ pinned_texts[hot_idx] };
                    if (hot != pinned[hot_idx] || std::data(hot.sv()) != std::data(pinned[hot_idx].sv())) {
                        failures.fetch_add(1U, std::memory_order_relaxed);
                    }

                    size_t const race_idx = ((tid * 3U) + step) % NumUnpinnedHot;
                    auto contended = shared_string{ unpinned_texts[race_idx] };
                    if (contended.sv() != unpinned_texts[race_idx]) {
                        failures.fetch_add(1U, std::memory_order_relaxed);
                    }

                    if ((step & 31U) == 0U) {
                        auto const lock = std::scoped_lock{ handoff_mutex };
                        handoff[(tid + (step / 32U)) % NumUnpinnedHot] = std::move(contended);
                    }
                }
            });
        }

        for (auto& thread : threads) {
            thread.join();
        }

        EXPECT_EQ(0U, failures.load());
        handoff.clear();
        EXPECT_EQ(baseline + NumPinnedHot, poolSize());
    }

    EXPECT_EQ(baseline, poolSize());
}
