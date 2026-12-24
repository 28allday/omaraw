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


// ── snapshots ───────────────────────────────────────────────────────────

QVariantList Backend::snapshots(int assetId) {
    QVariantList out;
    for (const QVariant &v : m_catalog.snapshots(assetId)) {
        QVariantMap m = v.toMap();
        const int id = m.value(QStringLiteral("id")).toInt();
        m[QStringLiteral("values")] = QJsonDocument::fromJson(m.value(QStringLiteral("json")).toString().toUtf8()).array().toVariantList();
        m.remove(QStringLiteral("json"));
        m[QStringLiteral("preview")] = QStringLiteral("image://snapshots/%1?display=%2").arg(id).arg(DisplayColour::instance().revision());
        out << m;
    }
    return out;
}

int Backend::saveSnapshot(int assetId, const QString &name) {
    const AssetRecord r = m_catalog.asset(assetId ? assetId : m_currentId);
    if (!r.id) return 0;
    if (!m_engine || m_engine->imageId() < 0 || m_engine->imagePath() != r.path || m_engine->imageVariant() != r.variant) {
        setStatus(tr("Open this photo in Develop before saving a snapshot.")); return 0;
    }
    if (!m_engine->maintenanceReady()) { setStatus(tr("Wait for the current edit to finish before saving a snapshot.")); return 0; }
    const QVariantList values = m_engine->currentValues(true);
    const int historyEnd = m_engine->historyEnd();
    QImage preview = m_engine->linearCopy();
    if (values.isEmpty() || preview.isNull()) { setStatus(tr("Wait for a completed preview before saving a snapshot.")); return 0; }
    const QString json = QString::fromUtf8(QJsonDocument(QJsonArray::fromVariantList(values)).toJson(QJsonDocument::Compact));
    // Preserve scene-linear highlights and exclude soft proofing from the
    // saved look. The chosen view and monitor transform are applied on display.
    if (qMax(preview.width(), preview.height()) > SnapshotPreview::MaxEdge)
        preview = preview.scaled(SnapshotPreview::MaxEdge, SnapshotPreview::MaxEdge, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    const QByteArray stored = SnapshotPreview::encode(preview);
    if (!preview.isNull() && stored.isEmpty()) { setStatus(tr("Could not encode the snapshot preview.")); return 0; }
    const QString title = name.trimmed().isEmpty() ? tr("Snapshot %1").arg(m_catalog.snapshots(r.id).size() + 1) : name.trimmed();
    const int id = m_catalog.createSnapshot(r.id, title, historyEnd, json, stored);
    if (!id) { setStatus(tr("Could not save the snapshot: %1").arg(m_catalog.lastError())); return 0; }
    {
        QMutexLocker l(&m_snapMutex); ++m_snapRevision;
        if (!preview.isNull()) m_snapImages.insert(id, new QImage(preview), int((preview.sizeInBytes() + 1023) / 1024));
        else m_snapImages.remove(id);
    }
    setStatus(tr("Saved snapshot \"%1\"").arg(title));
    emit snapshotsChanged(r.id);
    return id;
}

bool Backend::renameSnapshot(int id, const QString &name) {
    if (id <= 0 || name.trimmed().isEmpty() || !m_catalog.renameSnapshot(id, name.trimmed())) return false;
    emit snapshotsChanged(m_currentId);
    return true;
}

bool Backend::compareSnapshot(int id) {
    const AssetRecord asset = m_catalog.asset(m_currentId);
    if (!m_engine || !m_engine->ready() || m_engine->imageId() < 0
        || m_engine->imagePath() != asset.path || m_engine->imageVariant() != asset.variant) return false;
    for (const QVariant &snapshot : m_catalog.snapshots(asset.id)) {
        const auto row = snapshot.toMap();
        if (row.value(QStringLiteral("id")).toInt() != id) continue;
        const QJsonDocument stored = QJsonDocument::fromJson(row.value(QStringLiteral("json")).toString().toUtf8());
        if (!stored.isArray() || stored.array().isEmpty()) return false;
        m_engine->compareSnapshot(id, stored.array().toVariantList());
        return true;
    }
    return false;
}

bool Backend::deleteSnapshot(int id) {
    if (id <= 0 || !m_catalog.deleteSnapshot(id)) return false;
    if (m_engine && m_engine->snapshotId() == id) m_engine->clearSnapshotComparison();
    { QMutexLocker l(&m_snapMutex); ++m_snapRevision; m_snapImages.remove(id); }
    emit snapshotsChanged(m_currentId);
    return true;
}

QImage Backend::snapshotImage(int id) const {
    QString path; quint64 revision;
    {
        QMutexLocker lock(&m_snapMutex);
        if (const auto *cached = m_snapImages.object(id)) return *cached;
        path = m_snapCatalogPath; revision = m_snapRevision;
    }
    const QImage image = SnapshotPreview::decode(SnapshotPreview::read(path, id));
    {
        QMutexLocker lock(&m_snapMutex);
        // A deleted/reused id or a different catalog must not receive a late
        // result from an earlier asynchronous image request.
        if (revision == m_snapRevision && !image.isNull())
            m_snapImages.insert(id, new QImage(image), int((image.sizeInBytes() + 1023) / 1024));
    }
    return image;
}

QImage SnapshotImageProvider::requestImage(const QString &id, QSize *size, const QSize &requestedSize) {
    Q_UNUSED(requestedSize)
    const QImage img = m_backend->snapshotImage(id.section(QLatin1Char('?'), 0, 0).toInt());
    if (size) *size = img.size();
    return DisplayColour::instance().convert(img);
}

// ── print & contact sheets ──────────────────────────────────────────────

QString Backend::makeContactSheet(bool shown, const QString &pdfPath, const QVariantMap &options) {
    QVector<int> ids;
    if (shown) ids = m_model.ids();
    else { for (int id : m_model.ids()) if (m_selection.contains(id)) ids << id; }
    if (ids.isEmpty()) return tr("nothing to lay out");
    QList<QImage> images;
    QStringList captions;
    const QString dir = Thumbnailer::defaultCacheDir();
    for (int id : ids) {
        const AssetRecord r = m_catalog.asset(id);
        if (!r.id) continue;
        // The grid thumbnail carries the edit; otherwise a fresh preview.
        QImage img = Thumbnailer::cached(dir, r.path, r.mtime, m_thumbEdge, r.variant);
        if (img.isNull()) img = Metadata::preview(r.path, 800);
        images << img;
        captions << (r.variant ? r.filename + QStringLiteral(" · ") + variantLabel(r) : r.filename);
    }
    int pages = 0;
    const QString err = Sheets::contactSheet(images, captions, pdfPath, Sheets::Options::fromMap(options), &pages);
    setStatus(err.isEmpty() ? tr("Contact sheet: %1 photos on %2 page%3 → %4").arg(images.size()).arg(pages).arg(pages == 1 ? "" : "s").arg(QFileInfo(pdfPath).fileName())
                            : tr("Contact sheet failed: %1").arg(err));
    return err;
}

QString Backend::makePrintSheet(const QStringList &files, const QString &pdfPath, const QVariantMap &options) {
    QStringList captions;
    for (const QString &f : files) captions << QFileInfo(f).completeBaseName();
    int pages = 0;
    const QString err = Sheets::printSheet(files, captions, pdfPath, Sheets::Options::fromMap(options), &pages);
    setStatus(err.isEmpty() ? tr("Print layout: %1 page%2 → %3").arg(pages).arg(pages == 1 ? "" : "s").arg(QFileInfo(pdfPath).fileName())
                            : tr("Print layout failed: %1").arg(err));
    return err;
}

QStringList Backend::sheetPapers() const { return Sheets::Options::papers(); }

int Backend::sheetLongEdge(const QVariantMap &options) const { return Sheets::longEdgePixels(Sheets::Options::fromMap(options)); }

// ── batch metadata ──────────────────────────────────────────────────────

void Backend::setCopyright(const QString &text, int id) {
    const QVector<int> t = targets(id);
    if (t.isEmpty() || !m_catalog.setCopyright(t, text.trimmed())) return;
    syncSidecars(t);
    m_model.invalidate(t);
    emit selectionChanged();
    setStatus(tr("Copyright set on %1 photo%2").arg(t.size()).arg(t.size() == 1 ? "" : "s"));
}

void Backend::setTitle(const QString &text, int id) {
    const QVector<int> t = targets(id);
    if (t.isEmpty() || !m_catalog.setTitle(t, text.trimmed())) return;
    syncSidecars(t);
    m_model.invalidate(t);
    emit selectionChanged();
    setStatus(tr("Title set on %1 photo%2").arg(t.size()).arg(t.size() == 1 ? "" : "s"));
}

void Backend::setCaption(const QString &text, int id) {
    const QVector<int> t = targets(id);
    if (t.isEmpty() || !m_catalog.setCaption(t, text.trimmed())) return;
    syncSidecars(t);
    m_model.invalidate(t);
    emit selectionChanged();
    setStatus(tr("Caption set on %1 photo%2").arg(t.size()).arg(t.size() == 1 ? "" : "s"));
}

void Backend::setCreator(const QString &text, int id) {
    const QVector<int> t = targets(id);
    if (t.isEmpty() || !m_catalog.setCreator(t, text.trimmed())) return;
    syncSidecars(t);
    m_model.invalidate(t);
    emit selectionChanged();
    setStatus(tr("Creator set on %1 photo%2").arg(t.size()).arg(t.size() == 1 ? "" : "s"));
}

QVariantMap Backend::selectionSummary() const {
    QVariantMap m;
    const QVector<int> t = targets(0);
    m[QStringLiteral("count")] = t.size();
    QString copyright, creator, label, title, caption; int rating = 0;
    bool cMixed = false, crMixed = false, lMixed = false, rMixed = false, tMixed = false, capMixed = false;
    for (int i = 0; i < t.size(); ++i) {
        const AssetRecord r = m_catalog.asset(t[i]);
        if (i == 0) { copyright = r.copyright; creator = r.creator; label = r.label; rating = r.rating; title = r.title; caption = r.caption; continue; }
        if (r.title != title) tMixed = true;
        if (r.caption != caption) capMixed = true;
        if (r.copyright != copyright) cMixed = true;
        if (r.creator != creator) crMixed = true;
        if (r.label != label) lMixed = true;
        if (r.rating != rating) rMixed = true;
    }
    m[QStringLiteral("copyright")] = cMixed ? QString() : copyright; m[QStringLiteral("copyrightMixed")] = cMixed;
    m[QStringLiteral("title")] = tMixed ? QString() : title; m[QStringLiteral("titleMixed")] = tMixed;
    m[QStringLiteral("caption")] = capMixed ? QString() : caption; m[QStringLiteral("captionMixed")] = capMixed;
    m[QStringLiteral("creator")] = crMixed ? QString() : creator; m[QStringLiteral("creatorMixed")] = crMixed;
    m[QStringLiteral("label")] = lMixed ? QString() : label; m[QStringLiteral("labelMixed")] = lMixed;
    m[QStringLiteral("rating")] = rMixed ? 0 : rating; m[QStringLiteral("ratingMixed")] = rMixed;
    return m;
}

// ── stacks ──────────────────────────────────────────────────────────────

void Backend::setCollapseStacks(bool on) {
    if (on == m_collapseStacks) return;
    m_collapseStacks = on;
    emit filterChanged();
    refresh();
}

void Backend::stackSelection() {
    QVector<int> t;
    for (int id : m_model.ids()) if (m_selection.contains(id)) t << id;
    if (t.size() < 2) { setStatus(tr("Select at least two photos to stack")); return; }
    const int stack = m_catalog.stackAssets(t);
    if (!stack) { setStatus(tr("Could not stack: %1").arg(m_catalog.lastError())); return; }
    // The photo you are on becomes the top, so it can be chosen before stacking.
    if (t.contains(m_currentId)) m_catalog.setStackTop(m_currentId);
    m_expandedStacks.remove(stack);
    const QVector<int> members = m_catalog.stackMembers(stack);
    if (!members.isEmpty()) {
        m_selection = {members.first()};
        m_currentId = members.first();
        m_anchorId = m_currentId;
        setStatus(tr("Stacked %1 photos · top: %2").arg(members.size()).arg(m_catalog.asset(m_currentId).filename));
    }
    refresh();
    emit selectionChanged();
}

void Backend::unstackSelection() {
    const QVector<int> t = targets(0);
    if (t.isEmpty()) return;
    QSet<int> stacks;
    for (int id : t) { const int s = m_catalog.asset(id).stackId; if (s) stacks.insert(s); }
    if (stacks.isEmpty()) { setStatus(tr("Nothing here is stacked")); return; }
    if (!m_catalog.unstack(t)) { setStatus(tr("Not unstacked: %1").arg(m_catalog.lastError())); return; }
    for (int s : stacks) m_expandedStacks.remove(s);
    setStatus(tr("Unstacked %1 stack%2").arg(stacks.size()).arg(stacks.size() == 1 ? "" : "s"));
    refresh();
    emit selectionChanged();
}

int Backend::autoStackShown(int seconds) {
    // Two or more selected photos: just those. Otherwise everything the
    // source holds, not just the collapsed view.
    QVector<int> ids;
    const bool selection = m_selection.size() > 1;
    if (selection) ids = QVector<int>(m_selection.cbegin(), m_selection.cend());
    else {
        QVariantList binds;
        const QString where = sourceWhere(binds);
        ids = m_catalog.assetIds(where, binds, orderFor(QStringLiteral("captured"), false));
    }
    const int made = m_catalog.autoStack(ids, seconds);
    setStatus(made ? tr("Made %1 stack%2 from shots within %3 s of each other").arg(made).arg(made == 1 ? "" : "s").arg(seconds)
                   : selection ? tr("No unstacked shots in the selection within %1 s of each other").arg(seconds)
                               : tr("No shots within %1 s of each other to stack").arg(seconds));
    if (made) { refresh(); emit selectionChanged(); }
    return made;
}

void Backend::setStackTop(int id) {
    const int target = id ? id : m_currentId;
    if (!target || !m_catalog.setStackTop(target)) return;
    setStatus(tr("Stack top set"));
    refresh();
    emit selectionChanged();
}

void Backend::toggleStack(int id) {
    const AssetRecord r = m_catalog.asset(id ? id : m_currentId);
    if (!r.id || !r.stackId) return;
    if (m_expandedStacks.contains(r.stackId)) {
        m_expandedStacks.remove(r.stackId);
        // Land on the top so the selection does not vanish with the members.
        const QVector<int> members = m_catalog.stackMembers(r.stackId);
        if (!members.isEmpty()) { m_selection = {members.first()}; m_currentId = members.first(); m_anchorId = m_currentId; }
    } else {
        m_expandedStacks.insert(r.stackId);
    }
    refresh();
    m_model.invalidateAll();
    emit selectionChanged();
}

// ── volumes ─────────────────────────────────────────────────────────────

void Backend::refreshWatches() {
    if (!m_watcher.directories().isEmpty()) m_watcher.removePaths(m_watcher.directories());
    QStringList dirs;
    for (const QString &d : m_catalog.watchedFolders()) if (QDir(d).exists()) dirs << d;
    if (!dirs.isEmpty()) m_watcher.addPaths(dirs);
}

void Backend::setFolderWatched(int folderId, bool on) {
    if (!m_catalog.setFolderWatched(folderId, on)) return;
    refreshWatches();
    emit foldersChanged();
    setStatus(on ? tr("Watching %1 for new photos").arg(m_catalog.folderPath(folderId)) : tr("No longer watching %1").arg(m_catalog.folderPath(folderId)));
}

void Backend::importWatched() {
    if (m_watchPending.isEmpty() || m_watchScan) return;
    if (m_importer.running()) { m_watchTimer.start(); return; }   // after the running import
    // A file being copied in is announced when it appears, not when it is
    // finished, and no further event comes. So a folder must look the same
    // on two checks in a row, with nothing written in the last two seconds,
    // before anything in it is read: otherwise a half-copied RAW would be
    // catalogued truncated. The walk can be long (an archive, a network
    // share), so it happens on a thread; every folder waiting is looked at.
    const QStringList dirs(m_watchPending.cbegin(), m_watchPending.cend());
    m_watchPending.clear();
    struct Look { bool gone = false; QString signature; qint64 newest = 0; };
    auto looks = std::make_shared<QHash<QString, Look>>();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    m_watchScan = QThread::create([dirs, looks, now, cancel = &m_watchScanCancel] {
        for (const QString &dir : dirs) {
            Look look;
            if (!QDir(dir).exists()) { look.gone = true; looks->insert(dir, look); continue; }
            qint64 bytes = 0, files = 0, latest = 0;
            QDirIterator it(dir, QDir::Files | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
            while (it.hasNext() && !*cancel) {
                it.next();
                const QFileInfo f = it.fileInfo();
                const qint64 m = f.lastModified().toMSecsSinceEpoch();
                bytes += f.size(); ++files; latest = qMax(latest, m);
                // A file dated ahead of the clock (a camera on another time
                // zone, copied with its date kept) says nothing about
                // whether writing has stopped: only the signature can.
                if (m <= now + 1000) look.newest = qMax(look.newest, m);
            }
            look.signature = QStringLiteral("%1/%2/%3").arg(files).arg(bytes).arg(latest);
            looks->insert(dir, look);
        }
    });
    connect(m_watchScan, &QThread::finished, this, [this, looks] {
        m_watchScan->deleteLater(); m_watchScan = nullptr;
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        QStringList ready;
        for (auto it = looks->cbegin(); it != looks->cend(); ++it) {
            if (it->gone) { m_watchSettle.remove(it.key()); continue; }
            const bool quiet = now - it->newest > 2000;
            if (m_watchSettle.value(it.key()) == it->signature && quiet) ready << it.key();
            else { m_watchSettle.insert(it.key(), it->signature); m_watchPending.insert(it.key()); }
        }
        // One import at a time: the first settled folder now, the others
        // stay settled and go as soon as it is done.
        std::sort(ready.begin(), ready.end());
        if (!ready.isEmpty() && !m_importer.running()) {
            const QString dir = ready.takeFirst();
            m_watchSettle.remove(dir);
            // In place, skipping what the catalog holds; the user's own
            // import choices are not touched.
            const ImportOptions keep = m_importOptions;
            ImportOptions o; o.mode = QStringLiteral("add"); o.skipDuplicates = true;
            m_importOptions = o;
            m_watchImporting = true;
            importFolder(dir);
            m_importOptions = keep;
        }
        for (const QString &dir : std::as_const(ready)) m_watchPending.insert(dir);
        if (!m_watchPending.isEmpty()) m_watchTimer.start();
    });
    m_watchScan->start();
}

QVariantList Backend::devices() const {
    QVariantList out;
    const QString root = QStorageInfo::root().rootPath(), home = QStorageInfo(QDir::homePath()).rootPath();
    for (const QStorageInfo &v : QStorageInfo::mountedVolumes()) {
        if (!v.isValid() || !v.isReady()) continue;
        const QString dev = QString::fromLocal8Bit(v.device());
        if (!dev.startsWith(QLatin1String("/dev/")) || dev.startsWith(QLatin1String("/dev/loop"))) continue;
        const QString path = v.rootPath();
        if (path == root || path == home || path.startsWith(QLatin1String("/boot")) || path.startsWith(QLatin1String("/efi"))) continue;
        QVariantMap m;
        m[QStringLiteral("name")] = v.displayName().isEmpty() || v.displayName() == path ? QFileInfo(path).fileName() : v.displayName();
        if (m.value(QStringLiteral("name")).toString().isEmpty()) m[QStringLiteral("name")] = path;
        m[QStringLiteral("path")] = path;
        m[QStringLiteral("bytesTotal")] = v.bytesTotal();
        m[QStringLiteral("bytesFree")] = v.bytesAvailable();
        m[QStringLiteral("removable")] = isRemovableSource(path);
        m[QStringLiteral("dcim")] = QDir(path + QStringLiteral("/DCIM")).exists();
        out << m;
    }
    return out;
}

int Backend::rescanFolders() {
    const int offline = m_catalog.rescanFolders();
    m_model.invalidateAll();
    refreshCounts();
    emit foldersChanged();
    setStatus(offline ? tr("%1 folder%2 offline").arg(offline).arg(offline == 1 ? " is" : "s are") : tr("Every folder is online"));
    return offline;
}

QString Backend::relinkFolder(int folderId, const QString &newPathOrUrl) {
    QString newPath = newPathOrUrl;
    if (newPath.startsWith(QLatin1String("file:"))) newPath = QUrl(newPath).toLocalFile();
    newPath = QDir::cleanPath(newPath);
    const QString oldPath = m_catalog.folderPath(folderId);
    if (oldPath.isEmpty()) return tr("no such folder");
    if (!QDir(newPath).exists()) return tr("%1 does not exist").arg(newPath);
    if (!m_catalog.relinkFolder(folderId, newPath)) { setStatus(tr("Could not relink: %1").arg(m_catalog.lastError())); return m_catalog.lastError(); }
    // The engine keeps every history attached by moving its film roll.
    if (m_engine) m_engine->relinkFolder(oldPath, newPath);
    m_catalog.rescanFolders();
    // How many photos actually turned up at the new place.
    int found = 0, total = 0;
    QVariantList folderBinds;
    const QString folderWhere = whereFor(QStringLiteral("folder"), folderId, {}, 0, QStringLiteral("any"), {}, folderBinds);
    for (int id : m_catalog.assetIds(folderWhere, folderBinds)) { ++total; if (QFile::exists(m_catalog.asset(id).path)) ++found; }
    m_model.invalidateAll();
    refresh();
    emit catalogChanged();
    emit foldersChanged();
    emit selectionChanged();
    setStatus(found == total ? tr("Relinked %1 → %2: all %3 photos found").arg(oldPath, newPath).arg(total)
                             : tr("Relinked %1 → %2: %3 of %4 photos found").arg(oldPath, newPath).arg(found).arg(total));
    return QString();
}

// ── tethered capture ────────────────────────────────────────────────────

int Backend::importCapture(const QString &path) {
    if (!m_catalog.isOpen() || !QFile::exists(path)) return 0;
    // One import record per session folder, so Previous Import is the session.
    const QString folder = QFileInfo(path).absolutePath();
    // Kept per catalog: a session's import record belongs to the catalog it was made in.
    if (folder != m_captureFolder || !m_captureImport || m_captureCatalog != m_catalog.path()) {
        m_captureImport = m_catalog.beginImport(folder); m_captureFolder = folder; m_captureCatalog = m_catalog.path();
    }
    const int id = Importer::importFile(m_catalog, path, m_captureImport);
    if (!id) { setStatus(tr("Could not catalogue %1").arg(QFileInfo(path).fileName())); return 0; }
    const bool tagsQueued=!m_autoTagEnabled || m_catalog.queueAutoTags({id});
    if(m_autoTagEnabled && tagsQueued) { m_autoTagTimer.start(0); emit autoTagsChanged(); }
    m_catalog.finishImport(m_captureImport, m_catalog.count(QStringLiteral("import_id=?"), {m_captureImport}));
    m_catalog.rescanFolders();
    // Show the session folder unless the capture is already in view.
    refresh();
    if (m_model.rowOf(id) < 0) setSource(QStringLiteral("folder"), m_catalog.ensureFolder(folder));
    select(id, 0);
    emit catalogChanged();
    emit foldersChanged();
    setStatus(tr("Captured %1 into the catalog").arg(QFileInfo(path).fileName()));
    if(!tagsQueued) setStatus(tr("Photo captured; could not queue subject tags: %1").arg(m_catalog.lastError()));
    return id;
}

// ── albums and smart albums ─────────────────────────────────────────────

bool Backend::renameAlbum(int id, const QString &name) {
    if (id <= 0 || name.trimmed().isEmpty() || !m_catalog.renameAlbum(id, name.trimmed())) return false;
    if ((m_sourceKind == QLatin1String("album") || m_sourceKind == QLatin1String("smart")) && m_sourceId == id) m_sourceTitle = name.trimmed();
    emit catalogChanged(); emit sourceChanged();
    return true;
}

bool Backend::removeFolder(int folderId) {
    const QString path = m_catalog.folderPath(folderId);
    if (path.isEmpty()) return false;
    const QString shownPath = m_sourceKind == QLatin1String("folder") ? m_catalog.folderPath(m_sourceId) : QString();
    const bool shown = shownPath == path || shownPath.startsWith(path + QLatin1Char('/'));
    if (!m_catalog.removeFolder(folderId)) {
        setStatus(tr("Nothing was removed from the catalog: %1").arg(m_catalog.lastError()));
        return false;
    }
    m_selection.clear();
    m_currentId = 0;
    refreshWatches();
    m_model.invalidateAll();
    if (shown) setSource(QStringLiteral("all"));
    else refresh();
    refreshCounts();
    emit foldersChanged();
    emit catalogChanged();
    emit selectionChanged();
    setStatus(tr("Removed %1 from the catalog (files untouched)").arg(path));
    return true;
}

bool Backend::deleteAlbum(int id) {
    if (id <= 0 || !m_catalog.deleteAlbum(id)) return false;
    if ((m_sourceKind == QLatin1String("album") || m_sourceKind == QLatin1String("smart")) && m_sourceId == id) setSource(QStringLiteral("all"));
    setStatus(tr("Album deleted (photos untouched)"));
    emit autoTagSettingsChanged();
    emit catalogChanged();
    return true;
}

void Backend::removeSelectionFromAlbum(int albumId) {
    const QVector<int> t = targets(0);
    if (!albumId || t.isEmpty()) return;
    if (!m_catalog.removeFromAlbum(albumId, t)) { setStatus(tr("Not removed from the album: %1").arg(m_catalog.lastError())); return; }
    setStatus(tr("Removed %1 from the album (still in the catalog)").arg(t.size()));
    if (m_sourceKind == QLatin1String("album") && m_sourceId == albumId) {
        // Photos no longer on show must not stay selected: the next Delete
        // would take them out of the catalog.
        m_selection.clear();
        m_currentId = 0;
        refresh();
        emit selectionChanged();
    }
    emit catalogChanged();
}

static QString sqlQuote(const QString &s) { QString q = s; q.replace(QLatin1Char('\''), QStringLiteral("''")); return QLatin1Char('\'') + q + QLatin1Char('\''); }
static QString sqlLike(const QString &s) { return QStringLiteral("LIKE ") + sqlQuote(QLatin1Char('%') + s.trimmed() + QLatin1Char('%')); }

QString Backend::smartRuleSql(const QVariantMap &r) {
    QStringList w;
    const int rating = r.value(QStringLiteral("rating")).toInt();
    if (rating > 0) w << QStringLiteral("rating>=%1").arg(qBound(1, rating, 5));
    const QString flag = r.value(QStringLiteral("flag")).toString();
    if (flag == QLatin1String("pick")) w << QStringLiteral("flag=1");
    else if (flag == QLatin1String("unflagged")) w << QStringLiteral("flag=0");
    else if (flag == QLatin1String("reject")) w << QStringLiteral("flag=-1");
    const QString label = r.value(QStringLiteral("label")).toString();
    if (!label.isEmpty()) w << QStringLiteral("label=%1").arg(sqlQuote(label));
    const QString subject = r.value(QStringLiteral("autoTag")).toString();
    if (!subject.isEmpty()) {
        const auto members=AutoTags::members(subject);
        if (members.isEmpty()) w << QStringLiteral("0=1");
        else {
            QStringList quoted; for(const auto &key:members) quoted << sqlQuote(key);
            w << QStringLiteral("COALESCE(variant_of,id) IN (SELECT asset_id FROM asset_auto_tags WHERE tag IN (%1) AND (decision=1 OR (decision=0 AND confidence>=%2)))")
                .arg(quoted.join(','), QString::number(AutoTags::threshold, 'f', 2));
        }
    }
    const QString keyword = r.value(QStringLiteral("keyword")).toString().trimmed();
    if (!keyword.isEmpty()) w << QStringLiteral("id IN (SELECT asset_id FROM asset_keywords ak JOIN keywords k ON k.id=ak.keyword_id WHERE k.name %1)").arg(sqlLike(keyword));
    const QString text = r.value(QStringLiteral("text")).toString().trimmed();
    if (!text.isEmpty()) w << QStringLiteral("(filename %1 OR path %1)").arg(sqlLike(text));
    const QString camera = r.value(QStringLiteral("camera")).toString().trimmed();
    if (!camera.isEmpty()) w << QStringLiteral("(make %1 OR model %1)").arg(sqlLike(camera));
    const QString lens = r.value(QStringLiteral("lens")).toString().trimmed();
    if (!lens.isEmpty()) w << QStringLiteral("lens %1").arg(sqlLike(lens));
    const QString format = r.value(QStringLiteral("format")).toString().trimmed();
    if (format == QLatin1String("raw")) w << QStringLiteral("is_raw=1");
    else if (!format.isEmpty()) w << QStringLiteral("format=%1").arg(sqlQuote(format.toUpper()));
    const QString edited = r.value(QStringLiteral("edited")).toString();
    if (edited == QLatin1String("yes")) w << QStringLiteral("edited=1"); else if (edited == QLatin1String("no")) w << QStringLiteral("edited=0");
    const QString from = r.value(QStringLiteral("from")).toString().trimmed(), to = r.value(QStringLiteral("to")).toString().trimmed();
    if (QDate::fromString(from, Qt::ISODate).isValid()) w << QStringLiteral("captured_at>=%1").arg(sqlQuote(from));
    if (QDate::fromString(to, Qt::ISODate).isValid()) w << QStringLiteral("captured_at<%1").arg(sqlQuote(QDate::fromString(to, Qt::ISODate).addDays(1).toString(Qt::ISODate)));
    if (r.value(QStringLiteral("stacked")).toString() == QLatin1String("top")) w << QStringLiteral("stack_id IS NOT NULL AND stack_pos=0");
    if (w.isEmpty()) return QStringLiteral("1=1");
    const QString glue = r.value(QStringLiteral("match")).toString() == QLatin1String("any") ? QStringLiteral(" OR ") : QStringLiteral(" AND ");
    return QLatin1Char('(') + w.join(glue) + QLatin1Char(')');
}

QString Backend::smartRuleSummary(const QVariantMap &r) {
    QStringList parts;
    if (const QString subject = r.value(QStringLiteral("autoTag")).toString(); !subject.isEmpty()) parts << tr("automatic tag %1").arg(AutoTags::label(subject));
    if (const int rating = r.value(QStringLiteral("rating")).toInt()) parts << tr("%1+ stars").arg(rating);
    const QString flag = r.value(QStringLiteral("flag")).toString();
    if (!flag.isEmpty()) parts << flag;
    if (const QString l = r.value(QStringLiteral("label")).toString(); !l.isEmpty()) parts << l;
    if (const QString k = r.value(QStringLiteral("keyword")).toString().trimmed(); !k.isEmpty()) parts << tr("keyword %1").arg(k);
    if (const QString t = r.value(QStringLiteral("text")).toString().trimmed(); !t.isEmpty()) parts << tr("name %1").arg(t);
    if (const QString c = r.value(QStringLiteral("camera")).toString().trimmed(); !c.isEmpty()) parts << c;
    if (const QString l = r.value(QStringLiteral("lens")).toString().trimmed(); !l.isEmpty()) parts << l;
    if (const QString f = r.value(QStringLiteral("format")).toString().trimmed(); !f.isEmpty()) parts << f.toUpper();
    if (const QString e = r.value(QStringLiteral("edited")).toString(); !e.isEmpty()) parts << (e == QLatin1String("yes") ? tr("edited") : tr("unedited"));
    if (const QString f = r.value(QStringLiteral("from")).toString().trimmed(); !f.isEmpty()) parts << tr("from %1").arg(f);
    if (const QString t = r.value(QStringLiteral("to")).toString().trimmed(); !t.isEmpty()) parts << tr("to %1").arg(t);
    if (r.value(QStringLiteral("stacked")).toString() == QLatin1String("top")) parts << tr("stack tops");
    if (parts.isEmpty()) return tr("every photo");
    return parts.join(r.value(QStringLiteral("match")).toString() == QLatin1String("any") ? tr(" or ") : tr(", "));
}

int Backend::createSmartAlbum(const QString &name, const QVariantMap &rule) {
    if (name.trimmed().isEmpty()) return 0;
    const QString json = QString::fromUtf8(QJsonDocument(QJsonObject::fromVariantMap(rule)).toJson(QJsonDocument::Compact));
    const int id = m_catalog.createAlbum(name.trimmed(), smartRuleSql(rule), json);
    if (id) { setStatus(tr("Smart album \"%1\": %2").arg(name.trimmed(), smartRuleSummary(rule))); emit catalogChanged(); }
    return id;
}

bool Backend::updateSmartAlbum(int id, const QString &name, const QVariantMap &rule) {
    if (id <= 0 || name.trimmed().isEmpty()) return false;
    const QString json = QString::fromUtf8(QJsonDocument(QJsonObject::fromVariantMap(rule)).toJson(QJsonDocument::Compact));
    if (!m_catalog.setSmartAlbum(id, name.trimmed(), smartRuleSql(rule), json)) return false;
    if (m_sourceKind == QLatin1String("smart") && m_sourceId == id) { m_sourceTitle = name.trimmed(); emit sourceChanged(); refresh(); }
    emit catalogChanged();
    return true;
}

QVariantMap Backend::smartAlbumRule(int id) const {
    for (const QVariant &a : m_catalog.albums(true)) {
        const QVariantMap m = a.toMap();
        if (m.value(QStringLiteral("id")).toInt() == id) return QJsonDocument::fromJson(m.value(QStringLiteral("json")).toString().toUtf8()).object().toVariantMap();
    }
    return QVariantMap();
}

int Backend::smartRuleCount(const QVariantMap &rule) const {
    return m_catalog.count(smartRuleSql(rule) + QStringLiteral(" AND flag<>-1"));
}

// ── help ────────────────────────────────────────────────────────────────
// The pages live in src/help/*.md and ship in the resources; this table is
// their order and grouping. Every DockHeader's helpSection must name one.
QVariantList Backend::helpSections() const {
    struct S { const char *id, *title, *group; };
    static const S sections[] = {
        {"start", "Welcome and workflow", "Start"},
        {"shortcuts", "Keyboard", "Start"},
        {"library", "Library", "Library"},
        {"import", "Importing", "Library"},
        {"culling", "Culling and rating", "Library"},
        {"organising", "Organising", "Library"},
        {"develop", "Develop", "Develop"},
        {"develop-prepare", "Prepare", "Develop"},
        {"develop-basic", "Light & tone", "Develop"},
        {"develop-colour", "Colour & look", "Develop"},
        {"develop-grading", "Grading", "Develop"},
        {"develop-curve", "Curve", "Develop"},
        {"develop-detail", "Detail", "Develop"},
        {"develop-film", "Effects and film", "Develop"},
        {"develop-lens", "Lens & geometry", "Develop"},
        {"develop-local", "Masks", "Develop"},
        {"develop-retouch", "Retouch", "Develop"},
        {"capture", "Capture", "Capture"},
        {"output", "Output", "Output"},
        {"print", "Print and contact sheets", "Output"},
        {"preferences", "Preferences and colour", "Settings"},
    };
    QVariantList out;
    for (const S &s : sections)
        out << QVariantMap{{QStringLiteral("id"), QString::fromLatin1(s.id)}, {QStringLiteral("title"), tr(s.title)}, {QStringLiteral("group"), tr(s.group)}};
    return out;
}

QString Backend::helpText(const QString &id) const {
    static const QRegularExpression safe(QStringLiteral("^[a-z-]+$"));
    if (!safe.match(id).hasMatch()) return QString();
    QFile f(QStringLiteral(":/help/") + id + QStringLiteral(".md"));
    if (!f.open(QIODevice::ReadOnly)) return QString();
    return QString::fromUtf8(f.readAll());
}
