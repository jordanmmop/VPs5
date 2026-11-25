#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QVBoxLayout>

#include "frontend/EmulatorBridge.h"
#include "frontend/Widgets.h"
#include "frontend/pages/Pages.h"
#include "graphics/VulkanProbe.h"

namespace ps5v::ui {

QString formatHz(double hz) {
    if (hz >= 1e9) return QStringLiteral("%1 GHz").arg(hz / 1e9, 0, 'f', 2);
    if (hz >= 1e6) return QStringLiteral("%1 MHz").arg(hz / 1e6, 0, 'f', 2);
    if (hz >= 1e3) return QStringLiteral("%1 kHz").arg(hz / 1e3, 0, 'f', 1);
    return QStringLiteral("%1 Hz").arg(hz, 0, 'f', 0);
}

DashboardPage::DashboardPage(EmulatorBridge& bridge, const diag::HostSystemInfo& host, QWidget* parent)
    : QWidget(parent), bridge_(bridge) {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(28, 24, 28, 24);
    root->setSpacing(18);

    // Hero.
    auto* hero = new QFrame(this);
    hero->setObjectName(QStringLiteral("Hero"));
    auto* heroLayout = new QVBoxLayout(hero);
    heroLayout->setContentsMargins(30, 26, 30, 26);
    auto* title = new QLabel(QStringLiteral("PS5 Virtual"), hero);
    title->setObjectName(QStringLiteral("HeroTitle"));
    auto* text = new QLabel(
        QStringLiteral("Environnement d'émulation expérimental. La machine actuellement émulée est une machine "
                       "pédagogique (processeur PVX-1) qui sert à construire et valider l'infrastructure : mémoire, "
                       "interruptions, ordonnancement, rendu, entrées, diagnostic."),
        hero);
    text->setObjectName(QStringLiteral("HeroText"));
    text->setWordWrap(true);
    auto* actions = new QHBoxLayout;
    auto* demo = new QPushButton(QStringLiteral("Lancer la démo graphique"), hero);
    demo->setObjectName(QStringLiteral("Primary"));
    auto* library = new QPushButton(QStringLiteral("Bibliothèque"), hero);
    auto* display = new QPushButton(QStringLiteral("Affichage"), hero);
    auto* diagnostics = new QPushButton(QStringLiteral("Diagnostic"), hero);
    actions->addWidget(demo);
    actions->addWidget(library);
    actions->addWidget(display);
    actions->addWidget(diagnostics);
    actions->addStretch();
    heroLayout->addWidget(title);
    heroLayout->addWidget(text);
    heroLayout->addSpacing(8);
    heroLayout->addLayout(actions);
    root->addWidget(hero);
    connect(demo, &QPushButton::clicked, this, &DashboardPage::launchDemo);
    connect(library, &QPushButton::clicked, this, &DashboardPage::openLibrary);
    connect(display, &QPushButton::clicked, this, &DashboardPage::openDisplay);
    connect(diagnostics, &QPushButton::clicked, this, &DashboardPage::openDiagnostics);

    // Honesty banner.
    auto* banner = new QFrame(this);
    banner->setObjectName(QStringLiteral("Banner"));
    auto* bannerLayout = new QHBoxLayout(banner);
    bannerLayout->setContentsMargins(16, 10, 16, 10);
    auto* bannerText = new QLabel(
        QStringLiteral("Aucun logiciel PS5 ne peut être exécuté à ce stade : le processeur x86-64, le système "
                       "d'exploitation et le GPU de la console ne sont pas encore émulés. Voir « Fonctionnalités »."),
        banner);
    bannerText->setObjectName(QStringLiteral("BannerText"));
    bannerText->setWordWrap(true);
    bannerLayout->addWidget(bannerText);
    root->addWidget(banner);

    // Live cards.
    auto* cards = new QGridLayout;
    cards->setSpacing(14);
    state_ = new StatCard(QStringLiteral("État"), this);
    program_ = new StatCard(QStringLiteral("Programme"), this);
    guestHz_ = new StatCard(QStringLiteral("Horloge invitée"), this);
    hostCpu_ = new StatCard(QStringLiteral("CPU hôte"), this);
    memory_ = new StatCard(QStringLiteral("Mémoire"), this);
    cards->addWidget(state_, 0, 0);
    cards->addWidget(program_, 0, 1);
    cards->addWidget(guestHz_, 0, 2);
    cards->addWidget(hostCpu_, 0, 3);
    cards->addWidget(memory_, 0, 4);
    root->addLayout(cards);

    // Host summary.
    root->addWidget(makeSectionTitle(QStringLiteral("Machine hôte"), this));
    auto* hostCard = new QFrame(this);
    hostCard->setObjectName(QStringLiteral("Card"));
    auto* hostLayout = new QVBoxLayout(hostCard);
    hostLayout->setContentsMargins(16, 12, 16, 12);
    const gfx::VulkanProbeResult vk = gfx::probeVulkan();
    QString gpu = QStringLiteral("Vulkan indisponible : %1").arg(QString::fromStdString(vk.error));
    if (!vk.devices.empty()) {
        gpu = QStringLiteral("%1 (%2, Vulkan %3)")
                  .arg(QString::fromStdString(vk.devices.front().name), QString::fromStdString(vk.devices.front().type),
                       QString::fromStdString(vk.devices.front().apiVersion));
    }
    const QString summary =
        QStringLiteral("<b>Système :</b> %1 (%2)<br><b>Processeur :</b> %3 — %4 cœurs logiques<br>"
                       "<b>Mémoire :</b> %5<br><b>GPU :</b> %6")
            .arg(QString::fromStdString(host.osPrettyName), QString::fromStdString(host.osVersion),
                 QString::fromStdString(host.cpuBrand), QString::number(host.logicalCores),
                 QString::fromStdString(diag::formatBytes(host.totalPhysicalMemory)), gpu.toHtmlEscaped());
    auto* summaryLabel = new QLabel(summary, hostCard);
    summaryLabel->setTextFormat(Qt::RichText);
    summaryLabel->setWordWrap(true);
    hostLayout->addWidget(summaryLabel);
    root->addWidget(hostCard);
    root->addStretch();

    connect(&bridge_, &EmulatorBridge::snapshotUpdated, this, &DashboardPage::refresh);
    connect(&bridge_, &EmulatorBridge::hostMetricsUpdated, this, &DashboardPage::refresh);
    refresh();
}

void DashboardPage::refresh() {
    const emu::MachineSnapshot& s = bridge_.snapshot();
    state_->setValue(QString::fromUtf8(emu::toString(s.mode).data()),
                     QStringLiteral("CPU : %1").arg(QString::fromUtf8(emu::toString(s.cpuState).data())));
    program_->setValue(s.hasProgram ? QString::fromStdString(s.programTitle) : QStringLiteral("aucun"),
                       s.hasProgram ? QStringLiteral("%1 instructions").arg(s.instructions) : QString());
    guestHz_->setValue(s.mode == emu::RunMode::Running ? formatHz(s.measuredCyclesPerSecond) : QStringLiteral("—"),
                       s.targetFrequencyHz ? QStringLiteral("mesurée — cible %1").arg(formatHz(static_cast<double>(s.targetFrequencyHz)))
                                           : QStringLiteral("mesurée — cible : illimitée"));
    const auto& h = bridge_.hostSample();
    hostCpu_->setValue(QStringLiteral("%1 %").arg(h.cpuPercentOfMachine, 0, 'f', 1),
                       QStringLiteral("processus — %1 % d'un cœur").arg(h.cpuPercentOfOneCore, 0, 'f', 0));
    memory_->setValue(QString::fromStdString(diag::formatBytes(h.residentBytes)),
                      QStringLiteral("ensemble résident du processus"));
}

}  // namespace ps5v::ui
