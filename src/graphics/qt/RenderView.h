#pragma once

#include <QImage>
#include <QString>
#include <QWidget>

#include <cstdint>

#include "core/Config.h"
#include "graphics/FrameStats.h"

namespace ps5v::gfx {

// Real, measured rendering statistics (nothing is estimated).
struct RenderStats {
    QString backend;          // "Vulkan" / "Logiciel (QPainter)"
    QString device;           // GPU name, or "CPU"
    double presentIntervalMs = 0.0;  // average time between two presented frames
    double presentsPerSecond = 0.0;  // derived from the measured interval
    double cpuRecordMs = 0.0;        // CPU time to record/paint one frame
    double gpuFrameMs = -1.0;        // GPU time from timestamp queries (-1 = unavailable)
    uint64_t framesRendered = 0;
    uint64_t guestFramesUploaded = 0;
    bool showingTestScene = true;
    QString lastError;
};

// A widget that displays the guest framebuffer (BGRA8, 0xAARRGGBB words) or,
// when no guest frame is available, a procedural test scene.
class RenderView {
public:
    virtual ~RenderView() = default;
    virtual QWidget* widget() = 0;
    // Copies the pixels; called from the GUI thread.
    virtual void setFrame(const uint8_t* bgra, int width, int height) = 0;
    // Back to the test scene (no program running / display disabled).
    virtual void clearFrame() = 0;
    [[nodiscard]] virtual RenderStats stats() const = 0;
    // Reads back the last rendered image (validation screenshots).
    virtual QImage grabFrame() = 0;
};

// Creates the requested backend. With Auto or Vulkan, falls back to the
// software view if Vulkan is unavailable and explains why in `fallbackReason`.
// `preferredGpu` is a Vulkan device name, or "auto" for the best discrete GPU.
RenderView* createRenderView(RenderBackendChoice choice, QWidget* parent, QString* fallbackReason,
                             const QString& preferredGpu = QStringLiteral("auto"));

}  // namespace ps5v::gfx
