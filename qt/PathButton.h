// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <span>
#include <string>

#include <sigslot/signal.hpp>

#include <QtCore/QPointer>
#include <QtCore/QStringList>

#include <QtWidgets/QToolButton>

class QComboBox;
class QFileDialog;
class QLabel;
class QStackedWidget;

namespace tr::app
{
class Session;
} // namespace tr::app

class PathButton : public QToolButton
{
    Q_OBJECT

public:
    enum Mode : uint8_t { DirectoryMode, FileMode };

    explicit PathButton(QWidget* parent = nullptr);

    void setMode(Mode mode);
    void setTitle(QString const& title);
    void setNameFilter(QString const& name_filter);

    void setPath(QString const& path);
    void setRecentPaths(QStringList const& paths);

    // The path is `session`'s, so the file dialog closes when it stops: the next session
    // may be on another machine.
    void setSession(tr::app::Session& session);

    [[nodiscard]] constexpr auto const& path() const noexcept
    {
        return path_;
    }

    [[nodiscard]] QSize sizeHint() const override;

signals:
    void pathChanged(QString const& path);

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    void onClicked();
    void updateAppearance();

    [[nodiscard]] QString displayName() const;
    [[nodiscard]] bool isDirMode() const;
    [[nodiscard]] QString effectiveTitle() const;

    QString name_filter_;
    QString path_;
    QString title_;
    QPointer<QFileDialog> dialog_;
    Mode mode_ = DirectoryMode;
    sigslot::scoped_connection stopped_connection_;
};

// Chooses a folder on a session's machine: a PathButton while the session is local,
// or an editable QComboBox of recent folders while it is remote.
class LocationEdit
{
public:
    void init(
        QStackedWidget* stack,
        PathButton* button,
        QComboBox* combo,
        QLabel* label,
        QString const& initial_path,
        std::span<std::string const> recent_paths,
        bool is_local);

    void setRecentPaths(std::span<std::string const> paths);
    bool setLocal(bool is_local);

    [[nodiscard]] QString path() const;

private:
    QStackedWidget* stack_ = {};
    PathButton* button_ = {};
    QComboBox* combo_ = {};
    QLabel* label_ = {};
};
