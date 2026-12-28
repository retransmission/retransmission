// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <array>
#include <cstdint> // int64_t
#include <optional>

#include <sigslot/signal.hpp>

#include <QtCore/QPointer>

#include <libtransmission/types.h>

#include <libtransmission-app/prefs-form.h>
#include <libtransmission-app/prefs.h>
#include <libtransmission-app/session.h>

#include "BaseDialog.h"
#include "Timer.h"
#include "ui_PrefsDialog.h"

class QLocale;
class QMessageBox;
class QString;

class PrefsDialog : public BaseDialog
{
    Q_OBJECT

public:
    PrefsDialog(tr::app::Session& session, tr::app::Prefs& prefs, QWidget* parent = nullptr);
    ~PrefsDialog() override;
    PrefsDialog& operator=(PrefsDialog&&) = delete;
    PrefsDialog& operator=(PrefsDialog const&) = delete;
    PrefsDialog(PrefsDialog&&) = delete;
    PrefsDialog(PrefsDialog const&) = delete;

private:
    void updatePortStatusLabel();
    [[nodiscard]] static QString getPortStatusText(tr::app::Session::PortStatus status);
    [[nodiscard]] static QString getScheduleDayText(tr_sched_day day, QLocale const& locale);
    [[nodiscard]] static QString getUnsupportedText(tr::app::PrefGate gate);

    void initListSection(tr::app::Session::ListKind kind);
    void onUpdateListClicked(tr::app::Session::ListKind kind);
    void onListUpdated(tr::app::Session::ListKind kind, int64_t count) const;
    void onListUpdateFailed(tr::app::Session::ListKind kind, std::optional<tr::app::RequestError> const& error) const;
    void updateListLabel(tr::app::Session::ListKind kind);
    void updateLocality();
    void updateWebClientButton();

    template<typename T, typename W, typename Signal>
    void bindEdits(W* w, tr_quark key, Signal signal);
    void bindFormEnabled(QWidgetList const& widgets, tr_quark key);
    template<typename T>
    void initFormCombo(QComboBox* w, tr_quark key);
    template<typename T, typename Spin>
    void initFormSpin(Spin* w, tr_quark key);
    void initFormWidget(PathButton* w, tr_quark key);
    void initFormWidget(QCheckBox* w, tr_quark key);
    void initFormWidget(QDoubleSpinBox* w, tr_quark key);
    void initFormWidget(QLineEdit* w, tr_quark key);
    void initFormWidget(QPlainTextEdit* w, tr_quark key);
    void initFormWidget(QSpinBox* w, tr_quark key);
    void initFormWidget(QTimeEdit* w, tr_quark key);

    void initDownloadingTab();
    void initSeedingTab();
    void initSpeedTab();
    void initPrivacyTab();
    void initNetworkTab();
    void initDesktopTab();
    void initRemoteTab();

    tr::app::Session& session_;
    tr::app::Prefs& prefs_;

    QtTimerMaker timer_maker_;
    tr::app::PrefsForm form_;
    tr::app::PrefsFormBinder binder_{ form_ };

    Ui::PrefsDialog ui_ = {};

    // the boxes showing the latest list updates, while they are open
    std::array<QPointer<QMessageBox>, std::size(tr::app::Session::ListKinds)> list_boxes_;

    sigslot::scoped_connection type_changed_connection_;
    sigslot::scoped_connection list_info_connection_;
    sigslot::scoped_connection web_client_connection_;
    sigslot::scoped_connection port_test_connection_;
    sigslot::scoped_connection list_updated_connection_;
    sigslot::scoped_connection list_update_failed_connection_;
    sigslot::scoped_connection stopped_connection_;
};
