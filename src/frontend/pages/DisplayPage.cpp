#include <QHBoxLayout>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QTimer>
#include <QVBoxLayout>

#include "core/Logger.h"
#include "frontend/EmulatorBridge.h"
#include "frontend/Widgets.h"
#include "frontend/pages/Pages.h"
#include "graphics/qt/SoftwareRenderView.h"
#if PS5V_HAS_VULKAN
#include "graphics/qt/VulkanRenderView.h"
#endif

namespace ps5v::ui {

DisplayPage::DisplayPage(EmulatorBridge& bridge, QWidget* parent) : QWidget(parent), bridge_(bridge) {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(28, 24, 28, 24);
    root->setSpacing(12);

    auto* header = new QHBoxLayout;
    auto* titles = new QVBoxLayout;
    title_ = new QLabel(QStringLiteral("Affichage"), this);
    title_->setObjectName(QStringLiteral("PageTitle"));
    status_ = new QLabel(this);
    status_->setObjectName(QStringLiteral("PageSubtitle"));
    titles->addWidget(title_);
    titles->addWidget(status_);
    header->addLayout(titles, 1);
    start_ = new QPushButton(QStringLiteral("Démarrer"), this);
    start_->setObjectName(QStringLiteral("Primary"));
    pause_ = new QPushButton(QStringLiteral("Pause"), this);
    step_ = new QPushButton(QStringLiteral("Pas à pas"), this);
    stop_ = new QPushButton(QStringLiteral("Arrêter"), this);
    auto* settings = new QPushButton(QStringLiteral("Configuration…"), this);
    for (QPushButton* b : {start_, pause_, step_, stop_, settings}) header->addWidget(b);
    root->addLayout(header);

    auto* body = new QHBoxLayout;
    auto* screen = new QFrame(this);
    screen->setObjectName(QStringLiteral("Card"));
    viewHost_ = new QVBoxLayout(screen);
    viewHost_->setContentsMargins(6, 6, 6, 6);
    body->addWidget(screen, 3);

    auto* side = new QVBoxLayout;
    side->addWidget(makeSectionTitle(QStringLiteral("Rendu (mesures réelles)"), this));
    renderInfo_ = new QLabel(this);
    renderInfo_->setObjectName(QStringLiteral("Muted"));
    renderInfo_->setWordWrap(true);
    renderInfo_->setTextFormat(Qt::RichText);
    renderInfo_->setMinimumWidth(260);
    side->addWidget(renderInfo_);
    side->addWidget(makeSectionTitle(QStringLiteral("Console de l'invité"), this));
    console_ = new QPlainTextEdit(this);
    console_->setObjectName(QStringLiteral("Mono"));
    console_->setReadOnly(true);
    console_->setMaximumBlockCount(2000);
    side->addWidget(console_, 1);
    auto* hint = new QLabel(
        QStringLiteral("Clavier : flèches = croix directionnelle, Z = A/Croix, X = B/Rond, A = X/Carré, "
                       "S = Y/Triangle, Entrée = Start/Options."),
        this);
    hint->setObjectName(QStringLiteral("Muted"));
    hint->setWordWrap(true);
    side->addWidget(hint);
    body->addLayout(side, 1);
    root->addLayout(body, 1);

    connect(start_, &QPushButton::clicked, &bridge_, &EmulatorBridge::start);
    connect(pause_, &QPushButton::clicked, &bridge_, &EmulatorBridge::pause);
    connect(step_, &QPushButton::clicked, &bridge_, &EmulatorBridge::step);
    connect(stop_, &QPushButton::clicked, &bridge_, &EmulatorBridge::stop);
    connect(settings, &QPushButton::clicked, this, &DisplayPage::openSettings);
    connect(&bridge_, &EmulatorBridge::snapshotUpdated, this, &DisplayPage::refreshControls);
    connect(&bridge_, &EmulatorBridge::frameUpdated, this, [this] {
        const emu::VideoFrame& f = bridge_.frame();
        if (view_) view_->setFrame(f.pixels.data(), static_cast<int>(f.width), static_cast<int>(f.height));
    });
    connect(&bridge_, &EmulatorBridge::displayCleared, this, [this] {
        if (view_) view_->clearFrame();
        console_->clear();
        consoleLength_ = 0;
    });
    auto* statsTimer = new QTimer(this);
    connect(statsTimer, &QTimer::timeout, this, &DisplayPage::refreshStats);
    statsTimer->start(500);

    recreateRenderView();
    refreshControls();
}

void DisplayPage::recreateRenderView() {
    if (view_) {
        viewHost_->removeWidget(view_->widget());
        delete view_->widget();
        view_ = nullptr;
    }
    QString reason;
    view_ = gfx::createRenderView(bridge_.config().renderBackend, this, &reason,
                                  QString::fromStdString(bridge_.config().gpuDevice));
    viewHost_->addWidget(view_->widget());
#if PS5V_HAS_VULKAN
    if (auto* vk = dynamic_cast<gfx::VulkanRenderView*>(view_)) {
        // Runtime Vulkan failures switch to the software view instead of leaving a black screen.
        connect(vk, &gfx::VulkanRenderView::renderingFailed, this, &DisplayPage::fallbackToSoftware);
    }
#endif
    if (!reason.isEmpty()) {
        logWarning("Rendu", "repli logiciel : {}", reason.toStdString());
    }
    const emu::VideoFrame& f = bridge_.frame();
    if (f.sequence != 0 && bridge_.snapshot().hasProgram) {
        view_->setFrame(f.pixels.data(), static_cast<int>(f.width), static_cast<int>(f.height));
    }
}

void DisplayPage::fallbackToSoftware(const QString& reason) {
    if (!view_ || dynamic_cast<gfx::SoftwareRenderView*>(view_)) return;  // already fell back
    logError("Rendu", "echec du rendu Vulkan ({}) : bascule vers le rendu logiciel", reason.toStdString());
    viewHost_->removeWidget(view_->widget());
    view_->widget()->deleteLater();
    view_ = new gfx::SoftwareRenderView(this);
    viewHost_->addWidget(view_->widget());
}

void DisplayPage::refreshControls() {
    const emu::MachineSnapshot& s = bridge_.snapshot();
    const bool running = s.mode == emu::RunMode::Running;
    title_->setText(s.hasProgram ? QString::fromStdString(s.programTitle) : QStringLiteral("Affichage"));
    QString st = QStringLiteral("%1 — CPU %2").arg(QString::fromUtf8(emu::toString(s.mode).data()),
                                                   QString::fromUtf8(emu::toString(s.cpuState).data()));
    if (s.cpuState == emu::CpuState::Faulted) st += QStringLiteral(" : ") + QString::fromStdString(s.fault.description);
    if (s.cpuState == emu::CpuState::Exited) st += QStringLiteral(" (code %1)").arg(s.exitCode);
    if (!s.hasProgram) st = QStringLiteral("Aucun programme chargé : scène de test du moteur de rendu.");
    status_->setText(st);
    start_->setEnabled(s.hasProgram && !running);
    start_->setText(s.mode == emu::RunMode::Paused ? QStringLiteral("Reprendre") : QStringLiteral("Démarrer"));
    pause_->setEnabled(running);
    step_->setEnabled(s.hasProgram && !running);
    stop_->setEnabled(s.hasProgram && s.mode != emu::RunMode::Stopped);

    const QString out = bridge_.guestConsole();
    if (out.size() != consoleLength_) {
        if (out.size() < consoleLength_) {
            console_->clear();
            consoleLength_ = 0;
        }
        console_->moveCursor(QTextCursor::End);
        console_->insertPlainText(out.mid(consoleLength_));
        consoleLength_ = static_cast<int>(out.size());
        console_->verticalScrollBar()->setValue(console_->verticalScrollBar()->maximum());
    }
}

void DisplayPage::refreshStats() {
    if (!view_) return;
    const gfx::RenderStats r = view_->stats();
    QString gpu = r.gpuFrameMs >= 0 ? QStringLiteral("%1 ms").arg(r.gpuFrameMs, 0, 'f', 3)
                                    : QStringLiteral("non mesurable (pas de requêtes timestamp)");
    renderInfo_->setText(
        QStringLiteral("<b>Moteur :</b> %1<br><b>Périphérique :</b> %2<br><b>Contenu :</b> %3<br>"
                       "<b>Présentations :</b> %4 /s (intervalle %5 ms)<br><b>Temps CPU / image :</b> %6 ms<br>"
                       "<b>Temps GPU / image :</b> %7<br><b>Images invitées reçues :</b> %8%9")
            .arg(r.backend.toHtmlEscaped(), r.device.toHtmlEscaped(),
                 r.showingTestScene ? QStringLiteral("scène de test") : QStringLiteral("framebuffer invité 320×180"))
            .arg(r.presentsPerSecond, 0, 'f', 1)
            .arg(r.presentIntervalMs, 0, 'f', 2)
            .arg(r.cpuRecordMs, 0, 'f', 3)
            .arg(gpu)
            .arg(r.guestFramesUploaded)
            .arg(r.lastError.isEmpty() ? QString() : QStringLiteral("<br><b>Erreur :</b> ") + r.lastError.toHtmlEscaped()));
}

}  // namespace ps5v::ui
