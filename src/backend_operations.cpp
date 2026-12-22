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


// ── rename and move on disk ─────────────────────────────────────────────

QString Backend::moveEngineError() const {
    if (!QFileInfo::exists(CatalogBackup::engineLibrary(m_catalog.path())) || (m_engine && m_engine->ready())) return {};
    return tr("The Develop engine is unavailable or still starting. Wait for it to be ready before moving photos with existing Develop data.");
}

QString Backend::moveFile(int id, const QString &newPath) {
    const AssetRecord r = m_catalog.asset(id);
    if (!r.id) return tr("no such photo");
    const QString from = r.path, to = QDir::cleanPath(newPath);
    if (from == to) return QString();
    const QString engineError = moveEngineError();
    if (!engineError.isEmpty()) return engineError;
    if (!QFile::exists(from)) return tr("%1 is offline").arg(r.filename);
    const QFileInfo toInfo(to);
    if (toInfo.exists() || toInfo.isSymLink()) return tr("%1 already exists").arg(to);
    if (!QDir(QFileInfo(to).absolutePath()).exists()) return tr("%1 does not exist").arg(QFileInfo(to).absolutePath());
    if (m_catalog.assetExists(to)) return tr("%1 is already in the catalog").arg(to);
    const QStringList sourceSidecars = Metadata::sidecarNames(from);
    for (const QString &path : Metadata::sidecarNames(to)) {
        const QFileInfo existing(path);
        if ((existing.exists() || existing.isSymLink()) && !sourceSidecars.contains(path))
            return tr("sidecar %1 already exists").arg(path);
    }
    const auto sidecars = Metadata::sidecarsFollowing(from, to);
    const int op = m_catalog.journalMove(from, to);
    if (!op) return tr("could not journal the move: %1").arg(m_catalog.lastError());
    if (!QFile::rename(from, to)) { m_catalog.journalDone(op); return tr("could not rename %1").arg(r.filename); }
    QVector<QPair<QString, QString>> copiedSidecars;
    for (const auto &sc : sidecars) {
        if (sc.first == sc.second) continue;
        // Keep source metadata until both the photo and its catalog row have
        // moved, so rollback never depends on reverse sidecar renames.
        if (QFile::copy(sc.first, sc.second)) { copiedSidecars.append(sc); continue; }
        const bool restored = QFile::rename(to, from);
        if (restored) {
            for (const auto &copy : copiedSidecars) QFile::remove(copy.second);
            m_catalog.journalDone(op);
        }
        return restored ? tr("could not copy sidecar %1; the original photo and sidecars were left in place").arg(sc.first)
            : tr("could not copy sidecar %1; the photo is at %2 and the original sidecars remain at %3").arg(sc.first, to, QFileInfo(from).absolutePath());
    }
    if (!m_catalog.movePath(from, to)) {
        // Put the file back rather than leave the catalog pointing nowhere.
        const bool restored = QFile::rename(to, from);
        if (restored) for (const auto &sc : copiedSidecars) QFile::remove(sc.second);
        // Only close the journal once the disk and the catalog agree again.
        // If the file could not come back it is at `to` while the catalog
        // still says `from`, which is exactly the disagreement replayMoves()
        // settles at the next open — so the row has to stay pending.
        if (restored) m_catalog.journalDone(op);
        return restored ? tr("could not update the catalog: %1").arg(m_catalog.lastError())
                        : tr("could not update the catalog, and %1 could not be put back; it is now at %2 and will be settled when the catalog is next opened").arg(r.filename, to);
    }
    m_catalog.journalDone(op);
    for (const auto &sc : copiedSidecars) QFile::remove(sc.first);
    followMovedFile(from, to);
    return QString();
}

void Backend::followMovedFile(const QString &from, const QString &to) {
    // Thumbnails are keyed by path: carry every variant's over so edits keep their previews.
    const QString cache = Thumbnailer::defaultCacheDir();
    for (int vid : m_catalog.assetIdsForPath(to)) {
        const AssetRecord v = m_catalog.asset(vid);
        // The grid's size and the full edited render; every other size is made again from the latter.
        for (const int edge : {m_thumbEdge, 0})
            Thumbnailer::moveEntry(cache, from, to, v.mtime, edge, v.variant);
    }
    const QString error = moveEngineError();
    if (!error.isEmpty() || !m_engine) finishMovedFile(from, to, error);
    else m_engine->moveImage(from, to);
}

void Backend::finishMovedFile(const QString &from, const QString &to, const QString &error) {
    const auto pending = m_importMoves.find({from, to});
    const bool thisImport = pending != m_importMoves.end() && pending.value() == m_importSerial;
    if (pending != m_importMoves.end()) m_importMoves.erase(pending);
    if (error.isEmpty()) return;
    // Engine history is keyed by image ID and retained on a failed move;
    // some variants may already have followed. Do not pretend that an
    // asynchronous filesystem rollback could atomically repair this.
    const QString message = tr("The photo is at %1, but Develop data could not be fully relinked from %2: %3. "
                               "Edits remain in the engine database; resolve the storage error before editing this photo.").arg(to, from, error);
    if (thisImport) {
        m_importMoveErrors << message;
        if (!m_lastImportError.isEmpty()) m_lastImportError += QLatin1Char('\n');
        m_lastImportError += message;
    }
    setStatus(message);
}

QString Backend::renamePhoto(int id, const QString &newName) {
    const AssetRecord r = m_catalog.asset(id ? id : m_currentId);
    if (!r.id) return tr("no such photo");
    QString name = newName.trimmed();
    if (name.isEmpty() || name.contains(QLatin1Char('/'))) return tr("not a file name");
    if (QFileInfo(name).suffix().isEmpty() && !QFileInfo(r.filename).suffix().isEmpty()) name += QLatin1Char('.') + QFileInfo(r.filename).suffix();
    const QString err = moveFile(r.id, QFileInfo(r.path).absolutePath() + QLatin1Char('/') + name);
    if (!err.isEmpty()) { setStatus(tr("Could not rename: %1").arg(err)); return err; }
    m_model.invalidateAll();
    refresh();
    emit catalogChanged(); emit foldersChanged(); emit selectionChanged();
    setStatus(tr("Renamed %1 → %2").arg(r.filename, name));
    return QString();
}

QString Backend::moveSelectionTo(const QString &folderOrUrl) {
    QString folder = folderOrUrl;
    if (folder.startsWith(QLatin1String("file:"))) folder = QUrl(folder).toLocalFile();
    folder = QDir::cleanPath(folder);
    if (!QDir(folder).exists()) { setStatus(tr("%1 does not exist").arg(folder)); return tr("%1 does not exist").arg(folder); }
    // Masters only: a variant shares its master's file and follows it.
    QSet<QString> paths;
    QVector<int> ids;
    for (int id : targets(0)) { const AssetRecord r = m_catalog.asset(id); if (r.id && !paths.contains(r.path)) { paths.insert(r.path); ids << m_catalog.idForPath(r.path, 0); } }
    int moved = 0; QString first;
    for (int id : ids) {
        if (!id) continue;
        const AssetRecord r = m_catalog.asset(id);
        const QString err = moveFile(id, folder + QLatin1Char('/') + r.filename);
        if (err.isEmpty()) ++moved; else if (first.isEmpty()) first = err;
    }
    m_catalog.rescanFolders();
    m_model.invalidateAll();
    refresh();
    emit catalogChanged(); emit foldersChanged(); emit selectionChanged();
    setStatus(first.isEmpty() ? tr("Moved %1 photos to %2").arg(moved).arg(folder) : tr("Moved %1 photos to %2; %3").arg(moved).arg(folder, first));
    return first;
}

// ── inspector ───────────────────────────────────────────────────────────

