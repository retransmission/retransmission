// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "PathButton.h"

#include "GtkCompat.h"
#include "Utils.h"

#include <libtransmission-app/session.h>

#include <libtransmission/log.h>

#include <gtkmm/box.h>
#include <gtkmm/button.h>
#include <gtkmm/dialog.h>
#include <gtkmm/entry.h>
#include <gtkmm/filechooser.h>
#include <gtkmm/filechoosernative.h>
#include <gtkmm/image.h>
#include <gtkmm/label.h>
#include <gtkmm/popover.h>
#include <gtkmm/separator.h>

#include <giomm/asyncresult.h>
#include <giomm/cancellable.h>
#include <giomm/file.h>
#include <giomm/fileinfo.h>
#include <giomm/icon.h>

#include <glibmm/convert.h>
#include <glibmm/error.h>
#include <glibmm/i18n.h>
#include <glibmm/property.h>
#include <glibmm/refptr.h>
#include <glibmm/ustring.h>

#include <sigc++/connection.h>
#include <sigc++/functors/mem_fun.h>
#include <sigc++/signal.h>
#include <sigc++/trackable.h>

#include <fmt/format.h>
#include <sigslot/signal.hpp>

#include <string>
#include <utility>
#include <vector>

namespace
{

using TrFileChooserAction = IF_GTKMM4(Gtk::FileChooser::Action, Gtk::FileChooserAction);

// gtkmm4 uses Widget::set_child(); gtkmm3 (a GtkBin subclass) uses add().
template<typename WidgetT>
void tr_set_child(WidgetT& parent, Gtk::Widget& child)
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    parent.set_child(child);
#else
    parent.add(child);
#endif
}

void tr_box_append(Gtk::Box& box, Gtk::Widget& child)
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    box.append(child);
#else
    box.pack_start(child, child.get_hexpand() || child.get_vexpand(), true, 0);
#endif
}

void tr_button_set_flat(Gtk::Button& button)
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    button.set_has_frame(false);
#else
    button.set_relief(Gtk::RELIEF_NONE);
#endif
}

void tr_image_set_from_icon_name(Gtk::Image& image, Glib::ustring const& icon_name)
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    image.set_from_icon_name(icon_name);
#else
    image.set_from_icon_name(icon_name, Gtk::ICON_SIZE_BUTTON);
#endif
}

// The const qualifier picks the Gio::Icon overload; gtkmm3 also offers an IconSet one.
void tr_image_set_from_gicon(Gtk::Image& image, Glib::RefPtr<Gio::Icon const> const& icon)
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    image.set(icon);
#else
    image.set(icon, Gtk::ICON_SIZE_BUTTON);
#endif
}

// gtkmm4 widgets are visible by default; gtkmm3 needs children shown explicitly.
// NOLINTNEXTLINE(misc-const-correctness)
void tr_show_all([[maybe_unused]] Gtk::Widget& widget)
{
#if !GTKMM_CHECK_VERSION(4, 0, 0)
    widget.show_all();
#endif
}

} // namespace

class PathButton::Impl : public sigc::trackable
{
public:
    explicit Impl(PathButton& widget);
    Impl(Impl&&) = delete;
    Impl(Impl const&) = delete;
    Impl& operator=(Impl&&) = delete;
    Impl& operator=(Impl const&) = delete;
    ~Impl();

    [[nodiscard]] std::string get_filename() const;
    void set_filename(std::string const& value);

    void set_recent_paths(std::vector<std::string> const& value);
    void set_browsable(bool browsable);
    void set_session(tr::app::Session& core);
    void set_activates_default(bool value);

    void add_filter(Glib::RefPtr<Gtk::FileFilter> const& value);

    [[nodiscard]] sigc::signal<void()>& signal_selection_changed();
    [[nodiscard]] sigc::signal<void()>& signal_text_edited();

    [[nodiscard]] bool mnemonic_activate(bool group_cycling);

private:
    void on_clicked();
    void show_dialog();
    void on_dialog_response(int response);
    // hides the file chooser, if it is open, with no response
    void close_dialog();
    void commit_entry();
    // sets the text field's text, which `text_edited_` doesn't report: the user didn't type it
    void set_entry_text(std::string const& text);

    // the recent paths, and "Other…" to browse when browsable
    void popup_recent_menu();

    void update();
    void update_mode();
    void update_visibility();

private:
    PathButton& widget_;

    Glib::Property<TrFileChooserAction> action_;
    Glib::Property<Glib::ustring> title_;

    sigc::signal<void()> selection_changed_;
    sigc::signal<void()> text_edited_;

