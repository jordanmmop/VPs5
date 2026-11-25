#include "frontend/MainWindow.h"

#include <QAbstractSpinBox>
#include <QApplication>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QDir>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPixmap>
#include <QPushButton>
#include <QScreen>
#include <QStackedWidget>
#include <QStatusBar>
#include <QVBoxLayout>

#include "frontend/EmulatorBridge.h"
#include "frontend/SettingsDialog.h"
#include "frontend/Theme.h"
#include "frontend/pages/Pages.h"
#include "ps5v/BuildInfo.h"

namespace ps5v::ui {

namespace {
struct PageDef {
    const char* key;
    QString label;
};
const QList<PageDef>& pageDefs() {
    static const QList<PageDef> defs = {
        {"dashboard", QStringLiteral("Tableau de bord")}, {"library", QStringLiteral("Bibliothèque")},
        {"display", QStringLiteral("Affichage")},         {"diagnostics", QStringLiteral("Diagnostic")},
        {"performance", QStringLiteral("Performances")},  {"hardware", QStringLiteral("Matériel")},
        {"x86", QStringLiteral("Analyse x86-64")},         {"logs", QStringLiteral("Journal")},
        {"controllers", QStringLiteral("Manettes")},      {"features", QStringLiteral("Fonctionnalités")},
        {"about", QStringLiteral("À propos")},
    };
    return defs;
}
}  // namespace

MainWindow::MainWindow(const EmulatorConfig& config, MainWindowOptions options, QWidget* parent)
    : QMainWindow(parent), config_(config), options_(std::move(options)), host_(diag::queryHostSystemInfo()) {
    setWindowTitle(QStringLiteral("PS5 Virtual %1 — environnement expérimental").arg(QLatin1String(build::kVersion)));
    setWindowIcon(makeAppIcon());
    resize(1440, 880);
    bridge_ = new EmulatorBridge(config_, this);

    auto* central = new QWidget(this);
    auto* layout = new QHBoxLayout(central);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    // Sidebar.
    auto* sidebar = new QWidget(central);
    sidebar->setObjectName(QStringLiteral("Sidebar"));
    sidebar->setFixedWidth(230);
    auto* side = new QVBoxLayout(sidebar);
    side->setContentsMargins(0, 0, 0, 12);
    auto* brand = new QLabel(QStringLiteral("PS5 Virtual"), sidebar);
    brand->setObjectName(QStringLiteral("Brand"));
    auto* brandSub = new QLabel(QStringLiteral("Émulation expérimentale · v%1").arg(QLatin1String(build::kVersion)), sidebar);
    brandSub->setObjectName(QStringLiteral("BrandSub"));
    nav_ = new QListWidget(sidebar);
    nav_->setObjectName(QStringLiteral("Nav"));
    for (const PageDef& p : pageDefs()) nav_->addItem(p.label);
    auto* settings = new QPushButton(QStringLiteral("Configuration…"), sidebar);
    side->addWidget(brand);
    side->addWidget(brandSub);
    side->addWidget(nav_, 1);
    auto* settingsRow = new QHBoxLayout;
    settingsRow->setContentsMargins(14, 0, 14, 0);
    settingsRow->addWidget(settings);
    side->addLayout(settingsRow);
    layout->addWidget(sidebar);

    // Pages (order matches pageDefs()).
    stack_ = new QStackedWidget(central);
    auto* dashboard = new DashboardPage(*bridge_, host_, stack_);
    library_ = new LibraryPage(*bridge_, stack_);
    display_ = new DisplayPage(*bridge_, stack_);
    auto* diagnostics = new DiagnosticsPage(*bridge_, host_, stack_);
    auto* performance = new PerformancePage(*bridge_, stack_);
    performance->setRenderViewProvider([this] { return display_->renderView(); });
    stack_->addWidget(dashboard);
    stack_->addWidget(library_);
    stack_->addWidget(display_);
    stack_->addWidget(diagnostics);
    stack_->addWidget(performance);
    auto* hardware = new HardwarePage(*bridge_, host_, stack_);
    hardware->setRenderViewProvider([this] { return display_->renderView(); });
    stack_->addWidget(hardware);
    x86_ = new X86AnalysisPage(stack_);
    stack_->addWidget(x86_);
    stack_->addWidget(new LogPage(options_.logSink, options_.logFilePath, stack_));
    stack_->addWidget(new ControllersPage(*bridge_, stack_));
    stack_->addWidget(new FeaturesPage(stack_));
    stack_->addWidget(new AboutPage(host_, stack_));
    layout->addWidget(stack_, 1);
    setCentralWidget(central);

    connect(nav_, &QListWidget::currentRowChanged, stack_, &QStackedWidget::setCurrentIndex);
    nav_->setCurrentRow(0);
    connect(settings, &QPushButton::clicked, this, &MainWindow::openSettings);
    connect(hardware, &HardwarePage::profileAccepted, this, [this](const EmulatorConfig& next) { applyAndSave(next); });
    connect(display_, &DisplayPage::openSettings, this, &MainWindow::openSettings);
    connect(dashboard, &DashboardPage::openLibrary, this, [this] { showPage(QStringLiteral("library")); });
    connect(dashboard, &DashboardPage::openDisplay, this, [this] { showPage(QStringLiteral("display")); });
    connect(dashboard, &DashboardPage::openDiagnostics, this, [this] { showPage(QStringLiteral("diagnostics")); });
    connect(dashboard, &DashboardPage::launchDemo, this, &MainWindow::launchDemo);
    connect(library_, &LibraryPage::programStarted, this, [this] { showPage(QStringLiteral("display")); });
    connect(bridge_, &EmulatorBridge::executionStopped, this, [this](const QString& reason) {
        statusBar()->showMessage(QStringLiteral("Exécution interrompue : %1").arg(reason), 8000);
    });

    // Status bar with live values.
    statusState_ = new QLabel(this);
    statusProgram_ = new QLabel(this);
    statusGuest_ = new QLabel(this);
    statusHost_ = new QLabel(this);
    statusBar()->addPermanentWidget(statusState_);
    statusBar()->addPermanentWidget(statusProgram_);
    statusBar()->addPermanentWidget(statusGuest_);
    statusBar()->addPermanentWidget(statusHost_);
    connect(bridge_, &EmulatorBridge::snapshotUpdated, this, &MainWindow::updateStatusBar);
    connect(bridge_, &EmulatorBridge::hostMetricsUpdated, this, &MainWindow::updateStatusBar);

    qApp->installEventFilter(this);
    logInfo("Frontend", "interface prete ({} pages)", stack_->count());
}

MainWindow::~MainWindow() { qApp->removeEventFilter(this); }

bool MainWindow::showPage(const QString& name) {
    const auto& defs = pageDefs();
    for (int i = 0; i < defs.size(); ++i) {
        if (name == QLatin1String(defs[i].key)) {
            nav_->setCurrentRow(i);
            return true;
        }
    }
    return false;
}

void MainWindow::analyzeX86(const QString& path, bool run) {
    x86_->analyze(path);
    showPage(QStringLiteral("x86"));
    if (run) x86_->execute(false);
}

bool MainWindow::loadAndStart(const QString& path, QString* error) {
    if (!bridge_->loadProgramFile(path, error)) return false;
    bridge_->start();
    showPage(QStringLiteral("display"));
    return true;
}

void MainWindow::launchDemo() {
    const QString dir = config_.homebrewDirectory.empty()
                            ? QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("homebrew"))
                            : QString::fromStdString(config_.homebrewDirectory);
    QString error;
    if (!loadAndStart(QDir(dir).filePath(QStringLiteral("gradient_demo.pvxasm")), &error)) {
        QMessageBox::warning(this, QStringLiteral("Démo introuvable"), error);
    }
}