QVariantMap Backend::info(int id) const {
    QVariantMap m;
    if (!id) return m;
    const AssetRecord r = m_catalog.asset(id);
    if (!r.id) return m;
    m[QStringLiteral("id")] = r.id;
    m[QStringLiteral("filename")] = r.filename;
    m[QStringLiteral("path")] = r.path;
    m[QStringLiteral("folder")] = QFileInfo(r.path).absolutePath();
    m[QStringLiteral("format")] = r.format;
    m[QStringLiteral("isRaw")] = r.isRaw;
    m[QStringLiteral("size")] = Metadata::formatSize(r.size);
    m[QStringLiteral("captured")] = Metadata::formatCaptured(r.capturedAt, true);
    m[QStringLiteral("capturedIso")] = r.capturedAt;
    m[QStringLiteral("dimensions")] = r.width ? QStringLiteral("%1 × %2").arg(r.width).arg(r.height) : QString();
    m[QStringLiteral("megapixels")] = r.width ? QStringLiteral("%1 MP").arg(r.width * qint64(r.height) / 1e6, 0, 'f', 1) : QString();
    m[QStringLiteral("bitDepth")] = r.bitDepth ? QStringLiteral("%1 bit").arg(r.bitDepth) : QString();
    m[QStringLiteral("iso")] = Metadata::formatIso(r.iso);
    m[QStringLiteral("exposure")] = Metadata::formatExposure(r);
    m[QStringLiteral("shutter")] = Metadata::formatShutter(r.shutter);
    m[QStringLiteral("aperture")] = Metadata::formatAperture(r.aperture);
    m[QStringLiteral("focal")] = Metadata::formatFocal(r.focalLength);
    m[QStringLiteral("make")] = r.make;
    m[QStringLiteral("model")] = r.model;
    m[QStringLiteral("camera")] = (r.make + QLatin1Char(' ') + r.model).trimmed();
    m[QStringLiteral("lens")] = r.lens;
    m[QStringLiteral("rating")] = r.rating;
    m[QStringLiteral("flag")] = r.flag;
    m[QStringLiteral("label")] = r.label;
    m[QStringLiteral("hasGps")] = r.hasGps;
    m[QStringLiteral("gpsLatitude")] = r.gpsLat;
    m[QStringLiteral("gpsLongitude")] = r.gpsLon;
    m[QStringLiteral("latitude")] = r.hasGps ? QStringLiteral("%1° %2").arg(qAbs(r.gpsLat), 0, 'f', 4).arg(r.gpsLat >= 0 ? "N" : "S") : QString();
    m[QStringLiteral("longitude")] = r.hasGps ? QStringLiteral("%1° %2").arg(qAbs(r.gpsLon), 0, 'f', 4).arg(r.gpsLon >= 0 ? "E" : "W") : QString();
    m[QStringLiteral("copyright")] = r.copyright;
    m[QStringLiteral("creator")] = r.creator;
    m[QStringLiteral("title")] = r.title;
    m[QStringLiteral("caption")] = r.caption;
    m[QStringLiteral("offline")] = !QFile::exists(r.path);
    const QVariantMap workingCopy = m_engine ? m_engine->offlineInfo(r.path) : QVariantMap();
    m[QStringLiteral("offlineCopy")] = workingCopy.value("available", false);
    m[QStringLiteral("offlineCopyStored")] = workingCopy.value("stored", false);
    m[QStringLiteral("offlineCopyBytes")] = workingCopy.value("bytes");
    const QVariantMap smart = m_engine ? m_engine->smartPreviewInfo(r.path) : QVariantMap();
    m[QStringLiteral("smartPreview")] = smart.value("available", false);
    m[QStringLiteral("smartPreviewStored")] = smart.value("stored", false);
    m[QStringLiteral("smartPreviewBytes")] = smart.value("bytes");
    m[QStringLiteral("smartPreviewWidth")] = smart.value("width");
    m[QStringLiteral("smartPreviewHeight")] = smart.value("height");
    {
        const QVariantMap review = sidecarReview(id);
        const bool changed = review.value(QStringLiteral("changed")).toBool();
        m[QStringLiteral("sidecar")] = !review.value(QStringLiteral("present")).toBool() ? tr("No sidecar") : changed ? tr("Changed outside OmaRAW") : tr("XMP sidecar present");
        m[QStringLiteral("sidecarChanged")] = changed;
        m[QStringLiteral("sidecarReview")] = review;
    }
    m[QStringLiteral("keywords")] = m_catalog.keywordsFor(id);
    m[QStringLiteral("autoTags")] = m_catalog.autoTags(id);
    m[QStringLiteral("autoTagScan")] = m_catalog.autoTagScanStatus(id);
    m[QStringLiteral("edited")] = r.edited;
    m[QStringLiteral("thumb")] = Thumbnailer::sourceFor(r.path, r.mtime, 1024, r.editRev, r.variant);
    m[QStringLiteral("variant")] = r.variant;
    m[QStringLiteral("variantOf")] = r.variantOf;
    m[QStringLiteral("variantName")] = r.variantName;
    m[QStringLiteral("variantLabel")] = variantLabel(r);
    m[QStringLiteral("variantCount")] = m_catalog.variantsOf(r.variantOf ? r.variantOf : r.id).size();
    m[QStringLiteral("stackId")] = r.stackId;
    m[QStringLiteral("stackPos")] = r.stackPos;
    m[QStringLiteral("stackCount")] = r.stackId ? r.stackCount : 0;
    return m;
}

QString Backend::thumbSource(int id, int edge) const {
    const AssetRecord r = m_catalog.asset(id);
    return r.id ? Thumbnailer::sourceFor(r.path, r.mtime, edge, r.editRev, r.variant) : QString();
}

QVariantList Backend::histogramOf(const QImage &src) {
    QVariantList out;
    if (src.isNull()) return out;
    const QImage img = src.convertToFormat(QImage::Format_RGB32);
    QVector<int> r(64, 0), g(64, 0), b(64, 0);
    for (int y = 0; y < img.height(); ++y) {
        const QRgb *line = reinterpret_cast<const QRgb *>(img.constScanLine(y));
        for (int x = 0; x < img.width(); ++x) {
            ++r[qRed(line[x]) >> 2]; ++g[qGreen(line[x]) >> 2]; ++b[qBlue(line[x]) >> 2];
        }
    }
    QVariantList rl, gl, bl;
    for (int i = 0; i < 64; ++i) { rl << r[i]; gl << g[i]; bl << b[i]; }
    out << QVariant(rl) << QVariant(gl) << QVariant(bl);
    return out;
}

QVariantList Backend::histogram(int id) const {
    const AssetRecord r = m_catalog.asset(id);
    if (!r.id) return QVariantList();
    // The 512 px grid thumbnail is what the browser already built; use it
    // when it is on disk, otherwise a small fresh preview.
    QImage img = Thumbnailer::cached(Thumbnailer::defaultCacheDir(), r.path, r.mtime, m_thumbEdge, r.variant);
    if (img.isNull()) img = Metadata::preview(r.path, 256);
    return histogramOf(img);
}

void Backend::revealInFileManager(int id) const {
    const AssetRecord r = m_catalog.asset(id);
    if (r.id) QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(r.path).absolutePath()));
}

QString Backend::mapUrl(double lat, double lon) {
    if (!std::isfinite(lat) || !std::isfinite(lon) || lat < -90 || lat > 90 || lon < -180 || lon > 180) return {};
    return QStringLiteral("https://www.openstreetmap.org/?mlat=%1&mlon=%2#map=16/%1/%2")
        .arg(QString::number(lat, 'f', 6), QString::number(lon, 'f', 6));
}

void Backend::openInMap(int id) const {
    const AssetRecord r = m_catalog.asset(id ? id : m_currentId);
    const QString url = r.id && r.hasGps ? mapUrl(r.gpsLat, r.gpsLon) : QString();
    if (!url.isEmpty()) QDesktopServices::openUrl(QUrl(url));
}

void Backend::applyEditedThumb(const QString &path, int variant, const QImage &render, int flags) {
    const int id = m_catalog.idForPath(path, variant);
    if (!id || render.isNull()) return;
    const AssetRecord r = m_catalog.asset(id);
    Thumbnailer::store(Thumbnailer::defaultCacheDir(), r.path, r.mtime, m_thumbEdge, render, r.variant);
    m_catalog.markEdited(id, flags);
    m_model.invalidate({id});
    emit previewChanged(id);
    if (id == m_currentId) emit selectionChanged();
}

static QVariantMap pv(const char *op, const char *field, double value) {
    QVariantMap m;
    m[QStringLiteral("op")] = QString::fromLatin1(op);
    m[QStringLiteral("field")] = QString::fromLatin1(field);
    m[QStringLiteral("value")] = value;
    return m;
}

