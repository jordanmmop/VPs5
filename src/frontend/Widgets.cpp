#include "frontend/Widgets.h"

#include <QPainter>
#include <QPainterPath>
#include <QVBoxLayout>

#include <algorithm>

#include "frontend/Theme.h"

namespace ps5v::ui {

QWidget* makePageHeader(const QString& title, const QString& subtitle, QWidget* parent) {
    auto* w = new QWidget(parent);
    auto* l = new QVBoxLayout(w);
    l->setContentsMargins(0, 0, 0, 8);
    l->setSpacing(2);
    auto* t = new QLabel(title, w);
    t->setObjectName(QStringLiteral("PageTitle"));
    auto* s = new QLabel(subtitle, w);
    s->setObjectName(QStringLiteral("PageSubtitle"));
    s->setWordWrap(true);
    l->addWidget(t);
    l->addWidget(s);
    return w;
}

QLabel* makeSectionTitle(const QString& text, QWidget* parent) {
    auto* l = new QLabel(text, parent);
    l->setObjectName(QStringLiteral("SectionTitle"));
    return l;
}

// --- StatCard -----------------------------------------------------------------------
StatCard::StatCard(const QString& title, QWidget* parent) : QFrame(parent) {
    setObjectName(QStringLiteral("Card"));
    auto* l = new QVBoxLayout(this);
    l->setContentsMargins(16, 14, 16, 14);
    l->setSpacing(4);
    auto* t = new QLabel(title, this);
    t->setObjectName(QStringLiteral("CardTitle"));
    t->setWordWrap(true);
    value_ = new QLabel(QStringLiteral("—"), this);
    value_->setObjectName(QStringLiteral("CardValue"));
    detail_ = new QLabel(this);
    detail_->setObjectName(QStringLiteral("CardDetail"));
    detail_->setWordWrap(true);
    l->addWidget(t);
    l->addWidget(value_);
    l->addWidget(detail_);
    setMinimumWidth(170);
    setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
}

void StatCard::setValue(const QString& value, const QString& detail) {
    value_->setText(value);
    detail_->setText(detail);
}

// --- Sparkline --------------------------------------------------------------------------
Sparkline::Sparkline(const QString& title, const QString& unit, QColor color, QWidget* parent)
    : QWidget(parent), title_(title), unit_(unit), color_(color) {
    setMinimumHeight(100);
}

void Sparkline::addSample(double value) {
    samples_.push_back(value);
    while (samples_.size() > kCapacity) samples_.pop_front();
    update();
}

void Sparkline::clear() {
    samples_.clear();
    update();
}

void Sparkline::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const QRectF r = QRectF(rect()).adjusted(1, 1, -1, -1);
    p.setPen(QPen(color::kBorder, 1));
    p.setBrush(QColor(0x10, 0x14, 0x22));
    p.drawRoundedRect(r, 12, 12);

    p.setPen(color::kTextMuted);
    QFont f = font();
    f.setPointSizeF(8.5);
    p.setFont(f);
    p.drawText(r.adjusted(12, 8, -12, 0), Qt::AlignLeft | Qt::AlignTop, title_);
    const QString current = samples_.empty() ? QStringLiteral("—")
                                             : QStringLiteral("%1 %2").arg(samples_.back(), 0, 'f', 1).arg(unit_);
    f.setPointSizeF(11);
    f.setBold(true);
    p.setFont(f);
    p.setPen(color::kText);
    p.drawText(r.adjusted(12, 6, -12, 0), Qt::AlignRight | Qt::AlignTop, current);

    if (samples_.size() < 2) return;
    const QRectF plot = r.adjusted(12, 34, -12, -10);
    double maxV = fixedMax_;
    if (maxV <= 0) maxV = std::max(1e-9, *std::max_element(samples_.begin(), samples_.end()) * 1.15);
    QPainterPath line;
    for (std::size_t i = 0; i < samples_.size(); ++i) {
        const double x = plot.left() + plot.width() * static_cast<double>(i + kCapacity - samples_.size()) /
                                           static_cast<double>(kCapacity - 1);
        const double y = plot.bottom() - plot.height() * std::clamp(samples_[i] / maxV, 0.0, 1.0);
        if (i == 0) line.moveTo(x, y);
        else line.lineTo(x, y);
    }
    QPainterPath fill = line;
    fill.lineTo(line.currentPosition().x(), plot.bottom());
    fill.lineTo(line.elementAt(0).x, plot.bottom());
    fill.closeSubpath();
    QColor fc = color_;
    fc.setAlpha(45);
    p.fillPath(fill, fc);
    p.setPen(QPen(color_, 2));
    p.setBrush(Qt::NoBrush);
    p.drawPath(line);
}

// --- GamepadView -------------------------------------------------------------------------
GamepadView::GamepadView(QWidget* parent) : QWidget(parent) { setMinimumSize(420, 240); }

