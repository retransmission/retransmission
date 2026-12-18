// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cerrno> // E2BIG, EILSEQ, EINVAL
#include <cstddef> // size_t
#include <cstdint> // int64_t, uint64_t
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <fmt/format.h>

#include <small/vector.hpp>

#include <rapidjson/encodedstream.h>
#include <rapidjson/encodings.h>
#include <rapidjson/error/en.h>
#include <rapidjson/memorystream.h>
#include <rapidjson/prettywriter.h>
#include <rapidjson/reader.h>
#include <rapidjson/writer.h>

#include <yyjson.h>

#define LIBTRANSMISSION_VARIANT_MODULE

#include "libtransmission/error.h"
#include "libtransmission/quark.h"
#include "libtransmission/string-utils.h"
#include "libtransmission/utils.h"
#include "libtransmission/variant-common.h"
#include "libtransmission/variant.h"

using namespace std::literals;

namespace
{
namespace parse_helpers
{
// arbitrary value... this is much deeper than our code goes
auto constexpr MaxDepth = 64U;

struct Node;
using Stack = small::max_size_vector<Node, MaxDepth>;

// NOLINTNEXTLINE(cppcoreguidelines-special-member-functions): Keep this type an aggregate
struct Node {
    tr_variant* var;
#if YYJSON_VERSION_HEX >= 0x000D00 // 0.13.0
    yyjson_val const* val;
#else
    yyjson_val* val;
#endif
    union {
        yyjson_arr_iter arr_iter;
        yyjson_obj_iter obj_iter;
    };

    // NOLINTNEXTLINE(readability-make-member-function-const)
    [[nodiscard]] bool handle_value(Stack& stack)
    {
        if (yyjson_is_null(val)) {
            *var = nullptr;
        } else if (yyjson_is_bool(val)) {
            *var = yyjson_get_bool(val);
        } else if (yyjson_is_uint(val)) {
            *var = yyjson_get_uint(val);
        } else if (yyjson_is_sint(val)) {
            *var = yyjson_get_sint(val);
        } else if (yyjson_is_real(val)) {
            *var = yyjson_get_real(val);
        } else if (yyjson_is_str(val)) {
            *var = std::string_view{ yyjson_get_str(val), yyjson_get_len(val) };
        } else {
            return false;
        }
        stack.pop_back();
        return true;
    }

    [[nodiscard]] bool handle_container(Stack& stack)
    {
        if (yyjson_is_arr(val)) {
            if (!var->holds_alternative<tr_variant::Vector>()) [[unlikely]] {
                std::construct_at(&arr_iter);
                yyjson_arr_iter_init(val, &arr_iter);
                *var = tr_variant::make_vector(yyjson_arr_size(val));
            }

            if (auto* const child = yyjson_arr_iter_next(&arr_iter)) [[likely]] {
                auto* const vec = var->get_if<tr_variant::Vector>();
                stack.emplace_back(&vec->emplace_back(), child);
            } else {
                stack.pop_back();
            }
            return true;
        }

        if (yyjson_is_obj(val)) {
            if (!var->holds_alternative<tr_variant::Map>()) [[unlikely]] {
                std::construct_at(&obj_iter);
                yyjson_obj_iter_init(val, &obj_iter);
                *var = tr_variant::Map{ yyjson_obj_size(val) };
            }

            if (auto* const key = yyjson_obj_iter_next(&obj_iter)) [[likely]] {
                auto* const map = var->get_if<tr_variant::Map>();
                auto* const child = yyjson_obj_iter_get_val(key);
                auto const key_quark = tr_quark_new({ yyjson_get_str(key), yyjson_get_len(key) });
                stack.emplace_back(&(*map)[key_quark], child);
            } else {
                stack.pop_back();
            }
            return true;
        }

        return false;
    }

