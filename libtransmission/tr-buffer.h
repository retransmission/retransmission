// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <algorithm> // for std::copy_n
#include <array>
#include <cstddef> // size_t
#include <memory> // std::unique_ptr
#include <ratio>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#ifdef _WIN32
#include <winsock2.h>
#else
#include <arpa/inet.h>
#endif

#include "libtransmission/types.h"
#include "libtransmission/utils.h" // for tr_htonll(), tr_ntohll()

namespace tr
{

namespace detail
{
template<typename T>
concept object_representation = std::same_as<T, char> || std::same_as<T, unsigned char> || std::same_as<T, std::byte>;
}

template<typename value_type>
class BufferReader
{
    static_assert(detail::object_representation<value_type>);

public:
    virtual ~BufferReader() = default;
    virtual void drain(size_t n_bytes) = 0;
    [[nodiscard]] virtual size_t size() const noexcept = 0;
    [[nodiscard]] virtual value_type const* data() const noexcept = 0;

    [[nodiscard]] auto empty() const noexcept
    {
        return size() == 0;
    }

    [[nodiscard]] auto const* begin() const noexcept
    {
        return data();
    }

    [[nodiscard]] auto const* end() const noexcept
    {
        return begin() + size();
    }

    template<typename T>
    [[nodiscard]] constexpr bool starts_with(T const& needle) const
    {
        auto const n_bytes = std::size(needle);
        auto const needle_begin = reinterpret_cast<value_type const*>(std::data(needle));
        auto const needle_end = needle_begin + n_bytes;
        return n_bytes <= size() && std::equal(needle_begin, needle_end, data());
    }

    [[nodiscard]] auto to_string_view() const
    {
        return std::string_view{ reinterpret_cast<char const*>(data()), size() };
    }

    [[nodiscard]] auto to_string() const
    {
        return std::string{ to_string_view() };
    }

    void to_buf(std::span<uint8_t> tgt)
    {
        to_buf(tgt.data(), tgt.size());
    }

    void to_buf(void* tgt, size_t n_bytes)
    {
        n_bytes = std::min(n_bytes, size());
        std::copy_n(data(), n_bytes, static_cast<value_type*>(tgt));
        drain(n_bytes);
    }

    [[nodiscard]] auto to_uint8()
    {
        auto tmp = uint8_t{};
        to_buf(&tmp, sizeof(tmp));
        return tmp;
    }

    [[nodiscard]] uint16_t to_uint16()
    {
        auto tmp = uint16_t{};
        to_buf(&tmp, sizeof(tmp));
        return ntohs(tmp);
    }

    [[nodiscard]] uint32_t to_uint32()
    {
        auto tmp = uint32_t{};
        to_buf(&tmp, sizeof(tmp));
        return ntohl(tmp);
    }

    [[nodiscard]] uint64_t to_uint64()
    {
        auto tmp = uint64_t{};
        to_buf(&tmp, sizeof(tmp));
        return tr_ntohll(tmp);
    }

    void clear()
    {
        drain(size());
    }
};

template<typename value_type>
class BufferWriter
{
    static_assert(detail::object_representation<value_type>);

public:
    virtual ~BufferWriter() = default;
    // These bytes are uninitialized, so callers must commit only what they write.
    [[nodiscard]] virtual std::pair<value_type*, size_t> reserve_space(size_t n_bytes) = 0;
    virtual void commit_space(size_t n_bytes) = 0;

    void add(void const* span_begin, size_t span_len)
    {
        auto [buf, buflen] = reserve_space(span_len);
        std::copy_n(static_cast<value_type const*>(span_begin), span_len, buf);
        commit_space(span_len);
    }

    template<typename ContiguousContainer>
    void add(ContiguousContainer const& container)
    {
        add(std::data(container), std::size(container));
    }

    template<typename OneByteType>
    void push_back(OneByteType ch)
    {
        add(&ch, 1);
    }

