#include "ui/MainWindow.h"
#include "ui/AccountDialog.h"
#include "ui/AltSetupWizard.h"
#include "ui/SettingsDialog.h"
#include "ui/SetupWizard.h"
#include "core/OverlayManager.h"
#include "core/AccountManager.h"
#include "core/WineManager.h"
#include "core/InstallDetector.h"
#include "core/ProcessManager.h"
#include "core/Gw2ApiClient.h"
#include "core/UpdateChecker.h"

#include <QApplication>
#include <QClipboard>
#include <QDialog>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QVBoxLayout>
#include <QSplitter>
#include <QGroupBox>
#include <QMenu>
#include <QMenuBar>
#include <QInputDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QMessageBox>
#include <QMouseEvent>
#include <QAction>
#include <QDesktopServices>
#include <QSystemTrayIcon>
#include <QUrl>
#include <QDateTime>
#include <QProcessEnvironment>
#include <QStandardPaths>
#include <QTextStream>
#include <QTimer>

// Renders an ISO-8601 timestamp as a short relative string ("3 days ago").
// Falls back to an absolute local date once the gap exceeds a month.
// A menu whose checkable entries toggle without dismissing it, so an entire
// multi-launch selection can be ticked in one pass.
class KeepOpenMenu : public QMenu
{
public:
    using QMenu::QMenu;

protected:
    void mouseReleaseEvent(QMouseEvent *event) override
    {
        QAction *action = activeAction();
        if (action && action->isEnabled() && action->isCheckable()) {
            action->trigger();
            return;     // swallow the click so the menu stays open
        }
        QMenu::mouseReleaseEvent(event);
    }
};

static QString relativeTime(const QDateTime &when)
{
    if (!when.isValid())
        return QString();

    qint64 secs = when.secsTo(QDateTime::currentDateTimeUtc());
    if (secs < 0)
        return "just now";
    if (secs < 60)
        return "just now";
    if (secs < 3600) {
        qint64 m = secs / 60;
        return QString("%1 minute%2 ago").arg(m).arg(m == 1 ? "" : "s");
    }
    if (secs < 86400) {
        qint64 h = secs / 3600;
        return QString("%1 hour%2 ago").arg(h).arg(h == 1 ? "" : "s");
    }
    if (secs < 86400 * 30) {
        qint64 d = secs / 86400;
        return QString("%1 day%2 ago").arg(d).arg(d == 1 ? "" : "s");
    }
    return when.toLocalTime().toString("d MMM yyyy");
}

static QString relativeTime(const QString &iso)
{
    return relativeTime(QDateTime::fromString(iso, Qt::ISODate));
}

MainWindow::MainWindow(bool devMode, QWidget *parent)
    : QMainWindow(parent)
    , m_devMode(devMode)
{
    // Create core managers
    m_overlayManager = new OverlayManager(this);
    m_accountManager = new AccountManager(this);
    m_wineManager = new WineManager(this);
    m_detector = new InstallDetector(this);
    m_processManager = new ProcessManager(m_overlayManager, m_accountManager,
                                          m_wineManager, this);
    m_apiClient = new Gw2ApiClient(this);
    m_updateChecker = new UpdateChecker(this);
    m_trayIcon = new QSystemTrayIcon(this);
    connect(m_apiClient, &Gw2ApiClient::dataReady, this, [this](const QString &) {
        refreshAccountList();
        // Clear status if no more pending requests
        if (m_apiClient->pendingCount() == 0)
            m_statusLabel->setText("API data updated");
    });
    connect(m_apiClient, &Gw2ApiClient::fetchError, this, [this](const QString &accountId, const QString &error) {
        appendLog(QString("API error (%1): %2").arg(accountId, error));
        if (m_apiClient->pendingCount() == 0)
            m_statusLabel->setText("API refresh failed");
    });

    m_apiRefreshTimer = new QTimer(this);
    connect(m_apiRefreshTimer, &QTimer::timeout, this, &MainWindow::fetchApiData);

    setupUi();
    setupMenuBar();
    updateButtonStates();

    // Connect process manager signals
    connect(m_processManager, &ProcessManager::instanceStarted,
            this, &MainWindow::onInstanceStarted);
    connect(m_processManager, &ProcessManager::instanceStopped,
            this, &MainWindow::onInstanceStopped);
    connect(m_processManager, &ProcessManager::instanceError,
            this, &MainWindow::onInstanceError);
    connect(m_processManager, &ProcessManager::instanceOutput,
            this, &MainWindow::onInstanceOutput);
    connect(m_processManager, &ProcessManager::launchBlocked,
            this, [this](const QString &accountId, const QString &title,
                         const QString &message) {
                appendLog(QString("BLOCKED [%1]: %2").arg(accountId, message));
                // Nothing else in the queue would fare any better.
                cancelMultiLaunch();
                QMessageBox::critical(this, title, message);
            });
    connect(m_processManager, &ProcessManager::setupComplete,
            this, &MainWindow::onSetupComplete);
    // Connected once here: Qt::UniqueConnection does not dedupe lambdas, so
    // connecting these per "Update Alts" run stacked a duplicate dialog each time.
    connect(m_processManager, &ProcessManager::updateComplete,
            this, [this](const QString &accountId, bool success) {
        auto acct = m_accountManager->account(accountId);
        QString name = acct.displayName.isEmpty() ? accountId : acct.displayName;
        appendLog(QString("Update %1: %2").arg(name, success ? "OK" : "FAILED"));
    });
    connect(m_processManager, &ProcessManager::allUpdatesComplete,
            this, [this]() {
        appendLog("=== All alt updates complete ===");
        QMessageBox::information(this, "Update Complete",
            "All alt accounts have been updated.\n"
            "You can now launch them normally.");
    });
    connect(m_processManager, &ProcessManager::patchDetected,
            this, [this]() {
        // Delay slightly so the instance stopped state is fully processed
        QTimer::singleShot(500, this, [this]() {
            auto reply = QMessageBox::question(this, "Game Patch Detected",
                "GW2 was patched during this session.\n\n"
                "Would you like to update alt accounts now?\n"
                "(This updates each alt's Local.dat so they can connect.)",
                QMessageBox::Yes | QMessageBox::No);
            if (reply == QMessageBox::Yes) {
                onUpdateAlts();
            }
        });
    });

    // Load accounts
    m_accountManager->load();
    refreshAccountList();
    refreshExternalAppList();
    fetchApiData();
    m_apiRefreshTimer->start(m_accountManager->apiRefreshInterval() * 60 * 1000);

    // Update check — delayed so the window is fully shown before any notification fires
    if (m_accountManager->checkForUpdatesEnabled()) {
        m_trayIcon->setIcon(windowIcon());
        connect(m_updateChecker, &UpdateChecker::updateAvailable, this,
                [this](const QString &latestVersion) {
            QString msg = QString("Version %1 is available. Get it at github.com/PieOrCake/sir_launchalot").arg(latestVersion);
            if (QSystemTrayIcon::isSystemTrayAvailable()) {
                m_trayIcon->show();
                m_trayIcon->showMessage("Sir Launchalot Update Available", msg,
                                        QSystemTrayIcon::Information, 8000);
            } else {
                appendLog("Update available: " + msg);
            }
        });
        QTimer::singleShot(3000, this, [this]() {
            m_updateChecker->check(APP_VERSION);
        });
    }

    // First run: show setup wizard; otherwise load saved settings
    if (m_accountManager->accounts().isEmpty()) {
        QTimer::singleShot(100, this, &MainWindow::runSetupWizard);
    } else {
        // Restore persisted prefix/exe
        m_basePrefix = m_accountManager->basePrefix();
        m_gw2ExePath = m_accountManager->gw2ExePath();

        if (m_basePrefix.isEmpty() || m_gw2ExePath.isEmpty()) {
            // Settings lost — try auto-detect as fallback
            QTimer::singleShot(100, this, &MainWindow::detectGW2Installation);
        } else {
            appendLog(QString("Loaded config — Prefix: %1").arg(m_basePrefix));
            appendLog(QString("  Exe: %1").arg(m_gw2ExePath));

            // Check umu-run is available
            if (!InstallDetector::isUmuInstalled()) {
                appendLog("ERROR: umu-run is not installed — launching will fail!");
                appendLog("  Install umu-launcher from your package manager or");
                appendLog("  https://github.com/Open-Wine-Components/umu-launcher");
            }

            // Restore or migrate protonPath for umu-run launches
            QString savedProton = m_accountManager->protonPath();

            // Migration: if protonPath was never set, try to derive from
            // the old wineRunnerPath or re-scan the install
            if (savedProton.isEmpty()) {
                QString oldRunner = m_accountManager->wineRunnerPath();
                if (!oldRunner.isEmpty()) {
                    savedProton = InstallDetector::deriveProtonPath(oldRunner);
                }
                // If derivation failed (e.g. Wine-GE runner), scan for the install
                if (savedProton.isEmpty()) {
                    auto installs = m_detector->discoverGW2Installs();
                    for (const auto &inst : installs) {
                        if (QFileInfo(inst.winePrefix).canonicalFilePath() ==
                            QFileInfo(m_basePrefix).canonicalFilePath()) {
                            savedProton = inst.protonPath;
                            break;
                        }
                    }
                }
                if (!savedProton.isEmpty()) {
                    m_accountManager->setProtonPath(savedProton);
                    appendLog(QString("  Migrated protonPath: %1").arg(savedProton));
                }
            }

            m_processManager->setProtonPath(savedProton);
            appendLog(QString("  Proton: %1").arg(
                savedProton.isEmpty() ? "GE-Proton (auto)" : savedProton));

            refreshAccountList();
        }
    }

    setWindowTitle(m_devMode ? "Sir Launchalot [DEV MODE]" : "Sir Launchalot");
    resize(320, 280);
}

