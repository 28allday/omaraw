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


// ── filter/sort ─────────────────────────────────────────────────────────

QString Backend::whereFor(const QString &kind, int id, const QString &text, int rating,
                          const QString &flag, const QString &label, QVariantList &binds) {
    return whereFor(kind, id, text, rating, flag, label, QVariantMap(), binds);
}

QString Backend::whereFor(const QString &kind, int id, const QString &text, int rating,
                          const QString &flag, const QString &label, const QVariantMap &extra, QVariantList &binds) {
    QStringList w;
    if (kind == QLatin1String("folder")) {
        w << QStringLiteral("folder_id IN (SELECT child.id FROM folders child JOIN folders parent ON parent.id=?"
                            " WHERE child.path=parent.path OR substr(child.path,1,length(parent.path)+1)=parent.path || '/')");
        binds << id;
    } else if (kind == QLatin1String("album") || kind == QLatin1String("quick")) {
        w << QStringLiteral("id IN (SELECT asset_id FROM album_assets WHERE album_id=?)");
        binds << id;
    } else if (kind == QLatin1String("smart")) {
        w << QStringLiteral("id IN (SELECT id FROM assets WHERE (SELECT smart_rule FROM albums WHERE id=?) IS NOT NULL)");
        binds << id;
    } else if (kind == QLatin1String("import")) {
        w << QStringLiteral("import_id=?");
        binds << id;
    } else if (kind == QLatin1String("keyword")) {
        w << QStringLiteral("id IN (SELECT ak.asset_id FROM asset_keywords ak JOIN keywords k ON k.id=ak.keyword_id"
                            " JOIN keywords parent ON parent.id=?"
                            " WHERE k.name=parent.name OR substr(k.name,1,length(parent.name)+1) COLLATE NOCASE = parent.name || '/')");
        binds << id;
    } else if (kind == QLatin1String("previousImport")) {
        w << QStringLiteral("import_id=(SELECT id FROM imports WHERE count>0 ORDER BY id DESC LIMIT 1)");
    } else if (kind == QLatin1String("recentAdded")) {
        w << QStringLiteral("imported_at >= datetime('now','localtime','-7 days')");
    } else if (kind == QLatin1String("recentExported")) {
        w << QStringLiteral("exported_at >= datetime('now','localtime','-7 days')");
    } else if (kind == QLatin1String("recentEdited")) {
        w << QStringLiteral("edited=1");
    } else if (kind == QLatin1String("rejected")) {
        w << QStringLiteral("flag=-1");
    } else if (kind == QLatin1String("offline")) {
        w << QStringLiteral("folder_id IN (SELECT id FROM folders WHERE online=0)");
    }
    // Rejected photos stay out of every ordinary view; the Rejected source
    // and an explicit reject filter are the two ways to see them.
    if (kind != QLatin1String("rejected") && flag != QLatin1String("reject") && flag != QLatin1String("any"))
        w << QStringLiteral("flag<>-1");
    if (!text.trimmed().isEmpty()) {
        w << QStringLiteral("(filename LIKE ? OR make LIKE ? OR model LIKE ? OR lens LIKE ? OR path LIKE ? OR title LIKE ? OR caption LIKE ?"
                            " OR id IN (SELECT asset_id FROM asset_keywords ak JOIN keywords k ON k.id=ak.keyword_id"
                            " WHERE k.name LIKE ? OR k.id IN (SELECT keyword_id FROM keyword_synonyms WHERE synonym LIKE ?)))");
        const QString like = QLatin1Char('%') + text.trimmed() + QLatin1Char('%');
        for (int i = 0; i < 9; ++i) binds << like;
    }
    if (rating > 0) { w << QStringLiteral("rating>=?"); binds << rating; }
    if (flag == QLatin1String("pick")) w << QStringLiteral("flag=1");
    else if (flag == QLatin1String("reject")) w << QStringLiteral("flag=-1");
    else if (flag == QLatin1String("unflagged")) w << QStringLiteral("flag=0");
    if (!label.isEmpty()) { w << QStringLiteral("label=?"); binds << label; }
    const QString type = extra.value(QStringLiteral("type")).toString(), edited = extra.value(QStringLiteral("edited")).toString(),
                  gps = extra.value(QStringLiteral("gps")).toString(), camera = extra.value(QStringLiteral("camera")).toString().trimmed();
    if (type == QLatin1String("raw")) w << QStringLiteral("is_raw=1");
    else if (type == QLatin1String("other")) w << QStringLiteral("is_raw=0");
    if (edited == QLatin1String("yes")) w << QStringLiteral("edited=1");
    else if (edited == QLatin1String("no")) w << QStringLiteral("edited=0");
    if (gps == QLatin1String("yes")) w << QStringLiteral("gps_lat IS NOT NULL");
    else if (gps == QLatin1String("no")) w << QStringLiteral("gps_lat IS NULL");
    if (!camera.isEmpty()) { w << QStringLiteral("trim(make || ' ' || model)=?"); binds << camera; }
    return w.join(QStringLiteral(" AND "));
}

QString Backend::orderFor(const QString &key, bool descending) {
    const QString dir = descending ? QStringLiteral(" DESC") : QString();
    // `variant` last so a virtual copy always sits right after its master.
    if (key == QLatin1String("imported")) return QStringLiteral("imported_at%1, variant_of IS NOT NULL, id%1").arg(dir);
    if (key == QLatin1String("filename")) return QStringLiteral("filename COLLATE NOCASE%1, variant").arg(dir);
    if (key == QLatin1String("rating")) return QStringLiteral("rating%1, captured_at, filename, variant").arg(dir);
    if (key == QLatin1String("edited")) return QStringLiteral("edited_at%1, captured_at, filename, variant").arg(dir);
    return QStringLiteral("captured_at%1, filename%1, variant").arg(dir);
}

QString Backend::sourceWhere(QVariantList &binds) const {
    if (m_sourceKind != QLatin1String("smart"))
        return whereFor(m_sourceKind, m_sourceId, m_filterText, m_filterRating, m_filterFlag, m_filterLabel, m_filterExtra, binds);
    // A smart album *is* its rule; the rule is trusted SQL written by
    // this app (never user text), combined with the normal filters.
    QString rule;
    for (const QVariant &r : m_catalog.albums(true))
        if (r.toMap().value(QStringLiteral("id")).toInt() == m_sourceId)
            rule = r.toMap().value(QStringLiteral("rule")).toString();
    QString where = whereFor(QStringLiteral("all"), 0, m_filterText, m_filterRating, m_filterFlag, m_filterLabel, m_filterExtra, binds);
    // A smart album whose rule has gone matches nothing, never everything.
    const QString own = rule.isEmpty() ? QStringLiteral("0") : QStringLiteral("(%1)").arg(rule);
    return where.isEmpty() ? own : own + QStringLiteral(" AND ") + where;
}

