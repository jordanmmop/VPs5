#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QTextBrowser>
#include <QUrl>
#include <QVBoxLayout>

#include "frontend/EmulatorBridge.h"
#include "frontend/Widgets.h"
#include "frontend/pages/Pages.h"
#include "storage/ProgramLibrary.h"

namespace ps5v::ui {

namespace {
constexpr int kPathRole = Qt::UserRole;
constexpr int kLoadableRole = Qt::UserRole + 1;
constexpr int kDetailsRole = Qt::UserRole + 2;

QString homebrewDirectory(const EmulatorConfig& c) {
    if (!c.homebrewDirectory.empty()) return QString::fromStdString(c.homebrewDirectory);
    return QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("homebrew"));
}
}  // namespace

LibraryPage::LibraryPage(EmulatorBridge& bridge, QWidget* parent) : QWidget(parent), bridge_(bridge) {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(28, 24, 28, 24);
    root->addWidget(makePageHeader(
        QStringLiteral("Bibliothèque de logiciels de test"),
        QStringLiteral("Programmes pour la machine expérimentale PVX-1 (.pvxasm, .pvx). Les autres formats reconnus "
                       "(ELF…) sont listés mais ne sont pas exécutables."),
        this));

    auto* bar = new QHBoxLayout;
    folder_ = new QLabel(this);
    folder_->setObjectName(QStringLiteral("Muted"));
    auto* rescanButton = new QPushButton(QStringLiteral("Actualiser"), this);
    auto* openFolder = new QPushButton(QStringLiteral("Ouvrir le dossier"), this);
    auto* openFile = new QPushButton(QStringLiteral("Ouvrir un fichier…"), this);
    bar->addWidget(folder_, 1);
    bar->addWidget(rescanButton);
    bar->addWidget(openFolder);
    bar->addWidget(openFile);
    root->addLayout(bar);

    auto* body = new QHBoxLayout;
    list_ = new QListWidget(this);
    list_->setObjectName(QStringLiteral("Library"));
    list_->setMinimumWidth(380);
    auto* side = new QVBoxLayout;
    details_ = new QTextBrowser(this);
    details_->setOpenExternalLinks(false);
    launch_ = new QPushButton(QStringLiteral("Lancer le programme"), this);
    launch_->setObjectName(QStringLiteral("Primary"));
    launch_->setEnabled(false);
    side->addWidget(details_, 1);
    side->addWidget(launch_);
    body->addWidget(list_, 3);
    body->addLayout(side, 2);
    root->addLayout(body, 1);

    connect(rescanButton, &QPushButton::clicked, this, &LibraryPage::rescan);
    connect(openFolder, &QPushButton::clicked, this, [this] {
        QDesktopServices::openUrl(QUrl::fromLocalFile(homebrewDirectory(bridge_.config())));
    });
    connect(openFile, &QPushButton::clicked, this, &LibraryPage::openFile);
    connect(list_, &QListWidget::currentRowChanged, this, &LibraryPage::showDetails);
    connect(list_, &QListWidget::itemDoubleClicked, this, &LibraryPage::launchSelected);
    connect(launch_, &QPushButton::clicked, this, &LibraryPage::launchSelected);
    rescan();
}

void LibraryPage::rescan() {
    const QString dir = homebrewDirectory(bridge_.config());
    folder_->setText(QStringLiteral("Dossier : %1").arg(QDir::toNativeSeparators(dir)));
    list_->clear();
    std::string error;
    const auto entries = storage::scanProgramDirectory(dir.toStdString(), &error);
    if (!error.empty()) {
        details_->setHtml(QStringLiteral("<p>%1</p>").arg(QString::fromStdString(error).toHtmlEscaped()));
    }
    for (const auto& e : entries) {
        const QString title = QString::fromStdString(e.title);
        const QString state = e.loadable ? QStringLiteral("✔ exécutable (machine expérimentale)")
                                         : QStringLiteral("✖ non exécutable");
        auto* item = new QListWidgetItem(QStringLiteral("%1\n%2 — %3")
                                             .arg(title, QString::fromStdString(e.fileName), state),
                                         list_);
        item->setData(kPathRole, QString::fromStdString(e.path.string()));
        item->setData(kLoadableRole, e.loadable);
        item->setData(kDetailsRole,
                      QStringLiteral("<h3>%1</h3><p><b>Fichier :</b> %2 (%3 octets)<br><b>Auteur :</b> %4<br>"
                                     "<b>État :</b> %5</p><p>%6</p>")
                          .arg(title.toHtmlEscaped(), QString::fromStdString(e.fileName).toHtmlEscaped())
                          .arg(e.sizeBytes)
                          .arg(QString::fromStdString(e.author.empty() ? "—" : e.author).toHtmlEscaped(),
                               QString::fromStdString(e.status).toHtmlEscaped().replace('\n', QStringLiteral("<br>")),
                               QString::fromStdString(e.description).toHtmlEscaped().replace('\n', QStringLiteral("<br>"))));
        if (!e.loadable) item->setForeground(QColor(0x8A, 0x93, 0xAD));
    }
    if (list_->count() > 0) list_->setCurrentRow(0);
    else if (error.empty()) details_->setHtml(QStringLiteral("<p>Aucun programme dans ce dossier.</p>"));
}

void LibraryPage::showDetails() {
    QListWidgetItem* item = list_->currentItem();
    launch_->setEnabled(item && item->data(kLoadableRole).toBool());
    if (item) details_->setHtml(item->data(kDetailsRole).toString());
}

void LibraryPage::launchSelected() {
    QListWidgetItem* item = list_->currentItem();
    if (!item || !item->data(kLoadableRole).toBool()) return;
    QString error;
    if (!bridge_.loadProgramFile(item->data(kPathRole).toString(), &error)) {
        QMessageBox::warning(this, QStringLiteral("Chargement impossible"), error);
        return;
    }
    bridge_.start();
    emit programStarted();
}

void LibraryPage::openFile() {
    const QString path = QFileDialog::getOpenFileName(
        this, QStringLiteral("Ouvrir un programme"), homebrewDirectory(bridge_.config()),
        QStringLiteral("Programmes PVX-1 (*.pvxasm *.pvx);;Tous les fichiers (*)"));
    if (path.isEmpty()) return;
    QString error;
    if (!bridge_.loadProgramFile(path, &error)) {
        QMessageBox::warning(this, QStringLiteral("Programme non pris en charge"), error);
        return;
    }
    bridge_.start();
    emit programStarted();
}

}  // namespace ps5v::ui
