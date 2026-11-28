#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QMetaObject>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QImage>
#include <QPixmap>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QSplitter>
#include <QTextBrowser>
#include <QVBoxLayout>

#include <algorithm>
#include <chrono>
#include <format>
#include <memory>
#include <utility>

#include "emulator/memory/GuestMemory.h"
#include "frontend/Widgets.h"
#include "frontend/pages/Pages.h"
#include "loader/ElfLoader.h"
#include "x86/NativeRunner.h"
#include "x86/X86Disassembler.h"
#include "x86/X86Program.h"
#include "gpu/CommandProcessor.h"
#include "x86/X86System.h"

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
        QStringLiteral("Analyse et exécution x86-64"),
        QStringLiteral("Programmes x86-64 non chiffrés : en-têtes, segments, chargement en mémoire invitée, "
                       "désassemblage (%1) et exécution par l'interpréteur et la recompilation dynamique des blocs "
                       "fréquents (sous-ensemble d'instructions, ABI de test du projet — pas l'ABI de la PS5). Les "
                       "fichiers chiffrés ou signés sont refusés.")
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
    auto* left = new QWidget(split);
    auto* leftLayout = new QVBoxLayout(left);
    leftLayout->setContentsMargins(0, 0, 0, 0);
    summary_ = new QTextBrowser(left);
    auto* runBar = new QHBoxLayout;
    run_ = new QPushButton(QStringLiteral("Exécuter"), left);
    run_->setObjectName(QStringLiteral("Primary"));
    compare_ = new QPushButton(QStringLiteral("Comparer avec l'exécution native"), left);
    const std::string nativeWhy = x86::nativeExecutionUnavailableReason();
    compare_->setEnabled(nativeWhy.empty());
    compare_->setToolTip(nativeWhy.empty()
                             ? QStringLiteral("Exécute aussi le programme directement sur ce processeur (sans "
                                              "isolation : réservé aux programmes de test du projet) et compare.")
                             : QString::fromStdString(nativeWhy));
    cores_ = new QSpinBox(left);
    cores_->setRange(1, 8);
    cores_->setValue(static_cast<int>(std::clamp(std::thread::hardware_concurrency(), 1U, 4U)));
    cores_->setPrefix(QStringLiteral("Cœurs : "));
    cores_->setToolTip(QStringLiteral("Cœurs invités x86-64 : les threads du programme sont répartis sur autant de "
                                      "threads hôtes (couche système v0.5)."));
    jit_ = new QCheckBox(QStringLiteral("Recompilation dynamique"), left);
    const std::string jitWhy = x86::jit::unavailableReason();
    jit_->setChecked(jitWhy.empty());
    jit_->setEnabled(jitWhy.empty());
    jit_->setToolTip(jitWhy.empty()
                         ? QStringLiteral("Traduit les blocs d'instructions fréquents en code hôte (v0.6) ; décochée : "
                                          "interpréteur seul. Mesures : docs/x86-performance.md.")
                         : QString::fromStdString(jitWhy));
    gpuMode_ = new QComboBox(left);
    gpuMode_->addItem(QStringLiteral("GPU : référence logicielle"), static_cast<int>(gpu::Mode::Reference));
    gpuMode_->addItem(QStringLiteral("GPU : Vulkan"), static_cast<int>(gpu::Mode::Vulkan));
    gpuMode_->addItem(QStringLiteral("GPU : comparer les deux"), static_cast<int>(gpu::Mode::Compare));
    gpuMode_->setToolTip(QStringLiteral("Commandes graphiques expérimentales des programmes de test (appel 16, format "
                                        "inventé pour le projet) : exécutées par le rendu logiciel de référence, par "
                                        "Vulkan, ou par les deux avec comparaison pixel à pixel."));
    pacing_ = new QCheckBox(QStringLiteral("60 images/s"), left);
    pacing_->setChecked(true);
    pacing_->setToolTip(QStringLiteral("Chaque présentation (paquet PRESENT) attend 1/60 s après la précédente, comme "
                                       "un rafraîchissement d'écran : une animation garde son rythme. Décochée : "
                                       "aussi vite que possible (l'écran est mis à jour au plus 60 fois par seconde)."));
    runBar->addWidget(cores_);
    runBar->addWidget(jit_);
    runBar->addWidget(gpuMode_);
    runBar->addWidget(pacing_);
    runBar->addWidget(run_);
    runBar->addWidget(compare_);
    runOutput_ = new QPlainTextEdit(left);
    runOutput_->setReadOnly(true);
    runOutput_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    runOutput_->setPlaceholderText(QStringLiteral("Sortie du programme et mesures"));
    auto* scroll = new QScrollArea(left);
    scroll->setWidgetResizable(true);
    scroll->setMinimumHeight(150);
    surfaces_ = new QWidget(scroll);
    surfacesLayout_ = new QHBoxLayout(surfaces_);
    surfacesLayout_->setContentsMargins(4, 4, 4, 4);
    scroll->setWidget(surfaces_);
    scroll->setVisible(false);
    // Screen: the surfaces presented by the program (PRESENT), shown while it runs.
    auto* screenBox = new QWidget(left);
    auto* screenLayout = new QVBoxLayout(screenBox);
    screenLayout->setContentsMargins(0, 0, 0, 0);
    screen_ = new QLabel(screenBox);
    screen_->setAlignment(Qt::AlignCenter);
    screen_->setMinimumSize(256, 160);
    screen_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    screen_->setStyleSheet(QStringLiteral("background-color: black;"));
    screenInfo_ = new QLabel(QStringLiteral("Écran : aucune image présentée"), screenBox);
    screenInfo_->setObjectName(QStringLiteral("Muted"));
    screenLayout->addWidget(screen_, 1);
    screenLayout->addWidget(screenInfo_);
    screenBox->setVisible(false);
    leftLayout->addWidget(summary_, 3);
    leftLayout->addLayout(runBar);
    leftLayout->addWidget(screenBox, 3);
    leftLayout->addWidget(runOutput_, 2);
    leftLayout->addWidget(scroll, 2);
    listing_ = new QPlainTextEdit(split);
    listing_->setReadOnly(true);
    listing_->setLineWrapMode(QPlainTextEdit::NoWrap);
    listing_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    split->addWidget(left);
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
    connect(run_, &QPushButton::clicked, this, [this] { execute(false); });
    connect(compare_, &QPushButton::clicked, this, [this] {
        // Native execution has no isolation: confirm for files that are not the project's test programs.
        if (QFileInfo(current_).absolutePath() != QDir(testProgramDirectory()).absolutePath() &&
            QMessageBox::question(this, QStringLiteral("Exécution native"),
                                  QStringLiteral("Ce fichier n'est pas un programme de test du projet. L'exécution "
                                                 "native n'est pas isolée : le code s'exécute avec les droits de PS5 "
                                                 "Virtual. Continuer ?")) != QMessageBox::Yes) {
            return;
        }
        execute(true);
    });
    run_->setEnabled(false);
    compare_->setEnabled(false);
    rescan();
}