bool MainWindow::eventFilter(QObject *obj, QEvent *event)
{
    if (obj == m_logWindow && event->type() == QEvent::Close) {
        // Log window closed by user
    }
    if (obj == m_accountList->viewport() && event->type() == QEvent::Drop) {
        // Let Qt process the drop first, then read the new order
        QTimer::singleShot(0, this, [this]() {
            QStringList orderedIds;
            for (int i = 0; i < m_accountList->count(); ++i) {
                QString id = m_accountList->item(i)->data(Qt::UserRole).toString();
                if (!id.isEmpty()) orderedIds.append(id);
            }
            m_accountManager->reorderItems(orderedIds);
            refreshAccountList();
        });
    }
    return QMainWindow::eventFilter(obj, event);
}

MainWindow::~MainWindow()
{
    m_processManager->stopAll();
    delete m_logWindow;
}

void MainWindow::setupUi()
{
    auto *central = new QWidget(this);
    setCentralWidget(central);

    auto *outerLayout = new QHBoxLayout(central);
    outerLayout->setSpacing(0);
    outerLayout->setContentsMargins(0, 0, 0, 0);

    // Left side: accounts + toolbar + status
    auto *leftWidget = new QWidget;
    auto *leftLayout = new QVBoxLayout(leftWidget);
    leftLayout->setSpacing(4);
    leftLayout->setContentsMargins(8, 8, 8, 8);

    // Account list
    m_accountList = new QListWidget;
    m_accountList->setSelectionMode(QAbstractItemView::SingleSelection);
    m_accountList->setStyleSheet("QListWidget::item:selected { background: transparent; }");
    m_accountList->setContextMenuPolicy(Qt::CustomContextMenu);
    m_accountList->setDragDropMode(QAbstractItemView::InternalMove);
    m_accountList->setDefaultDropAction(Qt::MoveAction);
    connect(m_accountList, &QListWidget::customContextMenuRequested,
            this, &MainWindow::onAccountContextMenu);
    connect(m_accountList, &QListWidget::itemDoubleClicked,
            this, [this](QListWidgetItem *) { onEditAccount(); });
    m_accountList->viewport()->installEventFilter(this);
    leftLayout->addWidget(m_accountList, 1);

    // Multi-account launch: left-click launches the ticked accounts in list
    // order, right-click picks which ones are ticked.
    m_multiLaunchBtn = new QPushButton;
    m_multiLaunchBtn->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_multiLaunchBtn, &QPushButton::clicked,
            this, &MainWindow::onMultiLaunch);
    connect(m_multiLaunchBtn, &QWidget::customContextMenuRequested,
            this, &MainWindow::onMultiLaunchMenu);
    leftLayout->addWidget(m_multiLaunchBtn);

    m_multiLaunchTimer = new QTimer(this);
    m_multiLaunchTimer->setSingleShot(true);
    connect(m_multiLaunchTimer, &QTimer::timeout,
            this, &MainWindow::processMultiLaunchQueue);
    updateMultiLaunchButton();

    // Status bar
    m_statusLabel = new QLabel;
    m_statusLabel->setFont(QFont(m_statusLabel->font().family(), m_statusLabel->font().pointSize() - 1));
    m_statusLabel->setStyleSheet("color: #9e9e9e;");
    leftLayout->addWidget(m_statusLabel);

    outerLayout->addWidget(leftWidget);

    // Log window (separate floating window)
    m_logWindow = new QWidget(nullptr, Qt::Window);
    m_logWindow->setWindowTitle(m_devMode ? "Sir Launchalot [DEV MODE] \u2014 Log"
                                         : "Sir Launchalot \u2014 Log");
    m_logWindow->resize(600, 350);
    m_logWindow->installEventFilter(this);
    auto *logLayout = new QVBoxLayout(m_logWindow);
    logLayout->setContentsMargins(8, 8, 8, 8);

    m_logView = new QTextEdit;
    m_logView->setReadOnly(true);
    m_logView->setFont(QFont("Monospace", 8));
    logLayout->addWidget(m_logView);

    auto *logBtnLayout = new QHBoxLayout;
    auto *copyLogBtn = new QPushButton("Copy");
    auto *clearLogBtn = new QPushButton("Clear");
    copyLogBtn->setFixedWidth(60);
    clearLogBtn->setFixedWidth(60);
    logBtnLayout->addStretch();
    logBtnLayout->addWidget(copyLogBtn);
    logBtnLayout->addWidget(clearLogBtn);
    logLayout->addLayout(logBtnLayout);

    connect(copyLogBtn, &QPushButton::clicked, this, [this]() {
        QApplication::clipboard()->setText(m_logView->toPlainText());
    });
    connect(clearLogBtn, &QPushButton::clicked, this, [this]() {
        m_logView->clear();
    });

    resize(320, 280);
}

