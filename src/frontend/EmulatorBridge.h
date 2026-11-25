#pragma once

#include <QObject>
#include <QString>
#include <QTimer>

#include <memory>

#include "core/Config.h"
#include "emulator/diagnostics/HostMetrics.h"
#include "emulator/system/ExecutionController.h"
#include "input/Gamepad.h"

namespace ps5v::ui {

// Owns the threaded emulator, the gamepad backend and the host monitor, and
// polls them from the GUI thread with QTimers. Pages only talk to this object.
class EmulatorBridge final : public QObject {
    Q_OBJECT
public:
    explicit EmulatorBridge(const EmulatorConfig& config, QObject* parent = nullptr);
    ~EmulatorBridge() override;

    [[nodiscard]] const EmulatorConfig& config() const { return config_; }
    // Applies a new configuration; rebuilds the machine when needed. Returns an error or empty.
    QString applyConfig(const EmulatorConfig& config);
    static emu::MachineConfig toMachineConfig(const EmulatorConfig& config);

    bool loadProgramFile(const QString& path, QString* error);
    [[nodiscard]] QString programPath() const { return programPath_; }
    void start();
    void pause();
    void stop();
    void step();

    emu::ExecutionController& controller() { return *controller_; }
    [[nodiscard]] const emu::MachineSnapshot& snapshot() const { return snapshot_; }
    [[nodiscard]] const diag::ProcessMonitor::Sample& hostSample() const { return hostSample_; }
    [[nodiscard]] const emu::VideoFrame& frame() const { return frame_; }
    [[nodiscard]] QString guestConsole() const;

    input::GamepadManager& gamepads() { return *gamepads_; }
    void setKeyboardState(const input::GamepadState& state) { keyboard_ = state; }
    [[nodiscard]] const input::GamepadState& activePadState() const { return activePad_; }
    [[nodiscard]] QString activePadName() const { return activePadName_; }
    [[nodiscard]] input::PadFamily activePadFamily() const { return activeFamily_; }

signals:
    void snapshotUpdated();      // ~10 Hz
    void hostMetricsUpdated();   // 2 Hz
    void frameUpdated();         // a new guest frame is available
    void displayCleared();       // no guest frame any more (stop / new program)
    void programLoaded(const QString& title);
    void executionStopped(const QString& reason);
    void gamepadsChanged();

private:
    void pollFrame();
    void pollSnapshot();
    void pollHost();
    void pollInput();

    EmulatorConfig config_;
    std::unique_ptr<emu::ExecutionController> controller_;
    std::unique_ptr<input::GamepadManager> gamepads_;
    diag::ProcessMonitor monitor_;

    QTimer frameTimer_;
    QTimer snapshotTimer_;
    QTimer hostTimer_;
    QTimer inputTimer_;

    QString programPath_;
    emu::MachineSnapshot snapshot_;
    diag::ProcessMonitor::Sample hostSample_;
    emu::VideoFrame frame_;
    uint64_t frameSequence_ = 0;

    input::GamepadState keyboard_;
    input::GamepadState activePad_;
    QString activePadName_;
    input::PadFamily activeFamily_ = input::PadFamily::Keyboard;
    emu::PadRegisters lastSent_;
    std::size_t lastDeviceCount_ = 0;
};

}  // namespace ps5v::ui
