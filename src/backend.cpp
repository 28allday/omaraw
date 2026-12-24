#include "backend.h"
#include "curatedpresets.h"
#include <QDirIterator>
#include <atomic>
#include <functional>
#include <QScopeGuard>
#include <QThread>
#include <memory>
#include <algorithm>
#include <QEventLoop>
#include "xmppreset.h"
#include "cameraprofiles.h"
#include <cmath>
#include <limits>
#include "catalogbackup.h"
#include "engineservice.h"
#include "aiservice.h"
#include "denoiseservice.h"
#include "hdrmerge.h"
#include "metadata.h"
#include "sheets.h"
#include "thumbnailer.h"
#include "resourcebudget.h"
#include "snapshotpreview.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QQuickWindow>
#include <QSqlQuery>
#include <QSqlError>
#include <QSaveFile>
#include <QCryptographicHash>
#include <QUuid>
#include <QDate>
#include <QDesktopServices>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QDir>
#include <QFileInfo>
#include <QProcessEnvironment>
#include <QSettings>
#include <QHash>
#include <QKeySequence>
#include <QKeyEvent>
#include <QRegularExpression>
#include <QLockFile>
#include <QProcess>
#include <QTimer>
#include <QStorageInfo>
#include <algorithm>
#include <QStandardPaths>
#include <QUrl>
#include <QDebug>

// Each Backend owns a connection of its own, so two in one process (the
// tests, a future second window) never pull the rug from under each other.
static QString localPath(QString p) { if (p.startsWith(QLatin1String("file:"))) p = QUrl(p).toLocalFile(); return QDir::cleanPath(p); }

static QString catalogConnectionName() {
    static int n = 0;
    return QStringLiteral("catalog-%1").arg(++n);
}

Backend::Backend(QObject *parent) : QObject(parent), m_catalog(catalogConnectionName()), m_importer(this) {
    setupAutoTags();
    connect(&m_resources, &ResourceSettings::memoryChanged, this, [this] {
        const int mib = m_resources.effectiveMemoryMiB();
        { QMutexLocker lock(&m_snapMutex); m_snapImages.setMaxCost(ResourceBudget::forMemory(mib).snapshots * 1024); }
        if (m_engine) m_engine->setMemoryBudget(mib);
    });
    m_snapImages.setMaxCost(ResourceBudget::forMemory(m_resources.effectiveMemoryMiB()).snapshots * 1024);
    connect(&DisplayColour::instance(), &DisplayColour::changed, this, [this] {
        m_model.invalidateAll(); emit selectionChanged(); emit catalogChanged();
    });
    m_writeSidecars = QSettings().value(QStringLiteral("sidecars/write"), false).toBool();
    m_embedXmp = QSettings().value(QStringLiteral("sidecars/embed"), false).toBool();
    m_autoAdvance = QSettings().value(QStringLiteral("library/autoAdvance"), false).toBool();
    m_autoBackup = QSettings().value(QStringLiteral("catalog/autoBackup"), true).toBool();
    m_askCatalog = QSettings().value(QStringLiteral("catalog/askAtStartup"), false).toBool();
    m_showLaunchScreen = QSettings().value(QStringLiteral("launch/showAtStartup"), true).toBool();
    m_recentKeywords = QSettings().value(QStringLiteral("library/recentKeywords")).toStringList();
    m_shortcutOverrides = QSettings().value(QStringLiteral("shortcuts/overrides")).toMap();
    m_reducedMotion = QSettings().value(QStringLiteral("access/reducedMotion"), false).toBool();
    m_labelNames = QSettings().value(QStringLiteral("labels/names")).toMap();
    m_highContrast = QSettings().value(QStringLiteral("access/highContrast"), false).toBool();
    m_colourCritical = QSettings().value(QStringLiteral("appearance/colourCritical"), false).toBool();
    m_favouritePresets = QSettings().value(QStringLiteral("develop/favouritePresets")).toStringList();
    m_recentPresets = QSettings().value(QStringLiteral("develop/recentPresets")).toStringList();
    // Watched folders: a burst of writes becomes one import once the disk
    // has been quiet for two seconds.
    m_watchTimer.setSingleShot(true);
    m_watchTimer.setInterval(2000);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this](const QString &dir) { m_watchPending.insert(dir); m_watchTimer.start(); });
    connect(&m_watchTimer, &QTimer::timeout, this, &Backend::importWatched);
    m_savedFilters = QSettings().value(QStringLiteral("library/savedFilters")).toList();
    m_model.setCatalog(&m_catalog);
    m_model.setSelection(&m_selection, &m_currentId);
    connect(this, &Backend::selectionChanged, this, &Backend::saveBrowsingSession);
    connect(&m_importer, &Importer::progress, this, [this](int done, int total, const QString &file) {
        m_importProgress = total > 0 ? double(done) / total : 0;
        m_importStatus = total > 0 ? tr("Importing %1 of %2 — %3").arg(done).arg(total).arg(file)
                                   : tr("Scanning…");
        emit importChanged();
    });
    m_importRefresh.setSingleShot(true);
    m_importRefresh.setInterval(200);
    connect(&m_importRefresh, &QTimer::timeout, this, [this] { refresh(); });
    connect(&m_importer, &Importer::assetsCommitted, this, [this] {
        // Only refresh committed rows. Coalesce bursts without restarting
        // the timer indefinitely during a continuous stream of copies.
        if (!m_importRefresh.isActive()) m_importRefresh.start();
    });
    connect(&m_importer, &Importer::runningChanged, this, [this] { emit importChanged(); });
    connect(&m_importer, &Importer::fileMoved, this, [this](const QString &from, const QString &to) {
        m_importMoves.insert({from, to}, m_importSerial);
        followMovedFile(from, to);
    });
    connect(&m_importer, &Importer::finished, this, [this](int imported, int skipped, int importId, const QString &importError) {
        m_importRefresh.stop();
        QStringList errors = m_importMoveErrors;
        if (!importError.isEmpty()) errors.prepend(importError);
        const QString err = errors.join(QLatin1Char('\n'));
        m_lastImportError = err;
        m_importProgress = 0;
        m_importStatus.clear();
        emit importChanged();
        if (!err.isEmpty()) setStatus(tr("Import failed: %1").arg(err));
        else {
            QStringList notes;
            if (m_importer.lastCopied()) notes << tr("%1 copied").arg(m_importer.lastCopied());
            if (m_importer.lastDuplicates()) notes << tr("%1 already in the catalog").arg(m_importer.lastDuplicates());
            if (m_importer.lastFailed()) notes << tr("%1 failed").arg(m_importer.lastFailed());
            if (m_importer.lastBackedUp()) notes << tr("%1 backed up").arg(m_importer.lastBackedUp());
            if (m_importer.lastBackupFailed()) notes << tr("%1 second copies failed").arg(m_importer.lastBackupFailed());
            const int other = skipped - m_importer.lastDuplicates() - m_importer.lastFailed();
            if (other > 0) notes << tr("%1 skipped").arg(other);
            if (m_importer.lastCancelled())
                setStatus(tr("Import stopped after %1 photos%2 — the rest of the folder was not imported").arg(imported)
                              .arg(notes.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(notes.join(QStringLiteral(", ")))));
            else
                setStatus(notes.isEmpty() ? tr("Imported %1 photos").arg(imported) : tr("Imported %1 photos (%2)").arg(imported).arg(notes.join(QStringLiteral(", "))));
        }
        refresh();
        m_catalog.rescanFolders();
        if (m_watchImporting) {
            // Only the rows this import made are new; the rest were re-read in place.
            m_watchImporting = false;
            const int fresh = err.isEmpty() ? m_catalog.assetIdsOfImport(importId).size() : 0;
            if (fresh) setStatus(tr("Watched folder: %1 new photo%2").arg(fresh).arg(fresh == 1 ? "" : "s"));
            refreshWatches();
        }
        // The card goes only after a clean verified run: a failed copy, a
        // checksum miss or a stop part-way keeps it in the reader.
        if (err.isEmpty() && !m_importer.lastCancelled() && m_runningImportOptions.eject && m_runningImportOptions.mode == QLatin1String("verify") && !m_importer.lastFailed() && !m_importer.lastBackupFailed()) {
            const QString summary = statusMessage();
            m_ejectNote = summary;
            const QString e = ejectVolumeOf(m_importSource);
            if (!e.isEmpty()) { m_ejectNote.clear(); setStatus(tr("%1 — could not eject: %2").arg(summary, e)); }
        }
        // The importer already marked new photos for their first edit before
        // publishing them. Do not mark one again if it was opened or reset
        // while the remaining photos were still importing.
        // An edit that came with a photo in its sidecar is its starting point.
        applyEditsFromSidecars(m_importer.lastSidecarEdits());
        // Presets with rules land on the new photos now.
        if (err.isEmpty() && imported > 0 && m_catalog.presetRules().size() > 0) {
            QVariantList ids;
            for (int id : m_catalog.assetIdsOfImport(importId)) ids << id;
            const int n = applyPresetRules(ids);
            if (n > 0) setStatus(tr("Imported %1 photos, auto-applying presets to %2").arg(imported).arg(n));
        }
        // Bursts in this import become stacks, as asked in the Import panel.
        if (err.isEmpty() && imported > 0 && m_runningImportOptions.autoStackSeconds > 0) {
            const int made = m_catalog.autoStack(m_catalog.assetIdsOfImport(importId), m_runningImportOptions.autoStackSeconds);
            if (made > 0) {
                setStatus(tr("Imported %1 photos and made %2 stack%3").arg(imported).arg(made).arg(made == 1 ? "" : "s"));
                refresh();
            }
        }
        if (m_buildSmartAfterImport && m_engine && imported > 0) {
            QStringList paths;
            for (int id : m_catalog.assetIdsOfImport(importId)) paths << m_catalog.asset(id).path;
            m_engine->setSmartPreviews(paths, true);
        }
        m_buildSmartAfterImport = false;
        if (!m_lastImportError.isEmpty()) setStatus(tr("Import needs attention: %1").arg(m_lastImportError));
        m_autoTagTimer.start(0);
        emit importFinished(imported, skipped);
    });
}