void MainWindow::setupMenuBar()
{
    auto *fileMenu = menuBar()->addMenu("&File");
    fileMenu->addAction("Setup &Wizard...", this, &MainWindow::runSetupWizard);
    fileMenu->addAction("&Settings...", this, &MainWindow::onSettings);
    fileMenu->addSeparator();
    m_addAltAction = fileMenu->addAction("Add &Alt...", this, &MainWindow::onAddAccount);
    fileMenu->addAction("Add &External App...", this, &MainWindow::onAddExternalApp);
    fileMenu->addAction("&Update Alts (after game patch)...", this, &MainWindow::onUpdateAlts);
    fileMenu->addSeparator();
    fileMenu->addAction("Show &Log", this, &MainWindow::onToggleLog);
    fileMenu->addAction(m_devMode ? "Exit &Dev Mode" : "&Dev Mode...", this, [this]() {
        if (!m_devMode) {
            auto reply = QMessageBox::question(this, "Enter Dev Mode",
                "Dev Mode uses a separate configuration so you can test\n"
                "without affecting your real accounts.\n\n"
                "The app will restart. Continue?",
                QMessageBox::Yes | QMessageBox::No);
            if (reply != QMessageBox::Yes) return;
        }
        // Restart the app with/without --dev
        QStringList args = QApplication::arguments().mid(1);  // skip argv[0]
        args.removeAll("--dev");
        if (!m_devMode) args.append("--dev");
        QProcess::startDetached(QApplication::applicationFilePath(), args);
        QApplication::quit();
    });
    fileMenu->addAction("&Quit", qApp, &QApplication::quit);

    auto *helpMenu = menuBar()->addMenu("&Help");
    helpMenu->addAction("&About", this, [this]() {
        QMessageBox about(this);
        about.setWindowTitle("About Sir Launchalot");
        about.setIconPixmap(windowIcon().pixmap(64, 64));
        about.setText(QString("<h2>Sir Launchalot v%1</h2>").arg(APP_VERSION));
        about.setInformativeText(
            "Guild Wars 2 multibox launcher for Linux.\n\n"
            "Features:\n"
            "  • Launch multiple GW2 accounts simultaneously\n"
            "  • Automatic Wine prefix cloning via rsync\n"
            "  • Per-account credentials and graphics settings\n"
            "  • GW2 API integration (Wizard's Vault progress)\n"
            "  • Batch alt updates after game patches\n"
            "  • External app launcher integration\n"
            "  • Lutris, Heroic, Faugus & Steam install detection\n\n"
            "Requires: umu-launcher, rsync");
        auto *kofi = about.addButton("Buy me a coffee", QMessageBox::ActionRole);
        about.addButton(QMessageBox::Close);
        about.setDefaultButton(QMessageBox::Close);
        about.setMinimumWidth(500);
        about.exec();
        if (about.clickedButton() == kofi)
            QDesktopServices::openUrl(QUrl("https://ko-fi.com/pieorcake"));
    });
}

void MainWindow::refreshAccountList()
{
    m_accountList->clear();

    // Build lookup maps
    QMap<QString, AccountManager::Account> acctMap;
    for (const auto &acct : m_accountManager->accounts()) {
        acctMap[acct.id] = acct;
    }
    QMap<QString, AccountManager::ExternalApp> appMap;
    for (const auto &app : m_accountManager->externalApps()) {
        appMap[app.id] = app;
    }

    // Render in interleaved order
    QStringList order = m_accountManager->orderedItemIds();
    for (const auto &id : order) {
        if (acctMap.contains(id)) {
            const auto &acct = acctMap[id];
            auto *item = new QListWidgetItem(m_accountList);
            item->setData(Qt::UserRole, acct.id);
            item->setFlags(Qt::ItemIsSelectable | Qt::ItemIsEnabled | Qt::ItemIsDragEnabled);

            auto *rowWidget = new QWidget;
            auto *rowLayout = new QHBoxLayout(rowWidget);
            rowLayout->setContentsMargins(6, 4, 6, 4);

            auto *leftCol = new QVBoxLayout;
            leftCol->setSpacing(0);

            // Line 1: display name + status
            auto *topLine = new QHBoxLayout;
            QString name = acct.displayName.isEmpty() ? acct.id : acct.displayName;
            auto *nameLabel = new QLabel(name);
            QFont nameFont = nameLabel->font();
            nameFont.setPointSize(nameFont.pointSize() + 1);
            nameLabel->setFont(nameFont);
            topLine->addWidget(nameLabel);
            topLine->addSpacing(6);

            auto state = m_processManager->instanceState(acct.id);
            bool isRunning = (state == ProcessManager::InstanceState::Running ||
                              state == ProcessManager::InstanceState::Starting);

            auto *statusLabel = new QLabel;
            statusLabel->setFont(QFont(statusLabel->font().family(), statusLabel->font().pointSize() - 1));

            if (isRunning) {
                statusLabel->setText(state == ProcessManager::InstanceState::Starting
                                     ? "\u23F3 Starting..." : "\u25B6 Running");
                statusLabel->setStyleSheet("color: #66bb6a;");
            } else if (state == ProcessManager::InstanceState::Stopping) {
                statusLabel->setText("\u23F9 Stopping...");
                statusLabel->setStyleSheet("color: #ffa726;");
            } else if (acct.isMain) {
                statusLabel->setText("\u2605 Main");
                statusLabel->setStyleSheet("color: #4fc3f7;");
            } else if (acct.isSteam) {
                statusLabel->setText("\u2693 Steam");
                statusLabel->setStyleSheet("color: #4fc3f7;");
            } else {
                QString savedLocalDat = m_overlayManager->dataDir() + "/" + acct.id + "/saved/Local.dat";
                if (QFile::exists(savedLocalDat)) {
                    statusLabel->setText("Ready");
                    statusLabel->setStyleSheet("color: #9e9e9e;");
                } else {
                    statusLabel->setText("Needs Setup");
                    statusLabel->setStyleSheet("color: #ef5350;");
                }
            }
            topLine->addWidget(statusLabel);
            topLine->addStretch();
            leftCol->addLayout(topLine);

            // API data display
            auto apiData = m_apiClient->cachedData(acct.id);
            QFont apiFont(nameLabel->font().family(), nameLabel->font().pointSize() - 3);

            // Line 2: account name
            if (acct.showAccountName && apiData.account.valid) {
                auto *acctNameLabel = new QLabel(apiData.account.name);
                acctNameLabel->setFont(apiFont);
                acctNameLabel->setStyleSheet("color: #b0bec5;");
                leftCol->addWidget(acctNameLabel);
            }

            // Line 3: daily + weekly vault
            QStringList vaultParts;
            if (acct.showDailyVault && apiData.dailyVault.valid) {
                bool dDone = apiData.dailyVault.metaClaimed ||
                    apiData.dailyVault.metaCurrent >= apiData.dailyVault.metaComplete;
                QString dText = QString("D:%1/%2")
                    .arg(apiData.dailyVault.objectivesComplete)
                    .arg(apiData.dailyVault.objectivesTotal);
                vaultParts << QString("<span style='color:%1'>%2</span>")
                    .arg(dDone ? "#66bb6a" : "#b0bec5", dText);
            }
            if (acct.showWeeklyVault && apiData.weeklyVault.valid) {
                bool wDone = apiData.weeklyVault.metaClaimed ||
                    apiData.weeklyVault.metaCurrent >= apiData.weeklyVault.metaComplete;
                QString wText = QString("W:%1/%2")
                    .arg(apiData.weeklyVault.objectivesComplete)
                    .arg(apiData.weeklyVault.objectivesTotal);
                vaultParts << QString("<span style='color:%1'>%2</span>")
                    .arg(wDone ? "#66bb6a" : "#b0bec5", wText);
            }
            if (!vaultParts.isEmpty()) {
                auto *vaultLabel = new QLabel(vaultParts.join("  \u2022  "));
                vaultLabel->setTextFormat(Qt::RichText);
                vaultLabel->setFont(apiFont);
                leftCol->addWidget(vaultLabel);
            }

            // Line 4: last seen — the newer of the API's last_modified and the
            // end of a session this launcher watched. The API lags roughly five
            // minutes behind a logout, so for an account played through Sir
            // Launchalot the local time is both sooner and more accurate.
            if (acct.showLastSeen) {
                const QString apiSeen = apiData.account.valid
                    ? apiData.account.lastModified : QString();
                QString rel = relativeTime(AccountManager::lastSeen(apiSeen, acct.lastPlayed));
                if (!rel.isEmpty()) {
                    auto *seenLabel = new QLabel("Last seen: " + rel);
                    seenLabel->setFont(apiFont);
                    seenLabel->setStyleSheet("color: #b0bec5;");
                    leftCol->addWidget(seenLabel);
                }
            }

            rowLayout->addLayout(leftCol, 1);

            QString accountId = acct.id;
            bool isSteam = acct.isSteam;
            bool needsSetup = !acct.isMain && !acct.isSteam &&
                !QFile::exists(m_overlayManager->dataDir() + "/" + acct.id + "/saved/Local.dat");

            auto *actionBtn = new QPushButton(isRunning ? "Stop" : "Launch");
            actionBtn->setFixedWidth(70);
            if (isRunning) {
                actionBtn->setStyleSheet("background-color: #c62828; color: white;");
            } else if (needsSetup) {
                actionBtn->setEnabled(false);
                actionBtn->setToolTip("Run Setup first (right-click \u2192 Setup Account)");
            } else if (isSteam) {
                actionBtn->setStyleSheet("background-color: #1565c0; color: white;");
            } else {
                actionBtn->setStyleSheet("background-color: #2e7d32; color: white;");
                actionBtn->setEnabled(!m_basePrefix.isEmpty());
            }

            connect(actionBtn, &QPushButton::clicked, this, [this, accountId, isRunning, isSteam]() {
                if (isRunning) {
                    m_processManager->stopAccount(accountId);
                } else if (isSteam) {
                    launchSteamAccount(accountId);
                } else {
                    appendLog(QString("Launching: %1").arg(accountId));
                    m_processManager->launchAccount(accountId, m_basePrefix, m_gw2ExePath);
                }
                refreshAccountList();
            });
            rowLayout->addWidget(actionBtn);

            item->setSizeHint(rowWidget->sizeHint());
            m_accountList->setItemWidget(item, rowWidget);

        } else if (appMap.contains(id)) {
            const auto &app = appMap[id];
            auto *item = new QListWidgetItem(m_accountList);
            item->setData(Qt::UserRole, app.id);
            item->setData(Qt::UserRole + 1, "externalApp");
            item->setFlags(Qt::ItemIsSelectable | Qt::ItemIsEnabled | Qt::ItemIsDragEnabled);

            auto *rowWidget = new QWidget;
            auto *rowLayout = new QHBoxLayout(rowWidget);
            rowLayout->setContentsMargins(6, 4, 6, 4);

            auto *nameLabel = new QLabel(app.name);
            QFont nameFont = nameLabel->font();
            nameFont.setPointSize(nameFont.pointSize() + 1);
            nameLabel->setFont(nameFont);
            rowLayout->addWidget(nameLabel);
            rowLayout->addStretch();

            QString appId = app.id;
            auto *launchBtn = new QPushButton("Launch");
            launchBtn->setFixedWidth(70);
            launchBtn->setStyleSheet("background-color: #1565c0; color: white;");
            connect(launchBtn, &QPushButton::clicked, this, [this, appId]() {
                onLaunchExternalApp(appId);
            });
            rowLayout->addWidget(launchBtn);

            item->setSizeHint(rowWidget->sizeHint());
            m_accountList->setItemWidget(item, rowWidget);
        }
    }

    updateButtonStates();
}

