// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstdint> // int64_t
#include <functional>
#include <initializer_list>
#include <map>
#include <optional>

#include <sigslot/signal.hpp>

#include <QtCore/QPointer>

#include <libtransmission/types.h>

#include <libtransmission-app/prefs-form.h>

#include "BaseDialog.h"
#include "Prefs.h"
#include "Session.h"
#include "Timer.h"
#include "ui_PrefsDialog.h"

class QLocale;
class QMessageBox;
class QString;

class PrefsDialog : public BaseDialog
{
    Q_OBJECT

public:
    PrefsDialog(Session& session, Prefs& prefs, QWidget* parent = nullptr);
    ~PrefsDialog() override;
    PrefsDialog& operator=(PrefsDialog&&) = delete;
    PrefsDialog& operator=(PrefsDialog const&) = delete;
    PrefsDialog(PrefsDialog&&) = delete;
    PrefsDialog(PrefsDialog const&) = delete;

private:
    template<typename T>
    void set(tr_quark const key, T const& val)
    {
        prefs_.set(key, val);
        refreshPref(key);
    }

    void refreshPref(tr_quark key);
    void refreshEnabled(tr_quark key);

    void portTestSetEnabled();
    void updatePortStatusLabel();
    [[nodiscard]] static QString getPortStatusText(tr::app::Session::PortStatus status);
    [[nodiscard]] static QString getScheduleDayText(tr_sched_day day, QLocale const& locale);

    void onUpdateBlocklistClicked();
    void onBlocklistUpdated(int64_t rule_count) const;
    void onBlocklistUpdateFailed(std::optional<tr::app::RequestError> const& error) const;
    void updateBlocklistLabel();
    void updateLocality();
    void updateRemoteTab();

    template<typename T, typename W, typename Setter>
    void addUpdater(W* w, tr_quark key, Setter setter);
    template<typename T, typename W, typename Setter, typename Signal>
    void bind(W* w, tr_quark key, Setter setter, Signal signal);
    void bindEnabled(QWidgetList const& widgets, std::initializer_list<tr_quark> keys);

    template<typename T, typename W, typename Setter, typename Signal>
    void bindForm(W* w, tr_quark key, Setter setter, Signal signal);
    void bindFormEnabled(QWidgetList const& widgets, tr_quark key);
    template<typename T>
    void initFormCombo(QComboBox* w, tr_quark key);
    template<typename T, typename Spin>
    void initFormSpin(Spin* w, tr_quark key);
    void initFormWidget(PathButton* w, tr_quark key);
    void initFormWidget(QCheckBox* w, tr_quark key);
    void initFormWidget(QDoubleSpinBox* w, tr_quark key);
    void initFormWidget(QLineEdit* w, tr_quark key);
    void initFormWidget(QSpinBox* w, tr_quark key);
    void initFormWidget(QTimeEdit* w, tr_quark key);

    template<typename T>
    void initCombo(QComboBox* w, tr_quark key);
    void initWidget(FreeSpaceLabel* w, tr_quark key);
    void initWidget(QCheckBox* w, tr_quark key);
    void initWidget(QLineEdit* w, tr_quark key);
    void initWidget(QPlainTextEdit* w, tr_quark key);
    void initWidget(QSpinBox* w, tr_quark key);

    void initDownloadingTab();
    void initSeedingTab();
    void initSpeedTab();
    void initPrivacyTab();
    void initNetworkTab();
    void initDesktopTab();
    void initRemoteTab();

    Session& session_;
    Prefs& prefs_;

    QtTimerMaker timer_maker_;
    tr::app::PrefsForm form_{ prefs_, session_, timer_maker_ };

    Ui::PrefsDialog ui_ = {};

    std::multimap<tr_quark, std::function<void()>> updaters_;

    // each form control's enable rule, applied to it and its buddies, by the control's key
    std::multimap<tr_quark, std::function<void()>> enablers_;

    // the box showing the latest blocklist update, while it is open
    QPointer<QMessageBox> blocklist_box_;

    sigslot::scoped_connection type_changed_connection_;
    sigslot::scoped_connection source_changed_connection_;
    sigslot::scoped_connection session_connection_;
    sigslot::scoped_connection stopped_connection_;
    sigslot::scoped_connection port_test_connection_;
    sigslot::scoped_connection blocklist_updated_connection_;
    sigslot::scoped_connection blocklist_update_failed_connection_;
    sigslot::scoped_connection form_value_connection_;
    sigslot::scoped_connection form_enabled_connection_;
};