    // browsing this machine
    Gtk::Button* const button_ = Gtk::make_managed<Gtk::Button>();
    Gtk::Image* const image_ = Gtk::make_managed<Gtk::Image>();
    Gtk::Label* const label_ = Gtk::make_managed<Gtk::Label>();
    Gtk::Image* const mode_ = Gtk::make_managed<Gtk::Image>();
    Gtk::Popover popover_;
    // the file chooser while it is open
    Glib::RefPtr<Gtk::FileChooserNative> dialog_;
    Glib::RefPtr<Gio::Cancellable> icon_cancellable_;

    // typing a path
    Gtk::Entry* const entry_ = Gtk::make_managed<Gtk::Entry>();
    Gtk::Button* const entry_menu_button_ = Gtk::make_managed<Gtk::Button>();
    Gtk::Popover entry_menu_;

    std::string current_file_;
    std::vector<std::string> recent_paths_;
    std::vector<Glib::RefPtr<Gtk::FileFilter>> filters_;
    bool browsable_ = true;
    bool setting_entry_text_ = false;
    // whether the user typed in the text field since it last committed or was set
    bool entry_edited_ = false;

    sigc::connection popover_destroy_conn_;
    sigc::connection entry_menu_destroy_conn_;
    sigslot::scoped_connection type_changed_tag_;
    sigslot::scoped_connection stopped_tag_;
};

PathButton::Impl::Impl(PathButton& widget)
    : widget_{ widget }
    , action_{ widget, "action", TR_GTK_FILE_CHOOSER_ACTION(OPEN) }
    , title_{ widget, "title", {} }
{
    action_.get_proxy().signal_changed().connect([this] { update_mode(); });

    label_->set_ellipsize(TR_PANGO_ELLIPSIZE_MODE(END));
    label_->set_hexpand(true);
    label_->set_halign(TR_GTK_ALIGN(START));

    auto* const layout = Gtk::make_managed<Gtk::Box>(TR_GTK_ORIENTATION(HORIZONTAL), 5);
    tr_box_append(*layout, *image_);
    tr_box_append(*layout, *label_);
    tr_box_append(*layout, *Gtk::make_managed<Gtk::Separator>(TR_GTK_ORIENTATION(VERTICAL)));
    tr_box_append(*layout, *mode_);
    tr_set_child(*button_, *layout);
    tr_show_all(*layout);
    button_->set_hexpand(true);
    tr_box_append(widget_, *button_);

    popover_destroy_conn_ = gtr_popover_attach(popover_, *button_);

    button_->signal_clicked().connect(sigc::mem_fun(*this, &Impl::on_clicked));

    entry_->set_hexpand(true);
    // before the default handler, so `selection_changed` reports the edit before the dialog responds
    entry_->signal_activate().connect(sigc::mem_fun(*this, &Impl::commit_entry), false);
    entry_->signal_changed().connect([this] {
        if (!setting_entry_text_) {
            entry_edited_ = true;
            text_edited_.emit();
        }
    });
    gtr_widget_on_focus_leave(*entry_, sigc::mem_fun(*this, &Impl::commit_entry));
    entry_->signal_unmap().connect(sigc::mem_fun(*this, &Impl::commit_entry));
    tr_box_append(widget_, *entry_);

    auto* const entry_menu_image = Gtk::make_managed<Gtk::Image>();
    tr_image_set_from_icon_name(*entry_menu_image, "pan-down-symbolic");
    tr_set_child(*entry_menu_button_, *entry_menu_image);
    tr_show_all(*entry_menu_image);
    entry_menu_button_->set_tooltip_text(_("Recent Folders"));
    entry_menu_button_->signal_clicked().connect(sigc::mem_fun(*this, &Impl::popup_recent_menu));
    tr_box_append(widget_, *entry_menu_button_);

    entry_menu_destroy_conn_ = gtr_popover_attach(entry_menu_, *entry_menu_button_);

    update();
    update_mode();
    update_visibility();
}

PathButton::Impl::~Impl()
{
    if (icon_cancellable_) {
        icon_cancellable_->cancel();
        icon_cancellable_ = {};
    }

    // a native chooser isn't the window's child, so closing the window leaves it open
    close_dialog();

    entry_menu_destroy_conn_.disconnect();
    popover_destroy_conn_.disconnect();
    gtr_popover_unparent(entry_menu_);
    gtr_popover_unparent(popover_);
}

std::string PathButton::Impl::get_filename() const
{
    // a typed path counts before the field commits it, e.g. when a mnemonic accepts the dialog
    return browsable_ ? current_file_ : std::string{ entry_->get_text() };
}

void PathButton::Impl::set_filename(std::string const& value)
{
    // a browsing button already shows the path it holds, and update() would query its file again
    if (!browsable_ || value != current_file_) {
        current_file_ = value;
        update();
    }

    selection_changed_.emit();
}