    ~Node()
    {
        switch (var->index()) {
        case tr_variant::VectorIndex:
            std::destroy_at(&arr_iter);
            break;
        case tr_variant::MapIndex:
            std::destroy_at(&obj_iter);
            break;
        default:
            break;
        }
    }
};

[[nodiscard]] std::expected<tr_variant, tr_error> val_to_variant(yyjson_doc const& doc)
{
    auto top = tr_variant{};
    auto stack = Stack{};

#if YYJSON_VERSION_HEX >= 0x000D00 // 0.13.0
    auto* const root = yyjson_doc_get_root(&doc);
#else
    auto* const root = yyjson_doc_get_root(const_cast<yyjson_doc*>(&doc));
#endif
    stack.emplace_back(&top, root);

    while (!stack.empty()) {
        if (stack.size() >= MaxDepth) [[unlikely]] {
            return std::unexpected<tr_error>{ std::in_place, E2BIG, "Max stack depth reached; unable to continue parsing"s };
        }

        if (auto& node = stack.back(); !node.handle_container(stack) && !node.handle_value(stack)) [[unlikely]] {
            return std::unexpected<tr_error>{ std::in_place, EINVAL, "Unhandled data type"s };
        }
    }

    return top;
}
} // namespace parse_helpers
} // namespace

std::optional<tr_variant> tr_variant_serde::parse_json(std::string_view input)
{
    if (input.empty()) {
        error_.set(EINVAL, "No content"s);
        end_ = input.data() != nullptr ? input.data() : "";
        return {};
    }

    auto err = yyjson_read_err{};
    auto* const doc = yyjson_read_opts(
        const_cast<char*>(input.data()),
        input.size(),
        YYJSON_READ_STOP_WHEN_DONE,
        nullptr,
        &err);
    if (doc == nullptr) {
        error_.set(
            EILSEQ,
            fmt::format(
                fmt::runtime(_("Couldn't parse JSON at position {position} '{text}': {error} ({error_code})")),
                fmt::arg("position", err.pos),
                fmt::arg("text", input.substr(err.pos, 16U)),
                fmt::arg("error", err.msg),
                fmt::arg("error_code", err.code)));
        end_ = input.data() + err.pos;
        return {};
    }
    auto const doc_ptr = std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)>{ doc, &yyjson_doc_free };

    end_ = input.data() + yyjson_doc_get_read_size(doc);

    auto ret = parse_helpers::val_to_variant(*doc);
    if (!ret) {
        error_ = std::move(ret.error());
        return {};
    }
    return std::move(ret.value());
}

// ---

namespace
{
namespace to_string_helpers
{
// implements RapidJSON's write-only stream concept using fmt::memory_buffer.
// See <rapidjson/stream.h> for details.
struct FmtOutputStream {
    using Ch = char;

    void Put(Ch const ch)
    {
        buf_.push_back(ch);
    }

    void Flush()
    {
    }

    [[nodiscard]] std::string to_string() const
    {
        return fmt::to_string(buf_);
    }

private:
    fmt::memory_buffer buf_;
};

template<typename WriterT>
struct JsonWriter {
    WriterT& writer;

    void operator()(std::monostate /*unused*/) const
    {
    }

    void operator()(std::nullptr_t) const
    {
        writer.Null();
    }

    void operator()(bool const val) const
    {
        writer.Bool(val);
    }

    void operator()(int64_t const val) const
    {
        writer.Int64(val);
    }

    void operator()(double const val) const
    {
        writer.Double(val);
    }

    void operator()(std::string_view const val) const
    {
        writer.String(tr_strv_to_utf8_string(val));
    }

    void operator()(tr_variant::Vector const& val) const
    {
        writer.StartArray();
        for (auto const& child : val) {
            child.visit(*this);
        }
        writer.EndArray();
    }

    void operator()(tr_variant::Map const& val) const
    {
        writer.StartObject();
        for (auto const& [key, child] : tr::variant::detail::sorted_entries(val)) {
            writer.Key(tr_strv_to_utf8_string(key));
            child->visit(*this);
        }
        writer.EndObject();
    }
};

template<typename WriterT>
[[nodiscard]] std::string to_json(tr_variant const& var)
{
    auto buf = FmtOutputStream{};
    auto writer = WriterT{ buf };
    var.visit(JsonWriter<WriterT>{ writer });
    return buf.to_string();
}

} // namespace to_string_helpers
} // namespace

std::string tr_variant_serde::to_json_string(tr_variant const& var) const
{
    using namespace to_string_helpers;
    using Out = FmtOutputStream;

    return compact_ ? to_json<rapidjson::Writer<Out>>(var) : to_json<rapidjson::PrettyWriter<Out>>(var);
}
