#pragma once

#include <QMainWindow>
#include <QSet>

#include <memory>

#include "core/Config.h"
#include "core/Logger.h"
#include "emulator/diagnostics/HostMetrics.h"

class QLabel;
class QListWidget;
class QStackedWidget;

namespace ps5v::ui {

class EmulatorBridge;
class DisplayPage;
class LibraryPage;
class X86AnalysisPage;

struct MainWindowOptions {
    QString configPath;
    QString logFilePath;  // empty when file logging is disabled
    std::shared_ptr<RingBufferSink> logSink;
};

class MainWindow final : public QMainWindow {
    Q_OBJECT
public:
    MainWindow(const EmulatorConfig& config, MainWindowOptions options, QWidget* parent = nullptr);
    ~MainWindow() override;

    // Page names: dashboard, library, display, diagnostics, performance, hardware,
    // x86, logs, controllers, features, about.
    bool showPage(const QString& name);
    // Opens an ELF64 x86-64 file in the analysis page; `run` also executes it
    // in the interpreter.
    void analyzeX86(const QString& path, bool run = false);
    bool loadAndStart(const QString& path, QString* error);
    // Writes the window (and, separately, the rendered frame) to PNG files.
    bool saveScreenshots(const QString& windowPng, const QString& framePng);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void closeEvent(QCloseEvent* event) override;

private:
    void openSettings();
    // Validates, saves and applies a configuration (settings dialog, hardware profile).
    void applyAndSave(EmulatorConfig next);
    void updateStatusBar();
    void launchDemo();
    bool handleKey(int key, bool pressed);

    EmulatorConfig config_;
    MainWindowOptions options_;
    diag::HostSystemInfo host_;
    EmulatorBridge* bridge_;
    QListWidget* nav_;
    QStackedWidget* stack_;
    DisplayPage* display_;
    LibraryPage* library_;
    X86AnalysisPage* x86_;
    QLabel* statusState_;
    QLabel* statusProgram_;
    QLabel* statusGuest_;
    QLabel* statusHost_;
    QSet<int> keysDown_;
};

}  // namespace ps5v::ui
