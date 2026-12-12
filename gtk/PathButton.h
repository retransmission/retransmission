// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <gtkmm/box.h>
#include <gtkmm/builder.h>
#include <gtkmm/filefilter.h>

#include <glibmm/refptr.h>

#include <memory>
#include <string>
#include <vector>

namespace tr::app
{
class Session;
} // namespace tr::app

// Picks a path, offering the recent ones: a button that browses this machine,
// or a text field, as `set_browsable()` or `set_session()` says.
class PathButton : public Gtk::Box
{
    using BaseWidgetType = Gtk::Box;

public:
    PathButton();
    PathButton(BaseObjectType* cast_item, Glib::RefPtr<Gtk::Builder> const& builder);
    PathButton(PathButton&&) = delete;
    PathButton(PathButton const&) = delete;
    PathButton& operator=(PathButton&&) = delete;
    PathButton& operator=(PathButton const&) = delete;
    ~PathButton() override;

    void set_recent_paths(std::vector<std::string> const& value);

    // Whether the path is picked with the button, else typed into the text field,
    // e.g. text that may name something other than a file. The button by default.
    void set_browsable(bool browsable);

    // The path is `core`'s, so it is browsable only while the session's files are on this
    // machine, and text typed for it is dropped when the session stops, uncommitted.
    // Without a session, the path is this machine's.
    void set_session(tr::app::Session& core);

    // Whether pressing Enter in the text field activates the enclosing dialog's default widget.
    void set_activates_default(bool value);

    [[nodiscard]] std::string get_filename() const;
    void set_filename(std::string const& value);

    void add_filter(Glib::RefPtr<Gtk::FileFilter> const& value);

    // when the path changes: `set_filename()`, a pick from the recent ones or by browsing,
    // or an edit the text field commits: on Enter, when it loses focus or unmaps, or when the button replaces it
    [[nodiscard]] sigc::signal<void()>& signal_selection_changed();

    // when the user types in the text field, before the edit commits; `get_filename()` has the text
    [[nodiscard]] sigc::signal<void()>& signal_text_edited();

protected:
    bool on_mnemonic_activate(bool group_cycling) override;

private:
    class Impl;
    std::unique_ptr<Impl> const impl_;
};