void Backend::refresh(bool preservePosition) {
    if (!m_catalog.isOpen()) { m_browseWhere.clear(); m_browseBinds.clear(); m_model.setIds({}); return; }
    QVariantList binds;
    QString where = sourceWhere(binds);
    if (m_collapseStacks) {
        // A collapsed stack is its top photo; expanded ones show every member.
        QStringList open;
        for (int s : m_expandedStacks) open << QString::number(s);
        const QString clause = QStringLiteral("(stack_id IS NULL OR stack_pos=0%1)")
            .arg(open.isEmpty() ? QString() : QStringLiteral(" OR stack_id IN (%1)").arg(open.join(QLatin1Char(','))));
        where = where.isEmpty() ? clause : where + QStringLiteral(" AND ") + clause;
    }
    QString order = orderFor(m_sortKey, m_sortDescending);
    if (m_sortKey == QLatin1String("custom") && m_sourceKind == QLatin1String("album") && m_sourceId)
        order = QStringLiteral("(SELECT position FROM album_assets aa WHERE aa.album_id=%1 AND aa.asset_id=assets.id)%2, id").arg(m_sourceId).arg(m_sortDescending ? QStringLiteral(" DESC") : QString());
    QVector<int> ids = m_catalog.assetIds(where, binds, order);
    if (m_aiFocusId && m_catalog.asset(m_aiFocusId).id && !ids.contains(m_aiFocusId))
        ids.prepend(m_aiFocusId);
    m_browseWhere = where; m_browseBinds = binds; m_browseOrder = order;
    const QSet<int> visible(ids.cbegin(), ids.cend());
    int replacement = ids.isEmpty() ? 0 : ids.first();
    if (preservePosition && m_currentId && !visible.contains(m_currentId)) {
        // Find the next survivor in the previous order, including when a
        // whole selection was flagged. At the end, use the previous survivor.
        const int row = m_model.rowOf(m_currentId);
        replacement = 0;
        for (int i = row + 1; i < m_model.rowCount() && !replacement; ++i)
            if (visible.contains(m_model.idAt(i))) replacement = m_model.idAt(i);
        for (int i = row - 1; i >= 0 && !replacement; --i)
            if (visible.contains(m_model.idAt(i))) replacement = m_model.idAt(i);
        if (!replacement && !ids.isEmpty()) replacement = ids.first();
    }
    m_model.setIds(ids);
    // Drop selection entries that left the view; keep current if visible.
    QSet<int> keep;
    for (int id : ids) if (m_selection.contains(id)) keep.insert(id);
    const bool selChanged = keep.size() != m_selection.size() || (m_currentId && !visible.contains(m_currentId));
    m_selection = keep;
    if (m_currentId && !visible.contains(m_currentId)) m_currentId = 0;
    if (!m_currentId && !ids.isEmpty() && m_selection.isEmpty()) {
        m_currentId = replacement;
        m_selection.insert(m_currentId);
        m_anchorId = m_currentId;
        m_model.selectionChanged({m_currentId});
        emit selectionChanged();
    } else if (selChanged) {
        if (!m_currentId)
            for (int id : ids) if (m_selection.contains(id)) { m_currentId = id; m_anchorId = id; break; }
        if (m_currentId) m_model.selectionChanged({m_currentId});
        emit selectionChanged();
    }
    refreshCounts();
    saveBrowsingSession();
}

void Backend::refreshCounts() {
    m_totalCount = m_catalog.isOpen() ? m_catalog.count() : 0;
    emit catalogChanged();
}

void Backend::setSortKey(const QString &k) { if (k == m_sortKey) return; m_sortKey = k; emit filterChanged(); refresh(); }
void Backend::setSortDescending(bool d) { if (d == m_sortDescending) return; m_sortDescending = d; emit filterChanged(); refresh(); }
void Backend::setFilterText(const QString &t) { if (t == m_filterText) return; m_filterText = t; emit filterChanged(); refresh(); }
void Backend::setFilterRating(int r) { r = qBound(0, r, 5); if (r == m_filterRating) return; m_filterRating = r; emit filterChanged(); refresh(); }
void Backend::setFilterFlag(const QString &f) { if (f == m_filterFlag) return; m_filterFlag = f; emit filterChanged(); refresh(); }
void Backend::setFilterLabel(const QString &l) { if (l == m_filterLabel) return; m_filterLabel = l; emit filterChanged(); refresh(); }
void Backend::setFilterExtra(const QVariantMap &e) {
    QVariantMap clean;
    for (const char *k : {"type", "edited", "gps", "camera"}) { const QString v = e.value(QLatin1String(k)).toString().trimmed(); if (!v.isEmpty()) clean[QLatin1String(k)] = v; }
    if (clean == m_filterExtra) return;
    m_filterExtra = clean;
    emit filterChanged();
    refresh();
}

bool Backend::filterActive() const {
    return !m_filterText.isEmpty() || m_filterRating > 0 || !m_filterFlag.isEmpty() || !m_filterLabel.isEmpty() || !m_filterExtra.isEmpty();
}

void Backend::setThumbEdge(int e) {
    e = qBound(128, e, 2048);
    if (e == m_thumbEdge) return;
    m_thumbEdge = e;
    m_model.setThumbEdge(e);
    emit thumbEdgeChanged();
}

// ── sources ─────────────────────────────────────────────────────────────

void Backend::setSource(const QString &kind, int id) {
    m_aiFocusId = 0;
    m_sourceKind = kind;
    // The Quick Collection is an album the app owns; resolve (or make) it.
    m_sourceId = kind == QLatin1String("quick") ? quickCollectionId() : id;
    if (kind == QLatin1String("all")) m_sourceTitle = tr("All Photographs");
    else if (kind == QLatin1String("quick")) m_sourceTitle = tr("Quick Collection");
    else if (kind == QLatin1String("previousImport")) m_sourceTitle = tr("Previous Import");
    else if (kind == QLatin1String("recentEdited")) m_sourceTitle = tr("Recently Edited");
    else if (kind == QLatin1String("recentAdded")) m_sourceTitle = tr("Recently Added");
    else if (kind == QLatin1String("rejected")) m_sourceTitle = tr("Rejected");
    else if (kind == QLatin1String("recentExported")) m_sourceTitle = tr("Recently Exported");
    else if (kind == QLatin1String("folder")) {
        m_sourceTitle = QString();
        for (const QVariant &r : m_catalog.folderTree())
            if (r.toMap().value(QStringLiteral("id")).toInt() == id)
                m_sourceTitle = r.toMap().value(QStringLiteral("name")).toString();
    } else if (kind == QLatin1String("album") || kind == QLatin1String("smart")) {
        for (const QVariant &r : m_catalog.albums(kind == QLatin1String("smart")))
            if (r.toMap().value(QStringLiteral("id")).toInt() == id)
                m_sourceTitle = r.toMap().value(QStringLiteral("name")).toString();
    } else if (kind == QLatin1String("keyword")) {
        m_sourceTitle = m_catalog.keywordPath(id).section(QLatin1Char('/'), -1);
    } else if (kind == QLatin1String("import")) {
        for (const QVariant &r : m_catalog.recentImports(50))
            if (r.toMap().value(QStringLiteral("id")).toInt() == id)
                m_sourceTitle = tr("Import %1").arg(r.toMap().value(QStringLiteral("date")).toString());
    } else m_sourceTitle = kind;
    emit sourceChanged();
    refresh();
}