Backend::~Backend() {
    stopAutoTags();
    cancelImportPreview();
    if (m_pathListingCancel) m_pathListingCancel->store(true);
    if (m_watchScan) { m_watchScanCancel = true; m_watchScan->wait(); delete m_watchScan; m_watchScan = nullptr; }
    for (const QPointer<QThread> &t : std::as_const(m_bgThreads)) {
        if (t && t->isRunning()) t->wait();
    }
    m_bgThreads.clear();
}

void Backend::setReducedMotion(bool on) {
    if (on == m_reducedMotion) return;
    m_reducedMotion = on;
    QSettings().setValue(QStringLiteral("access/reducedMotion"), on);
    emit accessibilityChanged();
}

void Backend::setHighContrast(bool on) {
    if (on == m_highContrast) return;
    m_highContrast = on;
    QSettings().setValue(QStringLiteral("access/highContrast"), on);
    emit accessibilityChanged();
}

void Backend::setColourCritical(bool on) {
    if (on == m_colourCritical) return;
    m_colourCritical = on;
    QSettings().setValue(QStringLiteral("appearance/colourCritical"), on);
    emit colourCriticalChanged();
}

void Backend::setShortcut(const QString &id, const QString &keys) {
    if (id.isEmpty()) return;
    m_shortcutOverrides[id] = keys;
    QSettings().setValue(QStringLiteral("shortcuts/overrides"), m_shortcutOverrides);
    emit shortcutsChanged();
}

void Backend::resetShortcut(const QString &id) {
    if (!m_shortcutOverrides.contains(id)) return;
    m_shortcutOverrides.remove(id);
    QSettings().setValue(QStringLiteral("shortcuts/overrides"), m_shortcutOverrides);
    emit shortcutsChanged();
}

void Backend::resetShortcuts() {
    if (m_shortcutOverrides.isEmpty()) return;
    m_shortcutOverrides.clear();
    QSettings().remove(QStringLiteral("shortcuts/overrides"));
    emit shortcutsChanged();
}

QString Backend::keyText(int key, int modifiers) const {
    if (key == Qt::Key_Control || key == Qt::Key_Shift || key == Qt::Key_Alt || key == Qt::Key_Meta || key == Qt::Key_unknown || key == 0) return QString();
    const QKeyCombination combo(Qt::KeyboardModifiers(modifiers & (Qt::ControlModifier | Qt::ShiftModifier | Qt::AltModifier | Qt::MetaModifier)), Qt::Key(key));
    return QKeySequence(combo).toString(QKeySequence::PortableText);
}

void Backend::registerShortcuts(const QVariantMap &defaults) { m_shortcutDefaults = defaults; }

static QString normalKeys(QString k) {
    k = k.trimmed();
    if (k == QLatin1String("Del")) return QStringLiteral("Delete");
    if (k == QLatin1String("Shift+Del")) return QStringLiteral("Shift+Delete");
    return k;
}

QString Backend::shortcutHint(const QString &defaultKeys) const {
    const QString want = normalKeys(defaultKeys);
    if (want.isEmpty()) return QString();
    for (auto it = m_shortcutDefaults.constBegin(); it != m_shortcutDefaults.constEnd(); ++it) {
        if (normalKeys(it.value().toString()) != want) continue;
        const auto o = m_shortcutOverrides.constFind(it.key());
        return o == m_shortcutOverrides.constEnd() ? defaultKeys : o.value().toString();
    }
    return defaultKeys;
}

QString Backend::relinkPhoto(int id, const QString &fileOrUrl) {
    const AssetRecord r = m_catalog.asset(id);
    if (!r.id) return tr("no such photo");
    const QString to = localPath(fileOrUrl);
    const QFileInfo fi(to);
    if (!fi.isFile()) return tr("%1 is not a file").arg(to);
    if (r.size > 0 && fi.size() != r.size) return tr("%1 is a different size from %2").arg(fi.fileName(), r.filename);
    if (to == r.path) return QString();
    if (!m_catalog.movePath(r.path, to)) return m_catalog.lastError();
    if (m_engine) m_engine->moveImage(r.path, to);
    m_catalog.rescanFolders();
    m_model.invalidateAll();
    refresh();
    emit catalogChanged(); emit foldersChanged(); emit selectionChanged();
    setStatus(tr("Relinked %1 → %2").arg(r.filename, to));
    return QString();
}

// Slow file work (reading whole files, walking folders) off the window's
// thread, while the window keeps drawing and the status line says how far
// it has got. Returns true once `work` has run to its end; the caller then
// writes the catalog on this thread. One such job at a time. `work` must
// look at `cancel` often: the window closing (or a catalog switch) ends the
// nested loop early, and the job is then told to stop rather than holding
// the window, and every lock it has, until it finishes on its own.
bool Backend::waitOffThread(const std::function<void(std::atomic<int> &, const std::atomic<bool> &)> &work, const std::function<QString(int)> &progress) {
    if (m_offThread) { setStatus(tr("Another file job is still running")); return false; }
    const QString catalogBefore = m_catalog.path();
    QPointer<Backend> self(this);
    m_offThread = true; m_offThreadCancel = false;
    emit fileJobChanged();
    const auto done = qScopeGuard([self] { if (self) { self->m_offThread = false; emit self->fileJobChanged(); } });
    std::atomic<int> step{0};
    QEventLoop loop;
    QThread *worker = QThread::create([&] { work(step, m_offThreadCancel); });
    connect(worker, &QThread::finished, &loop, &QEventLoop::quit);
    QTimer ticker; ticker.setInterval(250);
    connect(&ticker, &QTimer::timeout, this, [&] { if (self) setStatus(progress(step.load())); });
    worker->start(); ticker.start();
    if (!worker->isFinished()) loop.exec();
    // Still running: the application is quitting (quit() ends every event
    // loop, this one included). Stop it rather than wait for the whole job.
    if (!worker->isFinished()) m_offThreadCancel = true;
    worker->wait(); delete worker;
    if (!self || m_catalog.path() != catalogBefore) return false;
    if (m_offThreadCancel) { setStatus(tr("Stopped")); return false; }
    return true;
}

void Backend::cancelFileJob() { if (m_offThread) m_offThreadCancel = true; }

QVariantMap Backend::lastImportResult() const {
    return {{QStringLiteral("error"), m_lastImportError}, {QStringLiteral("copied"), m_importer.lastCopied()},
            {QStringLiteral("duplicates"), m_importer.lastDuplicates()}, {QStringLiteral("failed"), m_importer.lastFailed()},
            {QStringLiteral("backedUp"), m_importer.lastBackedUp()}, {QStringLiteral("backupFailed"), m_importer.lastBackupFailed()},
            {QStringLiteral("cancelled"), m_importer.lastCancelled()},
            {QStringLiteral("autoTagFailed"), m_catalog.failedAutoTagsForImport(m_catalog.lastImportId())}};
}

