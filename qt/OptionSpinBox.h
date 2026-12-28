// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <algorithm> // std::clamp()
#include <optional>
#include <type_traits> // std::is_floating_point_v, std::remove_cvref_t
#include <utility> // std::declval(), std::move()

#include <QtCore/QObject>
#include <QtCore/QSignalBlocker>
#include <QtCore/QString>

#include <QtWidgets/QDoubleSpinBox>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QSpinBox>

#include <libtransmission-app/option-field.h>

// While the torrents differ, it is blank as Qt's `clear()` leaves it: the units stay,
// and its arrows step from the first torrent's value.
template<typename Base>
class OptionSpinBoxBase : public Base
{
public:
    using Value = std::remove_cvref_t<decltype(std::declval<Base const&>().value())>;

    explicit OptionSpinBoxBase(QWidget* const parent = nullptr)
        : Base{ parent }
    {
        // an emptied spin box keeps the field's value, not Qt's last typed number that commit() would send;
        // runs after the spin box's own handler, which was connected first
        QObject::connect(this->lineEdit(), &QLineEdit::textChanged, this, [this] {
            if (this->cleanText().isEmpty()) {
                redraw(true);
            }
        });
    }

    void setMixedDescription(QString description)
    {
        mixed_description_ = std::move(description);
    }

    // Shows `number`, unless the spin box already shows it: a refresh leaves the user's typing alone.
    // Emits `valueChanged()` if the value changes, but sends nothing.
    void setNumber(tr::app::OptionNumber<Value> const& number)
    {
        if (field_.show({ .value = held(number.value), .mixed = number.mixed })) {
            redraw(field_.mixed());
        }
    }

    // Shows the field's number again, dropping any text typed into the spin box.
    void dropTyping()
    {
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
    // `value` as the spin box holds it: within range, and rounded to its decimals.
    // The field holds the same, so leaving the spin box untouched commits no change.
    [[nodiscard]] Value held(Value const value) const
    {
        auto const in_range = std::clamp(value, this->minimum(), this->maximum());
        if constexpr (std::is_floating_point_v<Value>) {
            return QString::number(in_range, 'f', this->decimals()).toDouble();
        } else {
            return in_range;
        }
    }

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