QVariantList Backend::catalogSections() const { return sectionsOf(m_catalog); }
QVariantList Backend::sectionsOf(const Catalog &catalog) {
    auto row = [](const QString &kind, const QString &name, const QString &icon, int count, bool enabled = true) {
        QVariantMap m;
        m[QStringLiteral("kind")] = kind; m[QStringLiteral("name")] = name;
        m[QStringLiteral("icon")] = icon; m[QStringLiteral("count")] = count;
        m[QStringLiteral("enabled")] = enabled;
        return m;
    };
    QVariantList out;
    if (!catalog.isOpen()) return out;
    QVariantList b;
    out << row(QStringLiteral("all"), tr("All Photographs"), QStringLiteral("images"), catalog.count(QStringLiteral("flag<>-1")));
    int quick = 0;
    for (const QVariant &a : catalog.albums(false))
        if (a.toMap().value(QStringLiteral("name")).toString() == QLatin1String("__quick"))
            quick = a.toMap().value(QStringLiteral("count")).toInt();
    out << row(QStringLiteral("quick"), tr("Quick Collection"), QStringLiteral("plus"), quick);
    out << row(QStringLiteral("previousImport"), tr("Previous Import"), QStringLiteral("download"),
               catalog.count(Backend::whereFor(QStringLiteral("previousImport"), 0, {}, 0, {}, {}, b)));
    b.clear();
    out << row(QStringLiteral("recentEdited"), tr("Recently Edited"), QStringLiteral("clock"),
               catalog.count(QStringLiteral("edited=1 AND flag<>-1")));
    out << row(QStringLiteral("recentAdded"), tr("Recently Added"), QStringLiteral("clock"),
               catalog.count(Backend::whereFor(QStringLiteral("recentAdded"), 0, {}, 0, {}, {}, b)));
    b.clear();
    const int exported = catalog.count(Backend::whereFor(QStringLiteral("recentExported"), 0, {}, 0, {}, {}, b));
    if (exported) out << row(QStringLiteral("recentExported"), tr("Recently Exported"), QStringLiteral("upload"), exported);
    out << row(QStringLiteral("rejected"), tr("Rejected"), QStringLiteral("x"), catalog.count(QStringLiteral("flag=-1")));
    const int offline = catalog.count(QStringLiteral("folder_id IN (SELECT id FROM folders WHERE online=0)"));
    if (offline) out << row(QStringLiteral("offline"), tr("Offline"), QStringLiteral("unplug"), offline);
    return out;
}

int Backend::quickCollectionId() {
    for (const QVariant &a : m_catalog.albums(false))
        if (a.toMap().value(QStringLiteral("name")).toString() == QLatin1String("__quick"))
            return a.toMap().value(QStringLiteral("id")).toInt();
    return m_catalog.createAlbum(QStringLiteral("__quick"));
}

int Backend::createAlbum(const QString &name, int parentId) {
    const int id = m_catalog.createAlbum(name.trimmed(), QString(), QString(), parentId);
    if (id) { setStatus(tr("Created album \"%1\"").arg(name.trimmed())); emit catalogChanged(); }
    return id;
}

QVariantList Backend::albums() const { return albumsOf(m_catalog, m_thumbEdge); }
QVariantList Backend::albumsOf(const Catalog &catalog, int thumbEdge) {
    QVariantList out;
    for (const QVariant &v : catalog.albums(false)) {
        QVariantMap m = v.toMap();
        int cover = m.value(QStringLiteral("cover")).toInt();
        AssetRecord r = cover ? catalog.asset(cover) : AssetRecord();
        if (!r.id) {
            const QVector<int> first = catalog.albumOrder(m.value(QStringLiteral("id")).toInt());
            if (!first.isEmpty()) r = catalog.asset(first.first());
        }
        m[QStringLiteral("thumb")] = r.id ? Thumbnailer::sourceFor(r.path, r.mtime, thumbEdge, r.editRev, r.variant) : QString();
        out << m;
    }
    return out;
}

// Counting a large catalog for every row of the sidebar takes longer than the
// edit that asked for it, so it happens elsewhere and arrives when it is done.
void Backend::readSidebar() {
    if (m_sidebarReading) { m_sidebarAgain = true; return; }
    if (!m_catalog.isOpen()) {
        m_sidebar.clear(); m_sidebarPath.clear();
        QVariantMap none;
        for (const char *list : {"sections", "folders", "albums", "smart", "imports", "keywords"}) none.insert(QLatin1String(list), QVariantList());
        none.insert(QStringLiteral("devices"), devices());
        emit sidebarRead(none);
        return;
    }
    m_sidebarReading = true;
    m_sidebarPool.start([this, path = m_catalog.path(), edge = m_thumbEdge] {
        QVariantMap lists;
        {
            Catalog catalog(QStringLiteral("sidebar"));
            if (catalog.openForReading(path)) {
                lists[QStringLiteral("sections")] = sectionsOf(catalog);
                lists[QStringLiteral("folders")] = catalog.folderTree();
                lists[QStringLiteral("albums")] = albumsOf(catalog, edge);
                lists[QStringLiteral("smart")] = catalog.albums(true);
                lists[QStringLiteral("imports")] = catalog.recentImports();
                lists[QStringLiteral("keywords")] = catalog.keywordTree();
            }
        }
        lists[QStringLiteral("devices")] = devices();
        QMetaObject::invokeMethod(this, [this, path, lists] {
            m_sidebarReading = false;
            const bool again = std::exchange(m_sidebarAgain, false);
            if (path != m_catalog.path()) { readSidebar(); return; }
            // Only what is different: a list that is set again rebuilds its rows.
            QVariantMap changed;
            for (auto it = lists.cbegin(); it != lists.cend(); ++it)
                if (m_sidebarPath != path || m_sidebar.value(it.key()) != it.value()) changed.insert(it.key(), it.value());
            m_sidebar = lists; m_sidebarPath = path;
            if (!changed.isEmpty()) emit sidebarRead(changed);
            if (again) readSidebar();
        }, Qt::QueuedConnection);
    });
}

