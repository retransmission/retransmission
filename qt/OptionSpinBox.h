// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <optional>
#include <type_traits> // std::remove_cvref_t
#include <utility> // std::declval(), std::move()

#include <QtCore/QObject>
#include <QtCore/QSignalBlocker>
#include <QtCore/QString>

#include <QtWidgets/QDoubleSpinBox>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QSpinBox>

#include <libtransmission-app/option-field.h>

// An Options tab spin box, shown and committed through a `tr::app::OptionField`.
// While the torrents differ, it is blank, as Qt's own `clear()` leaves it: the
// number goes, the units stay, and it holds the first torrent's value for its
// arrows to step from. Its accessible description then says so.
template<typename Base>
class OptionSpinBoxBase : public Base
{
public:
    using Value = std::remove_cvref_t<decltype(std::declval<Base const&>().value())>;

    explicit OptionSpinBoxBase(QWidget* const parent = nullptr)
        : Base{ parent }
    {
        // An emptied spin box keeps the field's value. Qt would keep the last
        // number typed, and commit() would send it. Runs after the spin box's
        // own handler, which was connected first.
        QObject::connect(this->lineEdit(), &QLineEdit::textChanged, this, [this] {
            if (this->cleanText().isEmpty()) {
                redraw(true);
            }
        });
    }

    // the accessible description while the torrents differ
    void setMixedDescription(QString description)
    {
        mixed_description_ = std::move(description);
    }

    // Shows `number`. Emits `valueChanged()` if the value changes, but sends nothing.
    void setNumber(tr::app::OptionNumber<Value> const& number)
    {
        // hold the value as the spin box does, within range and rounded to its
        // decimals, so that leaving the spin box untouched commits no change
        Base::setValue(number.value);
        field_.show({ .value = Base::value(), .mixed = number.mixed });
        redraw(field_.mixed());
    }

    // For `editingFinished()`, which also fires when focus only passes through:
    // returns the value to send to every torrent, if the user edited one.
    [[nodiscard]] std::optional<Value> commit()
    {
        auto const edit = this->hasAcceptableInput() ? std::optional{ Base::value() } : std::nullopt;
        auto const sent = field_.commit(edit);
        redraw(field_.mixed());
        return sent;
    }

private:
    void redraw(bool const blank)
    {
        Base::setValue(field_.value());
        if (blank) {
            // so the spin box doesn't take its empty text for an edit
            auto const blocker = QSignalBlocker{ this->lineEdit() };
            Base::clear();
        }

        this->setAccessibleDescription(field_.mixed() ? mixed_description_ : QString{});
    }

    tr::app::OptionField<Value> field_;
    QString mixed_description_;
};

class OptionSpinBox : public OptionSpinBoxBase<QSpinBox>
{
public:
    using OptionSpinBoxBase::OptionSpinBoxBase;
};

class OptionDoubleSpinBox : public OptionSpinBoxBase<QDoubleSpinBox>
{
public:
    using OptionSpinBoxBase::OptionSpinBoxBase;
};
