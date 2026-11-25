#include "frontend/SettingsDialog.h"

#include <QCheckBox>

#include <algorithm>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>

#include "graphics/VulkanProbe.h"
#include "host/HostMemory.h"

namespace ps5v::ui {

SettingsDialog::SettingsDialog(const EmulatorConfig& config, const QString& configPath,
                               const host::CpuTopology& topology, QWidget* parent)
    : QDialog(parent), base_(config) {
    setWindowTitle(QStringLiteral("Configuration — PS5 Virtual"));
    setMinimumWidth(560);
    auto* root = new QVBoxLayout(this);

    auto* machine = new QGroupBox(QStringLiteral("Machine expérimentale"), this);
    auto* mf = new QFormLayout(machine);
    ram_ = new QSpinBox(machine);
    ram_->setRange(1, 1024);
    ram_->setSuffix(QStringLiteral(" Mio"));
    frequencyMhz_ = new QSpinBox(machine);
    frequencyMhz_->setRange(1, 4000);
    frequencyMhz_->setSuffix(QStringLiteral(" MHz"));
    unthrottled_ = new QCheckBox(QStringLiteral("Sans limite (aussi vite que possible)"), machine);
    auto* freqRow = new QHBoxLayout;
    freqRow->addWidget(frequencyMhz_);
    freqRow->addWidget(unthrottled_);
    refresh_ = new QSpinBox(machine);
    refresh_->setRange(1, 240);
    refresh_->setSuffix(QStringLiteral(" Hz"));
    trace_ = new QCheckBox(QStringLiteral("Conserver les dernières instructions exécutées"), machine);
    traceDepth_ = new QSpinBox(machine);
    traceDepth_->setRange(16, 65536);
    mf->addRow(QStringLiteral("RAM invitée"), ram_);
    mf->addRow(QStringLiteral("Horloge cible"), freqRow);
    mf->addRow(QStringLiteral("Rafraîchissement (VSync)"), refresh_);
    mf->addRow(QStringLiteral("Trace des instructions"), trace_);
    mf->addRow(QStringLiteral("Profondeur de trace"), traceDepth_);
    root->addWidget(machine);

    auto* hardware = new QGroupBox(QStringLiteral("Matériel de ce PC"), this);
    auto* hf = new QFormLayout(hardware);
    cores_ = new QSpinBox(hardware);
    cores_->setRange(1, 8);
    cores_->setToolTip(QStringLiteral("Chaque cœur invité s'exécute sur son propre thread hôte."));
    auto* coresRow = new QHBoxLayout;
    coresRow->addWidget(cores_);
    auto* coresHint = new QLabel(QStringLiteral("ce PC : %1 cœurs physiques%2, %3 logiques")
                                     .arg(topology.physicalCores)
                                     .arg(topology.hybrid ? QStringLiteral(" (%1 performants)").arg(topology.performanceCores)
                                                          : QString())
                                     .arg(topology.logicalProcessors),
                                 hardware);
    coresHint->setObjectName(QStringLiteral("Muted"));
    coresRow->addWidget(coresHint, 1);
    priority_ = new QComboBox(hardware);
    priority_->addItem(QStringLiteral("Normale"), QStringLiteral("normal"));
    priority_->addItem(QStringLiteral("Au-dessus de la normale (recommandé)"), QStringLiteral("above_normal"));
    priority_->addItem(QStringLiteral("Haute"), QStringLiteral("high"));
    noThrottling_ = new QCheckBox(QStringLiteral("Désactiver le mode économie d'énergie pour les threads d'émulation"), hardware);
    pinThreads_ = new QCheckBox(QStringLiteral("Affinité stricte sur les cœurs performants (sinon simple indication)"), hardware);
    largePages_ = new QCheckBox(QStringLiteral("Pages larges pour la RAM invitée si autorisées"), hardware);
    largePages_->setToolTip(QString::fromStdString(host::queryLargePageSupport().reason));
    lockMemory_ = new QCheckBox(QStringLiteral("Verrouiller la RAM invitée en mémoire (jamais écrite sur disque)"), hardware);
    gpu_ = new QComboBox(hardware);
    gpu_->addItem(QStringLiteral("Automatique (GPU dédié en priorité)"), QStringLiteral("auto"));
    for (const auto& d : gfx::probeVulkan().devices) {
        gpu_->addItem(QStringLiteral("%1 (%2)").arg(QString::fromStdString(d.name), QString::fromStdString(d.type)),
                      QString::fromStdString(d.name));
    }
    hf->addRow(QStringLiteral("Cœurs invités"), coresRow);
    hf->addRow(QStringLiteral("Priorité des threads"), priority_);
    hf->addRow(QString(), noThrottling_);
    hf->addRow(QString(), pinThreads_);
    hf->addRow(QStringLiteral("Mémoire"), largePages_);
    hf->addRow(QString(), lockMemory_);
    hf->addRow(QStringLiteral("Carte graphique"), gpu_);
    root->addWidget(hardware);

    auto* video = new QGroupBox(QStringLiteral("Affichage et entrées"), this);
    auto* vf = new QFormLayout(video);
    backend_ = new QComboBox(video);
    backend_->addItem(QStringLiteral("Automatique (Vulkan, sinon logiciel)"), static_cast<int>(RenderBackendChoice::Auto));
    backend_->addItem(QStringLiteral("Vulkan"), static_cast<int>(RenderBackendChoice::Vulkan));
    backend_->addItem(QStringLiteral("Logiciel (QPainter)"), static_cast<int>(RenderBackendChoice::Software));
    keyboard_ = new QCheckBox(QStringLiteral("Utiliser le clavier comme manette"), video);
    deadzone_ = new QSpinBox(video);
    deadzone_->setRange(0, 50);
    deadzone_->setSuffix(QStringLiteral(" %"));
    vf->addRow(QStringLiteral("Moteur de rendu"), backend_);
    vf->addRow(QStringLiteral("Clavier"), keyboard_);
    vf->addRow(QStringLiteral("Zone morte des sticks"), deadzone_);
    root->addWidget(video);

    auto* misc = new QGroupBox(QStringLiteral("Journal et dossiers"), this);
    auto* of = new QFormLayout(misc);
    logLevel_ = new QComboBox(misc);
    logLevel_->addItems({QStringLiteral("trace"), QStringLiteral("debug"), QStringLiteral("info"), QStringLiteral("warning"),
                         QStringLiteral("error")});
    logToFile_ = new QCheckBox(QStringLiteral("Écrire le journal dans un fichier (au prochain démarrage)"), misc);
    homebrew_ = new QLineEdit(misc);
    homebrew_->setPlaceholderText(QStringLiteral("<dossier de l'exécutable>/homebrew"));
    auto* browse = new QPushButton(QStringLiteral("Parcourir…"), misc);
    auto* hbRow = new QHBoxLayout;
    hbRow->addWidget(homebrew_, 1);
    hbRow->addWidget(browse);
    of->addRow(QStringLiteral("Niveau de journal"), logLevel_);
    of->addRow(QString(), logToFile_);
    of->addRow(QStringLiteral("Dossier des programmes"), hbRow);
    root->addWidget(misc);

    auto* note = new QLabel(QStringLiteral("Fichier : %1\nModifier les cœurs, la RAM, l'horloge, le VSync, la trace ou les "
                                           "réglages matériels redémarre le programme en cours depuis son point d'entrée.")
                                .arg(QDir::toNativeSeparators(configPath)),
                            this);
    note->setObjectName(QStringLiteral("Muted"));
    note->setWordWrap(true);
    root->addWidget(note);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel | QDialogButtonBox::RestoreDefaults, this);
    buttons->button(QDialogButtonBox::Save)->setText(QStringLiteral("Enregistrer"));
    buttons->button(QDialogButtonBox::Save)->setObjectName(QStringLiteral("Primary"));
    buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("Annuler"));
    buttons->button(QDialogButtonBox::RestoreDefaults)->setText(QStringLiteral("Valeurs par défaut"));
    root->addWidget(buttons);

    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(buttons->button(QDialogButtonBox::RestoreDefaults), &QPushButton::clicked, this, [this] { load(EmulatorConfig{}); });
    connect(unthrottled_, &QCheckBox::toggled, frequencyMhz_, &QWidget::setDisabled);
    connect(trace_, &QCheckBox::toggled, traceDepth_, &QWidget::setEnabled);
    connect(browse, &QPushButton::clicked, this, [this] {
        const QString dir = QFileDialog::getExistingDirectory(this, QStringLiteral("Dossier des programmes"), homebrew_->text());
        if (!dir.isEmpty()) homebrew_->setText(dir);
    });
    load(config);
}

