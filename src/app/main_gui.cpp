// PS5 Virtual - graphical application (Qt 6).

#include <QApplication>
#include <QCommandLineParser>
#include <QDir>
#include <QStandardPaths>
#include <QTimer>

#include <memory>

#include "core/Config.h"
#include "core/Logger.h"
#include "emulator/diagnostics/HostMetrics.h"
#include "frontend/MainWindow.h"
#include "frontend/Theme.h"
#include "graphics/VulkanProbe.h"
#include "host/CpuTopology.h"
#include "host/HardwareProfile.h"
#include "ps5v/BuildInfo.h"

#if defined(_WIN32)
// Laptops with two GPUs (Intel/AMD integrated + NVIDIA/AMD dedicated): ask the
// NVIDIA Optimus and AMD PowerXpress drivers to run this program on the
// high-performance GPU instead of the power-saving one.
extern "C" {
__declspec(dllexport) unsigned long NvOptimusEnablement = 0x00000001;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}
#endif

using namespace ps5v;

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("PS5Virtual"));
    QApplication::setOrganizationName(QStringLiteral("PS5Virtual"));
    QApplication::setApplicationDisplayName(QStringLiteral("PS5 Virtual"));
    QApplication::setApplicationVersion(QLatin1String(build::kVersion));

    // Options used for automated validation (CI smoke test, screenshots).
    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Environnement d'emulation experimental"));
    parser.addHelpOption();
    parser.addVersionOption();
    const QCommandLineOption runOpt(QStringLiteral("run"), QStringLiteral("Charge et lance un programme."), QStringLiteral("fichier"));
    const QCommandLineOption pageOpt(QStringLiteral("page"), QStringLiteral("Page affichee au demarrage."), QStringLiteral("nom"));
    const QCommandLineOption backendOpt(QStringLiteral("backend"), QStringLiteral("auto|vulkan|software (ignore la config)."), QStringLiteral("moteur"));
    const QCommandLineOption shotOpt(QStringLiteral("screenshot"), QStringLiteral("Capture de la fenetre (PNG) avant de quitter."), QStringLiteral("png"));
    const QCommandLineOption frameOpt(QStringLiteral("frame-screenshot"), QStringLiteral("Capture de l'image rendue (PNG)."), QStringLiteral("png"));
    const QCommandLineOption quitOpt(QStringLiteral("quit-after"), QStringLiteral("Quitte apres N millisecondes."), QStringLiteral("ms"));
    const QCommandLineOption configOpt(QStringLiteral("config"), QStringLiteral("Fichier de configuration a utiliser."), QStringLiteral("ini"));
    const QCommandLineOption analyzeOpt(QStringLiteral("analyze"), QStringLiteral("Analyse un ELF64 x86-64 (sans l'executer)."), QStringLiteral("fichier"));
    const QCommandLineOption analyzeRunOpt(QStringLiteral("analyze-run"), QStringLiteral("Avec --analyze : execute aussi le programme dans l'interpreteur x86-64."));
    parser.addOptions({runOpt, pageOpt, backendOpt, shotOpt, frameOpt, quitOpt, configOpt, analyzeOpt, analyzeRunOpt});
    parser.process(app);

    const QString configPath = parser.isSet(configOpt)
                                   ? parser.value(configOpt)
                                   : QDir(QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation))
                                         .filePath(QStringLiteral("ps5virtual.ini"));
    ConfigLoadResult loaded = loadConfigFile(configPath.toStdString());
    EmulatorConfig config = loaded.config;
    if (parser.isSet(backendOpt)) {
        if (auto b = parseRenderBackend(parser.value(backendOpt).toStdString())) config.renderBackend = *b;
    }

    // Logging: console + in-memory ring (log page) + file.
    Logger& logger = Logger::instance();
    logger.setLevel(config.logLevel);
    logger.addSink(std::make_shared<ConsoleSink>());
    auto ring = std::make_shared<RingBufferSink>(5000);
    logger.addSink(ring);
    QString logFile;
    if (config.logToFile) {
        logFile = QDir(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation))
                      .filePath(QStringLiteral("logs/ps5virtual.log"));
        auto file = std::make_shared<FileSink>(logFile.toStdString());
        if (file->isOpen()) {
            logger.addSink(file);
        } else {
            logFile.clear();
        }
    }
    logInfo("App", "{} {} ({} {}) - configuration : {}{}", build::kProjectName, build::kVersion, build::kCompilerId,
            build::kBuildType, configPath.toStdString(), loaded.fileFound ? "" : " (absente, valeurs par defaut)");
    for (const std::string& w : loaded.warnings) logWarning("Config", "{}", w);

    // First launch: adapt the settings to this PC (measured, then saved).
    if (!loaded.fileFound) {
        const host::HardwareRecommendation rec =
            host::recommendConfig(config, diag::queryHostSystemInfo(), host::queryCpuTopology(), gfx::probeVulkan(),
                                  host::measureInterpreterCyclesPerSecond(0.3));
        config = rec.config;
        if (parser.isSet(backendOpt)) {
            if (auto b = parseRenderBackend(parser.value(backendOpt).toStdString())) config.renderBackend = *b;
        }
        for (const std::string& reason : rec.reasons) logInfo("Profil", "{}", reason);
        std::string error;
        if (saveConfigFile(config, configPath.toStdString(), &error)) {
            logInfo("Profil", "profil materiel applique et enregistre dans {}", configPath.toStdString());
        } else {
            logWarning("Profil", "profil applique mais non enregistre : {}", error);
        }
    }

    ui::applyDarkTheme(app);
    ui::MainWindow window(config, ui::MainWindowOptions{configPath, logFile, ring});
    window.show();

    if (parser.isSet(pageOpt)) window.showPage(parser.value(pageOpt));
    if (parser.isSet(analyzeOpt)) window.analyzeX86(parser.value(analyzeOpt), parser.isSet(analyzeRunOpt));
    if (parser.isSet(runOpt)) {
        QString error;
        if (!window.loadAndStart(parser.value(runOpt), &error)) logError("App", "--run : {}", error.toStdString());
        if (parser.isSet(pageOpt)) window.showPage(parser.value(pageOpt));
    }
    int exitCode = 0;
    if (parser.isSet(quitOpt)) {
        const int ms = parser.value(quitOpt).toInt();
        QTimer::singleShot(ms, &app, [&] {
            if ((parser.isSet(shotOpt) || parser.isSet(frameOpt)) &&
                !window.saveScreenshots(parser.value(shotOpt), parser.value(frameOpt))) {
                logError("App", "capture d'ecran impossible");
                exitCode = 1;
            }
            app.quit();
        });
    }
    const int rc = app.exec();
    logger.flush();
    return rc != 0 ? rc : exitCode;
}
