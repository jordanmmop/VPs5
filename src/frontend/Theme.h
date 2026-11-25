#pragma once

#include <QColor>
#include <QIcon>

class QApplication;

namespace ps5v::ui {

// Original dark theme (no proprietary assets): deep blue-black surfaces,
// a single blue accent, rounded cards.
namespace color {
inline const QColor kBackground{0x0A, 0x0C, 0x14};
inline const QColor kSurface{0x13, 0x17, 0x24};
inline const QColor kSurfaceRaised{0x1B, 0x21, 0x33};
inline const QColor kBorder{0x26, 0x2D, 0x44};
inline const QColor kText{0xE8, 0xEC, 0xF5};
inline const QColor kTextMuted{0x8A, 0x93, 0xAD};
inline const QColor kAccent{0x3D, 0x7B, 0xFF};
inline const QColor kSuccess{0x3C, 0xC9, 0x8A};
inline const QColor kWarning{0xF2, 0xB1, 0x3C};
inline const QColor kDanger{0xF0, 0x5A, 0x6A};
}  // namespace color

void applyDarkTheme(QApplication& app);
// Application icon drawn at runtime (geometric mark, no bitmap asset).
QIcon makeAppIcon();

}  // namespace ps5v::ui