QVariantList Backend::builtinPresets() {
    // Honest looks on modules the engine ships; values are in module units.
    auto row = [](int id, const QString &name, const QVariantList &values) {
        QVariantMap m;
        m[QStringLiteral("id")] = id; m[QStringLiteral("name")] = name;
        m[QStringLiteral("builtin")] = true; m[QStringLiteral("values")] = values;
        m[QStringLiteral("category")] = tr("Built-in"); m[QStringLiteral("tags")] = QStringList();
        return m;
    };
    QVariantList out = CuratedPresets::presets();
    out << row(-1, tr("Neutral"), {pv("exposure", "exposure", 0.7), pv("exposure", "black", 0.0),
                                    pv("sigmoid", "middle_grey_contrast", 1.5), pv("sigmoid", "contrast_skewness", 0.0),
                                    pv("colorbalancergb", "saturation_global", 0.0), pv("colorbalancergb", "chroma_global", 0.0), pv("colorbalancergb", "vibrance", 0.0),
                                    pv("colorbalancergb", "contrast", 0.0), pv("grain", "strength", 0.0), pv("vignette", "brightness", 0.0),
                                    QVariantMap{{"op", "monochrome"}, {"enabled", false}}});
    out << row(-2, tr("Punchy"), {pv("sigmoid", "middle_grey_contrast", 2.0), pv("sigmoid", "contrast_skewness", 0.1),
                                   pv("colorbalancergb", "saturation_global", 0.15), pv("colorbalancergb", "vibrance", 0.2),
                                   pv("colorbalancergb", "contrast", 0.1)});
    out << row(-3, tr("Matte"), {pv("exposure", "black", -0.01), pv("sigmoid", "middle_grey_contrast", 1.2),
                                  pv("sigmoid", "contrast_skewness", -0.25), pv("colorbalancergb", "saturation_global", -0.1)});
    QVariantList mono{pv("colorbalancergb", "saturation_global", 0.0), pv("colorbalancergb", "chroma_global", 0.0), pv("colorbalancergb", "vibrance", 0.0),
                      pv("sigmoid", "middle_grey_contrast", 1.7), pv("monochrome", "size", 2.0), pv("monochrome", "highlights", 0.0)};
    for (const char *band : {"mix_red", "mix_orange", "mix_yellow", "mix_green", "mix_aqua", "mix_blue", "mix_purple", "mix_magenta"})
        mono << pv("monochrome", band, 0.0);
    // Primary grading follows monochrome. Keep its tonal settings but clear
    // any earlier split-tone colours when choosing a neutral B&W recipe.
    for (const char *field : {"lift_C", "gamma_C", "gain_C", "offset_C"})
        mono << pv("omarawgrade", field, 0.0);
    mono << QVariantMap{{"op", "monochrome"}, {"enabled", true}};
    out << row(-4, tr("Monochrome"), mono);
    out << row(-5, tr("Warm"), {pv("channelmixerrgb", "temperature", 4300.0)});
    out << row(-6, tr("Cool"), {pv("channelmixerrgb", "temperature", 6800.0)});
    out << row(-7, tr("Film grain"), {pv("grain", "strength", 35.0), pv("sigmoid", "contrast_skewness", -0.1)});
    // Split tone uses the same editable Lift/Gain wheels as Primary correction.
    out << row(-8, tr("Split tone"), {pv("omarawgrade", "lift_H", 220.0), pv("omarawgrade", "lift_C", 0.04), pv("omarawgrade", "lift_Y", 0),
                                       pv("omarawgrade", "gamma_H", 0), pv("omarawgrade", "gamma_C", 0), pv("omarawgrade", "gamma_Y", 1),
                                       pv("omarawgrade", "gain_H", 40.0), pv("omarawgrade", "gain_C", 0.06), pv("omarawgrade", "gain_Y", 1),
                                       pv("omarawgrade", "offset_H", 0), pv("omarawgrade", "offset_C", 0), pv("omarawgrade", "offset_Y", 0),
                                       pv("omarawgrade", "lum_mix", 100), pv("colorbalancergb", "saturation_global", -0.05)});
    return out;
}

QVariantList Backend::presets() const {
    QVariantList out = builtinPresets();
    for (const QVariant &v : m_catalog.presets()) {
        QVariantMap m = v.toMap();
        const QJsonDocument doc = QJsonDocument::fromJson(m.value(QStringLiteral("json")).toString().toUtf8());
        m[QStringLiteral("values")] = doc.array().toVariantList();
        m[QStringLiteral("builtin")] = false;
        m.remove(QStringLiteral("json"));
        out << m;
    }
    for (QVariant &v : out) { QVariantMap m = v.toMap(); m[QStringLiteral("favourite")] = m_favouritePresets.contains(m.value(QStringLiteral("name")).toString()); v = m; }
    return out;
}

void Backend::toggleFavouritePreset(const QString &name) {
    if (name.isEmpty()) return;
    if (m_favouritePresets.contains(name)) m_favouritePresets.removeAll(name); else m_favouritePresets << name;
    QSettings().setValue(QStringLiteral("develop/favouritePresets"), m_favouritePresets);
    emit presetsChanged();
}

void Backend::notePresetApplied(const QString &name) {
    if (name.isEmpty()) return;
    m_recentPresets.removeAll(name);
    m_recentPresets.prepend(name);
    while (m_recentPresets.size() > 5) m_recentPresets.removeLast();
    QSettings().setValue(QStringLiteral("develop/recentPresets"), m_recentPresets);
    emit presetsChanged();
}

static QStringList normalisedPresetTags(const QStringList &input) {
    QStringList tags; QSet<QString> seen;
    for (const QString &value : input) {
        const QString tag = value.simplified();
        if (tag.isEmpty() || seen.contains(tag.toCaseFolded())) continue;
        seen.insert(tag.toCaseFolded()); tags << tag;
    }
    return tags;
}

int Backend::exportPresets(const QString &fileOrUrl) {
    QString path = localPath(fileOrUrl);
    if (!path.endsWith(QLatin1String(".json"), Qt::CaseInsensitive)) path += QStringLiteral(".json");
    QJsonArray list;
    for (const QVariant &v : m_catalog.presets()) {
        const QVariantMap m = v.toMap();
        list << QJsonObject{{"name", m.value("name").toString()},
                           {"values", QJsonDocument::fromJson(m.value("json").toString().toUtf8()).array()},
                           {"category", m.value("category").toString()},
                           {"tags", QJsonArray::fromStringList(m.value("tags").toStringList())}};
    }
    const QByteArray bytes = QJsonDocument(QJsonObject{{"omarawPresets", 2}, {"presets", list}}).toJson(QJsonDocument::Indented);
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit()) {
        setStatus(tr("Could not write %1: %2").arg(path, file.errorString())); return -1;
    }
    setStatus(tr("Wrote %1 preset%2 to %3").arg(list.size()).arg(list.size() == 1 ? "" : "s").arg(path));
    return list.size();
}

QString Backend::cameraProfilesFolder() const { return CameraProfiles::folder(); }
void Backend::setCameraProfilesFolder(const QString &folderOrUrl) {
    const QString folder = folderOrUrl.isEmpty() ? QString() : localFile(folderOrUrl);
    CameraProfiles::setFolder(folder);
    if (m_engine) m_engine->refreshCameraProfiles();
    if (folder.isEmpty()) { setStatus(tr("Camera profiles folder cleared")); return; }
    // Said at once, so a folder picker that shows no files (they are not
    // folders) is not taken for an empty choice.
    int cameras = 0;
    const int profiles = CameraProfiles::profileCount(&cameras);
    setStatus(profiles == 0 ? tr("No camera profiles (.dcp files) in %1 or its folders").arg(QDir::toNativeSeparators(folder))
                            : tr("%1 camera profiles for %2 cameras available. Profiles folder: %3").arg(profiles).arg(cameras).arg(QDir::toNativeSeparators(folder)));
}

int Backend::importPresets(const QString &fileOrUrl) {
    const QString path = localPath(fileOrUrl);
    const QString suffix = QFileInfo(path).suffix().toLower();
    if (suffix == QLatin1String("xmp") || suffix == QLatin1String("lrtemplate"))
        return importPresetFiles({fileOrUrl});
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) { setStatus(tr("Could not read %1").arg(path)); return -1; }
    if (file.size() > 64 * 1024 * 1024) { setStatus(tr("Preset file is too large.")); return -1; }
    QJsonParseError error;
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &error);
    const QJsonObject root = doc.object();
    // Early unversioned files used the version-1 row structure.
    const QJsonValue version = root.value("omarawPresets");
    const int format = version.isUndefined() ? 1 : version.toInt(-1);
    if (error.error != QJsonParseError::NoError || !doc.isObject() || !root.value("presets").isArray()) {
        setStatus(tr("%1 is not an OmaRAW preset file").arg(QFileInfo(path).fileName())); return -1;
    }
    if ((format != 1 && format != 2) || (!version.isUndefined() && version.toDouble(-1) != format)) {
        setStatus(tr("This preset file needs an unsupported format version.")); return -1;
    }
    QSet<QString> have;
    for (const QVariant &v : presets()) have.insert(v.toMap().value("name").toString().toCaseFolded());
    QVariantList pending; int skipped = 0;
    // Validate the whole document before making any catalogue changes.
    for (const QJsonValue &value : root.value("presets").toArray()) {
        const QJsonObject row = value.toObject();
        const QString name = row.value("name").toString().trimmed();
        const QJsonArray values = row.value("values").toArray();
        bool valid = value.isObject() && !name.isEmpty() && !values.isEmpty();
        for (const QJsonValue &setting : values) valid &= setting.isObject();
        if (format == 2) {
            valid &= row.value("category").isUndefined() || row.value("category").isString();
            valid &= row.value("tags").isUndefined() || row.value("tags").isArray();
            for (const QJsonValue &tag : row.value("tags").toArray()) valid &= tag.isString();
        }
        if (!valid) { setStatus(tr("The preset file contains an invalid preset; nothing was imported.")); return -1; }
        if (have.contains(name.toCaseFolded())) { ++skipped; continue; }
        pending << QVariantMap{{"name", name}, {"values", values.toVariantList()},
                               {"category", format == 2 ? row.value("category").toString().simplified() : QString()},
                               {"tags", format == 2 ? normalisedPresetTags(row.value("tags").toVariant().toStringList()) : QStringList()}};
        have.insert(name.toCaseFolded());
    }
    auto database = m_catalog.db();
    if (!pending.isEmpty()) {
        if (!database.transaction()) { setStatus(tr("Could not start preset import: %1").arg(database.lastError().text())); return -1; }
        for (const QVariant &value : pending) {
            const auto row = value.toMap();
            const QString json = QString::fromUtf8(QJsonDocument(QJsonArray::fromVariantList(row.value("values").toList())).toJson(QJsonDocument::Compact));
            if (!m_catalog.createPreset(row.value("name").toString(), json, row.value("category").toString(), row.value("tags").toStringList())) {
                database.rollback(); setStatus(tr("Could not import presets: %1").arg(m_catalog.lastError())); return -1;
            }
        }
        if (!database.commit()) { database.rollback(); setStatus(tr("Could not finish preset import: %1").arg(database.lastError().text())); return -1; }
        emit presetsChanged();
    }
    const int added = pending.size();
    setStatus(skipped ? tr("Imported %1 preset%2, %3 already here").arg(added).arg(added == 1 ? "" : "s").arg(skipped)
                      : tr("Imported %1 preset%2").arg(added).arg(added == 1 ? "" : "s"));
    return added;
}