void PathButton::Impl::set_recent_paths(std::vector<std::string> const& value)
{
    recent_paths_ = value;
    update_visibility();
}

void PathButton::Impl::set_session(tr::app::Session& core)
{
    auto const follow = [this, &core] {
        set_browsable(core.is_local_filesystem());
    };
    follow();
    type_changed_tag_ = core.type_changed.connect_scoped(follow);
    // a pick or typed path from before the stop would go to the next session, maybe on another machine
    stopped_tag_ = core.stopped.connect_scoped([this] {
        close_dialog();
        popover_.popdown();
        entry_menu_.popdown();
        set_entry_text(current_file_);
    });
}

void PathButton::Impl::set_activates_default(bool const value)
{
    entry_->set_activates_default(value);
}

void PathButton::Impl::set_browsable(bool const browsable)
{
    if (browsable_ == browsable) {
        return;
    }

    auto committed = false;
    if (!browsable_) {
        auto const text = std::string{ entry_->get_text() };
        if (std::exchange(entry_edited_, false) || text != current_file_) {
            current_file_ = text;
            committed = true;
        }
    }

    close_dialog();
    popover_.popdown();
    entry_menu_.popdown();

    browsable_ = browsable;
    update();
    update_visibility();

    if (committed) {
        selection_changed_.emit();
    }
}

void PathButton::Impl::add_filter(Glib::RefPtr<Gtk::FileFilter> const& value)
{
    filters_.push_back(value);
}

sigc::signal<void()>& PathButton::Impl::signal_selection_changed()
{
    return selection_changed_;
}

sigc::signal<void()>& PathButton::Impl::signal_text_edited()
{
    return text_edited_;
}

bool PathButton::Impl::mnemonic_activate(bool const group_cycling)
{
    if (browsable_) {
        return button_->mnemonic_activate(group_cycling);
    }

    return entry_->mnemonic_activate(group_cycling);
}

void PathButton::Impl::on_clicked()
{
    // with no recent paths to offer, e.g. for a file picker, act as a plain button
    if (recent_paths_.empty()) {
        show_dialog();
        return;
    }

    popup_recent_menu();
}

// Commits typing even when it ends as `current_file_` began: the caller may hold another path by now.
void PathButton::Impl::commit_entry()
{
    if (auto const text = std::string{ entry_->get_text() }; std::exchange(entry_edited_, false) || text != current_file_) {
        set_filename(text);
    }
}

void PathButton::Impl::set_entry_text(std::string const& text)
{
    auto const was_setting = std::exchange(setting_entry_text_, true);
    entry_->set_text(text);
    setting_entry_text_ = was_setting;
    entry_edited_ = false;
}

void PathButton::Impl::popup_recent_menu()
{
    auto& popover = browsable_ ? popover_ : entry_menu_;
    auto* const box = Gtk::make_managed<Gtk::Box>(TR_GTK_ORIENTATION(VERTICAL), 0);

    for (auto const& path : recent_paths_) {
        auto const display_path = Glib::filename_display_name(path);
        auto* const path_label = Gtk::make_managed<Gtk::Label>(display_path);
        path_label->set_halign(TR_GTK_ALIGN(START));
        path_label->set_ellipsize(TR_PANGO_ELLIPSIZE_MODE(START));
        path_label->set_max_width_chars(40);

        auto* const row = Gtk::make_managed<Gtk::Button>();
        tr_set_child(*row, *path_label);
        tr_button_set_flat(*row);
        row->set_tooltip_text(display_path);
        row->signal_clicked().connect([this, &popover, path] {
            popover.popdown();
            set_filename(path);
        });
        tr_box_append(*box, *row);
    }

    if (browsable_) {
        tr_box_append(*box, *Gtk::make_managed<Gtk::Separator>(TR_GTK_ORIENTATION(HORIZONTAL)));

        auto* const other_label = Gtk::make_managed<Gtk::Label>(_("Other…"));
        other_label->set_halign(TR_GTK_ALIGN(START));

        auto* const other = Gtk::make_managed<Gtk::Button>();
        tr_set_child(*other, *other_label);
        tr_button_set_flat(*other);
        other->signal_clicked().connect([this] {
            popover_.popdown();
            show_dialog();
        });
        tr_box_append(*box, *other);
    }

    gtr_popover_set_child(popover, *box);
    tr_show_all(*box);
    popover.popup();
}

