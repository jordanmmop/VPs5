// PS5 Virtual - graphical application (Qt 6).

#include <QApplication>
#include <QCommandLineParser>
#include <QDir>
#include <QStandardPaths>
#include <QTimer>

#include <memory>

#include "core/Config.h"
#include "core/Logger.h"
#include "frontend/MainWindow.h"
#include "frontend/Theme.h"
#include "ps5v/BuildInfo.h"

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
    parser.addOptions({runOpt, pageOpt, backendOpt, shotOpt, frameOpt, quitOpt, configOpt});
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

    ui::applyDarkTheme(app);
    ui::MainWindow window(config, ui::MainWindowOptions{configPath, logFile, ring});
    window.show();

    if (parser.isSet(pageOpt)) window.showPage(parser.value(pageOpt));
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