int Backend::importPresetFiles(const QStringList &filesOrUrls) {
    m_presetImportReport.clear();
    int added = 0, skipped = 0, failed = 0;
    if (filesOrUrls.size() > 1000) {
        setStatus(tr("Select at most 1000 preset files at a time."));
        m_presetImportReport << QVariantMap{{"name", tr("Import stopped")}, {"status", tr("Not imported")}, {"error", statusMessage()}};
        emit presetImportReportChanged(); return -1;
    }
    QSet<QString> names;
    qint64 bytesRemaining = 64 * 1024 * 1024;
    for (const auto &value : presets()) names.insert(value.toMap().value("name").toString().toCaseFolded());
    for (const QString &fileOrUrl : filesOrUrls) {
        const QString path = localPath(fileOrUrl), suffix = QFileInfo(path).suffix().toLower();
        QVariantMap report{{"file", path}, {"name", QFileInfo(path).fileName()}};
        const qint64 size = QFileInfo(path).size();
        if (size > bytesRemaining) {
            report["status"] = tr("Not imported");
            report["error"] = tr("This selection exceeds the 64 MiB preset import limit. Import a smaller batch.");
            m_presetImportReport << report; ++failed; continue;
        }
        bytesRemaining -= qMax(qint64(0), size);
        if (suffix == QLatin1String("json")) {
            const int count = importPresets(fileOrUrl);
            report["status"] = count < 0 ? tr("Not imported") : tr("%1 presets added").arg(count);
            report["error"] = count < 0 ? statusMessage() : QString();
            report["summary"] = statusMessage();
            if (count < 0) ++failed; else { added += count; if (!count) ++skipped; }
            for (const auto &value : presets()) names.insert(value.toMap().value("name").toString().toCaseFolded());
        } else if (suffix == QLatin1String("xmp") || suffix == QLatin1String("lrtemplate")) {
            QFile file(path); XmpPreset::Result preset;
            if (!file.open(QIODevice::ReadOnly)) preset.error = tr("Could not read this file.");
            else if (file.size() > 4 * 1024 * 1024) preset.error = tr("XMP presets must be smaller than 4 MiB.");
            else preset = XmpPreset::read(file.readAll(), path);
            if (!preset.name.isEmpty()) report["name"] = preset.name;
            report["converted"] = preset.converted; report["warnings"] = preset.warnings;
            report["approximate"] = true;
            if (preset.error.isEmpty() && names.contains(preset.name.toCaseFolded())) {
                report["status"] = tr("Already here; kept existing preset"); ++skipped;
            } else if (preset.error.isEmpty()) {
                const QString json = QString::fromUtf8(QJsonDocument(QJsonArray::fromVariantList(preset.values)).toJson(QJsonDocument::Compact));
                if (m_catalog.createPreset(preset.name, json, preset.category, {QStringLiteral("XMP"), QStringLiteral("approximate")})) {
                    names.insert(preset.name.toCaseFolded()); ++added;
                    report["status"] = tr("Imported as an approximate look");
                } else preset.error = tr("Could not save this preset: %1").arg(m_catalog.lastError());
            }
            if (!preset.error.isEmpty()) { report["status"] = tr("Not imported"); report["error"] = preset.error; ++failed; }
        } else {
            report["status"] = tr("Not imported");
            report["error"] = tr("Choose OmaRAW JSON, XMP or LRTEMPLATE files. Extract ZIP packs first; camera profiles are not presets.");
            ++failed;
        }
        m_presetImportReport << report;
    }
    if (added) emit presetsChanged();
    setStatus(tr("Presets: %1 added, %2 files skipped, %3 files failed. See the import report.").arg(added).arg(skipped).arg(failed));
    emit presetImportReportChanged();
    return failed && !added && !skipped ? -1 : added;
}

QVariantList Backend::presetRules() const {
    QVariantList out;
    for (const QVariant &v : m_catalog.presetRules()) { QVariantMap m = v.toMap(); m[QStringLiteral("text")] = ruleText(m); out << m; }
    return out;
}

static bool presetIsoRange(const QVariantMap &rule, int &lo, int &hi) {
    const auto read = [&](const char *key, int &output) {
        if (!rule.contains(key)) { output = 0; return true; }
        const QVariant value = rule.value(key);
        bool converted = false; const double number = value.toDouble(&converted);
        if (!converted || value.metaType().id() == QMetaType::Bool || !std::isfinite(number)
            || number < 0 || number > 2147483647 || std::floor(number) != number) return false;
        output = int(number); return true;
    };
    return read("isoMin", lo) && read("isoMax", hi) && (!lo || !hi || lo <= hi);
}

static bool presetExposureRange(const QVariantMap &rule, const QString &key, double &lo, double &hi) {
    const auto read = [&](const QString &field, double &output) {
        if (!rule.contains(field)) { output = 0; return true; }
        const QVariant value = rule.value(field);
        bool converted = false; double number = value.toDouble(&converted);
        if (!converted && key == QLatin1String("shutter") && value.metaType().id() == QMetaType::QString) {
            const auto parts = value.toString().split('/');
            if (parts.size() == 2) {
                bool a = false, b = false;
                const double numerator = parts[0].toDouble(&a), denominator = parts[1].toDouble(&b);
                converted = a && b && std::isfinite(numerator) && std::isfinite(denominator) && numerator >= 0 && denominator > 0;
                if (converted) number = numerator / denominator;
            }
        }
        if (!converted || value.metaType().id() == QMetaType::Bool || !std::isfinite(number) || number < 0) return false;
        output = number; return true;
    };
    return read(key + "Min", lo) && read(key + "Max", hi) && (!lo || !hi || lo <= hi);
}

static bool exposureMatches(double value, double lo, double hi) {
    if (!lo && !hi) return true;
    if (!std::isfinite(value) || value <= 0) return false;
    // Exiv2 and LibRaw expose these measurements as floats. Keep inclusive
    // boundaries inclusive after their single-precision rounding.
    const auto tolerance = [&](double bound) { return 4 * std::numeric_limits<float>::epsilon() * std::max(std::abs(value), std::abs(bound)); };
    return (!lo || value >= lo - tolerance(lo)) && (!hi || value <= hi + tolerance(hi));
}

static QString presetShutterText(double seconds) {
    // The metadata formatter uses integer reciprocal/whole-second labels.
    // Avoid its integer conversion for extreme but finite user-entered bounds.
    if (seconds > 1.0 / 2147483647.0 && seconds < 2147483647.0) return Metadata::formatShutter(seconds);
    return QStringLiteral("%1 s").arg(seconds, 0, 'g', 6);
}

int Backend::createPresetRule(const QString &preset, const QVariantMap &rule) {
    int lo = 0, hi = 0;
    if (!presetIsoRange(rule, lo, hi)) { setStatus(tr("Enter a valid ISO range; the starting value must not exceed the ending value.")); return 0; }
    double apertureLo = 0, apertureHi = 0, shutterLo = 0, shutterHi = 0;
    if (!presetExposureRange(rule, "aperture", apertureLo, apertureHi) || !presetExposureRange(rule, "shutter", shutterLo, shutterHi)) {
        setStatus(tr("Enter valid aperture and shutter ranges, with the lower value first. Shutter values use seconds or fractions such as 1/125.")); return 0;
    }
    QString name;
    for (const auto &value : presets()) {
        const auto existing = value.toMap().value("name").toString();
        if (existing.compare(preset.trimmed(), Qt::CaseInsensitive) == 0) { name = existing; break; }
    }
    if (name.isEmpty()) { setStatus(tr("This preset is no longer available.")); return 0; }
    auto normalised = rule; normalised["isoMin"] = lo; normalised["isoMax"] = hi;
    normalised["apertureMin"] = apertureLo; normalised["apertureMax"] = apertureHi;
    normalised["shutterMin"] = shutterLo; normalised["shutterMax"] = shutterHi;
    const int id = m_catalog.createPresetRule(name, normalised);
    if (id) { setStatus(tr("\"%1\" will be applied to %2").arg(name, ruleText(normalised))); emit presetRulesChanged(); }
    else setStatus(tr("Could not save the preset rule: %1").arg(m_catalog.lastError()));
    return id;
}

