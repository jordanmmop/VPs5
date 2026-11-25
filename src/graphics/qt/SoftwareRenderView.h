#pragma once

#include <QElapsedTimer>
#include <QImage>
#include <QTimer>
#include <QWidget>

#include "graphics/qt/RenderView.h"

namespace ps5v::gfx {

// CPU fallback: scales the guest framebuffer with QPainter. Paint time and
// presentation interval are measured with QElapsedTimer.
class SoftwareRenderView final : public QWidget, public RenderView {
    Q_OBJECT
public:
    explicit SoftwareRenderView(QWidget* parent = nullptr);

    QWidget* widget() override { return this; }
    void setFrame(const uint8_t* bgra, int width, int height) override;
    void clearFrame() override;
    [[nodiscard]] RenderStats stats() const override;
    QImage grabFrame() override { return grab().toImage(); }

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    void drawTestScene(QPainter& p, const QRect& target);

    QImage frame_;
    bool hasFrame_ = false;
    QTimer animation_;
    QElapsedTimer clock_;
    QElapsedTimer sincePresent_;
    FrameStats intervals_{120};
    FrameStats paintTimes_{120};
    uint64_t frames_ = 0;
    uint64_t uploads_ = 0;
};

}  // namespace ps5v::gfx