bool Backend::setAlbumCover(int albumId, int assetId) {
    if (!m_catalog.setAlbumCover(albumId, assetId)) return false;
    emit catalogChanged();
    setStatus(assetId ? tr("Album cover set") : tr("Album cover cleared"));
    return true;
}

bool Backend::moveInAlbum(int delta, int id) {
    if (m_sourceKind != QLatin1String("album") || !m_sourceId) return false;
    const int target = id ? id : m_currentId;
    if (!target || !m_catalog.moveInAlbum(m_sourceId, target, delta)) return false;
    if (m_sortKey != QLatin1String("custom")) { m_sortKey = QStringLiteral("custom"); m_sortDescending = false; emit filterChanged(); }
    refresh();
    return true;
}

bool Backend::moveInAlbumTo(int id, int row) {
    if (m_sourceKind != QLatin1String("album") || !m_sourceId || !id) return false;
    // The shown order is the album's when the sort is custom; a filter may
    // hide members, so the target is the album position of the photo shown at `row`.
    if (m_sortKey != QLatin1String("custom")) { m_sortKey = QStringLiteral("custom"); m_sortDescending = false; emit filterChanged(); refresh(); }
    const int at = m_model.idAt(qBound(0, row, qMax(0, m_model.rowCount() - 1)));
    const QVector<int> order = m_catalog.albumOrder(m_sourceId);
    const int index = at ? order.indexOf(at) : order.size() - 1;
    if (index < 0 || !m_catalog.moveInAlbumTo(m_sourceId, id, index)) return false;
    refresh();
    return true;
}

bool Backend::setAlbumParent(int id, int parentId) {
    if (!m_catalog.setAlbumParent(id, parentId)) { setStatus(tr("Could not move the album: %1").arg(m_catalog.lastError())); return false; }
    emit catalogChanged();
    return true;
}

void Backend::markExported(const QString &path, int variant) {
    const int id = m_catalog.idForPath(path, variant);
    if (!id) return;
    m_catalog.markExported(id);
    m_model.invalidate({id});
    refreshCounts();
}

QString Backend::labelName(const QString &colour) const {
    const QString n = m_labelNames.value(colour).toString().trimmed();
    if (!n.isEmpty()) return n;
    return colour.isEmpty() ? QString() : colour.left(1).toUpper() + colour.mid(1);
}

void Backend::setLabelName(const QString &colour, const QString &name) {
    if (colour.isEmpty()) return;
    const QString n = name.trimmed();
    if (n.isEmpty()) m_labelNames.remove(colour); else m_labelNames[colour] = n;
    QSettings().setValue(QStringLiteral("labels/names"), m_labelNames);
    emit labelNamesChanged();
}

void Backend::addSelectionToAlbum(int albumId) {
    if (!albumId) return;
    const QVector<int> ids = targets(0);
    if (!m_catalog.addToAlbum(albumId, ids)) setStatus(tr("Not added to the album: %1").arg(m_catalog.lastError()));
    else setStatus(tr("Added %1 to album").arg(ids.size()));
    emit catalogChanged();
    if (m_sourceKind == QLatin1String("album") && m_sourceId == albumId) refresh();
}

void Backend::addSelectionToQuickCollection() {
    const int id = quickCollectionId();
    const int n = targets(0).size();
    if (!m_catalog.addToAlbum(id, targets(0))) setStatus(tr("Not added to Quick Collection: %1").arg(m_catalog.lastError()));
    else setStatus(tr("Added %1 to Quick Collection").arg(n));
    emit catalogChanged();
    if (m_sourceKind == QLatin1String("quick")) refresh();
}

// ── import ──────────────────────────────────────────────────────────────

QVariantList Backend::outputTemplates() const { return QSettings().value("workflow/output").toList(); }
QVariantList Backend::metadataImportPresets() const { return QSettings().value("workflow/metadata").toList(); }

bool Backend::saveWorkflowPreset(const QString &kind, const QString &name, const QVariantMap &values) {
    const QString label = name.trimmed();
    if ((kind != "output" && kind != "metadata") || label.isEmpty() || label.size() > 80 || values.isEmpty()
        || QJsonDocument(QJsonObject::fromVariantMap(values)).toJson().size() > 65536) {
        setStatus(tr("Use a preset name of 1–80 characters and valid settings")); return false;
    }
    QSettings settings;
    const QString key = "workflow/" + kind;
    auto list = settings.value(key).toList();
    const QVariantMap row{{"name", label}, {"values", values}, {"version", 1}};
    bool replaced = false;
    for (auto &value : list) if (value.toMap().value("name").toString().compare(label, Qt::CaseInsensitive) == 0) { value = row; replaced = true; break; }
    if (!replaced) {
        if (list.size() >= 100) { setStatus(tr("Remove an unused preset before adding another")); return false; }
        list.append(row);
    }
    settings.setValue(key, list); settings.sync();
    if (settings.status() != QSettings::NoError) { setStatus(tr("Cannot save workflow presets")); return false; }
    emit workflowPresetsChanged();
    setStatus(tr("Saved %1").arg(label));
    return true;
}

bool Backend::deleteWorkflowPreset(const QString &kind, const QString &name) {
    if (kind != "output" && kind != "metadata") return false;
    QSettings settings;
    const QString key = "workflow/" + kind;
    auto list = settings.value(key).toList();
    const auto before = list.size();
    list.removeIf([&](const QVariant &value) { return value.toMap().value("name").toString() == name; });
    if (list.size() == before) return false;
    settings.setValue(key, list); settings.sync();
    if (settings.status() != QSettings::NoError) { setStatus(tr("Cannot remove the saved preset")); return false; }
    emit workflowPresetsChanged(); return true;
}

QVariantMap Backend::importOptions() const {
    QSettings s;
    ImportOptions o = ImportOptions::fromMap(s.value(QStringLiteral("import/options")).toMap());
    QVariantMap options = o.toMap();
    options["smartPreviews"] = s.value(QStringLiteral("import/smartPreviews"), false).toBool();
    options["autoTag"] = m_autoTagEnabled;
    return options;
}

