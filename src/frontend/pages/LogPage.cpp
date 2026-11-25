#include <QComboBox>
#include <QDesktopServices>
#include <QFileInfo>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include "frontend/Widgets.h"
#include "frontend/pages/Pages.h"

namespace ps5v::ui {

LogPage::LogPage(std::shared_ptr<RingBufferSink> sink, QString logFile, QWidget* parent)
    : QWidget(parent), sink_(std::move(sink)), logFile_(std::move(logFile)) {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(28, 24, 28, 24);
    root->addWidget(makePageHeader(
        QStringLiteral("Journal"),
        logFile_.isEmpty() ? QStringLiteral("Journal en mémoire (écriture fichier désactivée dans la configuration).")
                           : QStringLiteral("Également écrit dans %1").arg(logFile_),
        this));

    auto* bar = new QHBoxLayout;
    level_ = new QComboBox(this);
    level_->addItems({QStringLiteral("Tout (trace)"), QStringLiteral("Debug et plus"), QStringLiteral("Info et plus"),
                      QStringLiteral("Avertissements et erreurs"), QStringLiteral("Erreurs")});
    level_->setCurrentIndex(2);
    filter_ = new QLineEdit(this);
    filter_->setPlaceholderText(QStringLiteral("Filtrer (texte ou catégorie)…"));
    auto* clear = new QPushButton(QStringLiteral("Effacer l'affichage"), this);
    auto* open = new QPushButton(QStringLiteral("Ouvrir le fichier"), this);
    open->setEnabled(!logFile_.isEmpty());
    bar->addWidget(new QLabel(QStringLiteral("Niveau :"), this));
    bar->addWidget(level_);
    bar->addWidget(filter_, 1);
    bar->addWidget(clear);
    bar->addWidget(open);
    root->addLayout(bar);

    view_ = new QPlainTextEdit(this);
    view_->setObjectName(QStringLiteral("Mono"));
    view_->setReadOnly(true);
    view_->setLineWrapMode(QPlainTextEdit::NoWrap);
    view_->setMaximumBlockCount(5000);
    view_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    root->addWidget(view_, 1);

    connect(level_, &QComboBox::currentIndexChanged, this, &LogPage::rebuild);
    connect(filter_, &QLineEdit::textChanged, this, &LogPage::rebuild);
    connect(clear, &QPushButton::clicked, this, [this] { view_->clear(); });
    connect(open, &QPushButton::clicked, this, [this] { QDesktopServices::openUrl(QUrl::fromLocalFile(logFile_)); });
    auto* timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, &LogPage::poll);
    timer->start(250);
    poll();
}

void LogPage::rebuild() {
    view_->clear();
    lastSequence_ = 0;
    poll();
}

void LogPage::poll() {
    // Combo index i maps to LogLevel i (Trace, Debug, Info, Warning, Error).
    const auto minLevel = static_cast<LogLevel>(level_->currentIndex());
    const QString needle = filter_->text().trimmed();
    QStringList html;
    for (const LogEntry& e : sink_->entriesAfter(lastSequence_)) {
        lastSequence_ = e.sequence;
        if (e.level < minLevel) continue;
        const QString line = QString::fromStdString(formatLogEntry(e));
        if (!needle.isEmpty() && !line.contains(needle, Qt::CaseInsensitive)) continue;
        const char* color = e.level >= LogLevel::Error ? "#F05A6A" : e.level == LogLevel::Warning ? "#F2B13C" : "#C9D0E3";
        html << QStringLiteral("<span style=\"white-space:pre; color:%1\">%2</span>")
                    .arg(QLatin1String(color), line.toHtmlEscaped());
    }
    if (!html.isEmpty()) view_->appendHtml(html.join(QStringLiteral("<br>")));
}

}  // namespace ps5v::ui