int Backend::relinkOfflineIn(const QString &folderOrUrl) {
    const QString folder = localPath(folderOrUrl);
    if (!QDir(folder).exists()) { setStatus(tr("%1 does not exist").arg(folder)); return 0; }
    // Every offline master, keyed by name + size; a file under the folder
    // that matches (and agrees on capture time when both know it) takes it.
    QHash<QString, QVector<int>> wanted;
    for (int id : m_catalog.assetIds(QStringLiteral("variant=0"), {}, QStringLiteral("id"))) {
        const AssetRecord r = m_catalog.asset(id);
        if (r.id && !QFile::exists(r.path)) wanted[r.filename.toLower() + QLatin1Char('|') + QString::number(r.size)] << id;
    }
    if (wanted.isEmpty()) { setStatus(tr("No photo is offline")); return 0; }
    // Walking the folder and reading each candidate's capture time can take
    // minutes on a large drive: that happens on a thread.
    struct Found { QString path, key, capturedAt; bool readable = false; };
    QVector<Found> found;
    const QSet<QString> keys(wanted.keyBegin(), wanted.keyEnd());
    if (!waitOffThread([&](std::atomic<int> &step, const std::atomic<bool> &cancel) {
            for (const QString &f : Importer::scan(folder, true, &cancel, &step)) {
                if (cancel) return;
                const QFileInfo fi(f);
                const QString key = fi.fileName().toLower() + QLatin1Char('|') + QString::number(fi.size());
                if (!keys.contains(key)) continue;
                AssetRecord meta;
                const bool readable = Metadata::read(f, meta);
                found.push_back({f, key, meta.capturedAt, readable});
            }
        }, [this](int seen) { return tr("Looking for offline photos: %1 files checked…").arg(seen); }))
        return 0;
    int done = 0;
    for (const Found &f : std::as_const(found)) {
        auto it = wanted.find(f.key);
        if (it == wanted.end() || it->isEmpty()) continue;
        for (int i = 0; i < it->size(); ++i) {
            const AssetRecord r = m_catalog.asset(it->at(i));
            // Relinked by hand (or back online) while the walk ran: leave it.
            if (!r.id || QFile::exists(r.path)) { it->removeAt(i--); continue; }
            if (f.readable && !r.capturedAt.isEmpty() && !f.capturedAt.isEmpty() && r.capturedAt != f.capturedAt) continue;
            if (m_catalog.assetExists(f.path) || !m_catalog.movePath(r.path, f.path)) continue;
            if (m_engine) m_engine->moveImage(r.path, f.path);
            it->removeAt(i);
            ++done;
            break;
        }
    }
    m_catalog.rescanFolders();
    m_model.invalidateAll();
    refresh();
    emit catalogChanged(); emit foldersChanged(); emit selectionChanged();
    int left = 0; for (const auto &v : std::as_const(wanted)) left += v.size();
    setStatus(left ? tr("Relinked %1 photo%2; %3 still offline").arg(done).arg(done == 1 ? "" : "s").arg(left)
                   : tr("Relinked %1 photo%2").arg(done).arg(done == 1 ? "" : "s"));
    return done;
}

int Backend::hashSelection() {
    QVector<int> ids; QStringList paths;
    for (int id : targets(0)) {
        const AssetRecord r = m_catalog.asset(id);
        if (!r.id || r.variant || !r.hash.isEmpty() || !QFile::exists(r.path)) continue;
        ids << id; paths << r.path;
    }
    // Reading hundreds of RAWs takes minutes: on a thread. The catalog is written here.
    QVector<QString> hashes(paths.size());
    if (!waitOffThread([&](std::atomic<int> &step, const std::atomic<bool> &cancel) {
                           for (int i = 0; i < paths.size() && !cancel; ++i) { hashes[i] = Importer::sha256(paths[i], &cancel); step.store(i + 1); } },
                       [this, total = paths.size()](int read) { return tr("Checksumming %1 of %2…").arg(read).arg(total); }))
        return 0;
    int n = 0;
    for (int i = 0; i < ids.size(); ++i) if (!hashes[i].isEmpty() && m_catalog.setHash(ids[i], hashes[i])) ++n;
    setStatus(tr("Checksummed %1 photo%2").arg(n).arg(n == 1 ? "" : "s"));
    return n;
}

int Backend::selectDuplicates() {
    QSet<int> shown;
    for (int id : m_model.ids()) shown.insert(id);
    m_selection.clear();
    m_currentId = 0;
    int groups = 0;
    for (const QVector<int> &g : m_catalog.duplicateGroups()) {
        int here = 0;
        for (int id : g) if (shown.contains(id)) { m_selection.insert(id); if (!m_currentId) m_currentId = id; ++here; }
        if (here > 1) ++groups;
    }
    m_model.invalidateAll();
    emit selectionChanged();
    setStatus(m_selection.isEmpty() ? tr("No two shown photos share a checksum (checksum them first: Image ▸ Duplicates ▸ Checksum Selection)")
                                    : tr("%1 photos in %2 duplicate group%3 selected").arg(m_selection.size()).arg(groups).arg(groups == 1 ? "" : "s"));
    return m_selection.size();
}

void Backend::watchHoldKeys(QObject *app) { if (app) app->installEventFilter(this); }

bool Backend::eventFilter(QObject *watched, QEvent *event) {
    if (m_capturingKeys && event->type() == QEvent::ShortcutOverride) { event->accept(); return true; }
    if (m_capturingKeys && event->type() == QEvent::KeyPress) {
        auto *ke = static_cast<QKeyEvent *>(event);
        event->accept();
        // A modifier on its own waits for the key it goes with.
        const QString keys = ke->isAutoRepeat() ? QString() : keyText(ke->key(), ke->modifiers());
        if (!keys.isEmpty()) emit keysCaptured(keys);
        return true;
    }
    if (event->type() == QEvent::KeyPress || event->type() == QEvent::KeyRelease) {
        auto *ke = static_cast<QKeyEvent *>(event);
        if (!ke->isAutoRepeat() && (ke->modifiers() & ~Qt::KeypadModifier) == Qt::NoModifier) {
            QString name;
            switch (ke->key()) {
            case Qt::Key_Backslash: name = QStringLiteral("backslash"); break;
            case Qt::Key_J: name = QStringLiteral("j"); break;
            case Qt::Key_M: name = QStringLiteral("m"); break;
            case Qt::Key_F: name = QStringLiteral("f"); break;
            default: break;
            }
            if (!name.isEmpty()) emit holdKey(name, event->type() == QEvent::KeyPress);
        }
    }
    return QObject::eventFilter(watched, event);
}

void Backend::setAutoBackup(bool on) {
    if (on == m_autoBackup) return;
    m_autoBackup = on;
    QSettings().setValue(QStringLiteral("catalog/autoBackup"), on);
    emit autoBackupChanged();
}

void Backend::setAskCatalogAtStartup(bool on) {
    if (on == m_askCatalog) return;
    m_askCatalog = on;
    QSettings().setValue(QStringLiteral("catalog/askAtStartup"), on);
    emit askCatalogAtStartupChanged();
}

void Backend::setShowLaunchScreen(bool on) {
    if (on == m_showLaunchScreen) return;
    m_showLaunchScreen = on;
    QSettings().setValue(QStringLiteral("launch/showAtStartup"), on);
    emit showLaunchScreenChanged();
}

// ---- Catalogs -------------------------------------------------------------
// A catalog owns the folder it sits in: CatalogBackup::engineConfig and
// engineLibrary derive the Develop databases from that folder, so two
// catalogs beside each other would fight over one engine library and its
// locks. Creating a catalog therefore creates a folder for it.

static QString catalogFileName() { return QStringLiteral("catalog.db"); }

void Backend::rememberCatalog(const QString &path) {
    const QString clean = QFileInfo(path).absoluteFilePath();
    if (clean.isEmpty()) return;
    QSettings settings;
    settings.setValue(QStringLiteral("catalog/activePath"), clean);
    QStringList recent = settings.value(QStringLiteral("catalog/recent")).toStringList();
    recent.removeAll(clean);
    recent.prepend(clean);
    while (recent.size() > 12) recent.removeLast();
    settings.setValue(QStringLiteral("catalog/recent"), recent);
}

QVariantList Backend::recentCatalogs() const {
    const QString active = catalogPath().isEmpty() ? QString() : QFileInfo(catalogPath()).absoluteFilePath();
    QStringList recent = QSettings().value(QStringLiteral("catalog/recent")).toStringList();
    if (!active.isEmpty() && !recent.contains(active)) recent.prepend(active);
    QVariantList rows;
    for (const QString &path : recent) {
        // A catalog on a disconnected drive is left out of the menu rather
        // than offered as something that cannot open. The stored list is not
        // rewritten, so it comes back with the drive.
        if (!QFileInfo(path).isFile()) continue;
        const QDir folder = QFileInfo(path).absoluteDir();
        rows.append(QVariantMap{
            {QStringLiteral("path"), path},
            {QStringLiteral("folder"), folder.absolutePath()},
            {QStringLiteral("name"), folder.dirName()},
            {QStringLiteral("current"), path == active},
        });
    }
    return rows;
}

void Backend::clearRecentCatalogs() {
    QSettings settings;
    const QString active = catalogPath().isEmpty() ? QString() : QFileInfo(catalogPath()).absoluteFilePath();
    settings.setValue(QStringLiteral("catalog/recent"), active.isEmpty() ? QStringList() : QStringList{active});
    setStatus(tr("Recent catalogs cleared"));
}