bool Backend::deletePresetRule(int id) {
    const bool ok = m_catalog.deletePresetRule(id);
    if (ok) emit presetRulesChanged();
    return ok;
}

QString Backend::ruleText(const QVariantMap &rule) {
    QStringList parts;
    const QString camera = rule.value(QStringLiteral("camera")).toString().trimmed(), lens = rule.value(QStringLiteral("lens")).toString().trimmed();
    const QString format = rule.value(QStringLiteral("format")).toString().trimmed().toUpper();
    int lo = 0, hi = 0;
    if (!presetIsoRange(rule, lo, hi)) return tr("Invalid ISO range");
    if (!camera.isEmpty()) parts << camera;
    if (!lens.isEmpty()) parts << lens;
    if (!format.isEmpty()) parts << (format == QLatin1String("RAW") ? tr("any RAW") : format);
    if (lo > 0 && hi > 0) parts << tr("ISO %1–%2").arg(lo).arg(hi);
    else if (lo > 0) parts << tr("ISO %1 and above").arg(lo);
    else if (hi > 0) parts << tr("ISO up to %1").arg(hi);
    double apertureLo = 0, apertureHi = 0, shutterLo = 0, shutterHi = 0;
    if (!presetExposureRange(rule, "aperture", apertureLo, apertureHi) || !presetExposureRange(rule, "shutter", shutterLo, shutterHi)) return tr("Invalid exposure range");
    const auto appendRange = [&](double a, double b, const QString &first, const QString &last) {
        if (a > 0 && b > 0) parts << tr("%1 to %2").arg(first, last);
        else if (a > 0) parts << tr("%1 and above").arg(first);
        else if (b > 0) parts << tr("up to %1").arg(last);
    };
    appendRange(apertureLo, apertureHi, QStringLiteral("f/%1").arg(apertureLo, 0, 'g', 6), QStringLiteral("f/%1").arg(apertureHi, 0, 'g', 6));
    appendRange(shutterLo, shutterHi, presetShutterText(shutterLo), presetShutterText(shutterHi));
    return parts.isEmpty() ? tr("every photo") : parts.join(QStringLiteral(" · "));
}

bool Backend::ruleMatches(const QVariantMap &rule, const AssetRecord &r) {
    const QString camera = rule.value(QStringLiteral("camera")).toString().trimmed();
    if (!camera.isEmpty() && !(r.make + QLatin1Char(' ') + r.model).contains(camera, Qt::CaseInsensitive)) return false;
    const QString lens = rule.value(QStringLiteral("lens")).toString().trimmed();
    if (!lens.isEmpty() && !r.lens.contains(lens, Qt::CaseInsensitive)) return false;
    int lo = 0, hi = 0;
    if (!presetIsoRange(rule, lo, hi)) return false;
    if (lo > 0 && r.iso < lo) return false;
    if (hi > 0 && (r.iso <= 0 || r.iso > hi)) return false;
    double apertureLo = 0, apertureHi = 0, shutterLo = 0, shutterHi = 0;
    if (!presetExposureRange(rule, "aperture", apertureLo, apertureHi) || !presetExposureRange(rule, "shutter", shutterLo, shutterHi)
        || !exposureMatches(r.aperture, apertureLo, apertureHi) || !exposureMatches(r.shutter, shutterLo, shutterHi)) return false;
    const QString format = rule.value(QStringLiteral("format")).toString().trimmed().toUpper();
    if (!format.isEmpty()) {
        if (format == QLatin1String("RAW")) { if (!Metadata::isRawExtension(QFileInfo(r.path).suffix())) return false; }
        else if (r.format.compare(format, Qt::CaseInsensitive) != 0) return false;
    }
    return true;
}

QStringList Backend::presetsMatching(int assetId) const {
    QStringList out;
    const AssetRecord r = m_catalog.asset(assetId);
    if (!r.id) return out;
    for (const QVariant &v : m_catalog.presetRules()) {
        const QVariantMap rule = v.toMap();
        const QString name = rule.value(QStringLiteral("preset")).toString();
        if (ruleMatches(rule, r)) { out.removeAll(name); out << name; }
    }
    return out;
}

bool Backend::giveFirstEdit() {
    if (!m_engine || m_engine->imageId() < 0 || !m_engine->maintenanceReady()) return false;
    const int id = m_catalog.idForPath(m_engine->imagePath(), m_engine->imageVariant());
    if (!id || id == m_firstEditChecked) return false;   // asked after every render: once per photo
    m_firstEditChecked = id;
    if (!m_catalog.isAutoPending(id)) return false;
    // Once only, whatever happens next: a photo taken back to its original
    // with Reset stays there. (A fresh photo's history already holds the
    // engine's own automatic steps, so the history cannot say "untouched";
    // the mark can. Preset rules clear it when they give the starting point.)
    m_catalog.clearAutoPending(id);
    const QVariantList values = m_engine->firstEditValues();
    if (values.isEmpty()) return false;
    m_engine->applyValues(values);
    return true;
}

bool Backend::applyPreset(const QString &name) {
    if (!m_engine || m_engine->imageId()<0) return false;
    for (const auto &v : presets()) {
        const auto preset=v.toMap();
        if (preset.value("name").toString()!=name) continue;
        m_engine->applyPresetValues(preset.value("values").toList());
        notePresetApplied(name);
        setStatus(tr("Applied preset %1").arg(name));
        return true;
    }
    setStatus(tr("Preset not found: %1").arg(name)); return false;
}

int Backend::applyPresetRules(const QVariantList &ids) {
    const QVariantList all = presets();
    int n = 0;
    for (const QVariant &v : ids) {
        const int id = v.toInt();
        const QStringList names = presetsMatching(id);
        if (names.isEmpty()) continue;
        QVariantList values;
        // Preset selection is exclusive: the last matching rule wins.
        for (const QString &name : names)
            for (const QVariant &p : all) if (p.toMap().value(QStringLiteral("name")).toString() == name) values = p.toMap().value(QStringLiteral("values")).toList();
        if (values.isEmpty()) continue;
        ++n;
        m_catalog.clearAutoPending(id);   // the preset is its starting point instead
        const AssetRecord r = m_catalog.asset(id);
        if (m_engine) m_engine->applyPresetValuesTo({QVariantMap{{QStringLiteral("path"), r.path}, {QStringLiteral("variant"), r.variant}}}, values);
    }
    return n;
}

int Backend::savePreset(const QString &name, const QVariantList &values, const QString &category, const QStringList &tags) {
    if (name.trimmed().isEmpty() || values.isEmpty()) return 0;
    for (const auto &value : presets()) if (value.toMap().value("name").toString().compare(name.trimmed(), Qt::CaseInsensitive) == 0) {
        setStatus(tr("A preset with this name already exists. Choose a new name.")); return 0;
    }
    const QString json = QString::fromUtf8(QJsonDocument(QJsonArray::fromVariantList(values)).toJson(QJsonDocument::Compact));
    const int id = m_catalog.createPreset(name.trimmed(), json, category.simplified(), normalisedPresetTags(tags));
    if (id) { setStatus(tr("Saved preset \"%1\"").arg(name.trimmed())); emit presetsChanged(); }
    return id;
}

bool Backend::presetCaptureReady() {
    const auto asset = m_catalog.asset(m_currentId);
    if (!asset.id || !m_engine || m_engine->imageId() < 0 || m_engine->imagePath() != asset.path || m_engine->imageVariant() != asset.variant) {
        setStatus(tr("Open the selected photo in Develop before saving a preset.")); return false;
    }
    if (!m_engine->maintenanceReady() || m_engine->image().isNull()) {
        setStatus(tr("Wait for the current edit to finish before saving a preset.")); return false;
    }
    return true;
}

int Backend::saveCurrentPreset(const QString &name, const QStringList &groups, const QString &category, const QStringList &tags) {
    if (!presetCaptureReady()) return 0;
    QStringList known;
    for (const auto &value : EngineService::settingsGroups()) known << value.toMap().value("key").toString();
    if (groups.isEmpty() || std::any_of(groups.begin(), groups.end(), [&](const auto &group) { return !known.contains(group); })) {
        setStatus(tr("Choose the adjustment groups to include in the preset.")); return 0;
    }
    const auto values = m_engine->valuesFor(groups);
    if (values.isEmpty()) { setStatus(tr("The selected groups have no settings to save.")); return 0; }
    return savePreset(name, values, category, tags);
}

int Backend::saveCurrentModulePreset(const QString &name, const QString &operation, const QString &category, const QStringList &tags) {
    if (!presetCaptureReady()) return 0;
    const auto values = m_engine->valuesForModule(operation);
    if (values.isEmpty()) { setStatus(tr("This adjustment has no settings to save.")); return 0; }
    return savePreset(name, values, category, tags);
}

