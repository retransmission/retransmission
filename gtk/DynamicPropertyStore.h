// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include "Utils.h"

#include <glibmm/object.h>
#include <glibmm/value.h>
#include <glibmm/wrap.h>

#include <array>
#include <functional>
#include <type_traits>

template<typename ObjectT, typename PropertyT>
class DynamicPropertyStore
{
public:
    using ObjectType = ObjectT;
    using PropertyType = PropertyT;

    using PropertyIdType = guint;
    static_assert(std::is_same_v<std::underlying_type_t<PropertyType>, PropertyIdType>);

    struct PropertyInfo {
        template<typename MethodT>
        using ValueType = std::invoke_result_t<MethodT, ObjectType>;

        PropertyIdType id = 0;
        GParamSpec* spec = nullptr;
        std::function<void(ObjectType const&, GValue*)> getter;

        PropertyInfo() = default;

        template<typename MethodT>
        PropertyInfo(
            PropertyType const index,
            char const* const name,
            char const* const nick,
            char const* const blurb,
            MethodT const getter_method)
            : id(static_cast<PropertyIdType>(index))
            , spec(gtr_get_param_spec<ValueType<MethodT>>(name, nick, blurb))
            , getter([getter_method](ObjectType const& object, GValue* const value) {
                using ValT = ValueType<MethodT>;
                if constexpr (std::is_same_v<ValT, Glib::ustring>) {
                    g_value_set_string(value, (object.*getter_method)().c_str());
                } else if constexpr (std::is_same_v<ValT, bool>) {
                    g_value_set_boolean(value, (object.*getter_method)());
                } else if constexpr (std::is_same_v<ValT, float>) {
                    g_value_set_float(value, (object.*getter_method)());
                } else {
                    auto out = Glib::Value<ValT>{};
                    out.init(decltype(out)::value_type());
                    out.set((object.*getter_method)());
                    g_value_copy(out.gobj(), value);
                }
            })
        {
        }
    };

    static auto constexpr PropertyCount = static_cast<PropertyIdType>(PropertyType::N_PROPS);

public:
    [[nodiscard]] static DynamicPropertyStore& get() noexcept
    {
        static auto instance = DynamicPropertyStore();
        return instance;
    }

    void install(GObjectClass* const cls, std::initializer_list<PropertyInfo> const properties)
    {
        cls->get_property = &DynamicPropertyStore::get_property_vfunc;

        g_assert(properties_.size() == properties.size() + 1);
        std::move(properties.begin(), properties.end(), std::next(properties_.begin()));

        for (auto id = PropertyIdType{ 1 }; id < PropertyCount; ++id) {
            g_assert(id == properties_[id].id);
            g_object_class_install_property(cls, id, properties_[id].spec);
        }
    }

    void get_value(ObjectType const& object, PropertyType const index, GValue* const value) const
    {
        get_property(index).getter(object, value);
    }

    void notify_changed(ObjectType& object, PropertyType const index) const
    {
        g_object_notify_by_pspec(object.gobj(), get_property(index).spec);
    }

private:
    [[nodiscard]] PropertyInfo const& get_property(PropertyType const index) const noexcept
    {
        auto const id = static_cast<PropertyIdType>(index);
        g_assert(id > 0);
        g_assert(id < PropertyCount);
        return properties_[id];
    }

    static void get_property_vfunc(
        GObject* const object,
        PropertyIdType const id,
        GValue* const value,
        GParamSpec* /*param_spec*/)
    {
        if (id <= 0 || id >= PropertyCount) {
            return;
        }

        if (auto const* const typed_object = dynamic_cast<ObjectType const*>(Glib::wrap_auto(object));
            typed_object != nullptr) {
            get().get_value(*typed_object, PropertyType{ id }, value);
        }
    }

private:
    std::array<PropertyInfo, PropertyCount> properties_ = {};
};
