#include "graphics/qt/SoftwareRenderView.h"

#include <QLinearGradient>
#include <QPainter>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ps5v::gfx {

namespace {
// Largest 16:9 rectangle centred in `area`.
QRect letterbox(const QRect& area, int w, int h) {
    if (w <= 0 || h <= 0) return area;
    const double scale = std::min(area.width() / static_cast<double>(w), area.height() / static_cast<double>(h));
    const int tw = static_cast<int>(w * scale);
    const int th = static_cast<int>(h * scale);
    return QRect(area.x() + (area.width() - tw) / 2, area.y() + (area.height() - th) / 2, tw, th);
}
}  // namespace

SoftwareRenderView::SoftwareRenderView(QWidget* parent) : QWidget(parent) {
    setMinimumSize(320, 180);
    setAttribute(Qt::WA_OpaquePaintEvent);
    clock_.start();
    sincePresent_.start();
    // Continuous repaint at ~60 Hz, like the Vulkan view, so presentation stats are comparable.
    connect(&animation_, &QTimer::timeout, this, qOverload<>(&QWidget::update));
    animation_.start(16);
}

void SoftwareRenderView::setFrame(const uint8_t* bgra, int width, int height) {
    if (frame_.width() != width || frame_.height() != height) frame_ = QImage(width, height, QImage::Format_RGB32);
    // Format_RGB32 is 0xffRRGGBB per pixel = the guest's 0xAARRGGBB words (alpha ignored).
    for (int y = 0; y < height; ++y) {
        const auto rowBytes = static_cast<std::size_t>(width) * 4;
        std::memcpy(frame_.scanLine(y), bgra + static_cast<std::size_t>(y) * rowBytes, rowBytes);
    }
    hasFrame_ = true;
    ++uploads_;
}

void SoftwareRenderView::clearFrame() { hasFrame_ = false; }

RenderStats SoftwareRenderView::stats() const {
    RenderStats s;
    s.backend = QStringLiteral("Logiciel (QPainter)");
    s.device = QStringLiteral("CPU");
    s.presentIntervalMs = intervals_.average();
    s.presentsPerSecond = s.presentIntervalMs > 0 ? 1000.0 / s.presentIntervalMs : 0.0;
    s.cpuRecordMs = paintTimes_.average();
    s.gpuFrameMs = -1.0;
    s.framesRendered = frames_;
    s.guestFramesUploaded = uploads_;
    s.showingTestScene = !hasFrame_;
    return s;
}

void SoftwareRenderView::drawTestScene(QPainter& p, const QRect& target) {
    const double t = static_cast<double>(clock_.elapsed()) / 1000.0;
    QLinearGradient g(target.topLeft(), target.bottomRight());
    g.setColorAt(0.0, QColor::fromHsvF(static_cast<float>(std::fmod(t * 0.05, 1.0)), 0.6f, 0.35f));
    g.setColorAt(1.0, QColor::fromHsvF(static_cast<float>(std::fmod(t * 0.05 + 0.5, 1.0)), 0.6f, 0.20f));
    p.fillRect(target, g);
    p.setPen(QColor(140, 165, 255, 90));
    const double cellW = target.width() / 16.0;
    const double offset = std::fmod(t * 0.25 * cellW * 16.0 / 16.0, cellW);
    for (double x = target.left() - offset; x < target.right(); x += cellW) {
        p.drawLine(QPointF(x, target.top()), QPointF(x, target.bottom()));
    }
    for (int i = 0; i <= 9; ++i) {
        const double y = target.top() + i * target.height() / 9.0;
        p.drawLine(QPointF(target.left(), y), QPointF(target.right(), y));
    }
}

void SoftwareRenderView::paintEvent(QPaintEvent*) {
    QElapsedTimer paintTimer;
    paintTimer.start();
    QPainter p(this);
    p.fillRect(rect(), QColor(8, 9, 14));
    const QRect target = letterbox(rect(), 320, 180);
    if (hasFrame_) {
        p.drawImage(target, frame_);  // nearest-neighbour (no SmoothPixmapTransform hint)
    } else {
        drawTestScene(p, target);
    }
    p.end();
    paintTimes_.add(static_cast<double>(paintTimer.nsecsElapsed()) / 1e6);
    if (frames_ > 0) intervals_.add(static_cast<double>(sincePresent_.nsecsElapsed()) / 1e6);
    sincePresent_.restart();
    ++frames_;
}

}  // namespace ps5v::gfx