bool Backend::setPresetMetadata(int id, const QString &category, const QStringList &tags) {
    if (id <= 0) return false;
    if (!m_catalog.setPresetMetadata(id, category.simplified(), normalisedPresetTags(tags))) {
        setStatus(tr("Could not update preset organisation.")); return false;
    }
    emit presetsChanged();
    setStatus(tr("Updated preset organisation"));
    return true;
}

bool Backend::deletePreset(int id) {
    if (id <= 0) return false;
    const bool ok = m_catalog.deletePreset(id);
    if (ok) { emit presetsChanged(); emit presetRulesChanged(); }
    return ok;
}

void Backend::setStatus(const QString &m) {
    if (m == m_status) return;
    m_status = m;
    emit statusChanged();
}

// ── variants ────────────────────────────────────────────────────────────

QVariantList Backend::aiVersions() const {
    QVariantList versions = m_catalog.aiVersions(m_currentId);
    int number = 0;
    for (auto &entry : versions) {
        auto row = entry.toMap();
        const QString operation = row.value("operation").toString();
        row["label"] = operation == "original" ? tr("Original")
            : tr("%1 · version %2").arg(operation == "denoise" ? tr("AI denoise") : operation == "variant" ? tr("Edit variant") : tr("Object removal")).arg(++number);
        row["current"] = row.value("id").toInt() == m_currentId;
        entry = row;
    }
    return versions;
}

void Backend::focusAiVersion(int id) {
    m_aiFocusId = id;
    // Keep one photo in a collapsed stack while switching working versions.
    if (m_catalog.asset(id).stackId) m_catalog.setStackTop(id);
    select(id, 0);
    refresh();
}

bool Backend::openAiVersion(int id) {
    bool related = false;
    for (const auto &entry : aiVersions()) related |= entry.toMap().value("id").toInt() == id;
    if (!related || !m_engine) { setStatus(tr("Choose a version of this photo.")); return false; }
    if (m_engine->busy() || static_cast<AiService *>(m_engine->ai())->busy() ||
        static_cast<DenoiseService *>(m_engine->denoise())->busy()) {
        setStatus(tr("Wait for processing to finish before switching versions.")); return false;
    }
    const auto photo = m_catalog.asset(id);
    if (!QFileInfo::exists(photo.path)) {
        setStatus(tr("Reconnect or locate %1 to open this version.").arg(photo.filename)); return false;
    }
    static_cast<AiService *>(m_engine->ai())->cancel();
    focusAiVersion(id);
    m_engine->load(photo.path, photo.variant);
    setStatus(tr("Switched photo version. Edits on your other versions are kept."));
    return true;
}

bool Backend::openAiOriginal() {
    for (const auto &entry : aiVersions()) {
        const auto row = entry.toMap();
        if (row.value("operation") == "original") return openAiVersion(row.value("id").toInt());
    }
    return false;
}

bool Backend::openLatestAiVersion() {
    const auto versions = aiVersions();
    return !versions.isEmpty() && openAiVersion(versions.last().toMap().value("id").toInt());
}

int Backend::batchDenoiseSelection(double strength, const QString &backend, int isoOverride) {
    if (!m_engine) { setStatus(tr("Photo processing is not ready.")); return 0; }
    auto *denoise = static_cast<DenoiseService *>(m_engine->denoise());
    if (!denoise) return 0;
    const QList<int> ids = m_selection.isEmpty() && m_currentId > 0 ? QList<int>{m_currentId} : m_selection.values();
    QStringList paths;
    QSet<QString> seen;
    for (int id : ids) {
        const auto a = m_catalog.asset(id);
        if (!a.id || a.path.isEmpty() || seen.contains(a.path)) continue;
        seen.insert(a.path);
        paths << a.path;
    }
    const int queued = denoise->enqueueBatch(paths, strength, backend, isoOverride);
    if (queued > 0) setStatus(tr("Queued %1 RAW photo(s) for batch AI denoise.").arg(queued));
    else setStatus(tr("No eligible online RAW photos in the selection."));
    return queued;
}

QVariantMap Backend::analyzeFocus(int assetId) {
    const auto a = m_catalog.asset(assetId);
    if (!a.id) return {{"nx", 0.5}, {"ny", 0.5}, {"hasSubject", false}};
    const QString cache = Thumbnailer::defaultCacheDir();
    QImage img = Thumbnailer::cached(cache, a.path, a.mtime, 2048, a.variant);
    if (img.isNull()) img = Thumbnailer::cached(cache, a.path, a.mtime, 512, a.variant);
    if (img.isNull()) img = Metadata::preview(a.path, 1024);
    if (img.isNull() || img.width() < 8 || img.height() < 8)
        return {{"nx", 0.5}, {"ny", 0.5}, {"hasSubject", false}};
    const auto subject = AutoTags::bestSubject(img, QStringLiteral("subject"));
    const QImage small = img.width() > 640 || img.height() > 640
        ? img.scaled(640, 640, Qt::KeepAspectRatio, Qt::FastTransformation).convertToFormat(QImage::Format_Grayscale8)
        : img.convertToFormat(QImage::Format_Grayscale8);
    const int w = small.width(), h = small.height();
    int x0 = 1, y0 = 1, x1 = w - 1, y1 = h - 1;
    if (subject) {
        x0 = qBound(1, int(subject->x0 * w), w - 2);
        y0 = qBound(1, int(subject->y0 * h), h - 2);
        x1 = qBound(x0 + 1, int(subject->x1 * w), w - 1);
        y1 = qBound(y0 + 1, int(subject->y1 * h), h - 1);
    }
    constexpr int grid = 12;
    const int cw = qMax(1, (x1 - x0) / grid), ch = qMax(1, (y1 - y0) / grid);
    double bestScore = -1.0;
    double bestNx = subject ? 0.5 * (subject->x0 + subject->x1) : 0.5;
    double bestNy = subject ? 0.5 * (subject->y0 + subject->y1) : 0.5;
    for (int gy = 0; gy < grid; ++gy) {
        const int cy0 = y0 + gy * ch, cy1 = qMin(y1, cy0 + ch);
        if (cy1 <= cy0) continue;
        for (int gx = 0; gx < grid; ++gx) {
            const int cx0 = x0 + gx * cw, cx1 = qMin(x1, cx0 + cw);
            if (cx1 <= cx0) continue;
            double energy = 0.0;
            int count = 0;
            for (int y = cy0; y < cy1; ++y) {
                const uchar *up = small.constScanLine(y - 1);
                const uchar *cur = small.constScanLine(y);
                const uchar *dn = small.constScanLine(y + 1);
                for (int x = cx0; x < cx1; ++x) {
                    const int lap = std::abs(4 * int(cur[x]) - int(cur[x - 1]) - int(cur[x + 1]) - int(up[x]) - int(dn[x]));
                    energy += double(lap) * double(lap);
                    ++count;
                }
            }
            const double mean = count > 0 ? energy / count : 0.0;
            if (mean > bestScore) {
                bestScore = mean;
                bestNx = (0.5 * (cx0 + cx1)) / double(w);
                bestNy = (0.5 * (cy0 + cy1)) / double(h);
            }
        }
    }
    return {{"nx", qBound(0.0, bestNx, 1.0)}, {"ny", qBound(0.0, bestNy, 1.0)},
            {"hasSubject", subject.has_value()},
            {"subject", subject ? subject->label : QString()},
            {"sharpness", bestScore}};
}