QVariantMap Backend::importPreview(const QString &pathOrUrl) const {
    QString path = pathOrUrl;
    if (path.startsWith(QLatin1String("file:"))) path = QUrl(path).toLocalFile();
    QVariantMap out;
    const QFileInfo fi(path);
    out[QStringLiteral("folder")] = fi.absoluteFilePath();
    out[QStringLiteral("name")] = fi.fileName();
    const QStringList files = fi.isDir() ? Importer::scan(fi.absoluteFilePath()) : QStringList();
    qint64 bytes = 0;
    for (const QString &f : files) bytes += QFileInfo(f).size();
    out[QStringLiteral("count")] = files.size();
    out[QStringLiteral("bytes")] = bytes;
    out[QStringLiteral("size")] = Metadata::formatSize(double(bytes));
    return out;
}

void Backend::cancelImportPreview() {
    if (m_importPreviewCancel) m_importPreviewCancel->store(true);
}

int Backend::requestImportPreview(const QString &pathOrUrl, bool recursive) {
    cancelImportPreview();
    const int request = ++m_importPreviewRequest;
    const auto cancel = m_importPreviewCancel = std::make_shared<std::atomic<bool>>(false);
    const QString path = localPath(pathOrUrl), catalog = m_catalog.path();
    struct Result { QVariantMap preview; QString error; };
    const auto result = std::make_shared<Result>();
    auto *worker = QThread::create([path, catalog, recursive, cancel, result] {
        const QFileInfo folder(path);
        if (!folder.isDir() || !folder.isReadable() || !folder.isExecutable()) {
            result->error = tr("This source folder is unavailable. Reconnect the drive or choose another folder."); return;
        }
        QSet<QString> existing;
        const QString connection = QStringLiteral("import-preview-%1").arg(reinterpret_cast<quintptr>(QThread::currentThreadId()));
        {
            auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
            db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=5000")); db.setDatabaseName(catalog);
            if (!db.open()) result->error = tr("Cannot read the catalog for import review.");
            else {
                QSqlQuery query(db);
                if (!query.exec(QStringLiteral("SELECT path FROM assets"))) result->error = query.lastError().text();
                else while (!cancel->load() && query.next()) existing.insert(query.value(0).toString());
            }
        }
        QSqlDatabase::removeDatabase(connection);
        if (cancel->load() || !result->error.isEmpty()) return;
        const auto paths = Importer::scan(folder.absoluteFilePath(), recursive, cancel.get());
        const QString canonicalFolder = folder.canonicalFilePath();
        QVariantList files;
        qint64 bytes = 0;
        for (const auto &file : paths) {
            if (cancel->load()) return;
            const QFileInfo info(file);
            const qint64 mtime = info.lastModified().toSecsSinceEpoch();
            files << QVariantMap{{"path", file}, {"name", info.fileName()},
                {"relative", QDir(path).relativeFilePath(file)}, {"size", Metadata::formatSize(info.size())},
                {"type", info.suffix().toUpper()}, {"alreadyImported", existing.contains(info.absoluteFilePath())},
                {"unavailableReason", Importer::selectionError(canonicalFolder, file)},
                {"thumb", Thumbnailer::sourceFor(file, mtime, 320) + "&original=1"},
                {"preview", Thumbnailer::sourceFor(file, mtime, 1600) + "&original=1"}};
            bytes += info.size();
        }
        result->preview = {{"folder", folder.absoluteFilePath()}, {"name", folder.fileName()},
            {"count", files.size()}, {"bytes", bytes}, {"size", Metadata::formatSize(bytes)}, {"files", files}};
    });
    m_bgThreads.removeAll(nullptr);
    m_bgThreads.append(worker);
    connect(worker, &QThread::finished, this, [this, worker, request, cancel, result] {
        m_bgThreads.removeAll(worker);
        if (!cancel->load()) emit importPreviewReady(request, result->preview, result->error);
    });
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    worker->start();
    return request;
}

bool Backend::importFolderWith(const QString &pathOrUrl, const QVariantMap &options) {
    if (m_importer.running()) { setStatus(tr("An import is already running")); return false; }
    const ImportOptions o = ImportOptions::fromMap(options);
    if (o.selectedOnly && o.selectedFiles.isEmpty()) { setStatus(tr("Select at least one photo to import")); return false; }
    if (o.mode == QLatin1String("move") && !o.inPlace()) {
        const QString error = moveEngineError();
        if (!error.isEmpty()) { setStatus(error); return false; }
    }
    QSettings().setValue(QStringLiteral("import/options"), o.toMap());
    if (!o.inPlace()) {
        const QFileInfo d(o.destination);
        if (!d.isDir()) { setStatus(tr("Destination is not a folder: %1").arg(o.destination)); return false; }
        if (!d.isWritable()) { setStatus(tr("Destination is not writable: %1").arg(o.destination)); return false; }
    }
    if (!o.backup.isEmpty()) {
        const QFileInfo b(o.backup);
        if (!b.isDir()) { setStatus(tr("Second-copy folder is not a folder: %1").arg(o.backup)); return false; }
        if (!b.isWritable()) { setStatus(tr("Second-copy folder is not writable: %1").arg(o.backup)); return false; }
    }
    if(options.contains("autoTag")) setAutoTagEnabled(o.autoTag);
    m_importOptions = o;
    const bool smart = options.value("smartPreviews", false).toBool();
    QSettings().setValue(QStringLiteral("import/smartPreviews"), smart);
    importFolder(pathOrUrl);
    if (m_importer.running()) m_buildSmartAfterImport = smart;
    return m_importer.running();
}


// A card, a USB stick or drive: the kernel marks the disk removable, or it
// hangs off USB or an SD/MMC slot. A second internal drive is none of these
// and must never be ejected (powered off) after an import.
static bool hotplugBlockDevice(const QByteArray &device) {
    const QString name = QFileInfo(QFileInfo(QString::fromLocal8Bit(device)).canonicalFilePath()).fileName();
    if (name.isEmpty()) return false;
    const QString sys = QFileInfo(QStringLiteral("/sys/class/block/") + name).canonicalFilePath();
    if (!sys.startsWith(QLatin1String("/sys/devices/"))) return false;
    if (sys.contains(QLatin1String("/usb")) || name.startsWith(QLatin1String("mmcblk"))) return true;
    // A partition's own directory has no "removable"; its disk's does.
    for (QString dir = sys; dir.startsWith(QLatin1String("/sys/devices/")); dir = QFileInfo(dir).path()) {
        QFile flag(dir + QStringLiteral("/removable"));
        if (flag.open(QIODevice::ReadOnly)) return flag.readAll().trimmed() == "1";
    }
    return false;
}

