#include <QFontDatabase>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTabWidget>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>

#include "emulator/cpu/Disassembler.h"
#include "emulator/diagnostics/MachineReport.h"
#include "emulator/system/Machine.h"
#include "frontend/EmulatorBridge.h"
#include "frontend/Widgets.h"
#include "frontend/pages/Pages.h"
#include "graphics/VulkanProbe.h"

namespace ps5v::ui {

namespace {
QPlainTextEdit* monoView(QWidget* parent) {
    auto* v = new QPlainTextEdit(parent);
    v->setObjectName(QStringLiteral("Mono"));
    v->setReadOnly(true);
    v->setLineWrapMode(QPlainTextEdit::NoWrap);
    v->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    return v;
}
}  // namespace

DiagnosticsPage::DiagnosticsPage(EmulatorBridge& bridge, const diag::HostSystemInfo& host, QWidget* parent)
    : QWidget(parent), bridge_(bridge) {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(28, 24, 28, 24);
    root->addWidget(makePageHeader(
        QStringLiteral("Diagnostic"),
        QStringLiteral("État interne de la machine expérimentale : registres, code désassemblé, mémoire, "
                       "périphériques, ordonnanceur. Rafraîchi 5 fois par seconde."),
        this));

    auto* controls = new QHBoxLayout;
    auto* step = new QPushButton(QStringLiteral("Pas à pas"), this);
    auto* pause = new QPushButton(QStringLiteral("Pause"), this);
    auto* resume = new QPushButton(QStringLiteral("Reprendre"), this);
    fault_ = new QLabel(this);
    fault_->setWordWrap(true);
    fault_->setStyleSheet(QStringLiteral("color: #F05A6A;"));
    controls->addWidget(step);
    controls->addWidget(pause);
    controls->addWidget(resume);
    controls->addWidget(fault_, 1);
    root->addLayout(controls);
    connect(step, &QPushButton::clicked, &bridge_, &EmulatorBridge::step);
    connect(pause, &QPushButton::clicked, &bridge_, &EmulatorBridge::pause);
    connect(resume, &QPushButton::clicked, &bridge_, &EmulatorBridge::start);

    auto* grid = new QHBoxLayout;
    // Registers.
    registers_ = new QTableWidget(16 + 1 + 5 + 4, 2, this);
    registers_->setHorizontalHeaderLabels({QStringLiteral("Registre"), QStringLiteral("Valeur")});
    registers_->verticalHeader()->setVisible(false);
    registers_->horizontalHeader()->setStretchLastSection(true);
    registers_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    registers_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    registers_->setMinimumWidth(300);
    const QStringList names = [] {
        QStringList n;
        for (int i = 0; i < 15; ++i) n << QStringLiteral("r%1").arg(i);
        n << QStringLiteral("sp (r15)") << QStringLiteral("PC") << QStringLiteral("cr0 IVT") << QStringLiteral("cr1 STATUS")
          << QStringLiteral("cr2 CAUSE") << QStringLiteral("cr3 FAULT_ADDR") << QStringLiteral("cr4 EPC")
          << QStringLiteral("Cycles") << QStringLiteral("dont inactifs (WFI)") << QStringLiteral("Instructions")
          << QStringLiteral("Interruptions / exceptions");
        return n;
    }();
    for (int i = 0; i < names.size(); ++i) {
        registers_->setItem(i, 0, new QTableWidgetItem(names[i]));
        registers_->setItem(i, 1, new QTableWidgetItem(QStringLiteral("-")));
    }
    grid->addWidget(registers_, 2);

    auto* tabs = new QTabWidget(this);
    disassembly_ = monoView(this);
    trace_ = monoView(this);
    devices_ = monoView(this);
    auto* memoryTab = new QWidget(this);
    auto* memoryLayout = new QVBoxLayout(memoryTab);
    auto* addrRow = new QHBoxLayout;
    address_ = new QLineEdit(QStringLiteral("0x00010000"), memoryTab);
    addrRow->addWidget(new QLabel(QStringLiteral("Adresse :"), memoryTab));
    addrRow->addWidget(address_);
    memoryLayout->addLayout(addrRow);
    memory_ = monoView(memoryTab);
    memoryLayout->addWidget(memory_);
    tabs->addTab(disassembly_, QStringLiteral("Désassemblage"));
    tabs->addTab(trace_, QStringLiteral("Trace"));
    tabs->addTab(memoryTab, QStringLiteral("Mémoire"));
    tabs->addTab(devices_, QStringLiteral("Périphériques && ordonnanceur"));

    // Host / Vulkan information (static).
    auto* hostView = monoView(this);
    QString hostText = QStringLiteral("Système      : %1 (%2 %3)\nArchitecture : %4\nProcesseur   : %5 [%6], %7 cœurs\n")
                           .arg(QString::fromStdString(host.osPrettyName), QString::fromStdString(host.osName),
                                QString::fromStdString(host.osVersion), QString::fromStdString(host.architecture),
                                QString::fromStdString(host.cpuBrand), QString::fromStdString(host.cpuVendor))
                           .arg(host.logicalCores);
    QString feats;
    for (const auto& f : host.cpuFeatures) feats += QString::fromStdString(f) + QLatin1Char(' ');
    hostText += QStringLiteral("Extensions   : %1\nMémoire      : %2\n\n")
                    .arg(feats, QString::fromStdString(diag::formatBytes(host.totalPhysicalMemory)));
    const gfx::VulkanProbeResult vk = gfx::probeVulkan();
    hostText += vk.instanceCreated ? QStringLiteral("Vulkan : instance %1\n").arg(QString::fromStdString(vk.instanceVersion))
                                   : QStringLiteral("Vulkan : indisponible (%1)\n").arg(QString::fromStdString(vk.error));
    for (const auto& d : vk.devices) {
        hostText += QStringLiteral("  - %1 [%2] API %3, mémoire locale %4, timestamps %5\n")
                        .arg(QString::fromStdString(d.name), QString::fromStdString(d.type),
                             QString::fromStdString(d.apiVersion),
                             QString::fromStdString(diag::formatBytes(d.deviceLocalMemory)),
                             d.supportsTimestamps ? QStringLiteral("oui") : QStringLiteral("non"));
    }
    hostView->setPlainText(hostText);
    tabs->addTab(hostView, QStringLiteral("Hôte && Vulkan"));
    grid->addWidget(tabs, 5);
    root->addLayout(grid, 1);

    auto* timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, [this] {
        if (isVisible()) refresh();
    });
    timer->start(200);
}