bool Backend::mergeHdrSelection(bool align) {
    if (m_hdrBusy) { setStatus(tr("An HDR merge is already running.")); return false; }
    if (m_selection.size() < 2 || m_selection.size() > 9) {
        setStatus(tr("Select between 2 and 9 bracketed photos to merge to HDR."));
        return false;
    }
    QStringList paths;
    QList<int> sourceIds;
    QSet<QString> seen;
    for (int id : m_selection) {
        const auto a = m_catalog.asset(id);
        if (!a.id || a.path.isEmpty() || seen.contains(a.path)) continue;
        if (!QFileInfo(a.path).isFile()) {
            setStatus(tr("All selected photos must be online to merge to HDR."));
            return false;
        }
        seen.insert(a.path);
        paths << a.path;
        sourceIds << a.id;
    }
    if (paths.size() < 2) {
        setStatus(tr("Select at least 2 distinct online photos to merge to HDR."));
        return false;
    }
    const QString destination = HdrMerge::nextOutputPath(paths.first());
    if (destination.isEmpty()) {
        setStatus(tr("Could not choose an unused HDR DNG filename."));
        return false;
    }
    m_hdrBusy = true;
    m_hdrProgress = 0.0;
    m_hdrStatus = tr("Starting HDR merge (%1 frames)…").arg(paths.size());
    m_hdrCancel = std::make_shared<std::atomic_bool>(false);
    emit hdrChanged();
    setStatus(m_hdrStatus);
    const auto cancelFlag = m_hdrCancel;
    QPointer<Backend> self(this);
    QThreadPool::globalInstance()->start([self, paths, sourceIds, destination, align, cancelFlag] {
        HdrMerge::Options opts;
        opts.align = align;
        const auto res = HdrMerge::merge(paths, destination, opts, cancelFlag.get(),
            [self](double p, const QString &msg) {
                if (!self) return;
                QMetaObject::invokeMethod(self, [self, p, msg] {
                    if (!self || !self->m_hdrBusy) return;
                    self->m_hdrProgress = p;
                    self->m_hdrStatus = msg;
                    emit self->hdrChanged();
                }, Qt::QueuedConnection);
            });
        if (!self) return;
        QMetaObject::invokeMethod(self, [self, res, sourceIds] {
            if (!self) return;
            self->m_hdrBusy = false;
            self->m_hdrProgress = res.ok ? 1.0 : 0.0;
            self->m_hdrCancel.reset();
            if (!res.ok) {
                self->m_hdrStatus = res.error;
                emit self->hdrChanged();
                self->setStatus(res.error);
                return;
            }
            const auto refAsset = self->m_catalog.asset(self->m_catalog.idForPath(res.referencePath, 0));
            if (refAsset.id) Metadata::writeEmbedded(res.outputPath, self->sidecarData(refAsset), nullptr, nullptr);
            const QString folder = QFileInfo(res.outputPath).absolutePath();
            const int importId = refAsset.id ? refAsset.importId : self->m_catalog.beginImport(folder);
            const int id = Importer::importFile(self->m_catalog, res.outputPath, importId);
            if (!refAsset.id) self->m_catalog.finishImport(importId, id ? 1 : 0);
            if (id) {
                self->m_catalog.clearAutoPending(id);
                QList<int> stackIds = sourceIds;
                stackIds.prepend(id);
                self->m_catalog.stackAssets(stackIds);
                self->m_catalog.rescanFolders();
                self->refresh(true);
                self->select(id, 0);
                emit self->catalogChanged();
                emit self->foldersChanged();
            }
            self->m_hdrStatus = tr("HDR DNG saved: %1 (%2 frames, %3 EV span).")
                .arg(QFileInfo(res.outputPath).fileName())
                .arg(res.framesUsed)
                .arg(res.dynamicRangeStops, 0, 'f', 1);
            emit self->hdrChanged();
            self->setStatus(self->m_hdrStatus);
        }, Qt::QueuedConnection);
    });
    return true;
}

void Backend::cancelHdrMerge() {
    if (m_hdrCancel) m_hdrCancel->store(true);
}

void Backend::setEngine(EngineService *engine) {
    m_engine = engine;
    if (!engine) return;
    engine->setMemoryBudget(m_resources.effectiveMemoryMiB());
    // Library recovery may choose its cache location after Backend construction.
    m_resources.refreshCache();
    connect(static_cast<DenoiseService *>(engine->denoise()), &DenoiseService::saved, this,
            [this, engine](const QString &path, const QString &original, int variant) {
        const auto source = m_catalog.asset(m_catalog.idForPath(original, variant));
        QString metadataError;
        if (source.id) Metadata::writeEmbedded(path, sidecarData(source), nullptr, &metadataError);
        const QString folder = QFileInfo(path).absolutePath();
        // A processed version belongs to its original shoot, not a new import.
        const int import = source.id ? source.importId : m_catalog.beginImport(folder);
        const int id = Importer::importFile(m_catalog, path, import);
        if (!source.id) m_catalog.finishImport(import, id ? 1 : 0);
        if (!id) { setStatus(tr("DNG saved at %1, but could not be added to the catalog.").arg(path)); return; }
        m_catalog.clearAutoPending(id);
        m_catalog.markEdited(id); // Copied settings must satisfy edited-photo filters before selection.
        if (source.id) {
            if (!m_catalog.addAiVersion(source.id, id, "denoise")) metadataError += tr(" Could not link the original version.");
            m_catalog.stackAssets({source.id, id});
        }
        m_catalog.rescanFolders(); focusAiVersion(id);
        engine->openDenoiseCopy(path); emit catalogChanged(); emit foldersChanged();
        setStatus(metadataError.isEmpty() ? tr("AI denoise applied. Editing the DNG copy; the original is unchanged.")
                                         : tr("DNG saved; some catalog metadata could not be embedded: %1").arg(metadataError));
    });
    connect(static_cast<DenoiseService *>(engine->denoise()), &DenoiseService::batchItemSaved, this,
            [this](const QString &path, const QString &original) {
        const auto source = m_catalog.asset(m_catalog.idForPath(original, 0));
        if (source.id) Metadata::writeEmbedded(path, sidecarData(source), nullptr, nullptr);
        const QString folder = QFileInfo(path).absolutePath();
        const int import = source.id ? source.importId : m_catalog.beginImport(folder);
        const int id = Importer::importFile(m_catalog, path, import);
        if (!source.id) m_catalog.finishImport(import, id ? 1 : 0);
        if (!id) return;
        m_catalog.clearAutoPending(id);
        if (source.id) {
            m_catalog.addAiVersion(source.id, id, "denoise");
            m_catalog.stackAssets({source.id, id});
        }
        m_catalog.rescanFolders();
        refresh(true);
        emit catalogChanged(); emit foldersChanged();
    });
    connect(static_cast<DenoiseService *>(engine->denoise()), &DenoiseService::batchFinished, this,
            [this](int succeeded, int failed, int skipped) {
        setStatus(tr("Batch AI denoise finished: %1 denoised%2%3.")
            .arg(succeeded)
            .arg(failed ? tr(", %1 failed").arg(failed) : QString())
            .arg(skipped ? tr(", %1 skipped").arg(skipped) : QString()));
    });
    connect(static_cast<AiService *>(engine->ai()), &AiService::saved, this, [this, engine](const QString &path) {
        const auto source = m_catalog.asset(m_catalog.idForPath(engine->imagePath(), engine->imageVariant()));
        QString metadataError;
        if (source.id) Metadata::writeEmbedded(path, sidecarData(source), nullptr, &metadataError);
        const QString folder = QFileInfo(path).absolutePath();
        const int import = source.id ? source.importId : m_catalog.beginImport(folder);
        const int id = Importer::importFile(m_catalog, path, import);
        if (!source.id) m_catalog.finishImport(import, id ? 1 : 0);
        if (!id) { setStatus(tr("Saved %1, but could not add it to the catalog.").arg(path)); return; }
        m_catalog.clearAutoPending(id);
        m_catalog.markEdited(id);
        if (source.id) {
            if (!m_catalog.addAiVersion(source.id, id, "remove")) metadataError += tr(" Could not link the original version.");
            m_catalog.stackAssets({source.id, id});
        }
        m_catalog.rescanFolders(); focusAiVersion(id);
        engine->load(path, 0); emit catalogChanged(); emit foldersChanged();
        setStatus(metadataError.isEmpty() ? tr("Object removal applied. Keep editing; your original is in Photo versions.")
                                         : tr("Copy saved; catalog metadata could not be embedded: %1").arg(metadataError));
    });
    connect(engine, &EngineService::offlineChanged, this, [this, engine] { setStatus(engine->offlineStatus()); });
    connect(engine, &EngineService::sourceChanged, this, [this] { emit selectionChanged(); });
    connect(engine, &EngineService::offlineFinished, this, [this] { emit selectionChanged(); });
    connect(engine, &EngineService::imageMoved, this, &Backend::finishMovedFile);
    connect(engine, &EngineService::editedRender, this, &Backend::applyEditedThumb);
    connect(engine,&EngineService::imageMatchApplied,this,[this](const QString &path,int variant) {
        // A deliberate match is the starting look. Do not silently apply a
        // pending automatic first edit when this batch photo is opened later.
        const int id=m_catalog.idForPath(path,variant);
        if(id) {m_catalog.clearAutoPending(id);m_catalog.markEdited(id);}
    });
    // An edit, once it has settled, goes into the photo's sidecar too.
    m_sidecarTimer.setSingleShot(true);
    m_sidecarTimer.setInterval(3000);
    connect(&m_sidecarTimer, &QTimer::timeout, this, [this] {
        const QSet<int> due = std::exchange(m_sidecarDue, {});
        for (int id : due) { QString err; if (!writeSidecarFor(id, true, &err)) setStatus(tr("Sidecar not written: %1").arg(err)); }
    });
    connect(engine, &EngineService::editedRender, this, [this](const QString &path, int) {
        if (!m_writeSidecars) return;
        if (const int id = m_catalog.idForPath(path, 0)) { m_sidecarDue.insert(id); m_sidecarTimer.start(); }
    });
    connect(engine, &EngineService::sidecarEditReady, this, [this](const QString &path, bool has, const QByteArray &xmp, const QVariantMap &crs, const QString &error) {
        if (!has) { if (!error.isEmpty()) setStatus(tr("The edit was not written to the sidecar of %1: %2").arg(QFileInfo(path).fileName(), error)); return; }
        const AssetRecord r = m_catalog.asset(m_catalog.idForPath(path, 0));
        if (!r.id) return;
        const Metadata::SidecarEdit edit{xmp, crs};
        QString err;
        if (!storeMetadata(r, &edit, &err)) { setStatus(tr("Sidecar not written for %1: %2").arg(r.filename, err)); return; }
        emit sidecarWritten(r.id);
    });
    connect(engine, &EngineService::sourceExported, this, [this](const QString &src, int variant, bool ok) { if (ok) markExported(src, variant); });
    connect(engine, &EngineService::imageDuplicated, this, [this](const QString &path, int variant, int newVariant, const QString &err) {
        const int src = m_catalog.idForPath(path, variant);
        if (newVariant < 0 || !src) { setStatus(tr("Could not create a variant: %1").arg(err.isEmpty() ? tr("source left the catalog") : err)); return; }
        const int id = m_catalog.createVariant(src, newVariant, QString());
        if (!id) { setStatus(tr("Could not create a variant: %1").arg(m_catalog.lastError())); return; }
        // Start out looking like the source: copy its cached thumbnail.
        const AssetRecord r = m_catalog.asset(id);
        const QString dir = Thumbnailer::defaultCacheDir();
        for (const int edge : {m_thumbEdge, 0})
            Thumbnailer::copyEntry(dir, r.path, r.mtime, edge, variant, r.variant);
        setStatus(tr("Created %1 of %2").arg(variantLabel(r), r.filename));
        refresh();
        emit variantsChanged();
        if (m_model.rowOf(id) >= 0) select(id, 0);
    });
    connect(engine, &EngineService::imageRemoved, this, [this](const QString &path, int variant, const QString &err) {
        if (!err.isEmpty()) qWarning() << "engine remove" << path << variant << err;
    });
    connect(engine, &EngineService::versionsSwapped, this, [this](const QString &path, int a, int b, const QString &err) {
        const int id = m_catalog.idForPath(path, a); // the variant being promoted (a > 0)
        if (!err.isEmpty() || !id) { setStatus(tr("Could not promote the variant: %1").arg(err)); return; }
        const AssetRecord before = m_catalog.asset(id);
        if (!m_catalog.promoteVariant(id)) { setStatus(tr("Could not promote the variant: %1").arg(m_catalog.lastError())); return; }
        const QString dir = Thumbnailer::defaultCacheDir();
        for (const int edge : {m_thumbEdge, 0})
            Thumbnailer::swapEntries(dir, before.path, before.mtime, edge, a, b);
        setStatus(tr("Promoted to master"));
        m_model.invalidateAll();
        refresh();
        emit variantsChanged();
        emit selectionChanged();
    });
}