bool Backend::isRemovableSource(const QString &pathOrUrl) const {
    const QStorageInfo here(localPath(pathOrUrl));
    if (!here.isValid() || !here.isReady()) return false;
    const QString home = QStorageInfo(QDir::homePath()).rootPath();
    return here.rootPath() != QStorageInfo::root().rootPath() && here.rootPath() != home && !here.device().isEmpty()
           && here.device().startsWith("/dev/") && hotplugBlockDevice(here.device());
}

// The whole disk a block device belongs to, so a card reader lets go of the
// card: /dev/sdb1 → /dev/sdb, /dev/mmcblk0p1 → /dev/mmcblk0, and an
// unpartitioned card (/dev/mmcblk0, /dev/sdb) is its own disk. Asked of
// sysfs, where a partition is a directory inside its disk's.
static QString wholeDiskOf(const QString &dev) {
    const QString name = QFileInfo(dev).fileName();
    const QString sys = QStringLiteral("/sys/class/block/") + name;
    if (!QFileInfo::exists(sys + QStringLiteral("/partition"))) return dev;
    const QString parent = QFileInfo(QFileInfo(sys).canonicalFilePath()).absolutePath();
    const QString disk = QFileInfo(parent).fileName();
    return disk.isEmpty() ? dev : QStringLiteral("/dev/") + disk;
}

// Unmounts and powers off the volume holding `pathOrUrl`. What can be known
// at once (not removable, no udisksctl) comes back as the error; the rest
// runs without holding the window and ends in the status line.
QString Backend::ejectVolumeOf(const QString &pathOrUrl) {
    if (!isRemovableSource(pathOrUrl)) return tr("not a removable volume");
    const QStorageInfo here(localPath(pathOrUrl));
    const QString dev = QString::fromLocal8Bit(here.device());
    const QString tool = QStandardPaths::findExecutable(QStringLiteral("udisksctl"));
    if (tool.isEmpty()) return tr("udisksctl is not installed");
    const QString disk = wholeDiskOf(dev);
    // What the status said before (an import's summary) stays in front.
    const QString before = std::exchange(m_ejectNote, QString());
    const auto say = [this, before](const QString &m) { setStatus(before.isEmpty() ? m : before + QStringLiteral(" — ") + m); };
    auto *unmount = new QProcess(this);
    connect(unmount, &QProcess::finished, this, [say, unmount, tool, dev, disk, this](int code, QProcess::ExitStatus status) {
        unmount->deleteLater();
        if (status != QProcess::NormalExit || code != 0) {
            const QString why = QString::fromLocal8Bit(unmount->readAllStandardError()).trimmed();
            say(tr("Could not eject %1: %2").arg(dev, why.isEmpty() ? tr("unmount failed") : why));
            return;
        }
        auto *off = new QProcess(this);
        connect(off, &QProcess::finished, this, [say, off, dev, disk](int c, QProcess::ExitStatus st) {
            off->deleteLater();
            say(st == QProcess::NormalExit && c == 0 ? tr("Ejected %1").arg(disk) : tr("Unmounted %1; it can be removed").arg(dev));
        });
        connect(off, &QProcess::errorOccurred, this, [say, off, dev](QProcess::ProcessError e) {
            if (e == QProcess::FailedToStart) { off->deleteLater(); say(tr("Unmounted %1; it can be removed").arg(dev)); }
        });
        off->start(tool, {QStringLiteral("power-off"), QStringLiteral("-b"), disk, QStringLiteral("--no-user-interaction")});
    });
    connect(unmount, &QProcess::errorOccurred, this, [say, unmount, dev](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) { unmount->deleteLater(); say(tr("Could not eject %1: udisksctl did not start").arg(dev)); }
    });
    unmount->start(tool, {QStringLiteral("unmount"), QStringLiteral("-b"), dev, QStringLiteral("--no-user-interaction")});
    say(tr("Ejecting %1…").arg(dev));
    return QString();
}

// What the desktop hands over ("omaraw %f"): a folder imports in place, as
// before; a photo is brought in on its own (never its whole folder) and
// shown in Develop.
void Backend::openFromCommandLine(const QString &pathOrUrl) {
    const QString path = localPath(pathOrUrl);
    const QFileInfo fi(path);
    if (fi.isDir()) { importFolder(path); return; }
    if (!m_catalog.isOpen()) { setStatus(tr("No catalog open")); return; }
    if (!fi.isFile()) { setStatus(tr("%1 does not exist").arg(path)); return; }
    if (!Metadata::imageExtensions().contains(fi.suffix().toLower())) { setStatus(tr("OmaRAW cannot open %1").arg(fi.fileName())); return; }
    int id = m_catalog.idForPath(fi.absoluteFilePath());
    if (!id) {
        const int importId = m_catalog.beginImport(fi.absoluteFilePath());
        Metadata::Sidecar sc;
        id = Importer::importFile(m_catalog, fi.absoluteFilePath(), importId, &sc);
        m_catalog.finishImport(importId, id ? 1 : 0);
        if (!id) { setStatus(tr("Could not add %1 to the catalog: %2").arg(fi.fileName(), m_catalog.lastError())); return; }
        if (QSettings().value(QStringLiteral("develop/autoFirstEdit"), true).toBool()) m_catalog.setAutoPending({id});
        if (m_autoTagEnabled) {
            if(m_catalog.queueAutoTags({id})) { m_autoTagTimer.start(0); emit autoTagsChanged(); }
            else setStatus(tr("Photo added; could not queue subject tags: %1").arg(m_catalog.lastError()));
        }
        if (sc.hasEdit || (sc.hasCameraRaw && !sc.cameraRawOurs))
            applyEditsFromSidecars({{id, fi.absoluteFilePath(), sc.file, sc.hasEdit, Metadata::isRawExtension(fi.suffix().toLower()), sc.packet}});
        m_catalog.rescanFolders();
        emit catalogChanged(); emit foldersChanged();
    }
    setSource(QStringLiteral("all"));
    // An explicit desktop/open-file request takes precedence over a restored
    // filter or collapsed stack that would hide the requested photo.
    if (m_model.rowOf(id) < 0) {
        m_filterText.clear(); m_filterRating = 0; m_filterFlag.clear(); m_filterLabel.clear(); m_filterExtra.clear();
        const int stack = m_catalog.asset(id).stackId;
        if (stack) m_expandedStacks.insert(stack);
        emit filterChanged();
    }
    refresh();
    select(id);
    emit developRequested();
}