void DiagnosticsPage::refresh() {
    const emu::MachineSnapshot s = bridge_.controller().snapshot();
    auto hex = [](uint64_t v) { return QStringLiteral("0x%1").arg(v, 16, 16, QLatin1Char('0')).toUpper().replace(QStringLiteral("0X"), QStringLiteral("0x")); };
    for (int i = 0; i < 16; ++i) registers_->item(i, 1)->setText(hex(s.registers[static_cast<std::size_t>(i)]));
    registers_->item(16, 1)->setText(hex(s.pc));
    for (int i = 0; i < 5; ++i) registers_->item(17 + i, 1)->setText(hex(s.controlRegisters[static_cast<std::size_t>(i)]));
    registers_->item(22, 1)->setText(QString::number(s.cycles));
    registers_->item(23, 1)->setText(QString::number(s.idleCycles));
    registers_->item(24, 1)->setText(QString::number(s.instructions));
    registers_->item(25, 1)->setText(QStringLiteral("%1 / %2").arg(s.interruptsTaken).arg(s.exceptionsTaken));
    fault_->setText(s.cpuState == emu::CpuState::Faulted
                        ? QStringLiteral("Faute (vecteur %1) à 0x%2 : %3")
                              .arg(s.fault.vector)
                              .arg(s.fault.pc, 0, 16)
                              .arg(QString::fromStdString(s.fault.description))
                        : QString());

    bool ok = false;
    const uint64_t memAddr = address_->text().trimmed().toULongLong(&ok, 0);
    bridge_.controller().withMachine([&](emu::Machine& m) {
        QString dis;
        const uint64_t center = s.cpuState == emu::CpuState::Faulted ? s.fault.pc : s.pc;
        for (const auto& l : diag::disassembleAround(m, center, 12, 20)) {
            dis += QStringLiteral("%1 %2  %3  %4\n")
                       .arg(l.address == center ? QStringLiteral("=>") : QStringLiteral("  "))
                       .arg(l.address, 8, 16, QLatin1Char('0'))
                       .arg(l.readable ? QStringLiteral("%1").arg(l.word, 8, 16, QLatin1Char('0')) : QStringLiteral("--------"))
                       .arg(QString::fromStdString(l.text));
        }
        disassembly_->setPlainText(dis);

        const auto trace = m.cpu().traceSnapshot();
        if (trace.empty()) {
            trace_->setPlainText(QStringLiteral("Trace désactivée. Activez « Trace des instructions » dans la configuration."));
        } else {
            QString t;
            const std::size_t first = trace.size() > 200 ? trace.size() - 200 : 0;
            for (std::size_t i = first; i < trace.size(); ++i) {
                t += QStringLiteral("[%1] %2  %3\n")
                         .arg(trace[i].cycle, 12)
                         .arg(trace[i].pc, 8, 16, QLatin1Char('0'))
                         .arg(QString::fromStdString(emu::pvx::disassemble(trace[i].instruction, trace[i].pc)));
            }
            trace_->setPlainText(t);
        }

        memory_->setPlainText(ok ? QString::fromStdString(diag::hexDump(m, memAddr, 512))
                                 : QStringLiteral("Adresse invalide (ex. 0x40000000)"));

        QString dev = QStringLiteral("Carte mémoire :\n");
        for (const auto& r : m.memory().regions()) {
            dev += QStringLiteral("  %1-%2  %3 %4\n")
                       .arg(r.base, 8, 16, QLatin1Char('0'))
                       .arg(r.base + r.size - 1, 8, 16, QLatin1Char('0'))
                       .arg(r.mmio ? QStringLiteral("MMIO") : QStringLiteral("RAM "), QString::fromStdString(r.name));
        }
        dev += QStringLiteral("\nCœurs invités (%1%2) :\n").arg(m.coreCount()).arg(m.config().parallel && m.coreCount() > 1 ? QStringLiteral(", en parallèle") : QString());
        const auto cores = m.coreStats();
        for (std::size_t i = 0; i < cores.size(); ++i) {
            dev += QStringLiteral("  cœur %1 : %2, PC=%3, %4 instructions, %5 cycles inactifs\n")
                       .arg(i)
                       .arg(QString::fromUtf8(emu::toString(cores[i].state).data()))
                       .arg(cores[i].pc, 8, 16, QLatin1Char('0'))
                       .arg(cores[i].instructions)
                       .arg(cores[i].idleCycles);
        }
        dev += QStringLiteral("\nContrôleur d'interruptions : en attente 0x%1, masque 0x%2, total levées %3\n")
                   .arg(m.interrupts().pending(), 4, 16, QLatin1Char('0'))
                   .arg(m.interrupts().mask(), 4, 16, QLatin1Char('0'))
                   .arg(m.interrupts().totalRaised());
        dev += QStringLiteral("Minuteur : ctrl 0x%1, période %2 cycles, expirations %3\n")
                   .arg(m.timer().control(), 0, 16)
                   .arg(m.timer().period())
                   .arg(m.timer().expirations());
        dev += QStringLiteral("Vidéo : ctrl 0x%1, VSync %2, images présentées %3\n")
                   .arg(m.video().control(), 0, 16)
                   .arg(m.video().vsyncCount())
                   .arg(m.video().presentedCount());
        dev += QStringLiteral("Console : %1 octets écrits\n").arg(m.console().bytesWritten());
        dev += QStringLiteral("Fautes mémoire détectées : %1\n").arg(m.memory().faultCount());
        dev += QStringLiteral("\nOrdonnanceur (cycle %1, %2 événements exécutés) :\n").arg(m.scheduler().now()).arg(m.scheduler().firedCount());
        for (const auto& e : m.scheduler().pendingEvents()) {
            dev += QStringLiteral("  #%1 %2 à cycle %3 (dans %4)\n")
                       .arg(e.id)
                       .arg(QString::fromStdString(e.name))
                       .arg(e.dueCycle)
                       .arg(static_cast<qint64>(e.dueCycle) - static_cast<qint64>(m.scheduler().now()));
        }
        devices_->setPlainText(dev);
    });
}

}  // namespace ps5v::ui
