// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "FreeSpaceLabel.h"

#include "Session.h"
#include "Timer.h"

#include <libtransmission-app/free-space.h>

#include <libtransmission/values.h>

#include <glibmm/i18n.h>
#include <glibmm/ustring.h>

#include <fmt/format.h>

#include <memory>
#include <string>
#include <string_view>

class FreeSpaceLabel::Impl
{
public:
    Impl(FreeSpaceLabel& label, Glib::RefPtr<Session> const& core, std::string_view dir);
    Impl(Impl&&) = delete;
    Impl(Impl const&) = delete;
    Impl& operator=(Impl&&) = delete;
    Impl& operator=(Impl const&) = delete;
    ~Impl() = default;

    void set_dir(std::string_view dir);

private:
    void update();

    FreeSpaceLabel& label_;
    Glib::RefPtr<Session> const core_;
    GlibTimerMaker timer_maker_;
    tr::app::FreeSpace free_space_{ *core_, timer_maker_ };
    sigslot::scoped_connection changed_connection_;
};

void FreeSpaceLabel::Impl::update()
{
    auto text = Glib::ustring{};

    switch (free_space_.status()) {
    case tr::app::FreeSpace::Status::Known:
        text = fmt::format(
            fmt::runtime(_("{disk_space} free")),
            fmt::arg("disk_space", tr::Values::Storage{ free_space_.bytes(), tr::Values::Storage::Units::Bytes }.to_string()));
        break;
    case tr::app::FreeSpace::Status::Failed:
        text = _("Error");
        break;
    case tr::app::FreeSpace::Status::Idle:
    case tr::app::FreeSpace::Status::Asking:
        break;
    }

    label_.set_markup(std::empty(text) ? std::string{} : fmt::format("<i>{:s}</i>", text.raw()));
}

FreeSpaceLabel::FreeSpaceLabel(Glib::RefPtr<Session> const& core, std::string_view dir)
    : impl_(std::make_unique<Impl>(*this, core, dir))
{
}

FreeSpaceLabel::FreeSpaceLabel(
    BaseObjectType* cast_item,
    Glib::RefPtr<Gtk::Builder> const& /*builder*/,
    Glib::RefPtr<Session> const& core,
    std::string_view dir)
    : Gtk::Label(cast_item)
    , impl_(std::make_unique<Impl>(*this, core, dir))
{
}

FreeSpaceLabel::~FreeSpaceLabel() = default;

FreeSpaceLabel::Impl::Impl(FreeSpaceLabel& label, Glib::RefPtr<Session> const& core, std::string_view const dir)
    : label_(label)
    , core_(core)
    , changed_connection_(free_space_.changed.connect_scoped(&Impl::update, this))
{
    set_dir(dir);
    update();
}

void FreeSpaceLabel::set_dir(std::string_view dir)
{
    impl_->set_dir(dir);
}

void FreeSpaceLabel::Impl::set_dir(std::string_view const dir)
{
    free_space_.set_path(dir);
}