void MainWindow::updateButtonStates()
{
    // Need a base prefix and at least one main account before adding alts
    bool hasMain = false;
    for (const auto &acct : m_accountManager->accounts()) {
        if (acct.isMain) { hasMain = true; break; }
    }
    m_addAltAction->setEnabled(!m_basePrefix.isEmpty() && hasMain);
    updateMultiLaunchButton();
}

void MainWindow::appendLog(const QString &message)
{
    QString timestamp = QDateTime::currentDateTime().toString("hh:mm:ss");
    m_logView->append(QString("[%1] %2").arg(timestamp, message));
}

void MainWindow::detectGW2Installation()
{
    appendLog("Searching for GW2 installations...");

    auto installs = m_detector->discoverGW2Installs();
    if (installs.isEmpty()) {
        appendLog("No GW2 installation found. Please configure in Settings.");
        return;
    }

    auto &gw2 = installs.first();
    m_basePrefix = gw2.winePrefix;
    m_gw2ExePath = gw2.exePath;
    m_accountManager->setBasePrefix(m_basePrefix);
    m_accountManager->setGw2ExePath(m_gw2ExePath);

    // Persist protonPath from detected install
    m_accountManager->setProtonPath(gw2.protonPath);
    m_processManager->setProtonPath(gw2.protonPath);

    appendLog(QString("Found GW2: %1").arg(gw2.name));
    appendLog(QString("  Prefix: %1").arg(m_basePrefix));
    appendLog(QString("  Exe: %1").arg(m_gw2ExePath));
    appendLog(QString("  Proton: %1").arg(
        gw2.protonPath.isEmpty() ? "GE-Proton (auto)" : gw2.protonPath));

    updateButtonStates();
}

void MainWindow::runSetupWizard()
{
    if (!m_accountManager->accounts().isEmpty()) {
        QMessageBox::information(this, "Setup Wizard",
            "The setup wizard is only available when no accounts exist.\n\n"
            "Use File \u2192 Settings to change configuration, or remove all accounts first.");
        return;
    }

    if (!InstallDetector::isUmuInstalled()) {
        QMessageBox::critical(this, "umu-launcher Required",
            "umu-launcher (umu-run) is not installed.\n\n"
            "Sir Launchalot requires umu-launcher to run Guild Wars 2.\n"
            "Please install it from your distribution's package manager\n"
            "or from https://github.com/Open-Wine-Components/umu-launcher");
        return;
    }

    SetupWizard wizard(m_detector, m_wineManager, this);
    if (wizard.exec() == QDialog::Accepted) {
        // Set and persist the base prefix and exe path
        m_basePrefix = wizard.winePrefix();
        m_gw2ExePath = wizard.gw2ExePath();
        m_accountManager->setBasePrefix(m_basePrefix);
        m_accountManager->setGw2ExePath(m_gw2ExePath);

        // Persist protonPath from detected install (empty = auto GE-Proton)
        QString detectedProton = wizard.protonPath();
        m_accountManager->setProtonPath(detectedProton);
        m_processManager->setProtonPath(detectedProton);

        // Create the main account (or update if re-running wizard)
        AccountManager::Account mainAcct;
        mainAcct.id = "main";
        mainAcct.displayName = wizard.accountName();
        mainAcct.isMain = true;

        // Steam installs require -provider Portal to bypass Steam auth
        if (wizard.source() == "steam") {
            if (!mainAcct.extraArgs.contains("-provider")) {
                mainAcct.extraArgs << "-provider" << "Portal";
            }
        }

        m_accountManager->addAccount(mainAcct);

        appendLog(QString("Main account created: %1").arg(mainAcct.displayName));
        appendLog(QString("  Prefix: %1").arg(m_basePrefix));
        appendLog(QString("  Exe: %1").arg(m_gw2ExePath));
        appendLog(QString("  Proton: %1").arg(detectedProton.isEmpty() ? "GE-Proton (auto)" : detectedProton));

        refreshAccountList();
        updateButtonStates();
    } else {
        appendLog("Setup wizard cancelled. Use File > Settings to configure manually.");
    }
}

