// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <algorithm> // std::clamp()
#include <optional>
#include <type_traits>
#include <utility> // std::declval(), std::move()

#include <QtCore/QObject>
#include <QtCore/QSignalBlocker>
#include <QtCore/QString>

#include <QtWidgets/QDoubleSpinBox>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QSpinBox>

#include <libtransmission-app/option-field.h>

// A spin box for an option of one or more torrents. While they differ, it is blank as Qt's `clear()`
// leaves it: the units stay, and its arrows step from the first torrent's value.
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
            } else {
                unedited_ = this->hasAcceptableInput() ? std::nullopt : std::optional{ Base::value() };
            }
        });
        // e.g. a step, whose text Qt doesn't signal; Return signals even the number it puts back
        QObject::connect(this, qOverload<Value>(&Base::valueChanged), this, [this](Value const value) {
            if (unedited_ != value) {
                unedited_.reset();
            }
        });
    }

    void setMixedDescription(QString description)
    {
        mixed_description_ = std::move(description);
    }

    // Shows `number`, or leaves the user's typing alone if the field shows it already.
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
        auto const edit = unedited_ ? std::nullopt : std::optional{ Base::value() };
        auto const sent = field_.commit(edit);
        redraw(field_.mixed());
        return sent;
    }

private:
    // `value` as the spin box holds it, rounded to its decimals and within its range,
    // so that retyping the number shown commits no change
    [[nodiscard]] Value held(Value value) const
    {
        if constexpr (std::is_floating_point_v<Value>) {
            value = QString::number(value, 'f', this->decimals()).toDouble();
        }
        return std::clamp(value, this->minimum(), this->maximum());
    }

    void redraw(bool const blank)
    {
        Base::setValue(field_.value());
        if (blank) {
            // so the spin box doesn't take its empty text for an edit
            auto const blocker = QSignalBlocker{ this->lineEdit() };
            Base::clear();
        }

        unedited_ = Base::value();
        this->setAccessibleDescription(field_.mixed() ? mixed_description_ : QString{});
    }

    tr::app::OptionField<Value> field_;
    QString mixed_description_;
    std::optional<Value> unedited_; // set until the user enters a number: the one Qt holds, which commit() doesn't send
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