QString Backend::newCatalogParent() const {
    const QString last = QSettings().value(QStringLiteral("catalog/newParent")).toString();
    if (!last.isEmpty() && QFileInfo(last).isDir()) return last;
    const QString pictures = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
    if (!pictures.isEmpty() && QFileInfo(pictures).isDir()) return pictures;
    return QDir::homePath();
}

// Anything that would make a surprising folder name, and the separators that
// would put the catalog somewhere the user did not choose.
static QString catalogFolderName(const QString &name) {
    QString clean = name.simplified();
    clean.remove(QRegularExpression(QStringLiteral("[/\\\\:*?\"<>|]")));
    while (clean.startsWith(QLatin1Char('.'))) clean.remove(0, 1);
    return clean.trimmed();
}

QString Backend::localFile(const QString &fileOrUrl) const { return localPath(fileOrUrl); }
QUrl Backend::fileUrl(const QString &path) const { return path.isEmpty() ? QUrl() : QUrl::fromLocalFile(localPath(path)); }

QVariantMap Backend::browseFolder(const QString &pathOrUrl) const {
    QString path = localPath(pathOrUrl);
    if (path == QLatin1String("~")) path = QDir::homePath();
    else if (path.startsWith(QLatin1String("~/"))) path = QDir::homePath() + path.mid(1);
    const QFileInfo info(path);
    if (path.isEmpty() || !info.isAbsolute() || !info.exists() || !info.isDir())
        return {{QStringLiteral("error"), tr("That folder could not be found. Check the path or reconnect the drive.")}};
    if (!info.isReadable() || !info.isExecutable())
        return {{QStringLiteral("error"), tr("You do not have permission to open that folder.")}};
    const QString absolute = QDir::cleanPath(info.absoluteFilePath());
    const QString parent = QFileInfo(absolute).absolutePath();
    return {{QStringLiteral("path"), absolute}, {QStringLiteral("url"), QUrl::fromLocalFile(absolute)},
            {QStringLiteral("parent"), QUrl::fromLocalFile(parent)}};
}

int Backend::requestPathListing(const QString &pathOrUrl, bool showHidden, bool foldersOnly, const QStringList &nameFilters) {
    if (m_pathListingCancel) m_pathListingCancel->store(true);
    const auto cancel = m_pathListingCancel = std::make_shared<std::atomic<bool>>(false);
    const int request = ++m_folderListingRequest;
    const QString path = localPath(pathOrUrl);
    struct Listing { QVariantList entries; QString error; };
    const auto result = std::make_shared<Listing>();
    // Read actual paths, without parsing their #, ? or % characters as URLs.
    // A slow drive must not stop the interface. Results carry a request ID so
    // each picker can discard an older scan after navigating somewhere else.
    auto *worker = QThread::create([path, showHidden, foldersOnly, nameFilters, cancel, result] {
        if (cancel->load()) return;
        const QFileInfo info(path);
        if (!info.isDir() || !info.isReadable() || !info.isExecutable()) {
            result->error = tr("This folder is no longer available. Check the path or reconnect the drive.");
            return;
        }
        QDir::Filters filters = QDir::Dirs | QDir::NoDotAndDotDot | QDir::Readable;
        if (!foldersOnly) filters |= QDir::Files;
        if (showHidden) filters |= QDir::Hidden;
        const auto entries = QDir(path).entryInfoList(filters, QDir::DirsFirst | QDir::Name | QDir::IgnoreCase);
        for (const auto &entry : entries) {
            if (cancel->load()) return;
            if (entry.isDir() && !entry.isExecutable()) continue;
            if (!entry.isDir() && !nameFilters.isEmpty() && !QDir::match(nameFilters, entry.fileName())) continue;
            QVariantMap item{{QStringLiteral("name"), entry.fileName()},
                             {QStringLiteral("isDir"), entry.isDir()},
                             {QStringLiteral("url"), QUrl::fromLocalFile(entry.absoluteFilePath())}};
            const QString type = entry.suffix().toLower();
            if (!entry.isDir() && (type == "jpg" || type == "jpeg" || type == "png" || type == "tif" || type == "tiff")) {
                // Only the selected photograph is decoded, asynchronously by
                // the existing colour-managed provider. Ignore catalog edits.
                item["preview"] = Thumbnailer::sourceFor(entry.absoluteFilePath(), entry.lastModified().toSecsSinceEpoch(), 1600) + "&original=1";
                item["detail"] = type.toUpper() + QStringLiteral(" · ") + Metadata::formatSize(entry.size());
            }
            result->entries.append(item);
        }
    });
    m_bgThreads.removeAll(nullptr);
    m_bgThreads.append(worker);
    connect(worker, &QThread::finished, this, [this, worker, request, cancel, result] {
        m_bgThreads.removeAll(worker);
        if (!cancel->load()) emit pathListingReady(request, result->entries, result->error);
    });
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    worker->start();
    return request;
}

QVariantMap Backend::pickerFile(const QString &pathOrUrl, bool save, const QString &defaultSuffix) const {
    QString path = localPath(pathOrUrl);
    if (path.startsWith(QLatin1String("~/"))) path = QDir::homePath() + path.mid(1);
    if (!QFileInfo(path).isAbsolute()) return {{QStringLiteral("error"), tr("Choose a file using its full path.")}};
    if (save && QFileInfo(path).suffix().isEmpty() && !defaultSuffix.isEmpty())
        path += QLatin1Char('.') + (defaultSuffix.startsWith(QLatin1Char('.')) ? defaultSuffix.mid(1) : defaultSuffix);
    const QFileInfo info(path);
    if (info.isDir()) return {{QStringLiteral("error"), tr("That name belongs to a folder. Choose a file name instead.")}};
    if (!save && (!info.isFile() || !info.isReadable()))
        return {{QStringLiteral("error"), tr("That file could not be opened. Check the path and permissions.")}};
    const QFileInfo parent(info.absolutePath());
    if (save && (!parent.isDir() || !parent.isWritable() || !parent.isExecutable()
                 || (info.exists() && (!info.isFile() || !info.isWritable())) || (info.isSymLink() && !info.exists())))
        return {{QStringLiteral("error"), tr("This location cannot be written. Choose another folder or file name.")}};
    return {{QStringLiteral("path"), info.absoluteFilePath()}, {QStringLiteral("url"), QUrl::fromLocalFile(info.absoluteFilePath())},
            {QStringLiteral("parent"), QUrl::fromLocalFile(info.absolutePath())}, {QStringLiteral("name"), info.fileName()},
            {QStringLiteral("exists"), info.exists()}};
}

QVariantMap Backend::createPickerFolder(const QString &parentOrUrl, const QString &name) const {
    const auto parent = browseFolder(parentOrUrl);
    if (parent.contains(QStringLiteral("error"))) return parent;
    if (name.trimmed().isEmpty() || name == QLatin1String(".") || name == QLatin1String("..")
        || name.contains(QLatin1Char('/')) || name.contains(QLatin1Char('\\')) || name.contains(QChar::Null))
        return {{QStringLiteral("error"), tr("Enter a folder name without path separators.")}};
    const QDir directory(parent.value(QStringLiteral("path")).toString());
    if (QFileInfo::exists(directory.filePath(name))) return {{QStringLiteral("error"), tr("A file or folder already has that name.")}};
    if (!directory.mkdir(name)) return {{QStringLiteral("error"), tr("The folder could not be created. Check the location and permissions.")}};
    return browseFolder(directory.filePath(name));
}

QString Backend::proposedCatalogPath(const QString &parentOrUrl, const QString &name) const {
    const QString folder = catalogFolderName(name);
    if (folder.isEmpty()) return QString();
    return localPath(parentOrUrl) + QLatin1Char('/') + folder + QLatin1Char('/') + catalogFileName();
}

QString Backend::createCatalog(const QString &parentOrUrl, const QString &name) {
    const QString parent = localPath(parentOrUrl);
    const QString folderName = catalogFolderName(name);
    if (folderName.isEmpty()) { setStatus(tr("Give the catalog a name")); return QString(); }
    if (!QFileInfo(parent).isDir()) { setStatus(tr("Choose a folder to keep the catalog in")); return QString(); }
    const QString folder = parent + QLatin1Char('/') + folderName;
    const QString path = folder + QLatin1Char('/') + catalogFileName();
    if (QFileInfo::exists(path)) { setStatus(tr("There is already a catalog in %1").arg(folder)); return QString(); }
    // An existing folder is only used when it is empty: a catalog claims its
    // folder for engine databases, previews and backups.
    bool created = true;
    if (QFileInfo::exists(folder)) {
        if (!QFileInfo(folder).isDir()) { setStatus(tr("%1 is not a folder").arg(folder)); return QString(); }
        if (!QDir(folder).isEmpty()) { setStatus(tr("%1 already has files in it; choose another name").arg(folder)); return QString(); }
        created = false;
    } else if (!QDir().mkpath(folder)) {
        setStatus(tr("Could not create %1").arg(folder)); return QString();
    }
    // Build the schema now, in this window, so a folder that cannot be
    // written is reported here instead of failing after the relaunch.
    {
        // A connection name of its own: the default one belongs to the
        // catalog this window already has open.
        Catalog fresh(QStringLiteral("catalog-new"));
        if (!fresh.open(path)) {
            const QString error = fresh.lastError();
            fresh.close();
            QFile::remove(path);
            if (created) QDir().rmdir(folder);
            setStatus(tr("Could not create the catalog: %1").arg(error));
            return QString();
        }
        fresh.close();
    }
    QSettings().setValue(QStringLiteral("catalog/newParent"), parent);
    setStatus(tr("Created %1").arg(path));
    return path;
}

