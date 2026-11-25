#pragma once

#include <QDialog>

#include "core/Config.h"
#include "host/CpuTopology.h"

class QCheckBox;
class QComboBox;
class QLineEdit;
class QSpinBox;

namespace ps5v::ui {

// Configuration window. Edits a copy of EmulatorConfig; the caller validates,
// saves and applies the result when the dialog is accepted.
class SettingsDialog final : public QDialog {
    Q_OBJECT
public:
    SettingsDialog(const EmulatorConfig& config, const QString& configPath, const host::CpuTopology& topology,
                   QWidget* parent = nullptr);
    [[nodiscard]] EmulatorConfig result() const;

private:
    void load(const EmulatorConfig& c);

    QSpinBox* ram_;
    QSpinBox* frequencyMhz_;
    QCheckBox* unthrottled_;
    QSpinBox* refresh_;
    QCheckBox* trace_;
    QSpinBox* traceDepth_;
    QComboBox* backend_;
    QCheckBox* keyboard_;
    QSpinBox* deadzone_;
    QComboBox* logLevel_;
    QCheckBox* logToFile_;
    QLineEdit* homebrew_;
    QSpinBox* cores_;
    QComboBox* priority_;
    QCheckBox* noThrottling_;
    QCheckBox* pinThreads_;
    QCheckBox* largePages_;
    QCheckBox* lockMemory_;
    QComboBox* gpu_;
    EmulatorConfig base_;
};

}  // namespace ps5v::ui
