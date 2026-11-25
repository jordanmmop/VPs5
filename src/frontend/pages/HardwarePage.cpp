#include <QApplication>
#include <QFontDatabase>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QTextBrowser>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

#include "emulator/system/Machine.h"
#include "frontend/EmulatorBridge.h"
#include "frontend/Widgets.h"
#include "frontend/pages/Pages.h"
#include "graphics/VulkanProbe.h"
#include "host/HardwareProfile.h"
#include "host/HostMemory.h"

namespace ps5v::ui {

namespace {
QString q(const std::string& s) { return QString::fromStdString(s).toHtmlEscaped(); }

QFrame* card(const QString& title, QLabel*& body, QWidget* parent) {
    auto* frame = new QFrame(parent);
    frame->setObjectName(QStringLiteral("Card"));
    auto* l = new QVBoxLayout(frame);
    l->setContentsMargins(16, 14, 16, 14);
    auto* t = new QLabel(title, frame);
    t->setObjectName(QStringLiteral("CardTitle"));
    body = new QLabel(frame);
    body->setTextFormat(Qt::RichText);
    body->setWordWrap(true);
    body->setTextInteractionFlags(Qt::TextSelectableByMouse);
    l->addWidget(t);
    l->addWidget(body);
    l->addStretch();
    return frame;
}
}  // namespace

HardwarePage::HardwarePage(EmulatorBridge& bridge, const diag::HostSystemInfo& host, QWidget* parent)
    : QWidget(parent), bridge_(bridge), host_(host) {
    auto* scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    auto* content = new QWidget(scroll);
    auto* root = new QVBoxLayout(content);
    root->setContentsMargins(28, 24, 28, 24);
    root->setSpacing(14);
    root->addWidget(makePageHeader(
        QStringLiteral("Matériel"),
        QStringLiteral("Ce que PS5 Virtual utilise réellement sur ce PC : cœurs du processeur (un thread par cœur "
                       "invité), mémoire, carte graphique et réglages des threads. Les charges affichées sont mesurées."),
        content));

    auto* cards = new QGridLayout;
    cards->setSpacing(12);
    cards->addWidget(card(QStringLiteral("Processeur"), cpu_, content), 0, 0);
    cards->addWidget(card(QStringLiteral("Mémoire"), memory_, content), 0, 1);
    cards->addWidget(card(QStringLiteral("Carte graphique"), gpu_, content), 0, 2);
    root->addLayout(cards);

    root->addWidget(makeSectionTitle(QStringLiteral("Cœurs invités en direct (charge des threads hôtes)"), content));
    auto* coresFrame = new QFrame(content);
    coresFrame->setObjectName(QStringLiteral("Card"));
    coresLayout_ = new QVBoxLayout(coresFrame);
    coresLayout_->setContentsMargins(16, 12, 16, 12);
    root->addWidget(coresFrame);

    root->addWidget(makeSectionTitle(QStringLiteral("Réglages appliqués aux threads d'émulation"), content));
    threads_ = new QPlainTextEdit(content);
    threads_->setObjectName(QStringLiteral("Mono"));
    threads_->setReadOnly(true);
    threads_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    threads_->setMinimumHeight(110);
    root->addWidget(threads_);

    root->addWidget(makeSectionTitle(QStringLiteral("Profil recommandé pour ce PC"), content));
    profile_ = new QTextBrowser(content);
    profile_->setMinimumHeight(170);
    profile_->setHtml(QStringLiteral(
        "<p>Le profil mesure la vitesse de l'interpréteur sur votre processeur (environ une demi-seconde), puis "
        "propose le nombre de cœurs invités, l'horloge cible, la mémoire, le GPU et les réglages des threads. "
        "Il est appliqué automatiquement au premier lancement.</p>"));
    root->addWidget(profile_);
    auto* buttons = new QHBoxLayout;
    auto* measure = new QPushButton(QStringLiteral("Mesurer ce PC et proposer un profil"), content);
    apply_ = new QPushButton(QStringLiteral("Appliquer et enregistrer"), content);
    apply_->setObjectName(QStringLiteral("Primary"));
    apply_->setEnabled(false);
    buttons->addWidget(measure);
    buttons->addWidget(apply_);
    buttons->addStretch();
    root->addLayout(buttons);
    root->addStretch();

    scroll->setWidget(content);
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->addWidget(scroll);

    connect(measure, &QPushButton::clicked, this, &HardwarePage::measureProfile);
    connect(apply_, &QPushButton::clicked, this, [this] {
        if (!pending_) return;
        emit profileAccepted(*pending_);
        apply_->setEnabled(false);
        profile_->append(QStringLiteral("<p><b>Profil appliqué et enregistré.</b></p>"));
    });
    auto* timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, [this] {
        if (isVisible()) refreshLive();
    });
    timer->start(500);
    auto* slow = new QTimer(this);
    connect(slow, &QTimer::timeout, this, [this] {
        if (isVisible()) refreshStatic();
    });
    slow->start(3000);
    refreshStatic();
    refreshLive();
}

