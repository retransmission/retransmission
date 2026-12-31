// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "InteropObject.h"

namespace
{

// publish_instance() sets it once the transports exist and clears it at teardown, on the GUI thread only
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
tr::interop::Instance* published_instance = nullptr;

} // namespace

void InteropObject::publish_instance(tr::interop::Instance* const instance) noexcept
{
    published_instance = instance;
}

InteropObject::InteropObject(QObject* const parent)
    : QObject{ parent }
    , instance_{ nullptr }
{
}

InteropObject::InteropObject(tr::interop::Instance& instance, QObject* const parent)
    : QObject{ parent }
    , instance_{ &instance }
{
}

tr::interop::Instance* InteropObject::currentInstance() const noexcept
{
    return instance_ != nullptr ? instance_ : published_instance;
}

bool InteropObject::PresentWindow() const
{
    auto* const instance = currentInstance();
    return instance != nullptr && instance->present_window({}) == tr::interop::Reply::Yes;
}

bool InteropObject::PresentWindowWithToken(QString const& activation_token) const
{
    auto* const instance = currentInstance();
    return instance != nullptr && instance->present_window(activation_token.toStdString()) == tr::interop::Reply::Yes;
}

bool InteropObject::AddMetainfo(QString const& metainfo) const
{
    auto* const instance = currentInstance();
    return instance != nullptr && instance->add_metainfo(metainfo.toStdString()) == tr::interop::Reply::Yes;
}

QString InteropObject::ConfigDir() const
{
    auto* const instance = currentInstance();
    return instance != nullptr ? QString::fromStdString(instance->config_dir()) : QString{};
}
