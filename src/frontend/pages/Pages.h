#pragma once

// Pages of the main window. Each page reads the emulator through
// EmulatorBridge and displays only measured or real data.

#include <QWidget>

#include <functional>
#include <memory>
#include <thread>

#include "core/Config.h"
#include "core/Logger.h"
#include "emulator/diagnostics/HostMetrics.h"
#include "graphics/qt/RenderView.h"

class QLabel;
class QPushButton;
class QPlainTextEdit;
class QTableWidget;
class QListWidget;
class QLineEdit;
class QComboBox;
class QSpinBox;
class QCheckBox;
class QTextBrowser;
class QVBoxLayout;
class QHBoxLayout;

namespace ps5v::ui {

class EmulatorBridge;
class StatCard;
class Sparkline;
class GamepadView;

QString formatHz(double hz);

class DashboardPage final : public QWidget {
    Q_OBJECT
public:
    DashboardPage(EmulatorBridge& bridge, const diag::HostSystemInfo& host, QWidget* parent = nullptr);
signals:
    void openLibrary();
    void openDisplay();
    void openDiagnostics();
    void launchDemo();
private:
    void refresh();
    EmulatorBridge& bridge_;
    StatCard* state_;
    StatCard* program_;
    StatCard* guestHz_;
    StatCard* hostCpu_;
    StatCard* memory_;
};

class LibraryPage final : public QWidget {
    Q_OBJECT
public:
    LibraryPage(EmulatorBridge& bridge, QWidget* parent = nullptr);
    void rescan();
signals:
    void programStarted();
private:
    void launchSelected();
    void showDetails();
    void openFile();
    EmulatorBridge& bridge_;
    QListWidget* list_;
    QLabel* folder_;
    QTextBrowser* details_;
    QPushButton* launch_;
};

class DisplayPage final : public QWidget {
    Q_OBJECT
public:
    DisplayPage(EmulatorBridge& bridge, QWidget* parent = nullptr);
    void recreateRenderView();
    gfx::RenderView* renderView() { return view_; }
signals:
    void openSettings();
private:
    void refreshControls();
    void refreshStats();
    void fallbackToSoftware(const QString& reason);
    EmulatorBridge& bridge_;
    QVBoxLayout* viewHost_;
    gfx::RenderView* view_ = nullptr;
    QLabel* title_;
    QLabel* status_;
    QLabel* renderInfo_;
    QPushButton* start_;
    QPushButton* pause_;
    QPushButton* stop_;
    QPushButton* step_;
    QPlainTextEdit* console_;
    int consoleLength_ = 0;
};

class DiagnosticsPage final : public QWidget {
    Q_OBJECT
public:
    DiagnosticsPage(EmulatorBridge& bridge, const diag::HostSystemInfo& host, QWidget* parent = nullptr);
private:
    void refresh();
    EmulatorBridge& bridge_;
    QTableWidget* registers_;
    QPlainTextEdit* disassembly_;
    QPlainTextEdit* trace_;
    QPlainTextEdit* memory_;
    QPlainTextEdit* devices_;
    QLineEdit* address_;
    QLabel* fault_;
};

class PerformancePage final : public QWidget {
    Q_OBJECT
public:
    PerformancePage(EmulatorBridge& bridge, QWidget* parent = nullptr);
    // The display page may replace its view (backend change, Vulkan fallback): always ask.
    void setRenderViewProvider(std::function<gfx::RenderView*()> provider) { viewProvider_ = std::move(provider); }
private:
    void sample();
    EmulatorBridge& bridge_;
    std::function<gfx::RenderView*()> viewProvider_;
    StatCard* hostCpu_;
    StatCard* memory_;
    StatCard* guestHz_;
    StatCard* mips_;
    StatCard* load_;
    StatCard* present_;
    StatCard* gpu_;
    StatCard* vsync_;
    Sparkline* cpuGraph_;
    Sparkline* memGraph_;
    Sparkline* hzGraph_;
    Sparkline* frameGraph_;
    uint64_t lastVsyncs_ = 0;
    uint64_t lastFramesRendered_ = 0;
    qint64 lastSampleMs_ = 0;
};

class LogPage final : public QWidget {
    Q_OBJECT
public:
    LogPage(std::shared_ptr<RingBufferSink> sink, QString logFile, QWidget* parent = nullptr);
private:
    void poll();
    void rebuild();
    std::shared_ptr<RingBufferSink> sink_;
    QString logFile_;
    QPlainTextEdit* view_;
    QComboBox* level_;
    QLineEdit* filter_;
    uint64_t lastSequence_ = 0;
};

class FeaturesPage final : public QWidget {
    Q_OBJECT
public:
    explicit FeaturesPage(QWidget* parent = nullptr);
};

class ControllersPage final : public QWidget {
    Q_OBJECT
public:
    ControllersPage(EmulatorBridge& bridge, QWidget* parent = nullptr);
private:
    void refreshDevices();
    void refreshState();
    EmulatorBridge& bridge_;
    QLabel* backend_;
    QListWidget* devices_;
    GamepadView* view_;
    QLabel* active_;
};

// Plain ELF64 x86-64 programs: headers, segments, load map, disassembly
// (Zydis), execution in the x86-64 interpreter (with translated blocks by
// default, v0.6) and, on request, measured
// comparison with native execution (project test programs).
class X86AnalysisPage final : public QWidget {
    Q_OBJECT
public:
    explicit X86AnalysisPage(QWidget* parent = nullptr);
    ~X86AnalysisPage() override;
    void analyze(const QString& path);
    // Runs the current file in the interpreter (in a worker thread);
    // `compareWithNative` also runs it natively and compares.
    void execute(bool compareWithNative);
private:
    void rescan();
    QComboBox* samples_;
    QLabel* path_;
    QTextBrowser* summary_;
    QPlainTextEdit* listing_;
    QPushButton* run_;
    QPushButton* compare_;
    QSpinBox* cores_;
    QCheckBox* jit_;  // dynamic recompilation of basic blocks (v0.6)
    QComboBox* gpuMode_;  // graphics commands: reference, Vulkan, compare (v0.8)
    QCheckBox* pacing_;   // PRESENT paced at 60 images/s (v0.9)
    QLabel* screen_;      // last surface presented by the program (PRESENT), live (v0.9)
    QLabel* screenInfo_;
    QPlainTextEdit* runOutput_;
    QWidget* surfaces_;   // surfaces drawn by the program's graphics commands
    QHBoxLayout* surfacesLayout_;
    QString current_;
    std::thread worker_;
};

// What the emulator uses on this PC (CPU cores, memory, GPU, thread tuning),
// live per-core load, and the measured recommended profile.
class HardwarePage final : public QWidget {
    Q_OBJECT
public:
    HardwarePage(EmulatorBridge& bridge, const diag::HostSystemInfo& host, QWidget* parent = nullptr);
    void setRenderViewProvider(std::function<gfx::RenderView*()> provider) { viewProvider_ = std::move(provider); }
signals:
    // The user accepted the recommended profile (to be validated, saved and applied).
    void profileAccepted(const ps5v::EmulatorConfig& config);
private:
    void refreshStatic();
    void refreshLive();
    void measureProfile();
    EmulatorBridge& bridge_;
    diag::HostSystemInfo host_;
    std::function<gfx::RenderView*()> viewProvider_;
    QLabel* cpu_;
    QLabel* memory_;
    QLabel* gpu_;
    QVBoxLayout* coresLayout_;
    QList<QWidget*> coreRows_;
    QPlainTextEdit* threads_;
    QTextBrowser* profile_;
    QPushButton* apply_;
    std::unique_ptr<EmulatorConfig> pending_;
};

class AboutPage final : public QWidget {
    Q_OBJECT
public:
    AboutPage(const diag::HostSystemInfo& host, QWidget* parent = nullptr);
};

}  // namespace ps5v::ui