void PathButton::Impl::show_dialog()
{
    close_dialog();

    auto const title = title_.get_value();

    dialog_ = Gtk::FileChooserNative::create(
        !title.empty() ? title : _("Select File"),
        action_.get_value(),
        _("_Open"),
        _("_Cancel"));
    dialog_->set_transient_for(gtr_widget_get_window(widget_));
    dialog_->set_modal(true);

    if (!current_file_.empty()) {
        try {
            dialog_->set_file(Gio::File::create_for_path(current_file_));
        } catch (Glib::Error const& e) {
            tr_logAddDebug(fmt::format("Couldn't select file '{}': {}", current_file_, TR_GLIB_EXCEPTION_WHAT(e)));
        }
    }

    for (auto const& filter : filters_) {
        dialog_->add_filter(filter);
    }

    dialog_->signal_response().connect(sigc::mem_fun(*this, &Impl::on_dialog_response));
    dialog_->show();
}

void PathButton::Impl::on_dialog_response(int const response)
{
    auto const dialog = std::exchange(dialog_, {});
    if (!dialog || response != TR_GTK_RESPONSE_TYPE(ACCEPT)) {
        return;
    }

    if (auto const file = dialog->get_file()) {
        if (auto const path = file->get_path(); !path.empty()) {
            set_filename(path);
        }
    }
}

void PathButton::Impl::close_dialog()
{
    if (auto const dialog = std::exchange(dialog_, {})) {
        gtr_native_dialog_destroy(*dialog);
    }
}

void PathButton::Impl::update()
{
    if (icon_cancellable_) {
        icon_cancellable_->cancel();
        icon_cancellable_ = {};
    }

    if (!browsable_) {
        // the path may be on another machine, so it is shown as typed
        if (entry_->get_text().raw() != current_file_) {
            set_entry_text(current_file_);
        } else {
            entry_edited_ = false;
        }
        return;
    }

    if (!current_file_.empty()) {
        auto const file = Gio::File::create_for_path(current_file_);
        icon_cancellable_ = Gio::Cancellable::create();
        file->query_info_async(
            [this, file, cancellable = icon_cancellable_](Glib::RefPtr<Gio::AsyncResult> const& res) {
                if (cancellable->is_cancelled()) {
                    return;
                }
                icon_cancellable_ = {};

                try {
                    if (auto const info = file->query_info_finish(res)) {
                        if (auto const icon = info->get_icon()) {
                            tr_image_set_from_gicon(*image_, icon);
                            return;
                        }
                    }

                    tr_image_set_from_icon_name(*image_, "image-missing");
                } catch (Glib::Error const&) {
                    tr_image_set_from_icon_name(*image_, "image-missing");
                }
            },
            icon_cancellable_,
            G_FILE_ATTRIBUTE_STANDARD_ICON);

        label_->set_text(Glib::filename_display_basename(current_file_));
        button_->set_tooltip_text(Glib::filename_display_name(current_file_));
    } else {
        tr_image_set_from_icon_name(*image_, "image-missing");
        label_->set_text(_("(None)"));
        button_->set_tooltip_text({});
    }
}

void PathButton::Impl::update_visibility()
{
    button_->set_visible(browsable_);
    entry_->set_visible(!browsable_);
    entry_menu_button_->set_visible(!browsable_ && !recent_paths_.empty());
}

void PathButton::Impl::update_mode()
{
    tr_image_set_from_icon_name(
        *mode_,
        action_.get_value() == TR_GTK_FILE_CHOOSER_ACTION(SELECT_FOLDER) ? "folder-open-symbolic" : "document-open-symbolic");
}

PathButton::PathButton()
    : Glib::ObjectBase(typeid(PathButton))
    , impl_(std::make_unique<Impl>(*this))
{
}

PathButton::PathButton(BaseObjectType* cast_item, Glib::RefPtr<Gtk::Builder> const& /*builder*/)
    : Glib::ObjectBase(typeid(PathButton))
    , BaseWidgetType(cast_item)
    , impl_(std::make_unique<Impl>(*this))
{
}

PathButton::~PathButton() = default;

void PathButton::set_recent_paths(std::vector<std::string> const& value)
{
    impl_->set_recent_paths(value);
}

void PathButton::set_browsable(bool const browsable)
{
    impl_->set_browsable(browsable);
}

void PathButton::set_session(tr::app::Session& core)
{
    impl_->set_session(core);
}

void PathButton::set_activates_default(bool const value)
{
    impl_->set_activates_default(value);
}

std::string PathButton::get_filename() const
{
    return impl_->get_filename();
}

void PathButton::set_filename(std::string const& value)
{
    impl_->set_filename(value);
}

void PathButton::add_filter(Glib::RefPtr<Gtk::FileFilter> const& value)
{
    impl_->add_filter(value);
}

sigc::signal<void()>& PathButton::signal_selection_changed()
{
    return impl_->signal_selection_changed();
}

sigc::signal<void()>& PathButton::signal_text_edited()
{
    return impl_->signal_text_edited();
}

bool PathButton::on_mnemonic_activate(bool const group_cycling)
{
    return impl_->mnemonic_activate(group_cycling);
}