bool Backend::catalogAvailable(const QString &fileOrUrl) const {
    const QString path = localPath(fileOrUrl);
    if (!QFileInfo(path).isFile()) return false;
    // Only the locks this window does not already hold can be tested. Ordinary
    // catalogs share one engine settings folder, and catalogs in one folder
    // share an engine library, so those locks are usually this window's own;
    // a replacement window waits for them with --await-catalog instead.
    const QString mine = catalogPath();
    auto ours = [&mine](const QString &a, const QString &b) {
        return !mine.isEmpty() && QFileInfo(a).absoluteFilePath() == QFileInfo(b).absoluteFilePath();
    };
    auto free = [](const QString &lockPath) {
        QLockFile lock(lockPath);
        lock.setStaleLockTime(0);
        return lock.tryLock(0);
    };
    if (!free(path + QStringLiteral(".omaraw-lock"))) return false;
    if (!ours(CatalogBackup::engineLibrary(path), CatalogBackup::engineLibrary(mine))
        && !free(CatalogBackup::engineLibrary(path) + QStringLiteral(".omaraw-lock"))) return false;
    const QString config = CatalogBackup::engineConfig(path);
    if (QFileInfo(config).isDir() && !ours(config, CatalogBackup::engineConfig(mine))
        && !free(QFileInfo(config).canonicalFilePath() + QStringLiteral("/.omaraw-lock"))) return false;
    return true;
}

bool Backend::switchCatalog(const QString &fileOrUrl) {
    // A checksum or a search for offline photos writes this catalog when it
    // ends; the window must not go while it reads.
    if (m_offThread) { setStatus(tr("Wait for the checksum or offline search to finish (or stop it) before opening another catalog")); return false; }
    const QString path = localPath(fileOrUrl);
    if (!QFileInfo(path).isFile()) { setStatus(tr("That catalog no longer exists: %1").arg(path)); return false; }
    if (!catalogPath().isEmpty()
        && QFileInfo(path).canonicalFilePath() == QFileInfo(catalogPath()).canonicalFilePath()) {
        setStatus(tr("That catalog is already open")); return false;
    }
    // Check the catalog is free before this window goes: if the replacement
    // could not open it, the user would lose the window they were working in
    // and land in the chooser. These locks belong to the catalog being opened,
    // never to the one this window holds, so taking them briefly is safe.
    // Check it can actually be opened before this window goes: otherwise the
    // user loses the window they were working in and lands in the chooser.
    if (!catalogAvailable(path)) {
        setStatus(tr("%1 is already open in another OmaRAW window")
                      .arg(QFileInfo(path).absoluteDir().dirName()));
        return false;
    }
    // The engine initialises once per process, so the window is relaunched
    // onto the chosen catalog. --await-catalog makes the new process wait for
    // the locks this one is about to drop, and --await-exit for this process
    // to be gone, since the engine's own locks outlive OmaRAW's.
    QProcess process;
    process.setProgram(QCoreApplication::applicationFilePath());
    process.setArguments({QStringLiteral("--catalog"), path, QStringLiteral("--await-catalog"),
                          QStringLiteral("--await-exit"), QString::number(QCoreApplication::applicationPid())});
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    for (const QString &key : {QStringLiteral("OMARAW_CATALOG"), QStringLiteral("OMARAW_SELFTEST"), QStringLiteral("OMARAW_DEMO"), QStringLiteral("OMARAW_GRAB")}) env.remove(key);
    process.setProcessEnvironment(env);
    if (!process.startDetached()) { setStatus(tr("Could not open %1").arg(path)); return false; }
    rememberCatalog(path);
    setStatus(tr("Opening %1…").arg(QFileInfo(path).absoluteDir().dirName()));
    // Leaving now is what lets the new window in: it is waiting on the locks
    // this one holds. Deferred so the caller returns and the window closes
    // through the ordinary shutdown that releases them.
    QTimer::singleShot(0, qApp, &QCoreApplication::quit);
    return true;
}