void Backend::importFolder(const QString &pathOrUrl) {
    ImportOptions options = m_importOptions;
    options.autoTag = m_autoTagEnabled;
    options.autoFirstEdit = QSettings().value(QStringLiteral("develop/autoFirstEdit"), true).toBool();
    m_importOptions = ImportOptions();   // consume options even if validation fails
    if (!m_catalog.isOpen()) { setStatus(tr("No catalog open")); return; }
    QString path = pathOrUrl;
    if (path.startsWith(QLatin1String("file:"))) path = QUrl(path).toLocalFile();
    const QFileInfo fi(path);
    if (!fi.isDir()) { setStatus(tr("Not a folder: %1").arg(path)); return; }
    if (m_importer.running()) { setStatus(tr("An import is already running")); return; }
    if (options.mode == QLatin1String("move") && !options.inPlace()) {
        const QString error = moveEngineError();
        if (!error.isEmpty()) { setStatus(error); return; }
    }
    m_importProgress = 0;
    m_importStatus = tr("Scanning %1…").arg(fi.fileName());
    setStatus(m_importStatus);
    m_importSource = fi.absoluteFilePath();
    ++m_importSerial;
    m_importMoveErrors.clear();
    m_lastImportError.clear();
    m_buildSmartAfterImport = false;
    m_runningImportOptions = options;   // read again when it finishes
    m_importer.start(m_catalog.path(), fi.absoluteFilePath(), options);
    emit importChanged();
}

// ── selection ───────────────────────────────────────────────────────────

void Backend::selectionSetChanged(const QSet<int> &before) {
    QVector<int> changed;
    for (int id : before) if (!m_selection.contains(id)) changed << id;
    for (int id : m_selection) if (!before.contains(id)) changed << id;
    m_model.selectionChanged(changed);
    emit selectionChanged();
}

void Backend::select(int id, int mode) {
    if (!id) return;
    if (id != m_aiFocusId) m_aiFocusId = 0;
    const QSet<int> before = m_selection;
    const int prevCurrent = m_currentId;
    if (mode == 1) {
        if (m_selection.contains(id)) m_selection.remove(id); else m_selection.insert(id);
        m_currentId = m_selection.contains(id) ? id : (m_selection.isEmpty() ? 0 : m_currentId);
        m_anchorId = id;
    } else if (mode == 2 && m_anchorId) {
        const int a = m_model.rowOf(m_anchorId), b = m_model.rowOf(id);
        if (a >= 0 && b >= 0) {
            m_selection.clear();
            for (int r = qMin(a, b); r <= qMax(a, b); ++r) m_selection.insert(m_model.idAt(r));
        } else m_selection.insert(id);
        m_currentId = id;
    } else {
        m_selection.clear();
        m_selection.insert(id);
        m_currentId = id;
        m_anchorId = id;
    }
    if (prevCurrent != m_currentId) {
        m_model.selectionChanged({prevCurrent, m_currentId});
    }
    selectionSetChanged(before);
}

void Backend::selectAll() {
    const QSet<int> before = m_selection;
    for (int id : m_model.ids()) m_selection.insert(id);
    selectionSetChanged(before);
}

void Backend::clearSelection() {
    const QSet<int> before = m_selection;
    m_selection.clear();
    const int prev = m_currentId;
    m_currentId = 0;
    if (prev) m_model.selectionChanged({prev});
    selectionSetChanged(before);
}

void Backend::step(int delta) {
    if (m_model.rowCount() == 0) return;
    int row = m_model.rowOf(m_currentId);
    row = row < 0 ? 0 : qBound(0, row + delta, m_model.rowCount() - 1);
    select(m_model.idAt(row), 0);
}

void Backend::extendSelection(int delta) {
    if (m_model.rowCount() == 0) return;
    const int row = m_model.rowOf(m_currentId);
    if (row < 0 || !m_anchorId) { step(delta); return; }
    select(m_model.idAt(qBound(0, row + delta, m_model.rowCount() - 1)), 2);
}

QVariantList Backend::selectedIds() const {
    QVariantList out;
    for (int id : m_model.ids()) if (m_selection.contains(id)) out << id;
    return out;
}

int Backend::comparePartner() const {
    if (!m_currentId) return 0;
    for (int id : m_model.ids()) if (id != m_currentId && m_selection.contains(id)) return id;
    const int row = m_model.rowOf(m_currentId);
    if (row >= 0 && row + 1 < m_model.rowCount()) return m_model.idAt(row + 1);
    if (row > 0) return m_model.idAt(row - 1);
    return 0;
}

void Backend::setCurrent(int id) {
    if (!id || id == m_currentId) return;
    const int prev = m_currentId;
    m_currentId = id;
    m_selection.insert(id);
    m_model.selectionChanged({prev, id});
    emit selectionChanged();
}

QStringList Backend::selectedPaths() const {
    QStringList out;
    for (int id : m_model.ids()) if (m_selection.contains(id)) out << m_catalog.asset(id).path;
    if (out.isEmpty() && m_currentId) out << m_catalog.asset(m_currentId).path;
    return out;
}

QStringList Backend::shownPaths() const {
    QStringList out;
    for (int id : m_model.ids()) out << m_catalog.asset(id).path;
    return out;
}

QVector<int> Backend::targets(int id) const {
    if (id) return {id};
    QVector<int> v;
    for (int s : m_selection) v << s;
    if (v.isEmpty() && m_currentId) v << m_currentId;
    return v;
}

// ── culling ─────────────────────────────────────────────────────────────

void Backend::refreshAfterCull(int id, const QString &field) {
    const int previous = m_currentId;
    // What is listed, and in what order, only depends on the field when it is
    // sorted or filtered by it.
    if (m_browseOrder.contains(field) || m_browseWhere.contains(field)) refresh(true);
    else refreshCounts();
    // Filtering already advanced off a photo that left the view.
    if (m_currentId == previous) advanceAfterCull(id);
}

void Backend::setRating(int rating, int id) {
    const QVector<int> t = targets(id);
    if (t.isEmpty()) return;
    if (!m_catalog.setRating(t, rating)) { setStatus(tr("The rating was not saved: %1").arg(m_catalog.lastError())); return; }
    syncSidecars(t);
    m_model.invalidate(t);
    emit selectionChanged();
    setStatus(rating ? tr("%1 star%2").arg(rating).arg(rating == 1 ? "" : "s") : tr("Unrated"));
    refreshAfterCull(id, QStringLiteral("rating"));
}

void Backend::setFlag(int flag, int id) {
    const QVector<int> t = targets(id);
    if (t.isEmpty()) return;
    if (!m_catalog.setFlag(t, flag)) { setStatus(tr("The flag was not saved: %1").arg(m_catalog.lastError())); return; }
    m_model.invalidate(t);
    emit selectionChanged();
    setStatus(flag > 0 ? tr("Picked") : flag < 0 ? tr("Rejected") : tr("Unflagged"));
    refreshAfterCull(id, QStringLiteral("flag"));
}

