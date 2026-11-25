#include <QDateTime>
#include <QGridLayout>
#include <QLabel>
#include <QTimer>
#include <QVBoxLayout>

#include "frontend/EmulatorBridge.h"
#include "frontend/Theme.h"
#include "frontend/Widgets.h"
#include "frontend/pages/Pages.h"

namespace ps5v::ui {

PerformancePage::PerformancePage(EmulatorBridge& bridge, QWidget* parent) : QWidget(parent), bridge_(bridge) {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(28, 24, 28, 24);
    root->setSpacing(14);
    root->addWidget(makePageHeader(
        QStringLiteral("Performances"),
        QStringLiteral("Toutes les valeurs sont mesurées (horloges système, compteurs du processus, requêtes "
                       "timestamp GPU). Aucune valeur n'est estimée ni simulée. Échantillonnage : 2 par seconde."),
        this));

    auto* cards = new QGridLayout;
    cards->setSpacing(12);
    hostCpu_ = new StatCard(QStringLiteral("CPU hôte (processus)"), this);
    memory_ = new StatCard(QStringLiteral("Mémoire consommée"), this);
    guestHz_ = new StatCard(QStringLiteral("Fréquence invitée"), this);
    mips_ = new StatCard(QStringLiteral("Instructions / s"), this);
    load_ = new StatCard(QStringLiteral("Charge du thread d'émulation"), this);
    present_ = new StatCard(QStringLiteral("Présentations écran"), this);
    gpu_ = new StatCard(QStringLiteral("Temps de rendu"), this);
    vsync_ = new StatCard(QStringLiteral("VSync invitées"), this);
    const QList<StatCard*> all{hostCpu_, memory_, guestHz_, mips_, load_, present_, gpu_, vsync_};
    for (int i = 0; i < all.size(); ++i) cards->addWidget(all[i], i / 4, i % 4);
    root->addLayout(cards);

    auto* graphs = new QGridLayout;
    graphs->setSpacing(12);
    cpuGraph_ = new Sparkline(QStringLiteral("CPU hôte (% d'un cœur)"), QStringLiteral("%"), color::kAccent, this);
    memGraph_ = new Sparkline(QStringLiteral("Mémoire résidente"), QStringLiteral("Mio"), color::kSuccess, this);
    hzGraph_ = new Sparkline(QStringLiteral("Fréquence invitée mesurée"), QStringLiteral("MHz"), color::kWarning, this);
    frameGraph_ = new Sparkline(QStringLiteral("Intervalle entre présentations"), QStringLiteral("ms"), color::kDanger, this);
    graphs->addWidget(cpuGraph_, 0, 0);
    graphs->addWidget(memGraph_, 0, 1);
    graphs->addWidget(hzGraph_, 1, 0);
    graphs->addWidget(frameGraph_, 1, 1);
    root->addLayout(graphs, 1);

    auto* timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, &PerformancePage::sample);
    timer->start(500);
}

void PerformancePage::sample() {
    const auto& h = bridge_.hostSample();
    const emu::MachineSnapshot& s = bridge_.snapshot();
    const bool running = s.mode == emu::RunMode::Running;

    hostCpu_->setValue(QStringLiteral("%1 %").arg(h.cpuPercentOfMachine, 0, 'f', 1),
                       QStringLiteral("%1 % d'un cœur logique").arg(h.cpuPercentOfOneCore, 0, 'f', 0));
    memory_->setValue(QString::fromStdString(diag::formatBytes(h.residentBytes)),
                      QStringLiteral("privée : %1").arg(QString::fromStdString(diag::formatBytes(h.privateBytes))));
    guestHz_->setValue(running ? formatHz(s.measuredCyclesPerSecond) : QStringLiteral("—"),
                       s.targetFrequencyHz ? QStringLiteral("cible : %1").arg(formatHz(static_cast<double>(s.targetFrequencyHz)))
                                           : QStringLiteral("cible : illimitée"));
    mips_->setValue(running ? QStringLiteral("%1 M").arg(s.measuredInstructionsPerSecond / 1e6, 0, 'f', 2) : QStringLiteral("—"),
                    QStringLiteral("instructions PVX-1 exécutées"));
    load_->setValue(running ? QStringLiteral("%1 %").arg(s.emulationLoad * 100.0, 0, 'f', 0) : QStringLiteral("—"),
                    QStringLiteral("temps passé à exécuter le code invité"));

    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const double dt = lastSampleMs_ != 0 && nowMs > lastSampleMs_ ? static_cast<double>(nowMs - lastSampleMs_) / 1000.0 : 0.0;
    const double vsyncRate = dt > 0 && s.vsyncs >= lastVsyncs_ ? static_cast<double>(s.vsyncs - lastVsyncs_) / dt : 0.0;
    lastVsyncs_ = s.vsyncs;
    vsync_->setValue(running ? QStringLiteral("%1 /s").arg(vsyncRate, 0, 'f', 1) : QStringLiteral("—"),
                     QStringLiteral("%1 images invitées présentées").arg(s.framesPresented));

    gfx::RenderView* view = viewProvider_ ? viewProvider_() : nullptr;
    if (view) {
        const gfx::RenderStats r = view->stats();
        // Presentation rate counted over the sampling window (drops to 0 when the
        // display page is hidden and nothing is rendered).
        const uint64_t rendered = r.framesRendered >= lastFramesRendered_ ? r.framesRendered - lastFramesRendered_ : 0;
        const double presentRate = dt > 0 ? static_cast<double>(rendered) / dt : 0.0;
        lastFramesRendered_ = r.framesRendered;
        if (r.framesRendered == 0) {
            present_->setValue(QStringLiteral("0 /s"), QStringLiteral("%1 — aucune image rendue (page Affichage jamais ouverte)").arg(r.backend));
            gpu_->setValue(QStringLiteral("—"), QStringLiteral("aucune image rendue pour l'instant"));
        } else {
            present_->setValue(QStringLiteral("%1 /s").arg(presentRate, 0, 'f', 1),
                               presentRate > 0 ? QStringLiteral("%1 — intervalle moyen %2 ms").arg(r.backend).arg(r.presentIntervalMs, 0, 'f', 2)
                                               : QStringLiteral("%1 — affichage masqué : pas de rendu").arg(r.backend));
            gpu_->setValue(r.gpuFrameMs >= 0 ? QStringLiteral("%1 ms GPU").arg(r.gpuFrameMs, 0, 'f', 3)
                                             : QStringLiteral("%1 ms CPU").arg(r.cpuRecordMs, 0, 'f', 3),
                           r.gpuFrameMs >= 0 ? QStringLiteral("CPU : %1 ms par image (requêtes timestamp)").arg(r.cpuRecordMs, 0, 'f', 3)
                                             : QStringLiteral("GPU non mesurable sur ce moteur"));
            if (presentRate > 0) frameGraph_->addSample(r.presentIntervalMs);
        }
    }
    lastSampleMs_ = nowMs;

    cpuGraph_->addSample(h.cpuPercentOfOneCore);
    memGraph_->addSample(static_cast<double>(h.residentBytes) / (1024.0 * 1024.0));
    hzGraph_->addSample(running ? s.measuredCyclesPerSecond / 1e6 : 0.0);
}

}  // namespace ps5v::ui
