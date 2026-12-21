// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cerrno> // E2BIG, EILSEQ, EINVAL
#include <cstddef> // size_t
#include <cstdint> // int64_t, uint64_t
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <small/vector.hpp>

#include <yyjson.h>

#define LIBTRANSMISSION_VARIANT_MODULE

#include "libtransmission/error.h"
#include "libtransmission/quark.h"
#include "libtransmission/string-utils.h"
#include "libtransmission/tr-assert.h"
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

                // A repeated key always replaces its earlier value.
                auto& slot = (*map)[key_quark];
                slot.clear();
                stack.emplace_back(&slot, child);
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

[[nodiscard]] std::optional<tr_variant> val_to_variant(yyjson_doc const& doc, tr_error& error)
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
            error.set(E2BIG, "Max stack depth reached; unable to continue parsing"s);
            return {};
        }

        if (auto& node = stack.back(); !node.handle_container(stack) && !node.handle_value(stack)) [[unlikely]] {
            error.set(EINVAL, "Unhandled data type"s);
            return {};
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
        if (err.code == YYJSON_READ_ERROR_EMPTY_CONTENT) {
            error_.set(EINVAL, "No content"s);
            end_ = input.data() + input.size();
        } else {
            error_.set(
                EILSEQ,
                fmt::format(
                    fmt::runtime(_("Couldn't parse JSON at position {position} '{text}': {error} ({error_code})")),
                    fmt::arg("position", err.pos),
                    fmt::arg("text", input.substr(err.pos, 16U)),
                    fmt::arg("error", err.msg),
                    fmt::arg("error_code", err.code)));
            end_ = input.data() + err.pos;
        }
        return {};
    }
    auto const doc_ptr = std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)>{ doc, &yyjson_doc_free };

    end_ = input.data() + yyjson_doc_get_read_size(doc);

    return parse_helpers::val_to_variant(*doc, error_);
}

// ---

namespace
{
namespace to_string_helpers
{
[[nodiscard]] yyjson_mut_val* to_mut_str(yyjson_mut_doc* const doc, std::string_view const val)
{
    if (tr_strv_is_valid_utf8(val)) {
        return yyjson_mut_strn(doc, val.empty() ? "" : std::data(val), std::size(val));
    }

    auto const utf8 = tr_strv_to_utf8_string(val, false);
    return yyjson_mut_strncpy(doc, utf8.data(), utf8.size());
}

struct ToMutDoc {
    yyjson_mut_doc* doc;

    yyjson_mut_val* operator()(std::monostate /*unused*/) const
    {
        TR_ASSERT_MSG(false, "tr_variant deserialized from JSON or benc should never have this state.");
        return yyjson_mut_null(doc);
    }

    yyjson_mut_val* operator()(std::nullptr_t) const
    {
        return yyjson_mut_null(doc);
    }

    yyjson_mut_val* operator()(bool const val) const
    {
        return yyjson_mut_bool(doc, val);
    }

    yyjson_mut_val* operator()(int64_t const val) const
    {
        return yyjson_mut_sint(doc, val);
    }

    yyjson_mut_val* operator()(double const val) const
    {
        return yyjson_mut_real(doc, val);
    }

    yyjson_mut_val* operator()(std::string_view const val) const
    {
        return to_mut_str(doc, val);
    }

    yyjson_mut_val* operator()(tr_variant::Vector const& val) const
    {
        auto* const arr = yyjson_mut_arr(doc);
        for (auto const& child : val) {
            auto* const v = child.visit(*this);
            yyjson_mut_arr_append(arr, v);
        }
        return arr;
    }

    yyjson_mut_val* operator()(tr_variant::Map const& val) const
    {
        auto* const obj = yyjson_mut_obj(doc);
        for (auto const& [key, child] : tr::variant::detail::sorted_entries(val)) {
            auto* const k = to_mut_str(doc, key);
            auto* const v = child->visit(*this);
            yyjson_mut_obj_add(obj, k, v);
        }
        return obj;
    }
};

void* clear_and_resize_str(void* const vstr, size_t const size)
{
    auto* const str = static_cast<std::string*>(vstr);
    str->clear();
    str->resize(size);
    return str->data();
}

void* resize_str(void* const vstr, void* const /*ptr*/, size_t /*old_size*/, size_t const size)
{
    auto* const str = static_cast<std::string*>(vstr);
    str->resize(size);
    return str->data();
}

void clear_str(void* const vstr, void* const /*ptr*/)
{
    static_cast<std::string*>(vstr)->clear();
}
} // namespace to_string_helpers
} // namespace

std::string tr_variant_serde::to_json_string(tr_variant const& var) const
{
    using namespace to_string_helpers;

    auto* const doc = yyjson_mut_doc_new(nullptr);
    auto const doc_ptr = std::unique_ptr<yyjson_mut_doc, decltype(&yyjson_mut_doc_free)>{ doc, yyjson_mut_doc_free };

    auto* const root = var.visit(ToMutDoc{ doc });
    yyjson_mut_doc_set_root(doc, root);

    auto ret = std::string{};
    auto const alc = yyjson_alc{
        .malloc = &clear_and_resize_str,
        .realloc = &resize_str,
        .free = &clear_str,
        .ctx = &ret,
    };
    auto len = size_t{};
    auto err = yyjson_write_err{};
    [[maybe_unused]] auto const ptr = yyjson_mut_write_opts(
        doc,
        (compact_ ? YYJSON_WRITE_NOFLAG : YYJSON_WRITE_PRETTY) | YYJSON_WRITE_INF_AND_NAN_AS_NULL,
        &alc,
        &len,
        &err);
    TR_ASSERT(ptr != nullptr);
    ret.resize(len);

    return ret;
}