void MainWindow::onAddAccount()
{
    // Check for detected Steam install that could be added as a Steam alt
    bool steamAvailable = false;
    bool steamAlreadyAdded = false;
    for (const auto &acct : m_accountManager->accounts()) {
        if (acct.isSteam) { steamAlreadyAdded = true; break; }
    }
    if (!steamAlreadyAdded) {
        auto installs = m_detector->discoverGW2Installs();
        for (const auto &inst : installs) {
            if (inst.source == "steam") {
                // Only offer if Steam prefix isn't already the main account's prefix
                if (QFileInfo(inst.winePrefix).canonicalFilePath() !=
                    QFileInfo(m_basePrefix).canonicalFilePath()) {
                    steamAvailable = true;
                }
                break;
            }
        }
    }

    if (steamAvailable) {
        auto reply = QMessageBox::question(this, "Add Alt",
            "A Steam GW2 installation was detected.\n\n"
            "Would you like to add it as a Steam alt?\n"
            "(Launches via Steam with API tracking \u2014 no prefix cloning needed.)\n\n"
            "Click 'No' to add a regular alt instead.",
            QMessageBox::Yes | QMessageBox::No | QMessageBox::Cancel);
        if (reply == QMessageBox::Cancel) return;
        if (reply == QMessageBox::Yes) {
            addSteamAlt();
            return;
        }
    }

    // Regular alt flow
    if (m_basePrefix.isEmpty()) {
        QMessageBox::warning(this, "Not Ready",
            "Please run the Setup Wizard first (File menu) to detect your GW2 installation.");
        return;
    }

    if (!m_processManager->runningAccounts().isEmpty()) {
        QMessageBox::warning(this, "Accounts Running",
            "Stop all running accounts before adding a new alt.\n\n"
            "Setup mode needs to launch GW2 via umu-run to capture credentials.");
        return;
    }

    m_wizardActive = true;
    AltSetupWizard wiz(m_accountManager, m_processManager, m_overlayManager, this);
    wiz.exec();
    m_wizardActive = false;

    if (wiz.setupSucceeded()) {
        auto acct = wiz.createdAccount();
        appendLog(QString("Added and set up account: %1").arg(acct.displayName));
    }
    refreshAccountList();
    updateButtonStates();
}

void MainWindow::addSteamAlt()
{
    // Auto-detect steam command (native vs flatpak)
    QString steamCommand;
    if (!QStandardPaths::findExecutable("steam").isEmpty()) {
        steamCommand = "steam steam://rungameid/1284210";
    } else {
        steamCommand = "flatpak run com.valvesoftware.Steam steam://rungameid/1284210";
    }

    AccountDialog dlg(this);
    dlg.setBasePrefix(m_accountManager->basePrefix());
    dlg.setWindowTitle("Add Steam Alt");
    dlg.setSteamMode(steamCommand);
    if (dlg.exec() != QDialog::Accepted) return;

    auto acct = dlg.account();
    if (acct.displayName.isEmpty()) {
        acct.displayName = "Steam";
    }
    acct.isSteam = true;

    if (m_accountManager->addAccount(acct)) {
        appendLog(QString("Added Steam alt: %1").arg(acct.displayName));
        fetchApiData();
        refreshAccountList();
        updateButtonStates();
    }
}

void MainWindow::launchSteamAccount(const QString &accountId)
{
    auto acct = m_accountManager->account(accountId);
    if (acct.launchCommand.isEmpty()) {
        appendLog(QString("ERROR: No launch command for Steam account '%1'")
            .arg(acct.displayName));
        return;
    }

    appendLog(QString("Launching Steam: %1 (%2)")
        .arg(acct.displayName, acct.launchCommand));

    // Install .desktop file for KDE taskbar icon
    if (acct.launchCommand.contains("1284210")) {
        QString appsDir = QDir::homePath() + "/.local/share/applications";
        QString desktopPath = appsDir + "/steam-gw2.desktop";
        QString iconPath = QDir::homePath()
            + "/.local/share/icons/hicolor/256x256/apps/gw2.png";
        if (!QFile::exists(iconPath)) iconPath = "gw2";

        QDir().mkpath(appsDir);
        QFile desktop(desktopPath);
        if (desktop.open(QIODevice::WriteOnly | QIODevice::Text)) {
            QTextStream ds(&desktop);
            ds << "[Desktop Entry]\n";
            ds << "Type=Application\n";
            ds << "Name=GW2 - " << acct.displayName << "\n";
            ds << "Exec=steam steam://rungameid/1284210\n";
            ds << "StartupWMClass=steam_app_1284210\n";
            ds << "NoDisplay=true\n";
            ds << "Icon=" << iconPath << "\n";
        }
        QProcess::startDetached("update-desktop-database", {appsDir});
    }

    // Launch with env cleanup and session detach (same as external apps)
    QStringList args = QProcess::splitCommand(acct.launchCommand);
    if (args.isEmpty()) return;
    QString program = args.takeFirst();
    QStringList wrappedArgs;
    wrappedArgs << "-u" << "GIO_LAUNCHED_DESKTOP_FILE"
                << "-u" << "GIO_LAUNCHED_DESKTOP_FILE_PID"
                << "-u" << "DESKTOP_STARTUP_ID"
                << "-u" << "XDG_ACTIVATION_TOKEN"
                << "setsid" << "--wait" << program << args;
    QProcess::startDetached("env", wrappedArgs);
}

// Carries across the fields the edit dialog does not manage. Anything not listed
// here is owned by the dialog: name, extraArgs, envVars, addon settings, API key
// and display toggles, sidecars, and the Steam launch command.
static AccountManager::Account mergeEditedAccount(const AccountManager::Account &original,
                                                   AccountManager::Account edited)
{
    edited.id = original.id;
    edited.email = original.email;
    edited.password = original.password;
    edited.localDatPath = original.localDatPath;
    edited.gfxSettingsPath = original.gfxSettingsPath;
    edited.multiLaunch = original.multiLaunch;   // ticked in the launch menu, not here
    edited.lastPlayed = original.lastPlayed;     // recorded when a session ends
    return edited;
}

void MainWindow::onEditAccount()
{
    auto items = m_accountList->selectedItems();
    if (items.isEmpty()) return;

    QString id = items.first()->data(Qt::UserRole).toString();
    auto acct = m_accountManager->account(id);

    AccountDialog dlg(this);
    dlg.setBasePrefix(m_accountManager->basePrefix());
    if (!m_gw2ExePath.isEmpty())
        dlg.setAddonsDir(QFileInfo(m_gw2ExePath).absolutePath() + "/addons");
    connect(&dlg, &AccountDialog::resyncAddonSettingsRequested, this,
            [this, &dlg, acct](const QString &id) {
                // Resync copies whatever the account's selections currently say,
                // so save what is on screen first — otherwise the button would
                // act on the previously saved list rather than the visible one.
                m_accountManager->updateAccount(mergeEditedAccount(acct, dlg.account()));
                onResyncAddonSettings(id);
            });
    dlg.setAccount(acct);
    if (dlg.exec() == QDialog::Accepted) {
        auto updated = mergeEditedAccount(acct, dlg.account());
        if (m_accountManager->updateAccount(updated)) {
            appendLog(QString("Updated account: %1").arg(updated.displayName));
            fetchApiData();
            refreshAccountList();
        }
    }
}

void MainWindow::onResyncAddonSettings(const QString &accountId)
{
    if (m_basePrefix.isEmpty() || m_gw2ExePath.isEmpty()) {
        QMessageBox::warning(this, "Resync Addon Settings",
            "No Guild Wars 2 installation is configured yet.");
        return;
    }

    if (m_processManager->resyncAddonSettings(accountId, m_basePrefix, m_gw2ExePath)) {
        appendLog("Resynced addon settings from the main account.");
        QMessageBox::information(this, "Resync Addon Settings",
            "Addon settings copied from the main account.");
    } else {
        QMessageBox::information(this, "Resync Addon Settings",
            "This alt has no addon folder yet. Its settings will be copied "
            "from the main account the next time it launches.");
    }
}

void MainWindow::onRemoveAccount()
{
    auto items = m_accountList->selectedItems();
    if (items.isEmpty()) return;

    QString id = items.first()->data(Qt::UserRole).toString();
    auto acct = m_accountManager->account(id);

    if (acct.isMain && m_accountManager->accounts().size() > 1) {
        QMessageBox::warning(this, "Cannot Remove",
            "Remove all alt accounts before removing the main account.");
        return;
    }

    auto result = QMessageBox::question(this, "Remove Account",
        QString("Remove account '%1'?\n\n"
                "This will delete the overlay data for this account.")
            .arg(acct.displayName));

    if (result == QMessageBox::Yes) {
        m_processManager->stopAccount(id);
        m_accountManager->removeAccount(id);
        appendLog(QString("Removed account: %1").arg(acct.displayName));
        refreshAccountList();
    }
}