void MainWindow::openSettings() {
    SettingsDialog dialog(config_, options_.configPath, bridge_->topology(), this);
    if (dialog.exec() != QDialog::Accepted) return;
    applyAndSave(dialog.result());
}

void MainWindow::applyAndSave(EmulatorConfig next) {
    for (const std::string& msg : validateConfig(next)) logWarning("Config", "{}", msg);
    std::string saveError;
    if (!saveConfigFile(next, options_.configPath.toStdString(), &saveError)) {
        QMessageBox::warning(this, QStringLiteral("Enregistrement impossible"), QString::fromStdString(saveError));
    }
    const bool backendChanged = next.renderBackend != config_.renderBackend || next.gpuDevice != config_.gpuDevice;
    const bool folderChanged = next.homebrewDirectory != config_.homebrewDirectory;
    config_ = next;
    const QString err = bridge_->applyConfig(next);
    if (!err.isEmpty()) QMessageBox::warning(this, QStringLiteral("Configuration refusée"), err);
    if (backendChanged) display_->recreateRenderView();
    if (folderChanged) library_->rescan();
    logInfo("Config", "configuration enregistree dans {}", options_.configPath.toStdString());
}

void MainWindow::updateStatusBar() {
    const emu::MachineSnapshot& s = bridge_->snapshot();
    statusState_->setText(QStringLiteral("● %1").arg(QString::fromUtf8(emu::toString(s.mode).data())));
    statusState_->setStyleSheet(s.mode == emu::RunMode::Running ? QStringLiteral("color:#3CC98A;")
                                : s.cpuState == emu::CpuState::Faulted ? QStringLiteral("color:#F05A6A;")
                                                                       : QStringLiteral("color:#8A93AD;"));
    statusProgram_->setText(s.hasProgram ? QString::fromStdString(s.programTitle) : QStringLiteral("aucun programme"));
    statusGuest_->setText(s.mode == emu::RunMode::Running
                              ? QStringLiteral("Invité : %1 · %2 MIPS")
                                    .arg(formatHz(s.measuredCyclesPerSecond))
                                    .arg(s.measuredInstructionsPerSecond / 1e6, 0, 'f', 1)
                              : QStringLiteral("Invité : —"));
    const auto& h = bridge_->hostSample();
    statusHost_->setText(QStringLiteral("Hôte : CPU %1 % · %2")
                             .arg(h.cpuPercentOfMachine, 0, 'f', 1)
                             .arg(QString::fromStdString(diag::formatBytes(h.residentBytes))));
}