    void add_uint8(uint8_t uch)
    {
        add(&uch, 1);
    }

    void add_uint16(uint16_t hs)
    {
        add_uint16_n(htons(hs));
    }

    void add_uint16_n(uint16_t ns)
    {
        add(&ns, sizeof(ns));
    }

    void add_uint32(uint32_t hl)
    {
        add_uint32_n(htonl(hl));
    }

    void add_uint32_n(uint32_t nl)
    {
        add(&nl, sizeof(nl));
    }

    void add_uint64(uint64_t hll)
    {
        add_uint64_n(tr_htonll(hll));
    }

    void add_uint64_n(uint64_t nll)
    {
        add(&nll, sizeof(nll));
    }

    void add_port(tr_port port)
    {
        auto nport = port.network();
        add(&nport, sizeof(nport));
    }
};

template<size_t N, typename value_type = std::byte, typename GrowthFactor = std::ratio<3, 2>>
class StackBuffer final
    : public BufferReader<value_type>
    , public BufferWriter<value_type>
{
public:
    // Not `= default`: `StackBuffer{}` would then zero the whole inline array.
    // NOLINTNEXTLINE(modernize-use-equals-default)
    StackBuffer() noexcept
    {
    }
    ~StackBuffer() override = default;
    StackBuffer(StackBuffer&&) = delete;
    StackBuffer(StackBuffer const&) = delete;
    StackBuffer& operator=(StackBuffer&&) = delete;
    StackBuffer& operator=(StackBuffer const&) = delete;

    template<typename ContiguousContainer>
    explicit StackBuffer(ContiguousContainer const& data)
    {
        BufferWriter<value_type>::add(data);
    }

    [[nodiscard]] size_t size() const noexcept override
    {
        return end_pos_ - begin_pos_;
    }

    [[nodiscard]] value_type const* data() const noexcept override
    {
        return buf_ + begin_pos_;
    }

    void drain(size_t n_bytes) override
    {
        begin_pos_ += std::min(n_bytes, size());

        if (begin_pos_ == end_pos_) // empty; reuse the buf
        {
            begin_pos_ = end_pos_ = 0U;
        }
    }

    std::pair<value_type*, size_t> reserve_space(size_t n_bytes) override
    {
        if (auto const free_at_end = capacity_ - end_pos_; free_at_end < n_bytes) {
            auto const size = this->size();
            // Moving the data of a nearly full buffer frees little space, so the next few
            // calls would each move it again. Growing instead keeps the copying in
            // proportion to what is written.
            if (capacity_ - size >= std::max(n_bytes, capacity_ / 4U)) {
                // move data so that all free space is at the end
                std::copy(data(), data() + size, buf_);
            } else // too little free space, so grow
            {
                auto const grown = capacity_ * static_cast<size_t>(GrowthFactor::num) / static_cast<size_t>(GrowthFactor::den);
                auto const capacity = std::max(size + n_bytes, grown);
                // NOLINTNEXTLINE(modernize-avoid-c-arrays)
                auto heap = std::make_unique_for_overwrite<value_type[]>(capacity);
                std::copy(data(), data() + size, heap.get());
                heap_ = std::move(heap);
                buf_ = heap_.get();
                capacity_ = capacity;
            }
            begin_pos_ = 0;
            end_pos_ = size;
        }

        // These bytes are uninitialized, so callers must commit only what they write.
        return { buf_ + end_pos_, n_bytes };
    }

    void commit_space(size_t n_bytes) override
    {
        end_pos_ += n_bytes;
    }

private:
    // Not cleared: writers overwrite whatever they reserve.
    std::array<value_type, N> inline_;
    std::unique_ptr<value_type[]> heap_; // NOLINT(modernize-avoid-c-arrays)
    value_type* buf_ = inline_.data(); // `heap_` once it is allocated
    size_t capacity_ = N;
    size_t begin_pos_ = {};
    size_t end_pos_ = {};
};

} // namespace tr