void MainWindow::onSetupAccount()
{
    auto items = m_accountList->selectedItems();
    if (items.isEmpty()) return;

    QString id = items.first()->data(Qt::UserRole).toString();
    auto acct = m_accountManager->account(id);

    if (acct.isMain) {
        QMessageBox::information(this, "Setup Account",
            "The main account doesn't need setup — it uses the base prefix directly.");
        return;
    }

    if (!m_processManager->runningAccounts().isEmpty()) {
        QMessageBox::warning(this, "Accounts Running",
            "Stop all running accounts before running setup.");
        return;
    }

    auto result = QMessageBox::information(this, "Setup Account",
        QString("This will launch GW2 to capture credentials for '%1'.\n\n"
                "Steps:\n"
                "1. Enter your alt account credentials on the GW2 launcher\n"
                "2. Check 'Remember Account Name' and 'Remember Password'\n"
                "3. Log in and reach character select\n"
                "4. Close the game\n\n"
                "Your main account's credentials will be backed up and restored automatically.\n\n"
                "Continue?").arg(acct.displayName),
        QMessageBox::Ok | QMessageBox::Cancel, QMessageBox::Ok);

    if (result != QMessageBox::Ok) return;

    appendLog(QString("Starting setup for: %1").arg(acct.displayName));
    m_processManager->setupAccount(id);
    refreshAccountList();
}

void MainWindow::onSetupComplete(const QString &accountId, bool success)
{
    auto acct = m_accountManager->account(accountId);
    if (success) {
        appendLog(QString("Setup complete for '%1' \u2014 credentials captured!")
            .arg(acct.displayName));
    } else {
        appendLog(QString("Setup for '%1' did not capture credentials.")
            .arg(acct.displayName));
    }

    // Only show popups when setup was triggered outside the wizard (via context menu)
    if (!m_wizardActive) {
        if (success) {
            QMessageBox::information(this, "Setup Complete",
                QString("Credentials captured for '%1'!\n\n"
                        "You can now launch this account and it will auto-login.")
                    .arg(acct.displayName));
        } else {
            QMessageBox::warning(this, "Setup Incomplete",
                QString("Credentials were not captured for '%1'.\n\n"
                        "Make sure you entered alt credentials with 'Remember' checked, "
                        "logged in, and closed the game normally.")
                    .arg(acct.displayName));
        }
    }
    refreshAccountList();
}

void MainWindow::onSettings()
{
    SettingsDialog dlg(this);
    dlg.setBasePrefix(m_basePrefix);
    dlg.setGw2ExePath(m_gw2ExePath);
    dlg.setApiRefreshInterval(m_accountManager->apiRefreshInterval());
    dlg.setCheckForUpdatesEnabled(m_accountManager->checkForUpdatesEnabled());
    dlg.setMultiLaunchDelay(m_accountManager->multiLaunchDelay());
    dlg.setConfirmMultiLaunchEnabled(m_accountManager->confirmMultiLaunch());

    if (dlg.exec() == QDialog::Accepted) {
        m_basePrefix = dlg.basePrefix();
        m_gw2ExePath = dlg.gw2ExePath();
        m_accountManager->setBasePrefix(m_basePrefix);
        m_accountManager->setGw2ExePath(m_gw2ExePath);

        int interval = dlg.apiRefreshInterval();
        m_accountManager->setApiRefreshInterval(interval);
        m_apiRefreshTimer->start(interval * 60 * 1000);

        m_accountManager->setCheckForUpdatesEnabled(dlg.checkForUpdatesEnabled());
        m_accountManager->setMultiLaunchDelay(dlg.multiLaunchDelay());
        m_accountManager->setConfirmMultiLaunch(dlg.confirmMultiLaunchEnabled());

        appendLog("Settings updated.");
        refreshAccountList();
    }
}

void MainWindow::onToggleLog()
{
    if (m_logWindow->isVisible()) {
        m_logWindow->hide();
    } else {
        m_logWindow->show();
        m_logWindow->raise();
        m_logWindow->activateWindow();
    }
}

// Selects the row for an account or external app by id, looking it up now
// rather than trusting a pointer taken earlier. Returns false when the item has
// gone, in which case the caller should do nothing.
bool MainWindow::selectAccountRow(const QString &id)
{
    for (int i = 0; i < m_accountList->count(); ++i) {
        auto *item = m_accountList->item(i);
        if (item && item->data(Qt::UserRole).toString() == id) {
            m_accountList->setCurrentRow(i);
            return true;
        }
    }
    return false;
}

void MainWindow::onAccountContextMenu(const QPoint &pos)
{
    auto *item = m_accountList->itemAt(pos);
    if (!item) return;

    QString id = item->data(Qt::UserRole).toString();
    QString itemType = item->data(Qt::UserRole + 1).toString();

    // Only the id is captured below, never the item. menu.exec() runs a nested
    // event loop, and refreshAccountList() clears the list — which an arriving
    // API reply or an exiting game will do — so any item pointer taken now is
    // liable to be dangling by the time an action fires.
    QMenu menu(this);

    if (itemType == "externalApp") {
        auto *editAction = menu.addAction("Edit");
        connect(editAction, &QAction::triggered, this, [this, id]() {
            onEditExternalApp(id);
        });
        auto *removeAction = menu.addAction("Remove");
        connect(removeAction, &QAction::triggered, this, [this, id]() {
            onRemoveExternalApp(id);
        });
    } else {
        auto acct = m_accountManager->account(id);

        if (!acct.isMain && !acct.isSteam) {
            bool hasRunning = !m_processManager->runningAccounts().isEmpty();
            auto *setupAction = menu.addAction("Setup Account (re-capture credentials)");
            setupAction->setEnabled(!hasRunning);
            connect(setupAction, &QAction::triggered, this, [this, id]() {
                if (selectAccountRow(id)) onSetupAccount();
            });
            menu.addSeparator();
        }

        auto *editAction = menu.addAction("Edit");
        connect(editAction, &QAction::triggered, this, [this, id]() {
            if (selectAccountRow(id)) onEditAccount();
        });

        auto *removeAction = menu.addAction("Remove");
        connect(removeAction, &QAction::triggered, this, [this, id]() {
            if (selectAccountRow(id)) onRemoveAccount();
        });
    }

    menu.exec(m_accountList->viewport()->mapToGlobal(pos));
}

void MainWindow::refreshExternalAppList()
{
    refreshAccountList();
}

void MainWindow::onAddExternalApp()
{
    QDialog dlg(this);
    dlg.setWindowTitle("Add External App");
    dlg.setMinimumWidth(450);
    auto *layout = new QVBoxLayout(&dlg);
    auto *form = new QFormLayout;
    auto *nameEdit = new QLineEdit;
    nameEdit->setPlaceholderText("e.g. Discord, TeamSpeak, ...");
    form->addRow("App name:", nameEdit);
    auto *cmdEdit = new QLineEdit;
    cmdEdit->setPlaceholderText("e.g. discord, /usr/bin/teamspeak");
    form->addRow("Command:", cmdEdit);
    layout->addLayout(form);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    layout->addWidget(buttons);

    if (dlg.exec() != QDialog::Accepted) return;
    if (nameEdit->text().trimmed().isEmpty() || cmdEdit->text().trimmed().isEmpty()) return;

    AccountManager::ExternalApp app;
    app.id = QString("app_%1").arg(QDateTime::currentMSecsSinceEpoch());
    app.name = nameEdit->text().trimmed();
    app.command = cmdEdit->text().trimmed();
    m_accountManager->addExternalApp(app);
    appendLog(QString("Added external app: %1").arg(app.name));
    refreshExternalAppList();
}

