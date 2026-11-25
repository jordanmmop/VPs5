// Fonctionnalites, Manettes, A propos.
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QTableWidget>
#include <QTextBrowser>
#include <QTimer>
#include <QVBoxLayout>
#include <QtGlobal>

#include "compatibility/FeatureRegistry.h"
#include "frontend/EmulatorBridge.h"
#include "frontend/Theme.h"
#include "frontend/Widgets.h"
#include "frontend/pages/Pages.h"
#include "ps5v/BuildInfo.h"

#if PS5V_HAS_VULKAN
#include <vulkan/vulkan_core.h>
#endif

namespace ps5v::ui {

namespace {
QString qs(std::string_view s) { return QString::fromUtf8(s.data(), static_cast<int>(s.size())); }
}  // namespace

// --- Fonctionnalites -----------------------------------------------------------------
FeaturesPage::FeaturesPage(QWidget* parent) : QWidget(parent) {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(28, 24, 28, 24);
    root->addWidget(makePageHeader(
        QStringLiteral("Fonctionnalités"),
        QStringLiteral("Inventaire tenu à jour avec le code : ce qui fonctionne réellement, ce qui est expérimental, "
                       "ce qui manque et ce qui est volontairement exclu. Un test automatique vérifie qu'aucune "
                       "fonctionnalité PS5 n'est déclarée « implémentée » à tort."),
        this));
    const auto features = compat::features();
    auto* table = new QTableWidget(static_cast<int>(features.size()), 4, this);
    table->setHorizontalHeaderLabels(
        {QStringLiteral("Statut"), QStringLiteral("Domaine / fonctionnalité"), QStringLiteral("Description"), QStringLiteral("Vérification")});
    table->verticalHeader()->setVisible(false);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setWordWrap(true);
    table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    table->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Interactive);
    table->setColumnWidth(3, 260);
    int row = 0;
    for (const compat::Feature& f : features) {
        auto* status = new QTableWidgetItem(qs(compat::toString(f.status)));
        QColor c = color::kTextMuted;
        switch (f.status) {
            case compat::FeatureStatus::Implemented: c = color::kSuccess; break;
            case compat::FeatureStatus::Experimental: c = color::kWarning; break;
            case compat::FeatureStatus::Absent: c = color::kDanger; break;
            case compat::FeatureStatus::OutOfScope: c = color::kTextMuted; break;
        }
        status->setForeground(c);
        QFont bold = status->font();
        bold.setBold(true);
        status->setFont(bold);
        table->setItem(row, 0, status);
        table->setItem(row, 1, new QTableWidgetItem(qs(f.area) + QStringLiteral("\n") + qs(f.name)));
        table->setItem(row, 2, new QTableWidgetItem(qs(f.description)));
        table->setItem(row, 3, new QTableWidgetItem(qs(f.validation)));
        ++row;
    }
    table->verticalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    root->addWidget(table, 1);
}

// --- Manettes ----------------------------------------------------------------------------
ControllersPage::ControllersPage(EmulatorBridge& bridge, QWidget* parent) : QWidget(parent), bridge_(bridge) {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(28, 24, 28, 24);
    root->addWidget(makePageHeader(
        QStringLiteral("Manettes"),
        QStringLiteral("Manettes détectées par SDL3 (Xbox, DualSense, DualShock 4, génériques). La première manette "
                       "connectée pilote la manette 0 de la machine expérimentale ; le clavier peut la compléter."),
        this));
    backend_ = new QLabel(this);
    backend_->setObjectName(QStringLiteral("Muted"));
    root->addWidget(backend_);

    auto* body = new QHBoxLayout;
    auto* left = new QVBoxLayout;
    left->addWidget(makeSectionTitle(QStringLiteral("Périphériques"), this));
    devices_ = new QListWidget(this);
    devices_->setObjectName(QStringLiteral("Library"));
    left->addWidget(devices_, 1);
    auto* rumble = new QPushButton(QStringLiteral("Tester la vibration"), this);
    auto* led = new QPushButton(QStringLiteral("Tester la LED (bleu)"), this);
    left->addWidget(rumble);
    left->addWidget(led);
    auto* keys = new QLabel(
        QStringLiteral("<b>Clavier → manette</b><br>Flèches : croix directionnelle<br>Z : A / Croix — X : B / Rond<br>"
                       "A : X / Carré — S : Y / Triangle<br>Q / W : L1 / R1 — 1 / 3 : L2 / R2<br>"
                       "Entrée : Start / Options — Retour arrière : Back / Create<br>"
                       "I J K L : stick gauche"),
        this);
    keys->setObjectName(QStringLiteral("Muted"));
    left->addWidget(keys);
    body->addLayout(left, 2);

    auto* right = new QVBoxLayout;
    right->addWidget(makeSectionTitle(QStringLiteral("État en direct"), this));
    active_ = new QLabel(this);
    active_->setObjectName(QStringLiteral("Muted"));
    right->addWidget(active_);
    view_ = new GamepadView(this);
    right->addWidget(view_, 1);
    body->addLayout(right, 3);
    root->addLayout(body, 1);

    connect(&bridge_, &EmulatorBridge::gamepadsChanged, this, &ControllersPage::refreshDevices);
    connect(rumble, &QPushButton::clicked, this, [this] {
        for (const auto& d : bridge_.gamepads().devices()) bridge_.gamepads().rumble(d.id, 0x6000, 0xC000, 400);
    });
    connect(led, &QPushButton::clicked, this, [this] {
        for (const auto& d : bridge_.gamepads().devices()) bridge_.gamepads().setLed(d.id, 0x20, 0x60, 0xFF);
    });
    auto* timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, [this] {
        if (isVisible()) refreshState();
    });
    timer->start(33);
    refreshDevices();
}