void GamepadView::setState(const input::GamepadState& state, input::PadFamily family) {
    state_ = state;
    family_ = family;
    update();
}

void GamepadView::paintEvent(QPaintEvent*) {
    using input::Button;
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const double w = width();
    const double h = height();
    const double s = std::min(w / 460.0, h / 260.0);
    p.translate((w - 460 * s) / 2, (h - 260 * s) / 2);
    p.scale(s, s);

    // Body (generic, original silhouette).
    QPainterPath body;
    body.addRoundedRect(QRectF(40, 60, 380, 150), 70, 70);
    p.setPen(QPen(color::kBorder, 2));
    p.setBrush(QColor(0x17, 0x1C, 0x2C));
    p.drawPath(body);

    auto pressed = [&](Button b) { return (state_.buttons & input::bit(b)) != 0; };
    auto drawButton = [&](QPointF c, double r, Button b) {
        p.setPen(QPen(color::kBorder, 1.5));
        p.setBrush(pressed(b) ? color::kAccent : QColor(0x22, 0x29, 0x3F));
        p.drawEllipse(c, r, r);
        p.setPen(pressed(b) ? Qt::white : color::kTextMuted);
        QFont f = font();
        f.setPointSizeF(r > 12 ? 7.5 : 6.5);
        p.setFont(f);
        const QString label = QString::fromUtf8(input::buttonLabel(b, family_).data(),
                                                static_cast<int>(input::buttonLabel(b, family_).size()));
        p.drawText(QRectF(c.x() - 30, c.y() - r, 60, 2 * r), Qt::AlignCenter, label.left(6));
    };
    auto drawRect = [&](QRectF r, Button b, const QString& label) {
        p.setPen(QPen(color::kBorder, 1.5));
        p.setBrush(pressed(b) ? color::kAccent : QColor(0x22, 0x29, 0x3F));
        p.drawRoundedRect(r, 6, 6);
        p.setPen(pressed(b) ? Qt::white : color::kTextMuted);
        p.drawText(r, Qt::AlignCenter, label);
    };

    // Triggers (analog bars) and shoulders.
    auto trigger = [&](QRectF r, double v, const QString& label) {
        p.setPen(QPen(color::kBorder, 1.5));
        p.setBrush(QColor(0x22, 0x29, 0x3F));
        p.drawRoundedRect(r, 6, 6);
        QRectF fill = r;
        fill.setWidth(r.width() * std::clamp(v, 0.0, 1.0));
        p.setBrush(color::kAccent);
        p.setPen(Qt::NoPen);
        p.drawRoundedRect(fill, 6, 6);
        p.setPen(color::kText);
        p.drawText(r, Qt::AlignCenter, label);
    };
    trigger(QRectF(70, 8, 110, 20), state_.leftTrigger / 32767.0, QStringLiteral("L2 / LT"));
    trigger(QRectF(280, 8, 110, 20), state_.rightTrigger / 32767.0, QStringLiteral("R2 / RT"));
    drawRect(QRectF(70, 34, 110, 18), Button::L1, QStringLiteral("L1 / LB"));
    drawRect(QRectF(280, 34, 110, 18), Button::R1, QStringLiteral("R1 / RB"));

    // D-pad.
    drawRect(QRectF(97, 92, 22, 22), Button::DpadUp, QString());
    drawRect(QRectF(97, 136, 22, 22), Button::DpadDown, QString());
    drawRect(QRectF(75, 114, 22, 22), Button::DpadLeft, QString());
    drawRect(QRectF(119, 114, 22, 22), Button::DpadRight, QString());

    // Face buttons.
    drawButton(QPointF(350, 150), 15, Button::South);
    drawButton(QPointF(380, 120), 15, Button::East);
    drawButton(QPointF(320, 120), 15, Button::West);
    drawButton(QPointF(350, 90), 15, Button::North);

    // Centre buttons.
    drawButton(QPointF(195, 95), 10, Button::Back);
    drawButton(QPointF(265, 95), 10, Button::Start);
    drawButton(QPointF(230, 125), 11, Button::Guide);
    drawRect(QRectF(205, 66, 50, 14), Button::Touchpad, QString());

    // Sticks.
    auto stick = [&](QPointF c, int16_t x, int16_t y, Button click) {
        p.setPen(QPen(color::kBorder, 1.5));
        p.setBrush(pressed(click) ? QColor(0x1E, 0x2A, 0x4D) : QColor(0x10, 0x14, 0x22));
        p.drawEllipse(c, 30, 30);
        const QPointF knob(c.x() + 18.0 * x / 32767.0, c.y() + 18.0 * y / 32767.0);
        p.setBrush(color::kAccent);
        p.setPen(Qt::NoPen);
        p.drawEllipse(knob, 10, 10);
    };
    stick(QPointF(175, 170), state_.leftX, state_.leftY, Button::L3);
    stick(QPointF(285, 170), state_.rightX, state_.rightY, Button::R3);
}

}  // namespace ps5v::ui
