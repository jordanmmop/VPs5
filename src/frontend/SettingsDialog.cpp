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

namespace ps5v::ui {

SettingsDialog::SettingsDialog(const EmulatorConfig& config, const QString& configPath, QWidget* parent)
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

    auto* note = new QLabel(QStringLiteral("Fichier : %1\nModifier la RAM, l'horloge, le VSync ou la trace redémarre le "
                                           "programme en cours depuis son point d'entrée.")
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
    return c;
}

}  // namespace ps5v::ui
