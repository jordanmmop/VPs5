#pragma once

#include <QColor>
#include <QFrame>
#include <QLabel>
#include <QWidget>

#include <deque>

#include "input/Gamepad.h"

namespace ps5v::ui {

// Page header: big title + subtitle.
QWidget* makePageHeader(const QString& title, const QString& subtitle, QWidget* parent = nullptr);
QLabel* makeSectionTitle(const QString& text, QWidget* parent = nullptr);

// Rounded card showing one measured value.
class StatCard final : public QFrame {
    Q_OBJECT
public:
    StatCard(const QString& title, QWidget* parent = nullptr);
    void setValue(const QString& value, const QString& detail = QString());

private:
    QLabel* value_;
    QLabel* detail_;
};

// Small time-series graph of measured values (newest on the right).
class Sparkline final : public QWidget {
    Q_OBJECT
public:
    Sparkline(const QString& title, const QString& unit, QColor color, QWidget* parent = nullptr);
    void addSample(double value);
    void setFixedMaximum(double max) { fixedMax_ = max; }
    void clear();
    [[nodiscard]] QSize sizeHint() const override { return {320, 110}; }

protected:
    void paintEvent(QPaintEvent*) override;

private:
    QString title_;
    QString unit_;
    QColor color_;
    double fixedMax_ = 0.0;
    std::deque<double> samples_;
    static constexpr std::size_t kCapacity = 120;
};

// Live drawing of a gamepad state (buttons, sticks, triggers).
class GamepadView final : public QWidget {
    Q_OBJECT
public:
    explicit GamepadView(QWidget* parent = nullptr);
    void setState(const input::GamepadState& state, input::PadFamily family);
    [[nodiscard]] QSize sizeHint() const override { return {460, 260}; }

protected:
    void paintEvent(QPaintEvent*) override;

private:
    input::GamepadState state_;
    input::PadFamily family_ = input::PadFamily::Generic;
};

}  // namespace ps5v::ui
