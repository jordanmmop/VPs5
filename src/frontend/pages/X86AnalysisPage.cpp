#include <QComboBox>
#include <QCoreApplication>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSplitter>
#include <QTextBrowser>
#include <QVBoxLayout>

#include <format>

#include "emulator/memory/GuestMemory.h"
#include "frontend/Widgets.h"
#include "frontend/pages/Pages.h"
#include "loader/ElfLoader.h"
#include "x86/X86Disassembler.h"

namespace ps5v::ui {

namespace {

// Large binaries: the listing is capped to keep the widget responsive.
constexpr std::size_t kMaxListedInstructions = 50'000;

QString testProgramDirectory() {
    return QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("x86-tests"));
}

QString esc(const std::string& s) { return QString::fromStdString(s).toHtmlEscaped(); }

}  // namespace

X86AnalysisPage::X86AnalysisPage(QWidget* parent) : QWidget(parent) {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(28, 24, 28, 24);
    root->addWidget(makePageHeader(
        QStringLiteral("Analyse ELF64 / x86-64"),
        QStringLiteral("Analyse statique de programmes x86-64 non chiffrés : en-têtes, segments, relocations, "
                       "chargement en mémoire invitée et désassemblage (%1). Rien n'est exécuté ; les fichiers "
                       "chiffrés ou signés sont refusés.")
            .arg(QLatin1String(x86::decoderVersion())),
        this));

    auto* bar = new QHBoxLayout;
    auto* samplesLabel = new QLabel(QStringLiteral("Programmes de test du projet :"), this);
    samples_ = new QComboBox(this);
    samples_->setMinimumWidth(260);
    auto* open = new QPushButton(QStringLiteral("Ouvrir un fichier ELF…"), this);
    bar->addWidget(samplesLabel);
    bar->addWidget(samples_);
    bar->addStretch(1);
    bar->addWidget(open);
    root->addLayout(bar);
    path_ = new QLabel(this);
    path_->setObjectName(QStringLiteral("Muted"));
    path_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    root->addWidget(path_);

    auto* split = new QSplitter(Qt::Horizontal, this);
    summary_ = new QTextBrowser(split);
    listing_ = new QPlainTextEdit(split);
    listing_->setReadOnly(true);
    listing_->setLineWrapMode(QPlainTextEdit::NoWrap);
    listing_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    split->addWidget(summary_);
    split->addWidget(listing_);
    split->setStretchFactor(0, 2);
    split->setStretchFactor(1, 3);
    root->addWidget(split, 1);

    connect(open, &QPushButton::clicked, this, [this] {
        const QString file = QFileDialog::getOpenFileName(this, QStringLiteral("Analyser un exécutable ELF64"),
                                                          testProgramDirectory(),
                                                          QStringLiteral("ELF (*.elf *.so *.bin);;Tous les fichiers (*)"));
        if (!file.isEmpty()) analyze(file);
    });
    connect(samples_, &QComboBox::currentIndexChanged, this, [this](int index) {
        if (index >= 0) analyze(samples_->itemData(index).toString());
    });
    rescan();
}

void X86AnalysisPage::rescan() {
    samples_->clear();
    const QDir dir(testProgramDirectory());
    for (const QFileInfo& f : dir.entryInfoList({QStringLiteral("*.elf")}, QDir::Files, QDir::Name)) {
        samples_->addItem(f.completeBaseName(), f.absoluteFilePath());
    }
    if (samples_->count() == 0) {
        samples_->setEnabled(false);
        summary_->setHtml(QStringLiteral("<p>Aucun programme de test trouvé dans <code>%1</code>. Ouvrez un fichier "
                                         "ELF64 x86-64 non chiffré.</p>")
                              .arg(QDir::toNativeSeparators(dir.absolutePath()).toHtmlEscaped()));
    }
}