void SettingsDialog::load(const EmulatorConfig& c) {
    ram_->setValue(static_cast<int>(c.ramSizeMiB));
    unthrottled_->setChecked(c.cpuFrequencyHz == 0);
    frequencyMhz_->setValue(c.cpuFrequencyHz ? static_cast<int>(std::max<uint64_t>(1, c.cpuFrequencyHz / 1'000'000)) : 20);
    frequencyMhz_->setDisabled(c.cpuFrequencyHz == 0);
    refresh_->setValue(static_cast<int>(c.refreshRateHz));
    trace_->setChecked(c.instructionTrace);
    traceDepth_->setValue(static_cast<int>(c.traceDepth));
    traceDepth_->setEnabled(c.instructionTrace);
    backend_->setCurrentIndex(backend_->findData(static_cast<int>(c.renderBackend)));
    keyboard_->setChecked(c.keyboardAsGamepad);
    deadzone_->setValue(static_cast<int>(c.stickDeadzonePercent));
    logLevel_->setCurrentIndex(std::min(4, static_cast<int>(c.logLevel)));
    logToFile_->setChecked(c.logToFile);
    homebrew_->setText(QString::fromStdString(c.homebrewDirectory));
    cores_->setValue(static_cast<int>(c.guestCores));
    priority_->setCurrentIndex(std::max(0, priority_->findData(QString::fromStdString(c.threadPriority))));
    noThrottling_->setChecked(c.disablePowerThrottling);
    pinThreads_->setChecked(c.pinThreads);
    largePages_->setChecked(c.largePages);
    lockMemory_->setChecked(c.lockGuestMemory);
    int gpuIndex = gpu_->findData(QString::fromStdString(c.gpuDevice));
    if (gpuIndex < 0) {  // configured GPU not present any more: keep it visible
        gpu_->addItem(QStringLiteral("%1 (absent)").arg(QString::fromStdString(c.gpuDevice)), QString::fromStdString(c.gpuDevice));
        gpuIndex = gpu_->count() - 1;
    }
    gpu_->setCurrentIndex(gpuIndex);
}