void MainWindow::onEditExternalApp(const QString &appId)
{
    auto apps = m_accountManager->externalApps();
    for (const auto &app : apps) {
        if (app.id == appId) {
            QDialog dlg(this);
            dlg.setWindowTitle("Edit External App");
            dlg.setMinimumWidth(450);
            auto *layout = new QVBoxLayout(&dlg);
            auto *form = new QFormLayout;
            auto *nameEdit = new QLineEdit(app.name);
            form->addRow("App name:", nameEdit);
            auto *cmdEdit = new QLineEdit(app.command);
            form->addRow("Command:", cmdEdit);
            layout->addLayout(form);
            auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
            connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
            connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
            layout->addWidget(buttons);

            if (dlg.exec() != QDialog::Accepted) return;
            if (nameEdit->text().trimmed().isEmpty() || cmdEdit->text().trimmed().isEmpty()) return;

            AccountManager::ExternalApp updated;
            updated.id = app.id;
            updated.name = nameEdit->text().trimmed();
            updated.command = cmdEdit->text().trimmed();
            m_accountManager->updateExternalApp(updated);
            appendLog(QString("Updated external app: %1").arg(updated.name));
            refreshAccountList();
            return;
        }
    }
}

void MainWindow::onRemoveExternalApp(const QString &appId)
{
    m_accountManager->removeExternalApp(appId);
    appendLog(QString("Removed external app: %1").arg(appId));
    refreshExternalAppList();
}

void MainWindow::onLaunchExternalApp(const QString &appId)
{
    auto apps = m_accountManager->externalApps();
    for (const auto &app : apps) {
        if (app.id == appId) {
            appendLog(QString("Launching: %1 (%2)").arg(app.name, app.command));
            QStringList args = QProcess::splitCommand(app.command);
            if (args.isEmpty()) {
                appendLog(QString("ERROR: Empty command for '%1'").arg(app.name));
                return;
            }

            // If launching Steam GW2, install a .desktop file so KDE shows
            // the GW2 icon instead of Sir Launchalot's
            if (app.command.contains("1284210")) {
                QString appsDir = QDir::homePath() + "/.local/share/applications";
                QString desktopPath = appsDir + "/steam-gw2.desktop";
                QString iconPath = QDir::homePath()
                    + "/.local/share/icons/hicolor/256x256/apps/gw2.png";
                if (!QFile::exists(iconPath)) iconPath = "gw2";

                QDir().mkpath(appsDir);
                QFile desktop(desktopPath);
                if (desktop.open(QIODevice::WriteOnly | QIODevice::Text)) {
                    QTextStream ds(&desktop);
                    ds << "[Desktop Entry]\n";
                    ds << "Type=Application\n";
                    ds << "Name=Guild Wars 2 (Steam)\n";
                    ds << "Exec=steam steam://rungameid/1284210\n";
                    ds << "StartupWMClass=steam_app_1284210\n";
                    ds << "NoDisplay=true\n";
                    ds << "Icon=" << iconPath << "\n";
                }
                QProcess::startDetached("update-desktop-database", {appsDir});
            }

            // Clear desktop file hints so KDE doesn't show Sir Launchalot's
            // icon for the launched app, and use setsid for session detach
            QString program = args.takeFirst();
            QStringList wrappedArgs;
            wrappedArgs << "-u" << "GIO_LAUNCHED_DESKTOP_FILE"
                        << "-u" << "GIO_LAUNCHED_DESKTOP_FILE_PID"
                        << "-u" << "DESKTOP_STARTUP_ID"
                        << "-u" << "XDG_ACTIVATION_TOKEN"
                        << "setsid" << "--wait" << program << args;
            QProcess::startDetached("env", wrappedArgs);
            return;
        }
    }
}

void MainWindow::onUpdateAlts()
{
    if (m_basePrefix.isEmpty() || m_gw2ExePath.isEmpty()) {
        QMessageBox::warning(this, "Not Ready",
            "Please run the Setup Wizard first to configure your GW2 installation.");
        return;
    }

    if (!m_processManager->runningAccounts().isEmpty()) {
        QMessageBox::warning(this, "Accounts Running",
            "Stop all running accounts before updating alts.");
        return;
    }

    // Collect all alt account IDs that have saved credentials (skip Steam alts)
    QStringList altIds;
    for (const auto &acct : m_accountManager->accounts()) {
        if (!acct.isMain && !acct.isSteam) {
            QString savedLocalDat = m_overlayManager->dataDir() + "/" + acct.id + "/saved/Local.dat";
            if (QFile::exists(savedLocalDat)) {
                altIds.append(acct.id);
            } else {
                appendLog(QString("Skipping %1 — no saved credentials").arg(
                    acct.displayName.isEmpty() ? acct.id : acct.displayName));
            }
        }
    }

    if (altIds.isEmpty()) {
        QMessageBox::information(this, "No Alts",
            "No alt accounts with saved credentials found.\n"
            "Use 'Setup Account' on each alt first.");
        return;
    }

    auto reply = QMessageBox::question(this, "Update Alts",
        QString("This will update Local.dat for %1 alt account(s) by launching "
                "GW2 with -image in the base prefix.\n\n"
                "Make sure the main account is already updated.\n\n"
                "Continue?").arg(altIds.size()),
        QMessageBox::Yes | QMessageBox::No);
    if (reply != QMessageBox::Yes) return;

    appendLog(QString("=== Updating %1 alt(s) ===").arg(altIds.size()));

    m_processManager->updateAllAlts(altIds, m_basePrefix, m_gw2ExePath);
}

void MainWindow::onInstanceStarted(const QString &accountId)
{
    appendLog(QString("Instance started: %1").arg(accountId));
    refreshAccountList();
}

void MainWindow::onInstanceStopped(const QString &accountId)
{
    appendLog(QString("Instance stopped: %1").arg(accountId));

    // Record when this account was last played. The GW2 API only catches up
    // about five minutes after a logout, which is too slow to tell at a glance
    // which account you have already been through (issue #6).
    auto acct = m_accountManager->account(accountId);
    if (!acct.id.isEmpty()) {
        acct.lastPlayed = QDateTime::currentSecsSinceEpoch();
        m_accountManager->updateAccount(acct);
    }

    refreshAccountList();
}

void MainWindow::onInstanceError(const QString &accountId, const QString &error)
{
    appendLog(QString("ERROR [%1]: %2").arg(accountId, error));
    refreshAccountList();
}

void MainWindow::onInstanceOutput(const QString &accountId, const QString &output)
{
    appendLog(QString("[%1] %2").arg(accountId, output.trimmed()));

    // Reflect umu-launcher runtime update progress in the status label so the
    // user knows something is happening (updates can take 30s+ with no other UI feedback).
    QString line = output.trimmed();
    if (line.contains("Updating steamrt3") || line.contains("Downloading steamrt3")) {
        m_statusLabel->setText("⏳ Updating umu runtime, please wait...");
        m_statusLabel->setStyleSheet("color: #ffa726;");
    } else if (line.contains("steamrt3 is up to date") || line.contains("mtree is OK")) {
        m_statusLabel->setText("umu runtime up to date");
        m_statusLabel->setStyleSheet("color: #9e9e9e;");
    }
}

// ---------------------------------------------------------------------------
// Multi-account launch
// ---------------------------------------------------------------------------

QString MainWindow::multiLaunchSkipReason(const QString &accountId) const
{
    auto acct = m_accountManager->account(accountId);
    if (acct.id.isEmpty())
        return "no longer exists";

    if (m_processManager->instanceState(accountId) != ProcessManager::InstanceState::Stopped)
        return "already running";

    if (!acct.isSteam) {
        if (m_basePrefix.isEmpty())
            return "no base prefix configured";
        if (!acct.isMain &&
            !QFile::exists(m_overlayManager->dataDir() + "/" + accountId + "/saved/Local.dat"))
            return "needs Setup first";
    }

    return QString();
}