void HardwarePage::refreshStatic() {
    const host::CpuTopology& t = bridge_.topology();
    const EmulatorConfig& c = bridge_.config();
    std::vector<std::string> missing;
    const bool zen2 = diag::hostHasZen2BaselineFeatures(host_, &missing);
    QString feats;
    for (const auto& f : host_.cpuFeatures) feats += QString::fromStdString(f) + QLatin1Char(' ');
    cpu_->setText(
        QStringLiteral("<b>%1</b><br>%2 cœurs physiques, %3 logiques%4%5<br>Extensions : %6<br>Extensions Zen 2 : %7<br>"
                       "<b>Utilisés : %8 cœur(s) invité(s) = %8 thread(s) hôte%9</b>")
            .arg(q(host_.cpuBrand))
            .arg(t.physicalCores)
            .arg(t.logicalProcessors)
            .arg(t.smt ? QStringLiteral(" (SMT)") : QString())
            .arg(t.hybrid ? QStringLiteral("<br>Hybride : %1 cœurs performants, %2 économes (non utilisés)")
                                .arg(t.performanceCores)
                                .arg(t.efficiencyCores)
                          : QString())
            .arg(feats.toHtmlEscaped())
            .arg(zen2 ? QStringLiteral("toutes présentes") : QStringLiteral("incomplètes"))
            .arg(c.guestCores)
            .arg(c.guestCores > 1 ? QStringLiteral(" en parallèle") : QString()));

    QString guestRam;
    bridge_.controller().withMachine([&](emu::Machine& m) {
        for (const auto& r : m.memory().regions()) {
            if (!r.mmio && r.name == "RAM") {
                guestRam = QStringLiteral("%1 — %2").arg(q(diag::formatBytes(r.size)), q(r.hostNotes));
            }
        }
    });
    const host::LargePageSupport lp = host::queryLargePageSupport();
    const auto& sample = bridge_.hostSample();
    memory_->setText(QStringLiteral("<b>%1</b> au total, %2 disponibles<br>RAM invitée : %3<br>Pages larges : %4<br>"
                                    "Processus PS5 Virtual : %5 résidents")
                         .arg(q(diag::formatBytes(host_.totalPhysicalMemory)),
                              q(diag::formatBytes(diag::queryHostSystemInfo().availablePhysicalMemory)), guestRam,
                              q(lp.reason), q(diag::formatBytes(sample.residentBytes))));

    static const gfx::VulkanProbeResult vk = gfx::probeVulkan();  // devices do not change while running
    QString gpus;
    const std::string chosen = c.gpuDevice == "auto" ? host::bestVulkanDevice(vk) : c.gpuDevice;
    for (const auto& d : vk.devices) {
        gpus += QStringLiteral("%1 <b>%2</b> — %3, %4, Vulkan %5<br>")
                    .arg(d.name == chosen ? QStringLiteral("▶") : QStringLiteral("·"), q(d.name), q(d.type),
                         q(diag::formatBytes(d.deviceLocalMemory)), q(d.apiVersion));
    }
    if (vk.devices.empty()) gpus = QStringLiteral("Vulkan indisponible : %1<br>").arg(q(vk.error));
    QString active;
    if (gfx::RenderView* view = viewProvider_ ? viewProvider_() : nullptr) {
        const gfx::RenderStats r = view->stats();
        active = QStringLiteral("<b>Rendu actuel : %1 sur %2</b>").arg(r.backend.toHtmlEscaped(), r.device.toHtmlEscaped());
    }
    gpu_->setText(gpus + active +
                  QStringLiteral("<br>Choix : %1").arg(c.gpuDevice == "auto" ? QStringLiteral("automatique (GPU dédié en priorité)")
                                                                              : q(c.gpuDevice)));
}