EmulatorConfig SettingsDialog::result() const {
    EmulatorConfig c = base_;
    c.ramSizeMiB = static_cast<uint32_t>(ram_->value());
    c.cpuFrequencyHz = unthrottled_->isChecked() ? 0 : static_cast<uint64_t>(frequencyMhz_->value()) * 1'000'000;
    c.refreshRateHz = static_cast<uint32_t>(refresh_->value());
    c.instructionTrace = trace_->isChecked();
    c.traceDepth = static_cast<uint32_t>(traceDepth_->value());
    c.renderBackend = static_cast<RenderBackendChoice>(backend_->currentData().toInt());
    c.keyboardAsGamepad = keyboard_->isChecked();
    c.stickDeadzonePercent = static_cast<uint32_t>(deadzone_->value());
    c.logLevel = static_cast<LogLevel>(logLevel_->currentIndex());
    c.logToFile = logToFile_->isChecked();
    c.homebrewDirectory = homebrew_->text().trimmed().toStdString();
    c.guestCores = static_cast<uint32_t>(cores_->value());
    c.threadPriority = priority_->currentData().toString().toStdString();
    c.disablePowerThrottling = noThrottling_->isChecked();
    c.pinThreads = pinThreads_->isChecked();
    c.largePages = largePages_->isChecked();
    c.lockGuestMemory = lockMemory_->isChecked();
    c.gpuDevice = gpu_->currentData().toString().toStdString();
    return c;
}

}  // namespace ps5v::ui
