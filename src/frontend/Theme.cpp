#include "frontend/Theme.h"

#include <QApplication>
#include <QFont>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPixmap>
#include <QStyleFactory>

namespace ps5v::ui {

void applyDarkTheme(QApplication& app) {
    app.setStyle(QStyleFactory::create(QStringLiteral("Fusion")));
    QPalette p;
    p.setColor(QPalette::Window, color::kBackground);
    p.setColor(QPalette::WindowText, color::kText);
    p.setColor(QPalette::Base, color::kSurface);
    p.setColor(QPalette::AlternateBase, color::kSurfaceRaised);
    p.setColor(QPalette::Text, color::kText);
    p.setColor(QPalette::Button, color::kSurfaceRaised);
    p.setColor(QPalette::ButtonText, color::kText);
    p.setColor(QPalette::Highlight, color::kAccent);
    p.setColor(QPalette::HighlightedText, Qt::white);
    p.setColor(QPalette::ToolTipBase, color::kSurfaceRaised);
    p.setColor(QPalette::ToolTipText, color::kText);
    p.setColor(QPalette::PlaceholderText, color::kTextMuted);
    p.setColor(QPalette::Disabled, QPalette::Text, color::kTextMuted);
    p.setColor(QPalette::Disabled, QPalette::ButtonText, color::kTextMuted);
    app.setPalette(p);

    QFont font = app.font();
    font.setPointSizeF(10.0);
    app.setFont(font);

    app.setStyleSheet(QStringLiteral(R"(
        QMainWindow, QDialog { background: #0A0C14; }
        QWidget#Sidebar { background: #0E111B; border-right: 1px solid #1E2436; }
        QLabel#Brand { font-size: 17pt; font-weight: 700; color: #E8ECF5; padding: 18px 18px 2px 18px; }
        QLabel#BrandSub { color: #8A93AD; padding: 0 18px 16px 18px; font-size: 8.5pt; }
        QListWidget#Nav { background: transparent; border: none; outline: 0; padding: 4px 8px; }
        QListWidget#Nav::item { color: #AEB6CC; padding: 10px 14px; margin: 2px 0; border-radius: 10px; }
        QListWidget#Nav::item:hover { background: #171C2B; color: #E8ECF5; }
        QListWidget#Nav::item:selected { background: #1E2A4D; color: #FFFFFF; border-left: 3px solid #3D7BFF; }
        QLabel#PageTitle { font-size: 20pt; font-weight: 700; color: #E8ECF5; }
        QLabel#PageSubtitle { color: #8A93AD; }
        QLabel#SectionTitle { font-size: 11.5pt; font-weight: 600; color: #E8ECF5; margin-top: 6px; }
        QLabel#Muted { color: #8A93AD; }
        QFrame#Card { background: #13172A; border: 1px solid #232A40; border-radius: 14px; }
        QFrame#Hero { border-radius: 18px; border: 1px solid #263055;
                      background: qlineargradient(x1:0, y1:0, x2:1, y2:1, stop:0 #16224A, stop:0.55 #111833, stop:1 #0D1022); }
        QLabel#HeroTitle { font-size: 26pt; font-weight: 800; color: #FFFFFF; }
        QLabel#HeroText { color: #C4CCE4; font-size: 10.5pt; }
        QFrame#Banner { background: #2A2112; border: 1px solid #5C4718; border-radius: 10px; }
        QLabel#BannerText { color: #F6D58E; }
        QLabel#CardTitle { color: #8A93AD; font-size: 8.5pt; text-transform: uppercase; letter-spacing: 1px; }
        QLabel#CardValue { color: #FFFFFF; font-size: 17pt; font-weight: 700; }
        QLabel#CardDetail { color: #8A93AD; font-size: 8.5pt; }
        QPushButton { background: #1B2133; border: 1px solid #2A3250; border-radius: 9px; padding: 7px 16px; color: #E8ECF5; }
        QPushButton:hover { background: #232B44; border-color: #3D4A75; }
        QPushButton:pressed { background: #151A29; }
        QPushButton:disabled { color: #5A627A; border-color: #1F2538; }
        QPushButton#Primary { background: #3D7BFF; border: 1px solid #5A8FFF; color: white; font-weight: 600; }
        QPushButton#Primary:hover { background: #4C88FF; }
        QPushButton#Primary:disabled { background: #23345F; color: #8A99C2; }
        QLineEdit, QSpinBox, QComboBox, QPlainTextEdit, QTextBrowser {
            background: #0F1320; border: 1px solid #262D44; border-radius: 8px; padding: 5px; color: #E8ECF5;
            selection-background-color: #3D7BFF; }
        QPlainTextEdit#Mono, QTextBrowser#Mono { font-family: "Cascadia Mono", "Consolas", "DejaVu Sans Mono", monospace; font-size: 9pt; }
        QTableWidget, QListWidget#Library { background: #0F1320; border: 1px solid #232A40; border-radius: 10px;
            gridline-color: #1E2436; color: #E8ECF5; }
        QHeaderView::section { background: #151A2A; color: #8A93AD; border: none; border-bottom: 1px solid #232A40; padding: 6px; }
        QTableWidget::item:selected, QListWidget#Library::item:selected { background: #1E2A4D; }
        QListWidget#Library::item { padding: 10px; border-bottom: 1px solid #1A2032; }
        QTabWidget::pane { border: 1px solid #232A40; border-radius: 10px; top: -1px; }
        QTabBar::tab { background: transparent; color: #8A93AD; padding: 8px 14px; }
        QTabBar::tab:selected { color: #FFFFFF; border-bottom: 2px solid #3D7BFF; }
        QStatusBar { background: #0E111B; color: #8A93AD; border-top: 1px solid #1E2436; }
        QStatusBar QLabel { padding: 0 10px; }
        QScrollBar:vertical { background: transparent; width: 10px; }
        QScrollBar::handle:vertical { background: #262D44; border-radius: 5px; min-height: 30px; }
        QScrollBar::add-line, QScrollBar::sub-line { height: 0; }
        QCheckBox { color: #E8ECF5; }
        QGroupBox { border: 1px solid #232A40; border-radius: 10px; margin-top: 14px; padding-top: 10px; color: #E8ECF5; }
        QGroupBox::title { subcontrol-origin: margin; left: 12px; padding: 0 4px; color: #8A93AD; }
        QToolTip { background: #1B2133; color: #E8ECF5; border: 1px solid #2A3250; }
    )"));
}

QIcon makeAppIcon() {
    QPixmap pm(256, 256);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    QLinearGradient bg(0, 0, 256, 256);
    bg.setColorAt(0, QColor(0x2B, 0x5C, 0xE6));
    bg.setColorAt(1, QColor(0x12, 0x1A, 0x3A));
    p.setBrush(bg);
    p.setPen(Qt::NoPen);
    p.drawRoundedRect(QRectF(8, 8, 240, 240), 56, 56);
    // Stylised "V" made of two strokes + a small dot: an original mark.
    QPen pen(Qt::white, 26, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    p.setPen(pen);
    QPainterPath v;
    v.moveTo(70, 78);
    v.lineTo(128, 182);
    v.lineTo(186, 78);
    p.drawPath(v);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(0x9C, 0xC0, 0xFF));
    p.drawEllipse(QPointF(128, 70), 13, 13);
    return QIcon(pm);
}

}  // namespace ps5v::ui