X86AnalysisPage::~X86AnalysisPage() {
    if (worker_.joinable()) worker_.join();
}

void X86AnalysisPage::execute(bool compareWithNative) {
    if (current_.isEmpty() || worker_.joinable()) return;
    run_->setEnabled(false);
    compare_->setEnabled(false);
    runOutput_->setPlainText(QStringLiteral("Exécution en cours…"));
    const std::string path = current_.toStdString();
    const unsigned cores = static_cast<unsigned>(cores_->value());
    const bool jit = jit_->isChecked();
    const auto gpuMode = static_cast<gpu::Mode>(gpuMode_->currentData().toInt());
    const bool paced = pacing_->isChecked();
    screen_->clear();
    screenInfo_->setText(QStringLiteral("Écran : aucune image présentée"));
    worker_ = std::thread([this, path, compareWithNative, cores, jit, gpuMode, paced] {
        std::string text;
        QList<QPair<QString, QImage>> images;
        auto parsed = loader::readElfFile(path);
        x86::SystemConfig cfg;
        cfg.cores = cores;
        cfg.parallel = cores > 1;
        cfg.jit.enabled = jit;
        auto processor = gpu::CommandProcessor::create(gpuMode);
        if (processor) {
            cfg.gpu = processor.value().get();
            // Live screen: PRESENT delivers at most 60 images per second to the window.
            if (paced) processor.value()->setPresentPacing(1.0 / 60.0);
            auto last = std::make_shared<std::pair<uint64_t, std::chrono::steady_clock::time_point>>(
                0, std::chrono::steady_clock::now());
            processor.value()->setPresentHandler(
                [this, last](const gpu::PresentedFrame& f) {
                    const auto now = std::chrono::steady_clock::now();
                    const double dt = std::chrono::duration<double>(now - last->second).count();
                    const double rate = last->first && dt > 0 ? static_cast<double>(f.number - last->first) / dt : 0.0;
                    *last = {f.number, now};
                    QImage img = QImage(f.rgba.data(), static_cast<int>(f.width), static_cast<int>(f.height),
                                        static_cast<qsizetype>(f.width) * 4, QImage::Format_RGBA8888)
                                     .copy();
                    const QString info = QStringLiteral("Écran : image %1, surface %2 (%3x%4)%5")
                                             .arg(f.number)
                                             .arg(f.surface)
                                             .arg(f.width)
                                             .arg(f.height)
                                             .arg(rate > 0 ? QStringLiteral(", %1 images/s").arg(rate, 0, 'f', 1) : QString());
                    QMetaObject::invokeMethod(
                        this,
                        [this, img = std::move(img), info] {
                            screen_->parentWidget()->setVisible(true);
                            const QSize area = screen_->size();
                            const int scale = std::max(1, std::min(area.width() / std::max(1, img.width()),
                                                                   area.height() / std::max(1, img.height())));
                            screen_->setPixmap(QPixmap::fromImage(
                                img.scaled(img.size() * scale, Qt::KeepAspectRatio, Qt::FastTransformation)));
                            screenInfo_->setText(info);
                        },
                        Qt::QueuedConnection);
                },
                false, 1.0 / 60.0);
        } else {
            text += processor.error() + " (appel graphique refuse : -38)\n";
        }
        if (!parsed) {
            text = "Fichier refuse : " + parsed.error();
        } else if (auto run = x86::runSystem(parsed.value(), cfg); !run) {
            text = "Chargement refuse : " + run.error();
        } else {
            const x86::SystemRunResult& r = run.value();
            const auto fin = [](const x86::StopInfo& st) {
                return st.reason == x86::StopReason::Exited ? std::format("termine, code de sortie {}", st.exitCode)
                                                            : std::string(x86::toString(st.reason)) + " : " + st.message;
            };
            text = std::format("Emulation x86-64 ({}) : {}\n  {} instructions en {:.4f} s ({:.1f} MIPS), {} appels "
                               "systeme, {} blocs decodes\n",
                               r.jitActive ? "interpreteur et blocs traduits" : "interpreteur seul", fin(r.stop),
                               r.instructions, r.seconds,
                               r.seconds > 0 ? static_cast<double>(r.instructions) / r.seconds / 1e6 : 0.0, r.syscalls,
                               r.blocks);
            if (r.jitActive) {
                text += std::format("  {} blocs traduits, {:.1f} % des instructions executees en code traduit\n",
                                    r.jit.blocks,
                                    r.instructions ? 100.0 * static_cast<double>(r.jit.executed) /
                                                         static_cast<double>(r.instructions)
                                                   : 0.0);
            }
            text += std::format("  {} thread(s), {} coeur(s){}\n", r.threads.size(), r.cores,
                                r.parallel ? " en parallele" : "");
            if (compareWithNative) {
                auto nat = x86::runNative(parsed.value());
                if (!nat) {
                    text += "Execution native impossible : " + nat.error() + "\n";
                } else {
                    const x86::NativeRunResult& n = nat.value();
                    const bool same = n.output == r.output && n.stop.reason == r.stop.reason &&
                                      n.stop.exitCode == r.stop.exitCode;
                    text += std::format("Execution native : {}\n  {:.4f} s ({} syscall remplaces par un piege)\n",
                                        fin(n.stop), n.seconds, n.patchedSyscalls);
                    if (n.seconds > 0 && r.seconds > 0) {
                        text += std::format("  l'emulation est {:.1f} fois plus lente\n", r.seconds / n.seconds);
                    }
                    text += same ? "Resultats IDENTIQUES (sortie et fin du programme)\n"
                                 : "Resultats DIFFERENTS\n--- sortie native ---\n" + n.output + "\n";
                }
            }
            text += "--- sortie du programme (emulation) ---\n" + r.output;
            if (processor) {
                const gpu::GpuReport g = processor.value()->report();
                if (g.submissions) {
                    text += std::format("--- commandes graphiques ({}{}) ---\n  {} soumission(s), {} triangle(s), {} refusee(s)\n",
                                        gpu::toString(g.mode), g.device.empty() ? "" : ", " + g.device, g.submissions,
                                        g.triangles, g.rejected);
                    if (g.programsLoaded || g.frames) {
                        text += std::format("  shaders : {} programme(s), {} dessin(s) ({} triangles), {} image(s) "
                                            "presentee(s)\n",
                                            g.programsLoaded, g.programDraws, g.shadedTriangles, g.frames);
                    }
                    for (const std::string& e : g.errors) text += "  refus : " + e + "\n";
                    if (g.mode == gpu::Mode::Compare) {
                        text += std::format("  comparaison pixel a pixel : {} pixels, {} different(s) (dont {} sur les "
                                            "surfaces exactes), ecart max {} (shaders flottants : {})\n",
                                            g.comparedPixels, g.differingPixels, g.differingPixelsExact, g.maxDifference,
                                            g.maxDifferenceFloat);
                    }
                    for (const gpu::SurfaceImages& im : processor.value()->images()) {
                        const std::vector<uint8_t>& px = im.reference.empty() ? im.vulkan : im.reference;
                        QImage img(px.data(), static_cast<int>(im.width), static_cast<int>(im.height),
                                   static_cast<qsizetype>(im.width) * 4, QImage::Format_RGBA8888);
                        images.append({QStringLiteral("surface %1 (%2x%3)").arg(im.id).arg(im.width).arg(im.height),
                                       img.copy()});
                    }
                }
            }
        }
        QMetaObject::invokeMethod(
            this,
            [this, text = QString::fromStdString(text), images] {
                if (worker_.joinable()) worker_.join();
                runOutput_->setPlainText(text);
                while (QLayoutItem* item = surfacesLayout_->takeAt(0)) {
                    delete item->widget();
                    delete item;
                }
                for (const auto& [label, image] : images) {
                    auto* l = new QLabel(surfaces_);
                    const QImage shown = image.height() > 256 ? image.scaledToHeight(256, Qt::FastTransformation) : image;
                    l->setPixmap(QPixmap::fromImage(shown));
                    l->setToolTip(label);
                    surfacesLayout_->addWidget(l);
                }
                surfacesLayout_->addStretch(1);
                surfaces_->parentWidget()->parentWidget()->setVisible(!images.isEmpty());
                run_->setEnabled(true);
                compare_->setEnabled(x86::nativeExecutionUnavailableReason().empty());
            },
            Qt::QueuedConnection);
    });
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
    runOutput_->clear();
    current_.clear();
    run_->setEnabled(false);
    compare_->setEnabled(false);
    auto parsed = loader::readElfFile(path.toStdString());
    if (!parsed) {
        summary_->setHtml(QStringLiteral("<h3>Fichier refusé</h3><p>%1</p>").arg(esc(parsed.error())));
        return;
    }
    current_ = path;
    if (!worker_.joinable()) {
        run_->setEnabled(true);
        compare_->setEnabled(x86::nativeExecutionUnavailableReason().empty());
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
    html += QStringLiteral("<p><b>Exécution :</b> interpréteur x86-64 (sous-ensemble d'instructions) avec l'ABI de "
                           "test du projet ; une instruction hors du sous-ensemble arrête le programme avec un message "
                           "explicite.</p>");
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