bool MainWindow::handleKey(int key, bool pressed) {
    using input::Button;
    static const QHash<int, Button> kButtons = {
        {Qt::Key_Up, Button::DpadUp},     {Qt::Key_Down, Button::DpadDown}, {Qt::Key_Left, Button::DpadLeft},
        {Qt::Key_Right, Button::DpadRight}, {Qt::Key_Z, Button::South},     {Qt::Key_X, Button::East},
        {Qt::Key_A, Button::West},        {Qt::Key_S, Button::North},      {Qt::Key_Q, Button::L1},
        {Qt::Key_W, Button::R1},          {Qt::Key_1, Button::L2},         {Qt::Key_3, Button::R2},
        {Qt::Key_Return, Button::Start},  {Qt::Key_Enter, Button::Start},  {Qt::Key_Backspace, Button::Back},
    };
    static const QSet<int> kStick = {Qt::Key_I, Qt::Key_J, Qt::Key_K, Qt::Key_L};
    if (!kButtons.contains(key) && !kStick.contains(key)) return false;
    if (pressed) keysDown_.insert(key);
    else keysDown_.remove(key);

    input::GamepadState s;
    for (int k : keysDown_) {
        if (kButtons.contains(k)) s.buttons |= input::bit(kButtons.value(k));
    }
    s.leftX = static_cast<int16_t>((keysDown_.contains(Qt::Key_L) ? 32767 : 0) - (keysDown_.contains(Qt::Key_J) ? 32767 : 0));
    s.leftY = static_cast<int16_t>((keysDown_.contains(Qt::Key_K) ? 32767 : 0) - (keysDown_.contains(Qt::Key_I) ? 32767 : 0));
    bridge_->setKeyboardState(s);
    return true;
}

bool MainWindow::eventFilter(QObject* watched, QEvent* event) {
    if ((event->type() == QEvent::KeyPress || event->type() == QEvent::KeyRelease) && isActiveWindow() &&
        config_.keyboardAsGamepad) {
        // Never steal keys from text inputs.
        QWidget* focus = QApplication::focusWidget();
        const bool typing = qobject_cast<QLineEdit*>(focus) || qobject_cast<QPlainTextEdit*>(focus) ||
                            qobject_cast<QAbstractSpinBox*>(focus);
        auto* ke = static_cast<QKeyEvent*>(event);
        if (!typing && !ke->isAutoRepeat() && stack_->currentWidget() == display_) {
            if (handleKey(ke->key(), event->type() == QEvent::KeyPress)) return true;
        }
    }
    return QMainWindow::eventFilter(watched, event);
}

void MainWindow::closeEvent(QCloseEvent* event) {
    bridge_->pause();
    QMainWindow::closeEvent(event);
}

bool MainWindow::saveScreenshots(const QString& windowPng, const QString& framePng) {
    bool ok = true;
    if (!windowPng.isEmpty()) {
        // Grab from the window system so native child windows (the Vulkan
        // surface) are included; QWidget::grab() alone would leave them black.
        QPixmap shot;
        if (QScreen* s = screen()) shot = s->grabWindow(winId());
        if (shot.isNull()) shot = grab();
        ok = shot.save(windowPng) && ok;
    }
    if (!framePng.isEmpty() && display_->renderView()) {
        const QImage frame = display_->renderView()->grabFrame();
        ok = !frame.isNull() && frame.save(framePng) && ok;
    }
    return ok;
}

}  // namespace ps5v::ui