void ControllersPage::refreshDevices() {
    input::GamepadManager& g = bridge_.gamepads();
    backend_->setText(QStringLiteral("Backend : %1 — %2")
                          .arg(QString::fromStdString(g.backendName()), QString::fromStdString(g.statusMessage())));
    devices_->clear();
    for (const auto& d : g.devices()) {
        devices_->addItem(QStringLiteral("%1\n%2 — vibration : %3, LED : %4")
                              .arg(QString::fromStdString(d.name), QString::fromStdString(d.typeName),
                                   d.hasRumble ? QStringLiteral("oui") : QStringLiteral("non"),
                                   d.hasLed ? QStringLiteral("oui") : QStringLiteral("non")));
    }
    if (devices_->count() == 0) devices_->addItem(QStringLiteral("Aucune manette détectée (le clavier reste disponible)."));
}

void ControllersPage::refreshState() {
    active_->setText(QStringLiteral("Source active : %1").arg(bridge_.activePadName()));
    view_->setState(bridge_.activePadState(), bridge_.activePadFamily());
}

// --- A propos ------------------------------------------------------------------------------
AboutPage::AboutPage(const diag::HostSystemInfo& host, QWidget* parent) : QWidget(parent) {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(28, 24, 28, 24);
    root->addWidget(makePageHeader(QStringLiteral("À propos"), QStringLiteral("PS5 Virtual %1").arg(QLatin1String(build::kVersion)), this));
    auto* text = new QTextBrowser(this);
    text->setOpenExternalLinks(true);
#if PS5V_HAS_VULKAN
    const QString vulkanHeaders = QStringLiteral("1.%1.%2").arg(VK_API_VERSION_MINOR(VK_HEADER_VERSION_COMPLETE)).arg(VK_HEADER_VERSION);
#else
    const QString vulkanHeaders = QStringLiteral("non compilé");
#endif
    text->setHtml(QStringLiteral(
        "<h2>PS5 Virtual</h2>"
        "<p>Projet expérimental dont l'objectif à long terme est l'émulation de la PlayStation 5 sous Windows. "
        "<b>À ce stade, aucun logiciel PS5 ne peut être exécuté.</b> Le programme émule une machine pédagogique "
        "(processeur PVX-1 inventé pour le projet) afin de construire et de tester l'infrastructure "
        "d'émulation : mémoire virtuelle, interruptions, ordonnanceur, rendu Vulkan, entrées, diagnostic.</p>"
        "<h3>Limites légales et éthiques</h3><ul>"
        "<li>Aucun jeu, firmware, clé cryptographique ou ressource graphique propriétaire n'est inclus ou téléchargé.</li>"
        "<li>Aucun contournement de DRM, de chiffrement ou d'authentification n'est implémenté.</li>"
        "<li>Aucune connexion aux services en ligne de Sony ; aucun identifiant n'est demandé ni stocké.</li>"
        "<li>Les tests utilisent uniquement des programmes écrits pour le projet.</li></ul>"
        "<p>« PlayStation » et « PS5 » sont des marques de Sony Interactive Entertainment. Ce projet n'est ni affilié "
        "à Sony ni approuvé par Sony.</p>"
        "<h3>Build</h3><p>Version %1 (%2) — compilateur %3 %4 — cible %5/%6<br>"
        "Qt %7 (compilé avec %8) — en-têtes Vulkan %9</p>"
        "<h3>Hôte</h3><p>%10 — %11, %12 cœurs logiques</p>"
        "<h3>Documentation</h3><p>Voir le dossier <code>docs/</code> du dépôt : architecture.md, roadmap.md, "
        "limitations.md, pvx1-isa.md, ps5-hardware-public-info.md.</p>")
                      .arg(QLatin1String(build::kVersion), QLatin1String(build::kBuildType),
                           QLatin1String(build::kCompilerId), QLatin1String(build::kCompilerVersion),
                           QLatin1String(build::kSystemName), QLatin1String(build::kSystemProcessor),
                           QLatin1String(qVersion()), QStringLiteral(QT_VERSION_STR), vulkanHeaders)
                      .arg(QString::fromStdString(host.osPrettyName), QString::fromStdString(host.cpuBrand))
                      .arg(host.logicalCores));
    root->addWidget(text, 1);
}

}  // namespace ps5v::ui
