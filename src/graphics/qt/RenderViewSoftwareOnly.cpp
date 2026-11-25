// Used when PS5 Virtual is built with PS5V_WITH_VULKAN=OFF.
#include "core/Logger.h"
#include "graphics/qt/SoftwareRenderView.h"

namespace ps5v::gfx {

RenderView* createRenderView(RenderBackendChoice choice, QWidget* parent, QString* fallbackReason,
                             const QString& /*preferredGpu*/) {
    if (choice == RenderBackendChoice::Vulkan) {
        logWarning("Rendu", "Vulkan demande mais PS5 Virtual a ete compile sans Vulkan");
        if (fallbackReason) *fallbackReason = QStringLiteral("compile sans Vulkan (PS5V_WITH_VULKAN=OFF)");
    }
    return new SoftwareRenderView(parent);
}

}  // namespace ps5v::gfx