QString Backend::variantLabel(const AssetRecord &r) {
    if (!r.variant) return QString();
    return r.variantName.isEmpty() ? tr("Copy %1").arg(r.variant) : r.variantName;
}

void Backend::createVariant(int id) {
    const AssetRecord r = m_catalog.asset(id ? id : m_currentId);
    if (!r.id) return;
    if (!m_engine || !m_engine->ready()) { setStatus(tr("Variants need the engine")); return; }
    setStatus(tr("Creating a variant of %1…").arg(r.filename));
    m_engine->duplicateImage(r.path, r.variant);
}

bool Backend::renameVariant(int id, const QString &name) {
    const AssetRecord r = m_catalog.asset(id ? id : m_currentId);
    if (!r.id || !r.variant) return false;
    if (!m_catalog.setVariantName(r.id, name.trimmed())) return false;
    m_model.invalidate({r.id});
    emit variantsChanged();
    if (r.id == m_currentId) emit selectionChanged();
    return true;
}

void Backend::promoteVariant(int id) {
    const AssetRecord r = m_catalog.asset(id ? id : m_currentId);
    if (!r.id || !r.variant) return;
    if (!m_engine || !m_engine->ready()) { setStatus(tr("Variants need the engine")); return; }
    m_engine->swapVersions(r.path, r.variant, 0);
}

void Backend::deleteVariant(int id) {
    const AssetRecord r = m_catalog.asset(id ? id : m_currentId);
    if (!r.id || !r.variant) return;
    if (!m_catalog.removeAssets({r.id})) { setStatus(tr("The variant was not deleted: %1").arg(m_catalog.lastError())); return; }
    if (m_engine) m_engine->removeImage(r.path, r.variant);
    // Land on the master in ONE selection change (refresh keeps a current
    // row that is still shown), so Develop loads it once.
    m_selection.remove(r.id);
    if (m_currentId == r.id) { m_currentId = r.variantOf; m_anchorId = r.variantOf; m_selection.insert(r.variantOf); }
    setStatus(tr("Deleted %1 of %2").arg(variantLabel(r), r.filename));
    refresh();
    emit variantsChanged();
    emit selectionChanged();
}

QVariantList Backend::variantsOf(int id) const {
    QVariantList out;
    const AssetRecord r = m_catalog.asset(id ? id : m_currentId);
    if (!r.id) return out;
    QVector<int> ids{r.variantOf ? r.variantOf : r.id};
    ids += m_catalog.variantsOf(ids.first());
    for (int i : ids) {
        const AssetRecord a = m_catalog.asset(i);
        QVariantMap m;
        m[QStringLiteral("id")] = a.id;
        m[QStringLiteral("variant")] = a.variant;
        m[QStringLiteral("name")] = a.variantName;
        m[QStringLiteral("label")] = a.variant ? variantLabel(a) : tr("Master");
        m[QStringLiteral("current")] = a.id == m_currentId;
        m[QStringLiteral("edited")] = a.edited;
        m[QStringLiteral("thumb")] = Thumbnailer::sourceFor(a.path, a.mtime, m_thumbEdge, a.editRev, a.variant);
        out << m;
    }
    return out;
}

void Backend::keepSelectionOffline(bool keep) {
    if (!m_engine || !m_engine->ready()) { setStatus(tr("Wait for the engine before preparing offline copies")); return; }
    QStringList paths;
    for (int id : targets(0)) { const auto r = m_catalog.asset(id); if (r.id) paths << r.path; }
    m_engine->setOfflineCopies(paths, keep);
}

void Backend::buildSelectionSmartPreviews(bool keep) {
    if (!m_engine) return;
    QStringList paths;
    for (int id : targets(0)) { const auto r = m_catalog.asset(id); if (r.id) paths << r.path; }
    m_engine->setSmartPreviews(paths, keep);
}

QVariantList Backend::exportItems(bool shown) const {
    QVariantList out;
    QVector<int> ids;
    if (shown) ids = m_model.ids();
    else { for (int id : m_model.ids()) if (m_selection.contains(id)) ids << id; }
    const QHash<int, QStringList> keywords = m_catalog.keywordsFor(ids);
    for (const AssetRecord &r : m_catalog.assets(ids)) {
        QVariantMap m;
        m[QStringLiteral("path")] = r.path;
        m[QStringLiteral("variant")] = r.variant;
        m[QStringLiteral("name")] = r.variantName;
        // What the export's name tokens read.
        m[QStringLiteral("capturedAt")] = r.capturedAt;
        m[QStringLiteral("make")] = r.make;
        m[QStringLiteral("model")] = r.model;
        m[QStringLiteral("rating")] = r.rating;
        m[QStringLiteral("title")] = r.title;
        m[QStringLiteral("caption")] = r.caption;
        m[QStringLiteral("copyright")] = r.copyright;
        m[QStringLiteral("creator")] = r.creator;
        m[QStringLiteral("keywords")] = keywords.value(r.id);
        // For the resize modes and the validation.
        m[QStringLiteral("width")] = r.width;
        m[QStringLiteral("height")] = r.height;
        m[QStringLiteral("orientation")] = r.orientation;
        const bool copy = m_engine && m_engine->offlineInfo(r.path).value("available").toBool();
        m[QStringLiteral("offline")] = !QFile::exists(r.path) && !copy;
        m[QStringLiteral("offlineCopy")] = !QFile::exists(r.path) && copy;
        out << m;
    }
    return out;
}

QVariantMap Backend::folderSpace(const QString &pathOrUrl) const {
    QVariantMap m;
    const QString p = localPath(pathOrUrl);
    const QFileInfo fi(p);
    m[QStringLiteral("exists")] = fi.isDir();
    m[QStringLiteral("writable")] = fi.isDir() && fi.isWritable();
    const QStorageInfo st(p);
    m[QStringLiteral("bytesFree")] = st.isValid() && st.isReady() ? st.bytesAvailable() : qint64(-1);
    m[QStringLiteral("bytesTotal")] = st.isValid() && st.isReady() ? st.bytesTotal() : qint64(-1);
    return m;
}

void Backend::revealPath(const QString &path) const {
    const QFileInfo fi(localPath(path));
    if (!fi.exists()) return;
    QDesktopServices::openUrl(QUrl::fromLocalFile(fi.isDir() ? fi.absoluteFilePath() : fi.absolutePath()));
}

