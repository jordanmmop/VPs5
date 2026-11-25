#include "frontend/EmulatorBridge.h"

#include <QFileInfo>
#include <QMetaObject>

#include "core/Logger.h"
#include "storage/ProgramLibrary.h"

namespace ps5v::ui {

host::EmulationThreadPolicy EmulatorBridge::threadPolicy(const EmulatorConfig& c, const host::CpuTopology& topology) {
    host::EmulationThreadPolicy p;
    p.priority = host::parseThreadPriority(c.threadPriority).value_or(host::ThreadPriority::AboveNormal);
    p.disablePowerThrottling = c.disablePowerThrottling;
    p.hardAffinity = c.pinThreads;
    p.processors = host::preferredProcessors(topology, c.guestCores);
    return p;
}

emu::MachineConfig EmulatorBridge::toMachineConfig(const EmulatorConfig& c, const host::CpuTopology& topology) {
    emu::MachineConfig m;
    m.cores = c.guestCores;
    m.parallel = c.guestCores > 1;
    m.smpQuantum = c.smpQuantum;
    m.hostMemory = host::HostAllocationOptions{c.largePages, c.lockGuestMemory};
    const host::EmulationThreadPolicy policy = threadPolicy(c, topology);
    m.workerThreadSetup = [policy](unsigned core) { return host::tuneEmulationThread(core, policy); };
    m.ramSize = uint64_t{c.ramSizeMiB} * 1024 * 1024;
    // The guest clock drives VSync/timers; 0 (unthrottled) still needs a nominal clock.
    m.cpuFrequencyHz = c.cpuFrequencyHz ? c.cpuFrequencyHz : 20'000'000;
    m.refreshRateHz = c.refreshRateHz;
    m.traceDepth = c.instructionTrace ? c.traceDepth : 0;
    m.randomSeed = c.randomSeed;
    return m;
}

EmulatorBridge::EmulatorBridge(const EmulatorConfig& config, QObject* parent)
    : QObject(parent),
      config_(config),
      topology_(host::queryCpuTopology()),
      policy_(threadPolicy(config, topology_)),
      controller_(std::make_unique<emu::ExecutionController>(toMachineConfig(config, topology_), [this] {
          host::EmulationThreadPolicy policy;
          {
              std::lock_guard lock(policyMutex_);
              policy = policy_;
          }
          return host::tuneEmulationThread(0, policy);
      })),
      gamepads_(input::createGamepadManager()) {
    controller_->setTargetFrequency(config_.cpuFrequencyHz);
    // Called on the emulation thread: hop to the GUI thread.
    controller_->setStopCallback([this](emu::StopReason reason) {
        const QString text = QString::fromUtf8(emu::toString(reason).data());
        QMetaObject::invokeMethod(this, [this, text] { emit executionStopped(text); }, Qt::QueuedConnection);
    });

    connect(&frameTimer_, &QTimer::timeout, this, &EmulatorBridge::pollFrame);
    connect(&snapshotTimer_, &QTimer::timeout, this, &EmulatorBridge::pollSnapshot);
    connect(&hostTimer_, &QTimer::timeout, this, &EmulatorBridge::pollHost);
    connect(&inputTimer_, &QTimer::timeout, this, &EmulatorBridge::pollInput);
    frameTimer_.start(8);
    snapshotTimer_.start(100);
    hostTimer_.start(500);
    inputTimer_.start(8);
    pollSnapshot();
}

EmulatorBridge::~EmulatorBridge() {
    controller_->setStopCallback(nullptr);
    controller_.reset();  // joins the emulation thread
}

QString EmulatorBridge::applyConfig(const EmulatorConfig& config) {
    const EmulatorConfig previous = config_;
    const emu::MachineConfig before = toMachineConfig(config_, topology_);
    const emu::MachineConfig after = toMachineConfig(config, topology_);
    config_ = config;
    {
        std::lock_guard lock(policyMutex_);
        policy_ = threadPolicy(config, topology_);
    }
    Logger::instance().setLevel(config.logLevel);
    controller_->setTargetFrequency(config.cpuFrequencyHz);
    if (before.ramSize != after.ramSize || before.cpuFrequencyHz != after.cpuFrequencyHz ||
        before.refreshRateHz != after.refreshRateHz || before.traceDepth != after.traceDepth ||
        before.randomSeed != after.randomSeed || before.cores != after.cores || before.smpQuantum != after.smpQuantum ||
        before.hostMemory.largePages != after.hostMemory.largePages ||
        before.hostMemory.lock != after.hostMemory.lock || previous.threadPriority != config.threadPriority ||
        previous.pinThreads != config.pinThreads || previous.disablePowerThrottling != config.disablePowerThrottling) {
        const std::string err = controller_->reconfigure(after);
        controller_->setTargetFrequency(config.cpuFrequencyHz);
        frameSequence_ = 0;
        emit displayCleared();
        if (!err.empty()) return QString::fromStdString(err);
        logInfo("Frontend", "machine reconfiguree : {} coeur(s), RAM {} Mio, horloge {} Hz, VSync {} Hz", config.guestCores,
                config.ramSizeMiB, after.cpuFrequencyHz, config.refreshRateHz);
    }
    return {};
}

bool EmulatorBridge::loadProgramFile(const QString& path, QString* error) {
    auto image = storage::loadProgramFile(path.toStdString());
    if (!image) {
        if (error) *error = QString::fromStdString(image.error());
        logError("Frontend", "chargement de '{}' impossible : {}", path.toStdString(), image.error());
        return false;
    }
    const std::string err = controller_->load(image.value());
    if (!err.empty()) {
        if (error) *error = QString::fromStdString(err);
        logError("Frontend", "chargement refuse par la machine : {}", err);
        return false;
    }
    programPath_ = path;
    frameSequence_ = 0;
    emit displayCleared();
    const QString title = image.value().title.empty() ? QFileInfo(path).completeBaseName()
                                                      : QString::fromStdString(image.value().title);
    emit programLoaded(title);
    pollSnapshot();
    return true;
}

void EmulatorBridge::start() {
    controller_->start();
    pollSnapshot();
}

void EmulatorBridge::pause() {
    controller_->pause();
    pollSnapshot();
}

void EmulatorBridge::stop() {
    controller_->stop();
    frameSequence_ = 0;
    emit displayCleared();
    pollSnapshot();
}

void EmulatorBridge::step() {
    controller_->step();
    pollSnapshot();
}

QString EmulatorBridge::guestConsole() const { return QString::fromStdString(controller_->consoleOutput()); }

void EmulatorBridge::pollFrame() {
    if (controller_->latestFrame(frameSequence_, frame_)) {
        frameSequence_ = frame_.sequence;
        emit frameUpdated();
    }
}

void EmulatorBridge::pollSnapshot() {
    snapshot_ = controller_->snapshot();
    emit snapshotUpdated();
}

void EmulatorBridge::pollHost() {
    hostSample_ = monitor_.sample();
    emit hostMetricsUpdated();
}

void EmulatorBridge::pollInput() {
    gamepads_->poll();
    const auto devices = gamepads_->devices();
    if (devices.size() != lastDeviceCount_) {
        lastDeviceCount_ = devices.size();
        emit gamepadsChanged();
    }

    input::GamepadState pad;
    activePadName_ = QStringLiteral("Clavier");
    activeFamily_ = input::PadFamily::Keyboard;
    if (!devices.empty()) {
        if (auto s = gamepads_->state(devices.front().id)) {
            pad = *s;
            const double dz = config_.stickDeadzonePercent / 100.0;
            input::applyRadialDeadzone(pad.leftX, pad.leftY, dz);
            input::applyRadialDeadzone(pad.rightX, pad.rightY, dz);
            activePadName_ = QString::fromStdString(devices.front().name);
            activeFamily_ = devices.front().family;
        }
    }
    if (config_.keyboardAsGamepad) {
        pad.buttons |= keyboard_.buttons;
        if (pad.leftX == 0) pad.leftX = keyboard_.leftX;
        if (pad.leftY == 0) pad.leftY = keyboard_.leftY;
    }
    activePad_ = pad;

    emu::PadRegisters regs;
    regs.buttons = pad.buttons;
    regs.leftX = pad.leftX;
    regs.leftY = pad.leftY;
    regs.rightX = pad.rightX;
    regs.rightY = pad.rightY;
    regs.l2 = pad.leftTrigger;
    regs.r2 = pad.rightTrigger;
    regs.connected = !devices.empty() || config_.keyboardAsGamepad;
    if (regs.buttons != lastSent_.buttons || regs.leftX != lastSent_.leftX || regs.leftY != lastSent_.leftY ||
        regs.rightX != lastSent_.rightX || regs.rightY != lastSent_.rightY || regs.l2 != lastSent_.l2 ||
        regs.r2 != lastSent_.r2 || regs.connected != lastSent_.connected) {
        controller_->setPadState(regs);
        lastSent_ = regs;
    }
}

}  // namespace ps5v::ui