void Backend::dailyBackup() {
    if (!m_autoBackup || !m_catalog.isOpen()) return;
    if (importing() || (m_engine && !m_engine->maintenanceReady()
        && (m_engine->available() || QFileInfo::exists(CatalogBackup::engineLibrary(m_catalog.path()))))) return;
    // A catalog brought from elsewhere: the engine's own settings, part of a
    // backup, are made when it first starts. The next start makes the backup.
    if (QFileInfo::exists(CatalogBackup::engineLibrary(m_catalog.path())) && !QFileInfo::exists(CatalogBackup::engineConfig(m_catalog.path()) + QStringLiteral("/data.db"))) return;
    const QString key = QStringLiteral("catalog/lastCompleteBackup/") + QString::fromLatin1(QCryptographicHash::hash(m_catalog.path().toUtf8(), QCryptographicHash::Sha256).toHex());
    const QDateTime last = QSettings().value(key).toDateTime();
    if (last.isValid() && last.secsTo(QDateTime::currentDateTime()) < 24 * 3600) return;
    QString error;
    if (CatalogBackup::create(m_catalog.path(), m_catalog.backupPath(QStringLiteral("auto")) + QStringLiteral(".omaraw-backup"), &error).isEmpty()) {
        setStatus(tr("Daily backup failed: %1").arg(error)); return;
    }
    QSettings().setValue(key, QDateTime::currentDateTime());
    // The newest seven daily copies stay; pre-migration and manual ones are never pruned.
    QDir dir(m_catalog.backupDir());
    const QStringList autos = dir.entryList({QFileInfo(m_catalog.path()).completeBaseName() + QStringLiteral("-auto-*.omaraw-backup")}, QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (int i = 0; i + 7 < autos.size(); ++i) {
        QString error;
        const QString folder = dir.filePath(autos[i]);
        if (!QFileInfo(folder).isSymLink() && CatalogBackup::verify(folder + QStringLiteral("/manifest.json"), &error)) QDir(folder).removeRecursively();
    }
}

QString Backend::backupCatalog() {
    if (!m_catalog.isOpen()) return QString();
    if (importing() || (m_engine && !m_engine->maintenanceReady()
        && (m_engine->available() || QFileInfo::exists(CatalogBackup::engineLibrary(m_catalog.path()))))) {
        setStatus(tr("Wait for importing, editing and exporting to finish before backing up")); return {};
    }
    QString error;
    const QString manifest = CatalogBackup::create(m_catalog.path(), m_catalog.backupPath(QStringLiteral("manual")) + QStringLiteral(".omaraw-backup"), &error);
    setStatus(manifest.isEmpty() ? tr("Backup failed: %1").arg(error) : tr("Catalog and Develop backup saved to %1").arg(QFileInfo(manifest).absolutePath()));
    return manifest;
}

QString Backend::restoreCatalogBackup(const QString &manifest, const QString &parentFolder) {
    const QString destination = localPath(parentFolder) + QStringLiteral("/OmaRAW-recovered-")
        + QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss")) + QLatin1Char('-') + QUuid::createUuid().toString(QUuid::Id128).left(8);
    QString error;
    const QString path = CatalogBackup::restore(localPath(manifest), destination, &error);
    setStatus(path.isEmpty() ? tr("Restore failed: %1").arg(error) : tr("Recovered catalog saved to %1").arg(path));
    return path;
}

bool Backend::openCatalogWindow(const QString &fileOrUrl) {
    const QString path = localPath(fileOrUrl);
    if (!QFileInfo(path).isFile() || QFileInfo(path).canonicalFilePath() == QFileInfo(catalogPath()).canonicalFilePath()) {
        setStatus(tr("Choose another existing catalog")); return false;
    }
    QProcess process;
    process.setProgram(QCoreApplication::applicationFilePath());
    process.setArguments({QStringLiteral("--catalog"), path});
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    for (const QString &key : {QStringLiteral("OMARAW_CATALOG"), QStringLiteral("OMARAW_SELFTEST"), QStringLiteral("OMARAW_DEMO"), QStringLiteral("OMARAW_GRAB")}) env.remove(key);
    process.setProcessEnvironment(env);
    if (!process.startDetached()) { setStatus(tr("Could not open the recovered catalog")); return false; }
    return true;
}

QString Backend::checkCatalog() {
    if (!m_catalog.isOpen()) return QString();
    const QString r = m_catalog.integrityCheck();
    setStatus(r == QLatin1String("ok") ? tr("Catalog integrity: ok (%1 photos)").arg(m_catalog.count())
                                       : tr("Catalog integrity: %1").arg(r.section(QLatin1Char('\n'), 0, 0)));
    return r;
}

void Backend::startCatalogCheck() {
    if (m_catalog.isOpen()) m_maintenance.check(m_catalog.path(), CatalogBackup::engineConfig(m_catalog.path()));
}

QVariantMap Backend::catalogMaintenanceInfo() const {
    if (!m_catalog.isOpen()) return {};
    const QDir backups(m_catalog.backupDir());
    const auto entries = backups.entryInfoList({QFileInfo(m_catalog.path()).completeBaseName() + "-*.omaraw-backup"},
                                              QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks, QDir::Time);
    return {{"path", m_catalog.path()}, {"count", m_totalCount},
            {"size", Metadata::formatSize(QFileInfo(m_catalog.path()).size() + QFileInfo(m_catalog.path() + "-wal").size())},
            {"backupFolder", m_catalog.backupDir()},
            {"lastBackup", entries.isEmpty() ? QString() : entries.first().lastModified().toString("d MMM yyyy, HH:mm")}};
}

void Backend::revealBackups() const {
    if (!m_catalog.isOpen()) return;
    QDir().mkpath(m_catalog.backupDir());
    QDesktopServices::openUrl(QUrl::fromLocalFile(m_catalog.backupDir()));
}

QString Backend::licencesPath() const {
    // A package installs beside /usr/bin; a user-local test install keeps
    // the same layout under its own prefix.
    const QDir bin(QCoreApplication::applicationDirPath());
    for (const QString &candidate : {bin.absoluteFilePath("../share/licenses/omaraw"), QStringLiteral("/usr/share/licenses/omaraw")})
        if (QFileInfo(candidate).isDir()) return QDir(candidate).canonicalPath();
    return QString();
}

void Backend::revealLicences() const {
    const QString path = licencesPath();
    if (path.isEmpty()) { const_cast<Backend *>(this)->setStatus(tr("The licence notices are not installed with this build")); return; }
    QDesktopServices::openUrl(QUrl::fromLocalFile(path));
}

QString Backend::documentationPathFor(const QString &binDir, const QString &systemDir) {
    // Installed: the guide sits beside the binary the way the notices do.
    const QDir bin(binDir);
    const QString beside = bin.absoluteFilePath(QStringLiteral("../share/doc/omaraw"));
    if (QFileInfo(beside + QStringLiteral("/USER-GUIDE.md")).isFile()) return QDir(beside).canonicalPath();
    // Run from a build tree: the manual is in the source it was built from.
    // Walk up, and look into each sibling, which covers a build directory
    // beside the sources and the unpacked source of a package build.
    QDir up(binDir);
    const auto manualIn = [](const QString &directory) {
        for (const auto &name : {QStringLiteral("/docs/USER-GUIDE.md"), QStringLiteral("/README.md")}) {
            const QFileInfo file(directory + name);
            if (file.isFile()) return file.canonicalFilePath();
        }
        return QString();
    };
    for (int level = 0; level < 4; ++level) {
        const QString here = manualIn(up.absolutePath());
        if (!here.isEmpty()) return here;
        for (const QFileInfo &sibling : up.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            const QString there = manualIn(sibling.absoluteFilePath());
            if (!there.isEmpty() && QFileInfo(sibling.absoluteFilePath() + QStringLiteral("/src/help/start.md")).isFile())
                return there;
        }
        if (!up.cdUp()) break;
    }
    // Last, a system-wide package's guide. A build tree's own manual wins, so a
    // development build never shows an older installed release's guide.
    if (!systemDir.isEmpty() && QFileInfo(systemDir + QStringLiteral("/USER-GUIDE.md")).isFile()) return QDir(systemDir).canonicalPath();
    return QString();
}

QString Backend::documentationPath() const { return documentationPathFor(QCoreApplication::applicationDirPath()); }

void Backend::revealDocumentation() const {
    const QString path = documentationPath();
    if (path.isEmpty()) { const_cast<Backend *>(this)->setStatus(tr("The user guide is not installed with this build")); return; }
    QDesktopServices::openUrl(QUrl::fromLocalFile(path));
}

void Backend::setAutoAdvance(bool on) {
    if (on == m_autoAdvance) return;
    m_autoAdvance = on;
    QSettings().setValue(QStringLiteral("library/autoAdvance"), on);
    emit autoAdvanceChanged();
}

// A cull landed by key or menu (id 0) on a single photo: step on, unless
// this was the last one shown.
void Backend::advanceAfterCull(int id) {
    if (!m_autoAdvance || id != 0 || m_selection.size() != 1 || !m_currentId) return;
    const int row = m_model.rowOf(m_currentId);
    if (row >= 0 && row + 1 < m_model.rowCount()) step(1);
}

void Backend::saveFilter(const QString &name) {
    const QString n = name.trimmed();
    if (n.isEmpty()) return;
    QVariantMap f;
    f[QStringLiteral("name")] = n;
    f[QStringLiteral("text")] = m_filterText;
    f[QStringLiteral("rating")] = m_filterRating;
    f[QStringLiteral("flag")] = m_filterFlag;
    f[QStringLiteral("label")] = m_filterLabel;
    f[QStringLiteral("sortKey")] = m_sortKey;
    f[QStringLiteral("sortDescending")] = m_sortDescending;
    f[QStringLiteral("extra")] = m_filterExtra;
    QVariantList out;
    for (const QVariant &v : std::as_const(m_savedFilters)) if (v.toMap().value(QStringLiteral("name")).toString() != n) out << v;
    out << f;
    std::sort(out.begin(), out.end(), [](const QVariant &a, const QVariant &b) {
        return a.toMap().value(QStringLiteral("name")).toString().localeAwareCompare(b.toMap().value(QStringLiteral("name")).toString()) < 0; });
    m_savedFilters = out;
    QSettings().setValue(QStringLiteral("library/savedFilters"), m_savedFilters);
    emit savedFiltersChanged();
    setStatus(tr("Saved filter %1").arg(n));
}

bool Backend::applySavedFilter(const QString &name) {
    for (const QVariant &v : std::as_const(m_savedFilters)) {
        const QVariantMap f = v.toMap();
        if (f.value(QStringLiteral("name")).toString() != name) continue;
        // One refresh for the lot.
        m_filterText = f.value(QStringLiteral("text")).toString();
        m_filterRating = qBound(0, f.value(QStringLiteral("rating")).toInt(), 5);
        m_filterFlag = f.value(QStringLiteral("flag")).toString();
        m_filterLabel = f.value(QStringLiteral("label")).toString();
        m_sortKey = f.value(QStringLiteral("sortKey"), m_sortKey).toString();
        m_sortDescending = f.value(QStringLiteral("sortDescending"), m_sortDescending).toBool();
        m_filterExtra = f.value(QStringLiteral("extra")).toMap();
        emit filterChanged();
        refresh();
        setStatus(tr("Filter %1").arg(name));
        return true;
    }
    return false;
}

bool Backend::deleteSavedFilter(const QString &name) {
    QVariantList out;
    for (const QVariant &v : std::as_const(m_savedFilters)) if (v.toMap().value(QStringLiteral("name")).toString() != name) out << v;
    if (out.size() == m_savedFilters.size()) return false;
    m_savedFilters = out;
    QSettings().setValue(QStringLiteral("library/savedFilters"), m_savedFilters);
    emit savedFiltersChanged();
    return true;
}

void Backend::setWriteSidecars(bool on) {
    if (on == m_writeSidecars) return;
    m_writeSidecars = on;
    QSettings().setValue(QStringLiteral("sidecars/write"), on);
    emit writeSidecarsChanged();
    setStatus(on ? tr("Writing XMP sidecars beside originals") : tr("Sidecars off — metadata stays in the catalog"));
}

qint64 Backend::sidecarMtime(const QString &path) {
    QString sc = Metadata::existingSidecar(path);
    if (sc.isEmpty() && Metadata::embeddable(path) && QSettings().value(QStringLiteral("sidecars/embed"), false).toBool()) sc = path;
    return sc.isEmpty() ? 0 : QFileInfo(sc).lastModified().toSecsSinceEpoch();
}

QVariantMap Backend::sidecarReview(int id) const {
    QVariantMap m;
    const AssetRecord r = m_catalog.asset(id);
    if (!r.id) return m;
    const Metadata::Sidecar sc = Metadata::readSidecar(r.path, m_embedXmp);
    m[QStringLiteral("present")] = sc.present;
    if (!sc.present) { m[QStringLiteral("changed")] = false; return m; }
    QStringList differs;
    const QStringList mine = m_catalog.keywordsFor(id);
    if (sc.rating != r.rating) differs << QStringLiteral("rating");
    if (sc.label != r.label) differs << QStringLiteral("label");
    if (sc.title != r.title) differs << QStringLiteral("title");
    if (sc.caption != r.caption) differs << QStringLiteral("caption");
    if (sc.creator != r.creator) differs << QStringLiteral("creator");
    if (sc.copyright != r.copyright) differs << QStringLiteral("copyright");
    QStringList a = sc.keywords, b = mine; a.sort(Qt::CaseInsensitive); b.sort(Qt::CaseInsensitive);
    if (a != b) differs << QStringLiteral("keywords");
    m[QStringLiteral("rating")] = sc.rating;
    m[QStringLiteral("label")] = sc.label;
    m[QStringLiteral("keywords")] = sc.keywords;
    m[QStringLiteral("title")] = sc.title;
    m[QStringLiteral("caption")] = sc.caption;
    m[QStringLiteral("creator")] = sc.creator;
    m[QStringLiteral("copyright")] = sc.copyright;
    m[QStringLiteral("hasEdit")] = sc.hasEdit || (sc.hasCameraRaw && !sc.cameraRawOurs);
    m[QStringLiteral("differs")] = differs;
    // Changed = touched since we last read or wrote it, and not saying the same thing.
    m[QStringLiteral("changed")] = sidecarMtime(r.path) != r.sidecarSeen && !differs.isEmpty();
    return m;
}

void Backend::applySidecar(int id, const QString &field) {
    const AssetRecord r = m_catalog.asset(id);
    if (!r.id) return;
    const Metadata::Sidecar sc = Metadata::readSidecar(r.path, m_embedXmp);
    if (!sc.present) return;
    const bool all = field.isEmpty();
    if (all || field == QLatin1String("rating")) m_catalog.setRating({id}, sc.rating);
    if (all || field == QLatin1String("label")) m_catalog.setLabel({id}, sc.label);
    if (all || field == QLatin1String("title")) m_catalog.setTitle({id}, sc.title);
    if (all || field == QLatin1String("caption")) m_catalog.setCaption({id}, sc.caption);
    if (all || field == QLatin1String("creator")) m_catalog.setCreator({id}, sc.creator);
    if (all || field == QLatin1String("copyright")) m_catalog.setCopyright({id}, sc.copyright);
    if (all || field == QLatin1String("keywords")) {
        for (const QString &k : m_catalog.keywordsFor(id)) m_catalog.removeKeyword({id}, k);
        for (const QString &k : sc.keywords) m_catalog.addKeyword({id}, k);
    }
    // Nothing differs any more: this version of the sidecar is the one we know.
    if (sidecarReview(id).value(QStringLiteral("differs")).toStringList().isEmpty()) m_catalog.setSidecarSeen({id}, sidecarMtime(r.path));
    m_model.invalidate({id});
    emit selectionChanged();
    emit catalogChanged();
    setStatus(all ? tr("Took the sidecar's rating, label and keywords for %1").arg(r.filename) : tr("Took the sidecar's %1 for %2").arg(field, r.filename));
}

// Edits carried in by sidecars, onto their photos: OmaRAW's own exactly
// (and the photo needs no first edit then: this is its edit), the source editor's
// converted, on top of OmaRAW's first edit as the source editor's sit on its own
// defaults. The XMP settings with no OmaRAW counterpart are listed
// once in the status line.
int Backend::applyEditsFromSidecars(const QVector<Importer::SidecarEdit> &edits) {
    if (edits.isEmpty()) return 0;
    if (!m_engine || !m_engine->available()) { setStatus(tr("%1 photos carry an edit in their sidecar; it applies once the develop engine is running").arg(edits.size())); return 0; }
    QVariantList items;
    int xmp = 0;
    for (const Importer::SidecarEdit &e : edits) {
        if (e.exact) {
            m_catalog.clearAutoPending(e.id);
            items << QVariantMap{{"path", e.path}, {"variant", 0}, {"sidecar", e.file}, {"exact", true}};
            continue;
        }
        const XmpPreset::Result converted = XmpPreset::readSidecar(e.packet, e.raw);
        if (!converted.error.isEmpty() || converted.values.isEmpty()) continue;
        items << QVariantMap{{"path", e.path}, {"variant", 0}, {"values", converted.values}};
        ++xmp;
    }
    if (items.isEmpty()) return 0;
    m_engine->applySidecarEdits(items);
    setStatus(xmp ? tr("Applying the edits that came with %1 photos (%2 from XMP, converted approximately)").arg(items.size()).arg(xmp)
                        : tr("Applying the edits that came with %1 photos").arg(items.size()));
    return items.size();
}

// What the catalog says about a photo, as its sidecar carries it.
Metadata::Sidecar Backend::sidecarData(const AssetRecord &r) const {
    Metadata::Sidecar data;
    data.rating = r.rating; data.label = r.label; data.keywords = m_catalog.keywordsFor(r.id);
    data.title = r.title; data.caption = r.caption; data.creator = r.creator; data.copyright = r.copyright;
    return data;
}

// Where a photo's metadata goes: its sidecar, or, with in-file metadata on,
// inside a DNG, JPEG or TIFF (using embedded XMP).
bool Backend::storeMetadata(const AssetRecord &r, const Metadata::SidecarEdit *edit, QString *error) {
    const bool inFile = m_embedXmp && Metadata::embeddable(r.path);
    if (inFile ? !Metadata::writeEmbedded(r.path, sidecarData(r), edit, error) : !Metadata::writeSidecar(r.path, sidecarData(r), edit, error)) return false;
    if (inFile) {
        const QFileInfo fi(r.path);
        if (fi.exists()) m_catalog.updateFileStats(r.path, fi.size(), fi.lastModified().toSecsSinceEpoch());
        if (m_engine) m_engine->sourceRewritten(r.path);
    }
    m_catalog.setSidecarSeen({r.id}, sidecarMtime(r.path));
    return true;
}

void Backend::setEmbedXmp(bool on) {
    if (on == m_embedXmp) return;
    m_embedXmp = on;
    QSettings().setValue(QStringLiteral("sidecars/embed"), on);
    emit writeSidecarsChanged();
    setStatus(on ? tr("DNG, JPEG and TIFF files will carry their metadata and edit inside themselves")
                 : tr("Every photo's metadata goes to a sidecar; originals are not changed"));
}

// A photo's sidecar from the catalog, now. With `withEdit` the edit follows
// from the engine once it has read it (sidecarEditReady); otherwise, and
// until then, the develop sections already in the file stay as they are.
// A variant's metadata is its master's file: only the master writes.
bool Backend::writeSidecarFor(int id, bool withEdit, QString *error) {
    AssetRecord r = m_catalog.asset(id);
    if (!r.id) return false;
    if (r.variant) { r = m_catalog.asset(m_catalog.idForPath(r.path, 0)); if (!r.id) return false; }
    if (!storeMetadata(r, nullptr, error)) return false;
    if (withEdit && m_engine && m_engine->ready()) m_engine->requestSidecarEdit(r.path, r.isRaw);
    return true;
}

void Backend::keepCatalogOverSidecar(int id) {
    const AssetRecord r = m_catalog.asset(id);
    if (!r.id) return;
    QString err;
    if (!writeSidecarFor(id, false, &err)) { setStatus(tr("Sidecar not written for %1: %2").arg(r.filename, err)); return; }
    m_model.invalidate({id});
    emit selectionChanged();
    setStatus(tr("Sidecar of %1 rewritten from the catalog").arg(r.filename));
}

// The source editor's "Read Metadata from File": each selected photo takes what its
// sidecar says, its metadata and its edit, over the catalog's.
int Backend::readSidecarsForSelection() {
    QVector<Importer::SidecarEdit> edits;
    int n = 0;
    QSet<QString> seen;
    for (int id : targets(0)) {
        AssetRecord r = m_catalog.asset(id);
        if (!r.id || seen.contains(r.path)) continue;
        seen.insert(r.path);
        if (r.variant) r = m_catalog.asset(m_catalog.idForPath(r.path, 0));
        const Metadata::Sidecar sc = Metadata::readSidecar(r.path, m_embedXmp);
        if (!r.id || !sc.present) continue;
        applySidecar(r.id);
        ++n;
        if (sc.hasEdit || (sc.hasCameraRaw && !sc.cameraRawOurs)) edits.append({r.id, r.path, sc.file, sc.hasEdit, r.isRaw, sc.packet});
    }
    const int applied = applyEditsFromSidecars(edits);
    if (!applied) setStatus(n ? tr("Read %1 sidecar%2").arg(n).arg(n == 1 ? "" : "s") : tr("None of the selected photos has a sidecar"));
    emit selectionChanged();
    return n;
}

int Backend::checkSidecars() {
    QVector<int> changed;
    for (int id : m_model.ids()) if (sidecarReview(id).value(QStringLiteral("changed")).toBool()) changed << id;
    if (!changed.isEmpty()) {
        m_selection.clear();
        for (int id : changed) m_selection.insert(id);
        m_currentId = changed.first();
        m_model.invalidateAll();
        emit selectionChanged();
    }
    setStatus(changed.isEmpty() ? tr("No sidecar was changed outside OmaRAW")
                                : tr("%1 sidecar%2 changed outside OmaRAW — selected").arg(changed.size()).arg(changed.size() == 1 ? "" : "s"));
    return changed.size();
}

void Backend::syncSidecars(const QVector<int> &ids) {
    if (!m_writeSidecars) return;
    for (int id : ids) {
        const AssetRecord r = m_catalog.asset(id);
        QString err;
        if (r.id && !writeSidecarFor(id, false, &err))
            setStatus(tr("Sidecar not written for %1: %2").arg(r.filename, err));
    }
}

int Backend::writeSidecarsForSelection() {
    const QVector<int> t = targets(0);
    int n = 0;
    for (int id : t) {
        const AssetRecord r = m_catalog.asset(id);
        if (r.id && writeSidecarFor(id, true)) ++n;
    }
    setStatus(tr("Wrote %1 sidecar%2").arg(n).arg(n == 1 ? "" : "s"));
    emit selectionChanged();
    return n;
}

QString Backend::defaultCatalogPath() {
    const QString env = QProcessEnvironment::systemEnvironment().value(QStringLiteral("OMARAW_CATALOG"));
    if (!env.isEmpty()) return env;
    const QString active = QSettings().value(QStringLiteral("catalog/activePath")).toString();
    if (!active.isEmpty() && QFileInfo(active).isFile()) return active;
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
           + QStringLiteral("/omaraw/catalog.db");
}

QString Backend::browsingSessionKey() const {
    const QFileInfo file(m_catalog.path());
    const QString path = file.canonicalFilePath().isEmpty() ? file.absoluteFilePath() : file.canonicalFilePath();
    return QStringLiteral("library/sessions/")
        + QString::fromLatin1(QCryptographicHash::hash(path.toUtf8(), QCryptographicHash::Sha256).toHex());
}

void Backend::saveBrowsingSession() {
    if (!m_rememberBrowsing || m_restoringBrowsing || !m_catalog.isOpen()) return;
    QVariantList selected, expanded;
    QList<int> ids = m_selection.values(), stacks = m_expandedStacks.values();
    std::sort(ids.begin(), ids.end()); std::sort(stacks.begin(), stacks.end());
    for (int id : ids) selected << id;
    for (int id : stacks) expanded << id;
    const QVariantMap state{{"current", m_currentId}, {"selected", selected}, {"anchor", m_anchorId},
        {"source", m_sourceKind}, {"sourceId", m_sourceId}, {"sort", m_sortKey}, {"descending", m_sortDescending},
        {"text", m_filterText}, {"rating", m_filterRating}, {"flag", m_filterFlag}, {"label", m_filterLabel},
        {"extra", m_filterExtra}, {"collapseStacks", m_collapseStacks}, {"expandedStacks", expanded}};
    QSettings settings;
    const QString key = browsingSessionKey();
    if (settings.value(key).toMap() != state) settings.setValue(key, state);
}

void Backend::restoreBrowsingSession() {
    const QVariantMap state = QSettings().value(browsingSessionKey()).toMap();
    const AssetRecord current = m_catalog.asset(state.value("current").toInt());
    m_currentId = current.id;
    m_selection.clear();
    for (const QVariant &id : state.value("selected").toList())
        if (id.toInt() > 0) m_selection.insert(id.toInt()); // refresh drops deleted/hidden entries
    if (m_currentId) m_selection.insert(m_currentId);
    m_anchorId = state.value("anchor", m_currentId).toInt();
    m_sortKey = state.value("sort", "captured").toString();
    if (!(QStringList{"captured", "imported", "filename", "rating", "edited", "custom"}).contains(m_sortKey)) m_sortKey = "captured";
    m_sortDescending = state.value("descending", false).toBool();
    m_filterText = state.value("text").toString();
    m_filterRating = qBound(0, state.value("rating").toInt(), 5);
    m_filterFlag = state.value("flag").toString(); m_filterLabel = state.value("label").toString();
    m_filterExtra.clear();
    const QVariantMap extra = state.value("extra").toMap();
    for (const char *key : {"type", "edited", "gps", "camera"})
        if (!extra.value(QLatin1String(key)).toString().isEmpty()) m_filterExtra[QLatin1String(key)] = extra.value(QLatin1String(key)).toString();
    m_collapseStacks = state.value("collapseStacks", true).toBool();
    m_expandedStacks.clear();
    for (const QVariant &id : state.value("expandedStacks").toList()) if (id.toInt() > 0) m_expandedStacks.insert(id.toInt());
    if (current.stackId && current.stackPos > 0) m_expandedStacks.insert(current.stackId);
    QString source = state.value("source", "all").toString();
    if (!(QStringList{"all", "quick", "previousImport", "recentEdited", "recentAdded", "rejected",
                      "recentExported", "folder", "album", "smart", "keyword", "import"}).contains(source)) source = "all";
    m_sourceTitle.clear();
    emit filterChanged();
    setSource(source, qMax(0, state.value("sourceId").toInt()));
    // A collection may have been removed or its rules changed while closed.
    // Keep an existing last photo reachable instead of silently selecting row 0.
    if (m_sourceTitle.isEmpty() || (current.id && m_model.rowOf(current.id) < 0)) {
        m_filterText.clear(); m_filterRating = 0; m_filterFlag.clear(); m_filterLabel.clear(); m_filterExtra.clear();
        m_currentId = current.id; m_selection.clear();
        if (current.id) m_selection.insert(current.id);
        emit filterChanged();
        setSource(QStringLiteral("all"));
    }
    if (!m_currentId && m_model.rowCount() > 0) select(m_model.idAt(0), 0);
    if (!m_selection.contains(m_anchorId)) m_anchorId = m_currentId;
}

bool Backend::openCatalog(const QString &path) {
    if (m_offThread) { setStatus(tr("Wait for the current file job to finish before opening another catalog")); return false; }
    saveBrowsingSession();
    m_restoringBrowsing = true;
    const auto restoring = qScopeGuard([this] { m_restoringBrowsing = false; saveBrowsingSession(); });
    stopAutoTags();
    m_aiFocusId = 0;
    if (m_engine) m_engine->clearSnapshotComparison();
    const bool ok = m_catalog.open(path);
    m_maintenance.setCatalog(ok ? m_catalog.path() : QString());
    m_firstEditChecked = 0;   // ids belong to a catalog
    { QMutexLocker lock(&m_snapMutex); m_snapImages.clear(); m_snapCatalogPath = ok ? m_catalog.path() : QString(); ++m_snapRevision; }
    if (!ok) setStatus(tr("Could not open catalog: %1").arg(m_catalog.lastError()));
    // Every catalog that opens becomes the one to reopen next launch and
    // joins the recents, however it was chosen: menu, recents or command line.
    if (ok) rememberCatalog(m_catalog.path());
    if (ok) m_catalog.rescanFolders(); // drives come and go between sessions
    if (ok) dailyBackup();
    if (ok) refreshWatches();
    if (ok) {
        // A rename or move interrupted last time: settle it from the disk.
        const int settled = m_catalog.replayMoves();
        const int open = m_catalog.pendingMoves().size();
        if (settled || open) setStatus(open ? tr("Settled %1 interrupted moves; %2 need a look (File ▸ Offline Originals ▸ Rescan Folders)").arg(settled).arg(open)
                                            : tr("Settled %1 interrupted moves").arg(settled));
    }
    m_selection.clear();
    m_currentId = 0;
    if (ok && m_rememberBrowsing) restoreBrowsingSession();
    else setSource(QStringLiteral("all"));
    emit catalogChanged();
    emit selectionChanged();
    if (ok) { ensureAutoTagAlbums(); m_autoTagTimer.start(0); }
    emit autoTagSettingsChanged();
    emit autoTagsChanged();
    return ok;
}

QString Backend::catalogName() const {
    const QString stem = QFileInfo(m_catalog.path()).completeBaseName();
    return stem.isEmpty() ? tr("No catalog") : (stem == QLatin1String("catalog") ? tr("OmaRAW Catalog") : stem);
}

QString Backend::currentFilename() const {
    return m_currentId ? m_catalog.asset(m_currentId).filename : QString();
}

QString Backend::version() const { return QStringLiteral(OMARAW_VERSION); }
bool Backend::softwareInterface() const {
    return QQuickWindow::graphicsApi() == QSGRendererInterface::Software
        || QQuickWindow::sceneGraphBackend() == QStringLiteral("software");
}