void Backend::toggleFlag(int flag, int id) {
    const QVector<int> t = targets(id);
    if (t.isEmpty()) return;
    const AssetRecord r = m_catalog.asset(t.first());
    setFlag(r.flag == flag ? 0 : flag, id);
}

void Backend::setLabel(const QString &label, int id) {
    const QVector<int> t = targets(id);
    if (t.isEmpty()) return;
    if (!m_catalog.setLabel(t, label)) { setStatus(tr("The label was not saved: %1").arg(m_catalog.lastError())); return; }
    syncSidecars(t);
    m_model.invalidate(t);
    emit selectionChanged();
    refreshAfterCull(id, QStringLiteral("label"));
}

void Backend::toggleLabel(const QString &label, int id) {
    const QVector<int> t = targets(id);
    if (t.isEmpty()) return;
    const AssetRecord r = m_catalog.asset(t.first());
    setLabel(r.label == label ? QString() : label, id);
}

void Backend::noteRecentKeyword(const QString &keyword) {
    const QString k = Catalog::normalizeKeyword(keyword);
    if (k.isEmpty()) return;
    m_recentKeywords.removeAll(k);
    m_recentKeywords.prepend(k);
    while (m_recentKeywords.size() > 12) m_recentKeywords.removeLast();
    QSettings().setValue(QStringLiteral("library/recentKeywords"), m_recentKeywords);
    emit recentKeywordsChanged();
}

void Backend::addKeyword(const QString &keyword) {
    const QVector<int> t = targets(0);
    if (t.isEmpty() || Catalog::normalizeKeyword(keyword).isEmpty()) return;
    if (!m_catalog.addKeyword(t, keyword)) { setStatus(tr("The keyword was not saved: %1").arg(m_catalog.lastError())); return; }
    noteRecentKeyword(keyword);
    syncSidecars(t);
    emit selectionChanged();
    emit catalogChanged();   // the keyword tree in the sidebar follows
}

bool Backend::setKeywordSynonyms(int id, const QString &commaList) {
    if (!m_catalog.setKeywordSynonyms(id, commaList.split(QLatin1Char(','), Qt::SkipEmptyParts))) return false;
    emit catalogChanged();
    setStatus(tr("Synonyms saved for %1").arg(m_catalog.keywordPath(id).section(QLatin1Char('/'), -1)));
    return true;
}

bool Backend::deleteKeyword(int id) {
    // The shown source goes with it when it is this keyword or one under it.
    bool shown = false;
    if (m_sourceKind == QLatin1String("keyword")) {
        const QString gone = m_catalog.keywordPath(id), cur = m_catalog.keywordPath(m_sourceId);
        shown = m_sourceId == id || cur.startsWith(gone + QLatin1Char('/'));
    }
    if (!m_catalog.deleteKeyword(id)) return false;
    if (shown) setSource(QStringLiteral("all"));
    emit selectionChanged();
    emit catalogChanged();
    return true;
}

void Backend::removeKeyword(const QString &keyword) {
    const QVector<int> t = targets(0);
    if (t.isEmpty()) return;
    if (!m_catalog.removeKeyword(t, keyword)) { setStatus(tr("The keyword was not removed: %1").arg(m_catalog.lastError())); return; }
    syncSidecars(t);
    emit selectionChanged();
    emit catalogChanged();
}

QStringList Backend::currentKeywords() const {
    return m_currentId ? m_catalog.keywordsFor(m_currentId) : QStringList();
}

void Backend::removeSelectionFromCatalog() {
    const QVector<int> t = targets(0);
    if (t.isEmpty()) return;
    if (!m_catalog.removeAssets(t)) { setStatus(tr("Nothing was removed from the catalog: %1").arg(m_catalog.lastError())); return; }
    m_selection.clear();
    m_currentId = 0;
    setStatus(tr("Removed %1 from the catalog (files untouched)").arg(t.size()));
    refresh();
    emit selectionChanged();
}

int Backend::moveSelectionToTrash() {
    if (m_offThread) { setStatus(tr("Wait for the current file job to finish first")); return 0; }
    // Masters only: variants share the file and go with it.
    QSet<QString> paths; QVector<int> ids;
    for (int id : targets(0)) { const AssetRecord r = m_catalog.asset(id); if (r.id && !paths.contains(r.path)) { paths.insert(r.path); ids << id; } }
    int moved = 0; QString firstError;
    QVector<int> gone;
    for (int id : ids) {
        const AssetRecord r = m_catalog.asset(id);
        if (!QFile::exists(r.path)) {
            if (firstError.isEmpty()) firstError = tr("%1 is offline; remove it from the catalog instead").arg(r.filename);
            continue;
        }
        if (!QFile::moveToTrash(r.path)) { if (firstError.isEmpty()) firstError = tr("could not move %1 to the trash").arg(r.filename); continue; }
        for (const QString &sc : Metadata::sidecarNames(r.path)) if (QFile::exists(sc)) QFile::moveToTrash(sc);
        ++moved;
        for (int vid : m_catalog.assetIdsForPath(r.path)) { gone << vid; if (m_engine) m_engine->removeImage(r.path, m_catalog.asset(vid).variant); }
    }
    // The files are in the trash already; should the catalog refuse (busy
    // with an import), try once more before saying so plainly.
    if (!gone.isEmpty() && !m_catalog.removeAssets(gone)) {
        QThread::msleep(500);
        if (!m_catalog.removeAssets(gone) && firstError.isEmpty())
            firstError = tr("the catalog could not be updated (%1); the trashed photos show as offline until removed from the catalog").arg(m_catalog.lastError());
    }
    m_selection.clear();
    m_currentId = 0;
    refresh();
    emit catalogChanged();
    emit selectionChanged();
    setStatus(firstError.isEmpty() ? tr("Moved %1 photo%2 to the trash").arg(moved).arg(moved == 1 ? "" : "s")
                                   : tr("Moved %1 to the trash; %2").arg(moved).arg(firstError));
    return moved;
}

void Backend::reviewSidecar(int id) {
    const AssetRecord r = m_catalog.asset(id);
    if (!r.id) return;
    const QVariantMap review = sidecarReview(id);
    if (!review.value(QStringLiteral("present")).toBool()) return;
    const qint64 mtime = sidecarMtime(r.path);
    // Touched outside but saying nothing new: that version is the one we know.
    if (mtime != r.sidecarSeen && review.value(QStringLiteral("differs")).toStringList().isEmpty()) { m_catalog.setSidecarSeen({id}, mtime); m_model.invalidate({id}); }
}