void X86AnalysisPage::analyze(const QString& path) {
    {
        // Keep the sample list in sync when a file is opened another way.
        const QSignalBlocker block(samples_);
        samples_->setCurrentIndex(samples_->findData(QFileInfo(path).absoluteFilePath()));
    }
    path_->setText(QDir::toNativeSeparators(path));
    listing_->clear();
    auto parsed = loader::readElfFile(path.toStdString());
    if (!parsed) {
        summary_->setHtml(QStringLiteral("<h3>Fichier refusé</h3><p>%1</p>").arg(esc(parsed.error())));
        return;
    }
    const loader::ElfImage& img = parsed.value();

    QString html = QStringLiteral("<h3>%1</h3>").arg(QFileInfo(path).fileName().toHtmlEscaped());
    html += QStringLiteral("<p><b>Type :</b> %1<br><b>Point d'entrée :</b> 0x%2<br><b>Relocations :</b> %3</p>")
                .arg(esc(std::string(loader::elfTypeName(img.type))), QString::number(img.entry, 16))
                .arg(img.relocations.size());
    html += QStringLiteral("<h4>Segments</h4><table cellspacing='0' cellpadding='3'>"
                           "<tr><th align='left'>Type</th><th align='left'>Adresse</th><th align='right'>Taille</th>"
                           "<th>Droits</th></tr>");
    for (const auto& seg : img.segments) {
        html += QString::fromStdString(std::format("<tr><td>{}</td><td><code>0x{:x}</code></td><td align='right'>{}"
                                                   "</td><td><code>{}</code></td></tr>",
                                                   loader::segmentTypeName(seg.type), seg.vaddr, seg.memSize,
                                                   loader::segmentFlagsToString(seg.flags)));
    }
    html += QStringLiteral("</table>");

    // Real load into a scratch guest address space: shows the effective layout.
    const uint64_t base = img.positionIndependent() ? loader::kDefaultPieBase : 0;
    emu::GuestMemory memory;
    auto loaded = loader::mapIntoMemory(img, memory, base);
    if (loaded) {
        html += QString::fromStdString(std::format("<h4>Chargement en mémoire invitée (base 0x{:x})</h4><p>", base));
        for (const auto& m : loaded.value().mappings) {
            html += QString::fromStdString(std::format("<code>0x{:x} – 0x{:x} {}</code><br>", m.address,
                                                       m.address + m.size, emu::permToString(m.permissions)));
        }
        html += QString::fromStdString(std::format("Entrée 0x{:x} · {} relocation(s) appliquée(s) · {} page(s) "
                                                   "RELRO en lecture seule</p>",
                                                   loaded.value().entry, loaded.value().relocationsApplied,
                                                   loaded.value().relroPages));
    } else {
        html += QStringLiteral("<p><b>Chargement refusé :</b> %1</p>").arg(esc(loaded.error()));
    }
    for (const auto& note : img.notes) html += QStringLiteral("<p><i>%1</i></p>").arg(esc(note));
    html += QStringLiteral("<p><b>Exécution :</b> non disponible — aucun processeur x86-64 n'est encore émulé "
                           "(voir la feuille de route).</p>");
    summary_->setHtml(html);

    // Disassembly at the file's own addresses (comparable with llvm-objdump).
    QString text;
    std::size_t count = 0, invalid = 0;
    for (const auto& range : x86::disassembleExecutable(img)) {
        text += QString::fromStdString(std::format("; {} @ 0x{:x}\n", range.name, range.start));
        for (const auto& ins : range.instructions) {
            if (count == kMaxListedInstructions) break;
            ++count;
            invalid += ins.valid ? 0 : 1;
            text += QString::fromStdString(std::format("{}{:>10x}:  {:<30} {}\n", ins.address == img.entry ? "=>" : "  ",
                                                       ins.address, x86::bytesToHex(ins), ins.text));
        }
        text += QLatin1Char('\n');
    }
    text += QString::fromStdString(std::format("; {} instruction(s){}, {} octet(s) non décodable(s)\n", count,
                                               count == kMaxListedInstructions ? " (liste tronquée)" : "", invalid));
    listing_->setPlainText(text);
}

}  // namespace ps5v::ui