void HardwarePage::refreshLive() {
    const emu::MachineSnapshot& s = bridge_.snapshot();
    while (coreRows_.size() < static_cast<int>(s.cores.size())) {
        auto* row = new QWidget(this);
        auto* l = new QHBoxLayout(row);
        l->setContentsMargins(0, 2, 0, 2);
        auto* label = new QLabel(row);
        label->setMinimumWidth(300);
        auto* bar = new QProgressBar(row);
        bar->setRange(0, 100);
        bar->setTextVisible(true);
        l->addWidget(label);
        l->addWidget(bar, 1);
        coresLayout_->addWidget(row);
        coreRows_.append(row);
    }
    while (coreRows_.size() > static_cast<int>(s.cores.size())) delete coreRows_.takeLast();
    for (int i = 0; i < coreRows_.size(); ++i) {
        const emu::CoreSnapshot& c = s.cores[static_cast<std::size_t>(i)];
        auto* label = coreRows_[i]->findChild<QLabel*>();
        auto* bar = coreRows_[i]->findChild<QProgressBar*>();
        label->setText(QStringLiteral("Cœur invité %1 — %2 — %3 M instr./s")
                           .arg(i)
                           .arg(QString::fromUtf8(emu::toString(c.state).data()))
                           .arg(c.instructionsPerSecond / 1e6, 0, 'f', 1));
        bar->setValue(static_cast<int>(std::lround(std::min(1.0, c.hostLoad) * 100.0)));
        bar->setFormat(QStringLiteral("%p % d'un cœur hôte"));
    }
    QString reports;
    for (const auto& line : s.threadReports) reports += QString::fromStdString(line) + QLatin1Char('\n');
    if (reports.isEmpty()) reports = QStringLiteral("Les threads sont réglés au premier démarrage d'un programme.");
    if (threads_->toPlainText() != reports.trimmed()) threads_->setPlainText(reports.trimmed());
}

void HardwarePage::measureProfile() {
    QApplication::setOverrideCursor(Qt::WaitCursor);
    const bool wasRunning = bridge_.snapshot().mode == emu::RunMode::Running;
    if (wasRunning) bridge_.pause();  // measure without competing with the emulation threads
    const host::HardwareRecommendation rec =
        host::recommendConfig(bridge_.config(), diag::queryHostSystemInfo(), bridge_.topology(), gfx::probeVulkan(),
                              host::measureInterpreterCyclesPerSecond(0.5));
    if (wasRunning) bridge_.start();
    QApplication::restoreOverrideCursor();
    QString html = QStringLiteral("<ul>");
    for (const auto& r : rec.reasons) html += QStringLiteral("<li>%1</li>").arg(q(r));
    html += QStringLiteral("</ul><p>Appliquer ce profil redémarre le programme en cours.</p>");
    profile_->setHtml(html);
    pending_ = std::make_unique<EmulatorConfig>(rec.config);
    apply_->setEnabled(true);
}

}  // namespace ps5v::ui