void MainWindow::updateMultiLaunchButton()
{
    if (!m_multiLaunchBtn)
        return;

    if (m_multiLaunchTotal > 0) {
        int launched = m_multiLaunchTotal - m_multiLaunchQueue.size();
        m_multiLaunchBtn->setText(QString("Cancel (%1 of %2 launched)")
                                      .arg(launched).arg(m_multiLaunchTotal));
        m_multiLaunchBtn->setStyleSheet("background-color: #c62828; color: white;");
        m_multiLaunchBtn->setToolTip("Stop launching the remaining accounts");
        return;
    }

    int selected = 0;
    for (const auto &acct : m_accountManager->accounts()) {
        if (acct.multiLaunch) ++selected;
    }

    if (selected > 0) {
        m_multiLaunchBtn->setText(QString("Launch Selected (%1)").arg(selected));
        m_multiLaunchBtn->setStyleSheet("background-color: #2e7d32; color: white;");
        m_multiLaunchBtn->setToolTip("Launch the ticked accounts one after another\n"
                                     "(right-click to change the selection)");
    } else {
        m_multiLaunchBtn->setText("Select Accounts to Launch…");
        m_multiLaunchBtn->setStyleSheet(QString());
        m_multiLaunchBtn->setToolTip("Choose which accounts a single click should launch");
    }
}

void MainWindow::onMultiLaunchMenu(const QPoint &pos)
{
    showMultiLaunchMenu(m_multiLaunchBtn->mapToGlobal(pos));
}

void MainWindow::showMultiLaunchMenu(const QPoint &globalPos)
{
    if (m_multiLaunchTotal > 0)
        return;     // selection stays put while a queue is running

    auto accounts = m_accountManager->accounts();
    if (accounts.isEmpty()) {
        QMessageBox::information(this, "No Accounts",
            "Add an account before setting up a multi-account launch.");
        return;
    }

    KeepOpenMenu menu(this);
    menu.setToolTipsVisible(true);

    QAction *header = menu.addAction("Accounts to launch");
    header->setEnabled(false);
    menu.addSeparator();

    for (const auto &acct : accounts) {
        QAction *entry = menu.addAction(acct.displayName);
        entry->setCheckable(true);
        entry->setChecked(acct.multiLaunch);

        QString reason = multiLaunchSkipReason(acct.id);
        if (!reason.isEmpty())
            entry->setToolTip("Currently would be skipped: " + reason);

        QString id = acct.id;
        connect(entry, &QAction::toggled, this, [this, id](bool on) {
            auto acct = m_accountManager->account(id);
            if (acct.id.isEmpty()) return;
            acct.multiLaunch = on;
            m_accountManager->updateAccount(acct);
            updateMultiLaunchButton();
        });
    }

    menu.addSeparator();
    QAction *selectAll = menu.addAction("Select All");
    QAction *selectNone = menu.addAction("Select None");

    auto setAll = [this](bool on) {
        for (auto acct : m_accountManager->accounts()) {
            if (acct.multiLaunch == on) continue;
            acct.multiLaunch = on;
            m_accountManager->updateAccount(acct);
        }
        updateMultiLaunchButton();
    };
    connect(selectAll, &QAction::triggered, this, [setAll]() { setAll(true); });
    connect(selectNone, &QAction::triggered, this, [setAll]() { setAll(false); });

    menu.exec(globalPos);
}

void MainWindow::onMultiLaunch()
{
    if (m_multiLaunchTotal > 0) {
        cancelMultiLaunch();
        return;
    }

    QStringList ids;
    QStringList names;
    QStringList skipped;
    for (const auto &acct : m_accountManager->accounts()) {
        if (!acct.multiLaunch)
            continue;
        QString reason = multiLaunchSkipReason(acct.id);
        if (reason.isEmpty()) {
            ids << acct.id;
            names << acct.displayName;
        } else {
            skipped << QString("%1 — %2").arg(acct.displayName, reason);
        }
    }

    // Nothing ticked at all: go straight to the picker rather than scolding.
    if (ids.isEmpty() && skipped.isEmpty()) {
        showMultiLaunchMenu(m_multiLaunchBtn->mapToGlobal(
            QPoint(0, m_multiLaunchBtn->height())));
        return;
    }

    if (ids.isEmpty()) {
        QMessageBox::information(this, "Nothing to Launch",
            "None of the selected accounts can launch right now:\n\n  • "
            + skipped.join("\n  • "));
        return;
    }

    int delay = m_accountManager->multiLaunchDelay();

    if (m_accountManager->confirmMultiLaunch()) {
        QString text = QString("Launch %1 account%2 in this order?\n\n  • %3")
                           .arg(ids.size())
                           .arg(ids.size() == 1 ? "" : "s")
                           .arg(names.join("\n  • "));
        if (ids.size() > 1) {
            text += QString("\n\nEach launch starts %1 second%2 after the one before.")
                        .arg(delay).arg(delay == 1 ? "" : "s");
        }
        if (!skipped.isEmpty())
            text += "\n\nSkipped:\n  • " + skipped.join("\n  • ");

        auto reply = QMessageBox::question(this, "Launch Multiple Accounts", text,
                                           QMessageBox::Yes | QMessageBox::No,
                                           QMessageBox::No);
        if (reply != QMessageBox::Yes)
            return;
    }

    for (const auto &entry : skipped)
        appendLog("Multi-launch: skipping " + entry);

    startMultiLaunchQueue(ids);
}

void MainWindow::startMultiLaunchQueue(const QStringList &ids)
{
    m_multiLaunchQueue = ids;
    m_multiLaunchTotal = ids.size();
    appendLog(QString("Multi-launch: %1 account(s), %2s apart.")
                  .arg(ids.size()).arg(m_accountManager->multiLaunchDelay()));
    processMultiLaunchQueue();
}

void MainWindow::processMultiLaunchQueue()
{
    if (m_multiLaunchQueue.isEmpty())
        return;

    QString id = m_multiLaunchQueue.takeFirst();
    auto acct = m_accountManager->account(id);
    QString name = acct.displayName.isEmpty() ? id : acct.displayName;

    // Re-check: conditions can change between confirming and reaching this turn.
    QString reason = multiLaunchSkipReason(id);
    if (!reason.isEmpty()) {
        appendLog(QString("Multi-launch: skipping %1 — %2").arg(name, reason));
    } else {
        appendLog(QString("Multi-launch: launching %1").arg(name));
        if (acct.isSteam)
            launchSteamAccount(id);
        else
            m_processManager->launchAccount(id, m_basePrefix, m_gw2ExePath);
    }

    refreshAccountList();

    if (m_multiLaunchTotal == 0)
        return;     // cancelled while that launch was in flight

    if (m_multiLaunchQueue.isEmpty()) {
        appendLog("Multi-launch: finished.");
        m_multiLaunchTotal = 0;
        updateMultiLaunchButton();
        return;
    }

    m_multiLaunchTimer->start(m_accountManager->multiLaunchDelay() * 1000);
    updateMultiLaunchButton();
}

void MainWindow::cancelMultiLaunch()
{
    if (m_multiLaunchTotal == 0)
        return;

    m_multiLaunchTimer->stop();
    if (!m_multiLaunchQueue.isEmpty()) {
        appendLog(QString("Multi-launch cancelled — %1 account(s) not launched.")
                      .arg(m_multiLaunchQueue.size()));
    }
    m_multiLaunchQueue.clear();
    m_multiLaunchTotal = 0;
    updateMultiLaunchButton();
}

void MainWindow::fetchApiData()
{
    bool fetching = false;
    for (const auto &acct : m_accountManager->accounts()) {
        if (!acct.apiKey.isEmpty() &&
            (acct.showAccountName || acct.showDailyVault || acct.showWeeklyVault ||
             acct.showLastSeen)) {
            m_apiClient->fetchAccountData(acct.id, acct.apiKey);
            fetching = true;
        }
    }
    if (fetching)
        m_statusLabel->setText("Refreshing API data...");
}
