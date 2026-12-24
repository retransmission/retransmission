// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <bit>
#include <cstddef> // size_t
#include <cstdint> // uint8_t, uint64_t
#include <cstring> // std::memcpy
#include <span>
#include <vector> // std::vector

/**
 * @brief Implementation of the BitTorrent spec's Bitfield array of bits.
 *
 * This is for tracking the pieces a peer has. Its functionality is like
 * a bitset or vector<bool> with some added use cases:
 *
 * - It needs to be able to read/write the left-to-right bitfield format
 *   specified in the bittorrent spec. This is what raw() and getRaw()
 *   are for.
 *
 * - "Have all" is a special case where we know the peer has all the
 *   pieces and don't need to check the bit array. This is useful since
 *   (a) it's very common (i.e. seeds) and saves memory and work of
 *   allocating a bit array and doing lookups, and (b) if we have a
 *   magnet link and haven't gotten the metainfo yet, we may not know
 *   how many pieces there are -- but we can still know "this peer has
 *   all of them".
 *
 * - "Have none" is another special case that has the same advantages
 *   and motivations as "Have all".
 */
class tr_bitfield
{
public:
    explicit tr_bitfield(size_t bit_count);

    void set_has_all() noexcept;
    void set_has_none() noexcept;

    // set one or more bits
    bool set(size_t nth, bool value = true);
    bool set_span(size_t begin, size_t end, bool value = true);
    void unset(size_t bit)
    {
        set(bit, false);
    }
    void unset_span(size_t begin, size_t end)
    {
        set_span(begin, end, false);
    }
    [[nodiscard]] bool set_from_bools(std::span<bool const> flags);

    // "raw" here is in BEP0003 format: "The first byte of the bitfield
    // corresponds to indices 0 - 7 from high bit to low bit, respectively.
    // The next one 8-15, etc. Spare bits at the end are set to zero."
    [[nodiscard]] bool set_raw(std::span<std::byte const> raw);
    [[nodiscard]] std::vector<std::byte> raw() const;

    template<typename R>
        requires(!requires(R const& range) { std::span<std::byte const>{ range }; })
    [[nodiscard]] bool set_raw(R const& raw)
    {
        return set_raw(std::as_bytes(std::span<typename R::value_type const>{ raw }));
    }

    [[nodiscard]] constexpr bool has_all() const noexcept
    {
        return have_all_hint_ || (bit_count_ > 0 && bit_count_ == true_count_);
    }

    [[nodiscard]] constexpr bool has_none() const noexcept
    {
        return have_none_hint_ || (bit_count_ > 0 && true_count_ == 0);
    }

    [[nodiscard]] constexpr bool test(size_t bit) const
    {
        return has_all() || (!has_none() && test_flag(bit));
    }

    [[nodiscard]] constexpr size_t count() const noexcept
    {
        return true_count_;
    }

    [[nodiscard]] size_t count(size_t begin, size_t end) const;

    // True if every bit in [begin, end) is set, which an empty or inverted
    // span's are. Unlike `count(begin, end)`, it stops at the first unset bit.
    [[nodiscard]] bool has_all(size_t begin, size_t end) const noexcept;

    [[nodiscard]] constexpr size_t size() const noexcept
    {
        return bit_count_;
    }

    // Calls `func(bit)` for each set bit, in ascending order. Skips 64 unset
    // bits at a time and stops after the last set bit, so a sparse bitfield
    // costs about size() / 64 word loads instead of size() bit tests.
    template<typename Func>
    void for_each_set_bit(Func const& func) const
    {
        if (has_all()) {
            for (size_t bit = 0U; bit < bit_count_; ++bit) {
                func(bit);
            }
            return;
        }

        if (has_none()) {
            return;
        }

        auto n_left = true_count_;
        auto const n_bytes = std::size(flags_);
        for (size_t byte = 0U; n_left > 0U && byte < n_bytes; byte += sizeof(uint64_t)) {
            // Bytes are MSB-first, so a big-endian load puts bit `byte * 8`
            // in the word's high bit. A short final word is zero-padded.
            auto word = uint64_t{};
            // The fixed-size copy compiles to a single load.
            if (auto const n_bytes_left = n_bytes - byte; n_bytes_left >= sizeof(word)) {
                std::memcpy(&word, &flags_[byte], sizeof(word));
            } else {
                std::memcpy(&word, &flags_[byte], n_bytes_left);
            }
            if constexpr (std::endian::native == std::endian::little) {
                word = std::byteswap(word);
            }

            while (word != 0U) {
                auto const offset = static_cast<size_t>(std::countl_zero(word));
                auto const bit = (byte * 8U) + offset;
                if (bit >= bit_count_) {
                    return;
                }

                func(bit);
                if (--n_left == 0U) {
                    return;
                }
                word &= ~(uint64_t{ 0x8000000000000000U } >> offset);
            }
        }
    }

    [[nodiscard]] constexpr bool is_size_known() const noexcept
    {
        return size() != 0;
    }

    [[nodiscard]] bool init_size(size_t const bit_count) noexcept
    {
        return !is_size_known() && set_size(bit_count);
    }
    [[nodiscard]] bool shrink_to(size_t const bit_count) noexcept
    {
        return is_size_known() && set_size(bit_count);
    }

    [[nodiscard]] bool is_valid() const;

    tr_bitfield& operator|=(tr_bitfield const& that);

private:
    [[nodiscard]] constexpr size_t count_flags() const noexcept
    {
        auto ret = size_t{};
        for (auto const flag : flags_) {
            ret += popcount(flag);
        }
        return ret;
    }

    [[nodiscard]] constexpr bool test_flag(size_t n) const
    {
        if (n >> 3U >= std::size(flags_)) {
            return false;
        }

        return (flags_[n >> 3U] << (n & 7U) & std::byte{ 0x80 }) != std::byte{};
    }

    [[nodiscard]] bool ensure_bits_alloced(size_t n);
    [[nodiscard]] bool ensure_nth_bit_alloced(size_t nth);

    constexpr void free_array() noexcept
    {
        // move-assign to ensure the reserve memory is cleared
        flags_ = std::vector<std::byte>{};
    }

    void unset_excess_bits() noexcept;
    [[nodiscard]] bool set_size(size_t bit_count) noexcept;

    void increment_true_count(size_t inc) noexcept;
    void decrement_true_count(size_t dec) noexcept;
    void set_true_count(size_t n) noexcept;
    void rebuild_true_count() noexcept
    {
        set_true_count(count_flags());
    }

    [[nodiscard]] static constexpr size_t popcount(std::byte const value) noexcept
    {
        return static_cast<size_t>(std::popcount(std::to_integer<uint8_t>(value)));
    }

    std::vector<std::byte> flags_;

    size_t bit_count_ = 0;
    size_t true_count_ = 0;

    /* Special cases for when full or empty but we don't know the bit_count_.
       This occurs when a magnet link's peers send have all / have none */
    bool have_all_hint_ = false;
    bool have_none_hint_ = true;
};
