#include "engineservice_worker.h"

QVariantList EngineService::exportFormats() const {
    static const QHash<QString, QString> labels = {
        {QStringLiteral("jpeg"), QStringLiteral("JPEG")}, {QStringLiteral("tiff"), QStringLiteral("TIFF")},
        {QStringLiteral("png"), QStringLiteral("PNG")}, {QStringLiteral("webp"), QStringLiteral("WebP")},
        {QStringLiteral("avif"), QStringLiteral("AVIF")}, {QStringLiteral("jpegxl"), QStringLiteral("JPEG XL")},
        {QStringLiteral("psd"), QStringLiteral("PSD")}};
    QVariantList out;
    for (const QString &f : m_formats) {
        const QString id = f.section(QLatin1Char(':'), 0, 0), ext = f.section(QLatin1Char(':'), 1);
        QVariantMap m;
        m[QStringLiteral("id")] = id;
        m[QStringLiteral("label")] = labels.value(id, id);
        m[QStringLiteral("ext")] = ext;
        m[QStringLiteral("quality")] = id != QLatin1String("tiff") && id != QLatin1String("png") && id != QLatin1String("psd");
        m[QStringLiteral("bpp")] = id == QLatin1String("tiff") || id == QLatin1String("png") || id == QLatin1String("psd");
        out << m;
    }
    return out;
}

int EngineService::metaFlagsFor(bool exif, bool location, bool keywords, bool history) {
#ifdef OMARAW_ENGINE
    int f = OMA_META_METADATA;
    if (exif) f |= OMA_META_EXIF;
    if (location) f |= OMA_META_GEOTAG;
    if (keywords) f |= OMA_META_TAG;
    if (history) f |= OMA_META_HISTORY;
    return f;
#else
    Q_UNUSED(exif) Q_UNUSED(location) Q_UNUSED(keywords) Q_UNUSED(history)
    return -1;
#endif
}

void EngineService::exportBatch(const QStringList &paths, const QString &folder, int maxEdge, int quality, const QString &suffix,
                                const QString &format, int bpp, int metaFlags) {
    QVariantList items;
    for (const QString &p : paths) { QVariantMap m; m[QStringLiteral("path")] = p; m[QStringLiteral("variant")] = 0; items << m; }
    exportBatchItems(items, folder, maxEdge, quality, suffix, format, bpp, metaFlags);
}

static QString safeName(QString s) {
    s.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9._ -]+")), QStringLiteral("_"));
    return s.trimmed();
}

QString EngineService::exportName(const QString &pattern, const QVariantMap &item, int seq) {
    const QString path = item.value(QStringLiteral("path")).toString();
    const QFileInfo fi(path);
    const int variant = item.value(QStringLiteral("variant")).toInt();
    // The variant's name becomes part of the file name; "-vN" when unnamed.
    QString tag;
    if (variant) {
        tag = safeName(item.value(QStringLiteral("name")).toString()).replace(QLatin1Char(' '), QLatin1Char('_'));
        if (tag.isEmpty()) tag = QStringLiteral("v%1").arg(variant);
    }
    if (!pattern.contains(QLatin1Char('{'))) return (fi.completeBaseName() + (tag.isEmpty() ? QString() : QLatin1Char('-') + tag) + pattern).replace('/', '_').replace('\\', '_');
    QDateTime when = QDateTime::fromString(item.value(QStringLiteral("capturedAt")).toString(), Qt::ISODate);
    if (!when.isValid() && fi.exists()) when = fi.lastModified();
    const QString camera = safeName((item.value(QStringLiteral("make")).toString() + QLatin1Char(' ') + item.value(QStringLiteral("model")).toString()).simplified());
    QString out = pattern;
    out.replace(QLatin1String("{name}"), fi.completeBaseName());
    out.replace(QLatin1String("{tag}"), tag);
    out.replace(QLatin1String("{seq}"), QStringLiteral("%1").arg(seq, 3, 10, QLatin1Char('0')));
    out.replace(QLatin1String("{date}"), when.isValid() ? when.toString(QStringLiteral("yyyy-MM-dd")) : QString());
    out.replace(QLatin1String("{time}"), when.isValid() ? when.toString(QStringLiteral("HH-mm-ss")) : QString());
    out.replace(QLatin1String("{camera}"), camera);
    out.replace(QLatin1String("{rating}"), QString::number(item.value(QStringLiteral("rating")).toInt()));
    out.replace(QLatin1String("{folder}"), safeName(fi.dir().dirName()));
    out = safeName(out);
    // A pattern that resolved to nothing (or only punctuation) falls back to the original name.
    if (out.isEmpty() || !out.contains(QRegularExpression(QStringLiteral("[A-Za-z0-9]")))) out = fi.completeBaseName();
    return out;
}

QSize EngineService::exportSize(const QVariantMap &resize, int maxEdge, int w, int h, int orientation) {
    const QString mode = resize.value(QStringLiteral("mode"), QStringLiteral("long")).toString();
    const double v = resize.contains(QStringLiteral("value")) ? resize.value(QStringLiteral("value")).toDouble() : maxEdge;
    if (orientation >= 5 && orientation <= 8) std::swap(w, h);   // the file's pixels stand on their side
    if (mode == QLatin1String("none") || v <= 0) return QSize(0, 0);
    if (mode == QLatin1String("width")) return QSize(int(v), 0);
    if (mode == QLatin1String("height")) return QSize(0, int(v));
    if (mode == QLatin1String("short")) {
        if (w <= 0 || h <= 0) return QSize(int(v), int(v));
        return w >= h ? QSize(0, int(v)) : QSize(int(v), 0);
    }
    if (mode == QLatin1String("megapixels") || mode == QLatin1String("percent")) {
        if (w <= 0 || h <= 0) return QSize(0, 0);
        const double scale = mode == QLatin1String("percent") ? v / 100.0 : std::sqrt(v * 1e6 / (double(w) * h));
        if (scale >= 1.0) return QSize(0, 0);                       // never upsized
        return QSize(qMax(1, int(std::lround(w * scale))), qMax(1, int(std::lround(h * scale))));
    }
    return QSize(int(v), int(v));                                    // long edge
}

void EngineService::retryFailed() {
    int n = 0;
    for (int i = 0; i < m_queue.size(); ++i) {
        QVariantMap row = m_queue[i].toMap();
        const QString st = row.value(QStringLiteral("status")).toString();
        if (st != QLatin1String("failed") && st != QLatin1String("cancelled")) continue;
        row[QStringLiteral("status")] = QStringLiteral("queued"); row[QStringLiteral("error")] = QString(); row[QStringLiteral("out")] = QString();
        m_queue[i] = row; ++n;
    }
    if (!n) return;
    m_exportFailed = qMax(0, m_exportFailed - n);
    m_cancelExport = false;
    notifyExportQueue();
    if (!m_exporting) exportNext();
}

void EngineService::removeQueueRow(int index) {
    if (index < 0 || index >= m_queue.size()) return;
    const QVariantMap row = m_queue[index].toMap();
    const QString st = row.value(QStringLiteral("status")).toString();
    if (st == QLatin1String("rendering")) return;
    if (st == QLatin1String("done")) m_exportDone = qMax(0, m_exportDone - 1);
    if (st == QLatin1String("failed")) m_exportFailed = qMax(0, m_exportFailed - 1);
    m_queue.removeAt(index);
    notifyExportQueue();
}

void EngineService::moveQueueRow(int index, int delta) {
    const int to = index + delta;
    if (index < 0 || index >= m_queue.size() || to < 0 || to >= m_queue.size()) return;
    if (m_queue[index].toMap().value(QStringLiteral("status")) != QLatin1String("queued") || m_queue[to].toMap().value(QStringLiteral("status")) != QLatin1String("queued")) return;
    m_queue.swapItemsAt(index, to);
    notifyExportQueue();
}

void EngineService::duplicateQueueRow(int index) {
    if (index < 0 || index >= m_queue.size()) return;
    QVariantMap row = m_queue[index].toMap();
    row[QStringLiteral("status")] = QStringLiteral("queued"); row[QStringLiteral("error")] = QString(); row[QStringLiteral("out")] = QString();
    m_queue.insert(index + 1, row);
    notifyExportQueue();
    if (!m_exporting) exportNext();
}

QString EngineService::outputProfileError(int profile, const QString &path, int bpp) const {
    if (profile < 0 || profile > 3) return tr("Choose an output profile");
    // Linear encoding spends most of 256 levels on the highlights; an 8-bit
    // file in it bands visibly in the shadows.
    if (profile == 2 && bpp < 16) return tr("Linear ProPhoto RGB needs 16 bits: choose 16 bit, or another profile for an 8-bit file");
    QString error;
    if (profile == 3) Proof::readRgbProfile(path, &error);
    return error;
}

void EngineService::exportBatchItems(const QVariantList &items, const QString &folder, int maxEdge, int quality, const QString &suffix,
                                     const QString &format, int bpp, int metaFlags, const QVariantMap &finishing, const QVariantMap &options) {
    if (!m_ready || items.isEmpty()) { setStatus(tr("Nothing to export")); return; }
    const int profile = options.value(QStringLiteral("outputProfile")).toInt();
    const int intent = options.value(QStringLiteral("outputIntent")).toInt();
    QString error = outputProfileError(profile, options.value(QStringLiteral("outputIcc")).toString(), bpp);
    QVariantMap colour{{QStringLiteral("profile"), profile}, {QStringLiteral("intent"), intent}};
    if (profile == 3) colour[QStringLiteral("icc")] = Proof::readRgbProfile(options.value(QStringLiteral("outputIcc")).toString(), &error);
    if (intent < 0 || intent > 3) error = tr("Choose a rendering intent");
    // A watermark picture that has moved or cannot be read would otherwise
    // be left off every file in the batch without a word.
    const QString mark = finishing.value(QStringLiteral("imagePath")).toString();
    if (error.isEmpty() && !mark.isEmpty() && QImageReader(mark).size().isEmpty())
        error = tr("the watermark picture %1 cannot be read").arg(QFileInfo(mark).fileName());
    if (!error.isEmpty()) { setStatus(tr("Export: %1").arg(error)); return; }
    m_exportFormat = format; m_exportBpp = bpp; m_exportMeta = metaFlags; m_exportFinishing = finishing; m_exportOptions = options;
    const QVariantMap resize = options;
    const QString absoluteFolder = QFileInfo(folder).absoluteFilePath();
    QDir().mkpath(absoluteFolder);
    int seq = 0;
    for (const QVariant &it : items) {
        const QVariantMap m = it.toMap();
        const QString p = QFileInfo(m.value(QStringLiteral("path")).toString()).absoluteFilePath();
        const int variant = m.value(QStringLiteral("variant")).toInt();
        QString tag;
        if (variant) { tag = safeName(m.value(QStringLiteral("name")).toString()).replace(QLatin1Char(' '), QLatin1Char('_')); if (tag.isEmpty()) tag = QStringLiteral("v%1").arg(variant); }
        QVariantMap row;
        row[QStringLiteral("folder")] = absoluteFolder;
        row[QStringLiteral("format")] = format;
        row[QStringLiteral("quality")] = quality;
        row[QStringLiteral("bpp")] = bpp;
        row[QStringLiteral("meta")] = metaFlags;
        row[QStringLiteral("finishing")] = finishing;
        row[QStringLiteral("options")] = options;
        row[QStringLiteral("colour")] = colour;
        row[QStringLiteral("file")] = p;
        row[QStringLiteral("variant")] = variant;
        row[QStringLiteral("tag")] = tag;
        row[QStringLiteral("stem")] = exportName(suffix, m, ++seq);
        QVariantMap describe;
        for (const char *k : {"title", "caption", "copyright", "creator", "keywords"}) if (m.contains(QLatin1String(k))) describe[QLatin1String(k)] = m.value(QLatin1String(k));
        if (options.value(QStringLiteral("ppi")).toInt() > 0) describe[QStringLiteral("ppi")] = options.value(QStringLiteral("ppi")).toInt();
        row[QStringLiteral("describe")] = describe;
        row[QStringLiteral("rating")] = m.value(QStringLiteral("rating")).toInt();
        const QSize sz = exportSize(resize, maxEdge, m.value(QStringLiteral("width")).toInt(), m.value(QStringLiteral("height")).toInt(), m.value(QStringLiteral("orientation"), 1).toInt());
        row[QStringLiteral("maxW")] = sz.width(); row[QStringLiteral("maxH")] = sz.height();
        row[QStringLiteral("name")] = QFileInfo(p).fileName() + (variant ? QStringLiteral(" (%1)").arg(tag) : QString());
        row[QStringLiteral("status")] = QStringLiteral("queued");
        row[QStringLiteral("out")] = QString();
        row[QStringLiteral("error")] = QString();
        m_queue << row;
    }
    m_exportFolder = folder; m_exportSuffix = suffix; m_exportEdge = maxEdge; m_exportQuality = quality;
    m_cancelExport = false;
    notifyExportQueue();
    if (!m_exporting) exportNext();
}

bool EngineService::saveExportQueue() {
    if (m_queueUnreadable) return false;
    if (m_queuePath.isEmpty()) return true;
    return ExportState::save(m_queuePath, m_queue, &m_queueError);
}

void EngineService::notifyExportQueue(bool persist) {
    m_exportDone = m_exportFailed = 0;
    for (const auto &value : std::as_const(m_queue)) {
        const QString status = value.toMap().value("status").toString();
        if (status == "done") ++m_exportDone;
        if (status == "failed") ++m_exportFailed;
    }
    if (persist && !saveExportQueue()) m_exportPaused = true;
    emit exportQueueChanged();
}

void EngineService::pauseExport() {
    m_exportPaused = true;
    notifyExportQueue();
    setStatus(m_exporting ? tr("Pausing after the current photo…") : tr("Export queue paused"));
}

void EngineService::resumeExport() {
    if (!m_ready || m_formats.isEmpty()) { setStatus(tr("Wait for the export engine to become ready")); return; }
    if (!saveExportQueue()) { notifyExportQueue(); setStatus(m_queueError); return; }
    m_exportPaused = false;
    m_cancelExport = false;
    notifyExportQueue();
    if (!m_exporting) exportNext();
}

void EngineService::exportNext() {
    const bool pending = std::any_of(m_queue.cbegin(), m_queue.cend(), [](const QVariant &v) { return v.toMap().value("status") == "queued"; });
    if (pending && m_exportPaused && !m_cancelExport) {
        m_exporting = false;
        notifyExportQueue();
        setStatus(m_queueError.isEmpty() ? tr("Export queue paused — Resume to continue") : m_queueError);
        return;
    }
    if (pending && (!m_ready || m_formats.isEmpty())) return;
    // Next queued row, in order.
    for (int i = 0; i < m_queue.size(); ++i) {
        QVariantMap row = m_queue[i].toMap();
        if (row.value(QStringLiteral("status")) != QLatin1String("queued")) continue;
        if (m_cancelExport) { row[QStringLiteral("status")] = QStringLiteral("cancelled"); m_queue[i] = row; continue; }
        // Checked again here, not only when queued: a queue resumed after a
        // relaunch may point at a watermark picture that has since gone.
        const QString mark = row.value(QStringLiteral("finishing")).toMap().value(QStringLiteral("imagePath")).toString();
        if (!mark.isEmpty() && QImageReader(mark).size().isEmpty()) {
            row[QStringLiteral("status")] = QStringLiteral("failed");
            row[QStringLiteral("error")] = tr("the watermark picture %1 cannot be read").arg(QFileInfo(mark).fileName());
            m_queue[i] = row; ++m_exportFailed; m_exporting = true;
            continue;
        }
        row[QStringLiteral("status")] = QStringLiteral("rendering");
        m_queue[i] = row;
        m_exporting = true;
        const QString src = row.value(QStringLiteral("file")).toString();
        const int variant = row.value(QStringLiteral("variant")).toInt();
        // Never clobber: a taken name gets a counter. The storage appends
        // the format's extension, so the check uses the same one.
        QString ext = QStringLiteral("jpg");
        const QString format = row.value(QStringLiteral("format"), m_exportFormat).toString();
        for (const QString &f : m_formats) if (f.startsWith(format + QLatin1Char(':'))) ext = f.section(QLatin1Char(':'), 1);
        const QString base = row.value(QStringLiteral("folder"), m_exportFolder).toString() + QLatin1Char('/') + row.value(QStringLiteral("stem")).toString();
        QString stem = base;
        for (int n = 2; QFile::exists(stem + QLatin1Char('.') + ext); ++n) stem = base + QStringLiteral("-%1").arg(n);
        row[QStringLiteral("out")] = stem + QLatin1Char('.') + ext;
        row[QStringLiteral("error")] = QString();
        m_queue[i] = row;
        // Journal the exact attempt before any encoder can write a file.
        if (!saveExportQueue()) {
            row[QStringLiteral("status")] = QStringLiteral("queued");
            m_queue[i] = row;
            m_exporting = false;
            m_exportPaused = true;
            notifyExportQueue();
            setStatus(m_queueError);
            return;
        }
        notifyExportQueue(false);
        setStatus(tr("Exporting %1…").arg(QFileInfo(src).fileName()));
        QMetaObject::invokeMethod(m_worker, "exportFile", Qt::QueuedConnection,
                                  Q_ARG(QString, src), Q_ARG(int, variant), Q_ARG(QString, stem), Q_ARG(QString, format),
                                  Q_ARG(int, row.contains(QStringLiteral("maxW")) ? row.value(QStringLiteral("maxW")).toInt() : m_exportEdge),
                                  Q_ARG(int, row.contains(QStringLiteral("maxH")) ? row.value(QStringLiteral("maxH")).toInt() : m_exportEdge),
                                  Q_ARG(int, row.value(QStringLiteral("quality"), m_exportQuality).toInt()), Q_ARG(int, row.value(QStringLiteral("bpp"), m_exportBpp).toInt()), Q_ARG(int, row.value(QStringLiteral("meta"), m_exportMeta).toInt()),
                                  Q_ARG(QVariantMap, row.value(QStringLiteral("finishing")).toMap()), Q_ARG(QVariantMap, row.value(QStringLiteral("describe")).toMap()), Q_ARG(QVariantMap, row.value(QStringLiteral("colour")).toMap()),
                                  Q_ARG(QString, row.value(QStringLiteral("folder")).toString()), Q_ARG(QVariantMap, row.value(QStringLiteral("options")).toMap()));
        return;
    }
    const bool was = m_exporting;
    m_exporting = false;
    notifyExportQueue();
    if (was) {
        setStatus(m_exportFailed ? tr("Export finished: %1 done, %2 failed").arg(m_exportDone).arg(m_exportFailed)
                                 : tr("Exported %1 photos to %2").arg(m_exportDone).arg(m_exportFolder));
        emit exportBatchFinished(m_exportDone, m_exportFailed);
    }
}

QString EngineService::proofProfileNameOf(const QString &path) const {
    QString p = path;
    if (p.startsWith(QLatin1String("file:"))) p = QUrl(p).toLocalFile();
    return Proof::profileName(p);
}

void EngineService::cancelExport() {
    m_cancelExport = true;
    m_exportPaused = false;
    for (auto &value : m_queue) {
        auto row = value.toMap();
        if (row.value("status") == "queued") { row.insert("status", "cancelled"); value = row; }
    }
    notifyExportQueue();
    if (!m_exporting) exportNext();
}

void EngineService::clearExportQueue() {
    if (m_exporting) return;
    if (m_queueUnreadable && QFile::exists(m_queuePath)) {
        const QString saved = m_queuePath + QStringLiteral(".unreadable-") + QString::number(QDateTime::currentMSecsSinceEpoch());
        if (!QFile::rename(m_queuePath, saved)) { setStatus(tr("Cannot preserve the unreadable queue file")); return; }
    }
    m_queueUnreadable = false; m_exportPaused = false; m_cancelExport = false;
    m_queue.clear(); m_exportDone = 0; m_exportFailed = 0;
    notifyExportQueue();
}

// ── settings across photos ──────────────────────────────────────────────
// The groups a copy / sync dialog offers. `defaultOn` is what the dialog
// ticks to begin with: crop and retouch spots are about one frame's
// content, so they start off.
QVariantList EngineService::settingsGroups() {
    struct G { const char *key, *label; bool defaultOn; };
    static const G groups[] = {
        {"wb", "White balance", true}, {"basic", "Basic tone", true}, {"curve", "Tone curves", true},
        {"profile", "Creative profile", true}, {"color", "Colour", true}, {"detail", "Detail", true}, {"film", "Film", true}, {"lens", "Lens and geometry", true},
        {"crop", "Crop and straighten", false}, {"local", "Local adjustments", true}, {"retouch", "Retouch spots", false},
    };
    QVariantList out;
    for (const G &g : groups)
        out << QVariantMap{{QStringLiteral("key"), QString::fromLatin1(g.key)}, {QStringLiteral("label"), tr(g.label)}, {QStringLiteral("defaultOn"), g.defaultOn}};
    return out;
}

// Which settings group a saved-state row (a currentValues row) belongs to.
QString EngineService::groupOf(const QVariantMap &row) {
    if(row.value("liquifyset").toBool()) return "retouch";
    if(row.value("rasterset").toBool()) return "local";
    if (row.value(QStringLiteral("local")).toBool() || row.value(QStringLiteral("localset")).toBool()) return QStringLiteral("local");
    if (row.value(QStringLiteral("spotset")).toBool()) return QStringLiteral("retouch");
    if (row.value(QStringLiteral("curveset")).toBool() || row.value(QStringLiteral("lumacurveset")).toBool() || row.value(QStringLiteral("tonecurveset")).toBool()) return QStringLiteral("curve");
    if (row.value(QStringLiteral("zoneset")).toBool()) return QStringLiteral("color");
    const QString op = row.value(QStringLiteral("op")).toString(), field = row.value(QStringLiteral("field")).toString();
    if (op == QLatin1String("omarawprofile")) return QStringLiteral("profile");
    if (op == QLatin1String("omarawprint")) return QStringLiteral("film");
    if (op == QLatin1String("colorbalancergb")) return QStringLiteral("color");
    if (op == QLatin1String("crop") || (op == QLatin1String("ashift") && (field == QLatin1String("rotation") || field == QLatin1String("cropmode")))) return QStringLiteral("crop");
    if (engineIsWhiteBalance(op, field)) return QStringLiteral("wb");
    static QHash<QString, QString> byRow;
    if (byRow.isEmpty()) {
        for (const QVariant &v : curatedParams()) {
            const QVariantMap c = v.toMap();
            byRow.insert(c.value(QStringLiteral("op")).toString() + QLatin1Char('.') + c.value(QStringLiteral("field")).toString(),
                         c.value(QStringLiteral("group")).toString().toLower());
        }
    }
    return byRow.value(op + QLatin1Char('.') + field, QStringLiteral("basic"));
}

QVariantList EngineService::valuesFor(const QStringList &groups) const {
    QVariantList out;
    for (const QVariant &v : currentValues(true)) if (groups.contains(groupOf(v.toMap()))) out << v;
    return out;
}

QString EngineService::moduleOf(const QVariantMap &row) {
    if(row.value("liquifyset").toBool()) return "liquify";
    if(row.value("rasterset").toBool()) return "rasterfile";
    if (row.value("spotset").toBool()) return "retouch";
    if (row.value("local").toBool() || row.value("localset").toBool()) return {};
    if (row.value("curveset").toBool()) return QStringLiteral("rgbcurve");
    if (row.value("lumacurveset").toBool()) return QStringLiteral("omarawcurve");
    if (row.value("tonecurveset").toBool()) return QStringLiteral("tonecurve");
    if (row.value("zoneset").toBool()) return QStringLiteral("colorzones");
    return row.value("op").toString();
}

QVariantList EngineService::valuesForModule(const QString &operation) const {
    QVariantList out;
    if (operation.isEmpty()) return out;
    for (const auto &value : currentValues(operation == "retouch")) if (moduleOf(value.toMap()) == operation) out << value;
    return out;
}

QStringList EngineService::clipboardModules() const {
    QStringList operations;
    for (const auto &value : m_settingsClipboard) {
        const auto operation = moduleOf(value.toMap());
        if (!operation.isEmpty() && !operations.contains(operation)) operations << operation;
    }
    return operations;
}

bool EngineService::copySettings(const QStringList &groups) {
    if (m_imgid < 0 || !maintenanceReady() || image().isNull()) { setStatus(tr("Wait for a completed edit before copying settings.")); return false; }
    const auto values = valuesFor(groups);
    if (values.isEmpty()) { setStatus(tr("Choose the settings to copy.")); return false; }
    m_settingsClipboard = values;
    emit settingsClipboardChanged();
    setStatus(tr("Copied %1 settings from %2").arg(m_settingsClipboard.size()).arg(QFileInfo(m_path).fileName()));
    return true;
}

bool EngineService::copyModuleSettings(const QString &operation) {
    if (m_imgid < 0 || !maintenanceReady() || image().isNull()) { setStatus(tr("Wait for a completed edit before copying settings.")); return false; }
    const auto values = valuesForModule(operation);
    if (values.isEmpty()) { setStatus(tr("This adjustment has no settings to copy.")); return false; }
    m_settingsClipboard = values; emit settingsClipboardChanged();
    setStatus(tr("Copied adjustment settings from %1").arg(QFileInfo(m_path).fileName())); return true;
}

// A paste leaves alone an adjustment that is off in what was copied and off
// here too: it would change only hidden values, a History step with
// nothing to see. (A snapshot restore keeps them: it restores exactly.)
QVariantList EngineService::withoutHiddenChanges(const QVariantList &rows) const {
    QSet<QString> offThere;
    for (const QVariant &v : rows) {
        const QVariantMap m = v.toMap();
        if (m.value(QStringLiteral("local")).toBool() || m.value(QStringLiteral("localset")).toBool()) continue;
        if (m.contains(QStringLiteral("enabled")) && !m.value(QStringLiteral("enabled")).toBool()) offThere << moduleOf(m);
    }
    QVariantList out;
    for (const QVariant &v : rows) {
        const QVariantMap m = v.toMap();
        const QString op = moduleOf(m);
        if (!op.isEmpty() && offThere.contains(op) && !moduleEnabled(op) && !m.value(QStringLiteral("local")).toBool()) continue;
        out << v;
    }
    return out;
}

bool EngineService::pasteModuleSettings(const QString &operation) {
    if (m_imgid < 0 || !maintenanceReady() || image().isNull()) { setStatus(tr("Wait for a completed edit before pasting settings.")); return false; }
    QVariantList values;
    if (!valuesForModule(operation).isEmpty())
        for (const auto &value : m_settingsClipboard) if (moduleOf(value.toMap()) == operation) values << value;
    if (values.isEmpty()) { setStatus(tr("The clipboard has no settings for this adjustment.")); return false; }
    values = withoutHiddenChanges(values);
    if (values.isEmpty()) { setStatus(tr("The copied adjustment is off, as it is here: nothing to paste")); return true; }
    applyValues(values); setStatus(tr("Pasted adjustment settings")); return true;
}

void EngineService::pasteSettings() {
    editBoundary();
    if (m_imgid < 0 || m_settingsClipboard.isEmpty()) return;
    const QVariantList values = withoutHiddenChanges(m_settingsClipboard);
    if (!values.isEmpty()) applyValues(values);
    setStatus(tr("Pasted %1 settings").arg(m_settingsClipboard.size()));
}

void EngineService::requestSidecarEdit(const QString &path, bool raw) {
    if (!m_ready || path.isEmpty()) return;
    QMetaObject::invokeMethod(m_worker, "sidecarEdit", Qt::QueuedConnection, Q_ARG(QString, path), Q_ARG(bool, raw), Q_ARG(QVariantList, curatedParams()));
}

// Edits carried in sidecars, onto their photos: {path, variant, sidecar,
// exact} replaces the history with the sidecar's own (OmaRAW's or
// darktable's); {path, variant, values} applies a converted XMP edit.
void EngineService::applySidecarEdits(const QVariantList &items) {
    if (!m_ready || items.isEmpty()) return;
    if (m_syncPending == 0) { m_syncDone = 0; m_syncFailed = 0; }
    for (const QVariant &v : items) {
        const QVariantMap it = v.toMap();
        const QString path = it.value(QStringLiteral("path")).toString();
        const int variant = it.value(QStringLiteral("variant")).toInt();
        if (path.isEmpty()) continue;
        if (it.value(QStringLiteral("exact")).toBool()) {
            ++m_syncPending;
            QMetaObject::invokeMethod(m_worker, "applySidecarEdit", Qt::QueuedConnection, Q_ARG(QString, path), Q_ARG(int, variant),
                                      Q_ARG(QString, it.value(QStringLiteral("sidecar")).toString()), Q_ARG(int, 1024));
            // Companion state and the open view follow the worker's successful
            // replacement signal. A failed sidecar keeps the existing history.
        } else {
            const QVariantList values = it.value(QStringLiteral("values")).toList();
            if (!values.isEmpty()) applyValuesTo({it}, values);
        }
    }
    emit syncChanged();
    if (m_syncPending == 0) emit syncFinished(m_syncDone, m_syncFailed);
}

void EngineService::applyValuesTo(const QVariantList &items, const QVariantList &values) {
    if (!m_ready || items.isEmpty() || values.isEmpty()) return;
    if (m_syncPending == 0) { m_syncDone = 0; m_syncFailed = 0; }
    for (const QVariant &v : items) {
        const QVariantMap it = v.toMap();
        const QString path = it.value(QStringLiteral("path")).toString();
        const int variant = it.value(QStringLiteral("variant")).toInt();
        if (path.isEmpty()) continue;
        // The open photo takes the main path so the viewer follows.
        if (path == m_path && variant == m_variant && m_imgid >= 0) { applyValues(values); ++m_syncDone; continue; }
        ++m_syncPending;
        QMetaObject::invokeMethod(m_worker, "applyTo", Qt::QueuedConnection, Q_ARG(QString, path), Q_ARG(int, variant), Q_ARG(QVariantList, values), Q_ARG(int, 1024));
    }
    emit syncChanged();
    if (m_syncPending == 0) emit syncFinished(m_syncDone, m_syncFailed);
    else setStatus(m_syncPending == 1 ? tr("Applying settings to one photo…") : tr("Applying settings to %1 photos…").arg(m_syncPending));
}

void EngineService::nudgeValues(const QVariantList &items, const QString &op, const QString &field, double delta, double lo, double hi) {
    nudge(items, op, field, delta, lo, hi, QString());
}
// The Library's quick adjust for a control Develop shows as a ±100 or 0..100
// figure: the step is in those figures, so both read alike.
void EngineService::nudgeFigures(const QVariantList &items, const QString &op, const QString &field, double delta) {
    const QString how = figureDisplay(op, field);
    if (how.isEmpty()) { setStatus(tr("%1 has no figure scale; nudge it in its own units").arg(op + QLatin1Char('.') + field)); return; }
    nudge(items, op, field, delta, -std::numeric_limits<double>::max(), std::numeric_limits<double>::max(), how);
}
void EngineService::nudge(const QVariantList &items, const QString &op, const QString &field, double delta, double lo, double hi, const QString &how) {
    if (!m_ready || items.isEmpty() || op.isEmpty() || field.isEmpty()) return;
    if (m_syncPending == 0) { m_syncDone = 0; m_syncFailed = 0; }
    for (const QVariant &v : items) {
        const QVariantMap it = v.toMap();
        const QString path = it.value(QStringLiteral("path")).toString();
        const int variant = it.value(QStringLiteral("variant")).toInt();
        if (path.isEmpty()) continue;
        if (path == m_path && variant == m_variant && m_imgid >= 0) {
            // The open photo: read the value the panel shows, move it, and
            // let the viewer follow through the ordinary edit path.
            double cur = 0, def = 0, mn = lo, mx = hi;
            bool figures = false, off = false;
            for (const QVariant &pv : m_params) {
                const QVariantMap m = pv.toMap();
                if (m.value(QStringLiteral("op")) != op || m.value(QStringLiteral("field")) != field) continue;
                def = m.value("reset", m.value("def")).toDouble();
                off = !m.value(QStringLiteral("enabled")).toBool();
                cur = off ? offStart(op, field, def) : m.value(QStringLiteral("value")).toDouble();
                const double pmin = m.value(QStringLiteral("min")).toDouble(), pmax = m.value(QStringLiteral("max")).toDouble();
                if (pmax > pmin) { mn = qMax(mn, pmin); mx = qMin(mx, pmax); }
                figures = !how.isEmpty() && pmax > pmin;
                if (figures) { mn = pmin; mx = pmax; }
                break;
            }
            beginUndoGroup();
            editBoundary();
            if (const QString other = offSibling(op, field); off && !other.isEmpty()) setParam(op, other, 0);
            setParam(op, field, figures ? fromFigure(how, toFigure(how, cur, mn, def, mx) + delta, mn, def, mx) : qBound(mn, cur + delta, mx));
            endUndoGroup();
            ++m_syncDone;
            continue;
        }
        ++m_syncPending;
        QMetaObject::invokeMethod(m_worker, "nudge", Qt::QueuedConnection, Q_ARG(QString, path), Q_ARG(int, variant),
                                  Q_ARG(QString, op), Q_ARG(QString, field), Q_ARG(double, delta), Q_ARG(double, lo), Q_ARG(double, hi), Q_ARG(int, 1024), Q_ARG(QString, how));
    }
    emit syncChanged();
    if (m_syncPending == 0) emit syncFinished(m_syncDone, m_syncFailed);
    else setStatus(m_syncPending == 1 ? tr("Adjusting one photo…") : tr("Adjusting %1 photos…").arg(m_syncPending));
}

// QML bindings hear a signal before any connect()ed slot does, so the
// version has to move before the emit, never in a slot of its own.
void EngineService::paramsTouched() {
    ++m_paramsVersion;
    emit paramsChanged();
}

QVariantList EngineService::paramsFor(const QString &op) const {
    if (m_byOpVersion != m_paramsVersion) {
        m_byOp.clear();
        for (const QVariant &v : m_params) m_byOp[v.toMap().value(QStringLiteral("op")).toString()] << v;
        m_byOpVersion = m_paramsVersion;
    }
    return m_byOp.value(op);
}

void EngineService::loadCurveHistogram(bool luma) {
    const QString op = luma ? QStringLiteral("omarawcurve") : QStringLiteral("rgbcurve");
    if (op != m_curveHistogramOp) { m_curveHistogramOp = op; m_curveHistogramSerial = -1; m_curveHistogram.clear(); emit curveHistogramChanged(); }
    if (m_imgid < 0 || !m_ready || m_renderSerial == 0) return;
    // A second render of the whole picture: made once per set of settings
    // (a zoom or pan changes nothing it shows), and never queued behind
    // another, so a drag does not stack them up on the engine's thread.
    if (m_curveHistogramSerial == m_paramsSerial || m_curveHistogramInFlight) return;
    m_curveHistogramSerial = m_paramsSerial;
    m_curveHistogramInFlight = true;
    QMetaObject::invokeMethod(m_worker, "inputHistogram", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(QString, op), Q_ARG(int, m_paramsSerial));
}

void EngineService::loadLensCandidates() {
    if (m_imgid < 0) return;
    QMetaObject::invokeMethod(m_worker, "lensCandidates", Qt::QueuedConnection, Q_ARG(int, m_imgid));
}

void EngineService::setLensOverride(const QString &lens) {
    editBoundary();
    if (m_imgid < 0) return;
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "setLens", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(QString, lens.trimmed()));
    refresh();
    requestRender();
}

QVariantList EngineService::curatedParams() {
    // kind: nullptr = slider (a switch for a bool field, a dropdown for an
    // enum); "file" = a text field holding a path, shown as a chooser.
    struct Row { const char *group, *op, *field, *label, *suffix; int decimals; const char *kind; };
    static const Row rows[] = {
        {"Basic", "channelmixerrgb", "temperature", "White balance", " K", 0},
        {"Basic", "channelmixerrgb", "tint", "Tint", "", 0},
        {"Basic", "exposure", "exposure", "Exposure", " EV", 2},
        {"Basic", "exposure", "black", "Black level", "", 3},
        {"Basic", "shadhi", "shadows", "Shadows", "", 0},
        {"Basic", "shadhi", "highlights", "Highlights", "", 0},
        {"Basic", "sigmoid", "middle_grey_contrast", "Contrast", "", 2},
        {"Basic", "sigmoid", "contrast_skewness", "Skew", "", 2},
        {"Basic", "filmicrgb", "white_point_source", "White relative exposure", " EV", 2},
        {"Basic", "filmicrgb", "black_point_source", "Black relative exposure", " EV", 2},
        {"Basic", "highlights", "mode", "Highlight reconstruction", "", 0},
        {"Basic", "highlights", "clip", "Highlight clip", "", 2},
        {"Basic", "hazeremoval", "strength", "Dehaze", "", 2},
        {"Basic", "hazeremoval", "distance", "Dehaze distance", "", 2},
        {"Color", "omarawgrade", "lift_H", "Lift hue", "°", 1},
        {"Color", "omarawgrade", "lift_C", "Lift chroma", "", 3},
        {"Color", "omarawgrade", "lift_Y", "Lift level", "", 3},
        {"Color", "omarawgrade", "gamma_H", "Gamma hue", "°", 1},
        {"Color", "omarawgrade", "gamma_C", "Gamma chroma", "", 3},
        {"Color", "omarawgrade", "gamma_Y", "Gamma level", "", 3},
        {"Color", "omarawgrade", "gain_H", "Gain hue", "°", 1},
        {"Color", "omarawgrade", "gain_C", "Gain chroma", "", 3},
        {"Color", "omarawgrade", "gain_Y", "Gain level", "", 3},
        {"Color", "omarawgrade", "offset_H", "Offset hue", "°", 1},
        {"Color", "omarawgrade", "offset_C", "Offset chroma", "", 3},
        {"Color", "omarawgrade", "offset_Y", "Offset level", "", 3},
        {"Color", "omarawgrade", "lum_mix", "Lum Mix", "", 0},
        {"Color", "colorbalancergb", "saturation_global", "Saturation", "", 2},
        {"Color", "colorbalancergb", "vibrance", "Vibrance", "", 2},
        {"Color", "colorbalancergb", "contrast", "Contrast", "", 2},
        {"Color", "colorbalancergb", "chroma_global", "Chroma", "", 2},
        {"Color", "colorbalancergb", "brilliance_global", "Brilliance", "", 2},
        {"Color", "colorbalancergb", "hue_angle", "Hue shift", "°", 0},
        {"Color", "colorin", "type", "Input profile", "", 0},
        {"Color", "colorin", "intent", "Rendering intent", "", 0},
        {"Color", "colorin", "normalize", "Gamut clipping", "", 0},
        {"Color", "colorin", "type_work", "Working profile", "", 0},
        {"Color", "monochrome", "size", "B&W filter size", "", 2},
        {"Color", "monochrome", "highlights", "B&W highlights", "", 2},
        {"Profile", "omarawprofile", "look", "Profile", "", 0},
        {"Profile", "omarawprofile", "amount", "Amount", "", 0},
        {"Profile", "omarawprofile", "filepath", "Profile LUT", "", 0, "file"},
        {"Profile", "omarawprofile", "colorspace", "LUT colour space", "", 0},
        {"Retouch", "omarawrepair", "file", "AI repairs", "", 0, "file"},
        {"Color", "lut3d", "filepath", "LUT file", "", 0, "file"},
        {"Color", "lut3d", "colorspace", "LUT colour space", "", 0},
        {"Color", "lut3d", "interpolation", "LUT interpolation", "", 0},
        {"Detail", "sharpen", "amount", "Sharpen amount", "", 2},
        {"Detail", "sharpen", "radius", "Sharpen radius", " px", 1},
        {"Detail", "demosaic", "demosaicing_method", "Demosaic method", "", 0},
        {"Detail", "demosaic", "color_smoothing", "Colour smoothing", "", 0},
        {"Detail", "demosaic", "green_eq", "Match greens", "", 0},
        {"Detail", "demosaic", "cs_enabled", "Capture sharpen", "", 0},
        {"Detail", "demosaic", "cs_radius", "Capture sharpen radius", "", 2},
        {"Detail", "denoiseprofile", "mode", "Denoise method", "", 0},
        {"Detail", "denoiseprofile", "strength", "Denoise strength", "", 2},
        {"Detail", "bilat", "detail", "Clarity", "", 2},
        {"Detail", "diffuse", "texture", "Texture", "", 0},
        {"Detail", "hotpixels", "strength", "Hot pixels", "", 2},
        {"Detail", "hotpixels", "threshold", "Hot pixel threshold", "", 3},
        {"Detail", "hotpixels", "markfixed", "Mark fixed pixels", "", 0},
        {"Detail", "cacorrect", "avoidshift", "Chromatic aberration: avoid colour shift", "", 0},
        {"Film", "omarawprint", "stock", "Print stock", "", 0},
        {"Film", "omarawprint", "strength", "Print strength", "", 0},
        {"Film", "omarawprint", "white", "Display white", "", 0},
        {"Film", "omarawprint", "paper", "Paper white", "", 0},
        {"Film", "omarawprint", "trim_r", "Red printer light", "", 2},
        {"Film", "omarawprint", "trim_g", "Green printer light", "", 2},
        {"Film", "omarawprint", "trim_b", "Blue printer light", "", 2},
        {"Film", "omarawprint", "gain_r", "Red density", "", 2},
        {"Film", "omarawprint", "gain_g", "Green density", "", 2},
        {"Film", "omarawprint", "gain_b", "Blue density", "", 2},
        {"Film", "omarawprint", "profile", "Camera profile tables", "", 0, "file"},
        {"Film", "grain", "strength", "Grain", "", 0},
        {"Film", "grain", "scale", "Grain size", "", 1},
        {"Film", "grain", "midtones_bias", "Grain mid-tone bias", "", 0},
        {"Film", "bloom", "strength", "Bloom strength", "", 0},
        {"Film", "bloom", "size", "Bloom size", "", 0},
        {"Film", "bloom", "threshold", "Bloom threshold", "", 0},
        {"Film", "omarawhalation", "strength", "Halation", "", 0},
        {"Film", "omarawhalation", "scatter", "Halation scatter", "", 0},
        {"Film", "omarawhalation", "dye", "Halation dye transmission", "", 0},
        {"Film", "omarawhalation", "boost", "Halation boost", "", 0},
        {"Film", "omarawhalation", "threshold", "Halation threshold", "", 0},
        {"Lens", "lens", "method", "Lens correction method", "", 0},
        {"Lens", "lens", "modify_flags", "Lens corrections", "", 0},
        {"Lens", "lens", "scale", "Lens correction scale", "", 2},
        {"Lens", "flip", "orientation", "Orientation", "", 0},
        {"Lens", "defringe", "op_mode", "Defringe mode", "", 0},
        {"Lens", "defringe", "radius", "Defringe radius", " px", 1},
        {"Lens", "defringe", "thresh", "Defringe threshold", "", 1},
        {"Lens", "ashift", "rotation", "Rotate", "°", 2},
        {"Lens", "ashift", "lensshift_v", "Vertical", "", 2},
        {"Lens", "ashift", "lensshift_h", "Horizontal", "", 2},
        {"Lens", "ashift", "cropmode", "Constrain crop", "", 0},
        {"Lens", "crop", "cx", "Crop left", "", 3},
        {"Lens", "crop", "cy", "Crop top", "", 3},
        {"Lens", "crop", "cw", "Crop right", "", 3},
        {"Lens", "crop", "ch", "Crop bottom", "", 3},
        {"Film", "vignette", "brightness", "Vignette", "", 2},
        {"Film", "vignette", "scale", "Vignette start", " %", 0},
        {"Film", "vignette", "falloff_scale", "Vignette fall-off", " %", 0},
        {"Film", "vignette", "saturation", "Vignette saturation", "", 2},
        {"Film", "vignette", "shape", "Vignette shape", "", 2},
    };
    QVariantList out;
    for (const Row &r : rows) {
        QVariantMap m;
        m[QStringLiteral("group")] = QString::fromLatin1(r.group);
        m[QStringLiteral("op")] = QString::fromLatin1(r.op);
        m[QStringLiteral("field")] = QString::fromLatin1(r.field);
        m[QStringLiteral("label")] = QString::fromLatin1(r.label);
        m[QStringLiteral("suffix")] = QString::fromUtf8(r.suffix);
        m[QStringLiteral("decimals")] = r.decimals;
        if (r.kind) m[QStringLiteral("kind")] = QString::fromLatin1(r.kind);

        if (const QString how = figureDisplay(QString::fromLatin1(r.op), QString::fromLatin1(r.field)); !how.isEmpty())
            m[QStringLiteral("display")] = how;
        // darktable declares no limits for the B&W filter's size (its own
        // mouse wheel keeps it to 0.5..3); an unbounded range cannot be a
        // slider, let alone a 0..100 figure.
        if (!qstrcmp(r.op, "monochrome") && !qstrcmp(r.field, "size")) { m[QStringLiteral("uiMin")] = 0.5; m[QStringLiteral("uiMax")] = 3.0; }
        out << m;
    }
    for (const auto &band : {QPair<const char *, const char *>("red", "Reds"), {"orange", "Oranges"},
                             {"yellow", "Yellows"}, {"green", "Greens"}, {"aqua", "Aquas"},
                             {"blue", "Blues"}, {"purple", "Purples"}, {"magenta", "Magentas"}})
        out << QVariantMap{{"group", "Color"}, {"op", "monochrome"}, {"field", QStringLiteral("mix_") + QLatin1String(band.first)},
            {"label", tr(band.second)}, {"suffix", ""}, {"decimals", 2}, {"display", "strength"}};
    for (const char *band : {"red", "orange", "yellow", "green", "cyan", "blue", "lavender", "magenta"}) {
        for (const char *channel : {"hue", "sat", "bright"}) {
            const QString c = QString::fromLatin1(channel);
            out << QVariantMap{{"group", "Color"}, {"op", "colorequal"}, {"field", c + QLatin1Char('_') + QLatin1String(band)},
                {"label", c == "hue" ? tr("Hue") : c == "sat" ? tr("Saturation") : tr("Brightness")},
                {"suffix", c == "hue" ? QString::fromUtf8("°") : QString()}, {"decimals", c == "hue" ? 0 : 2},
                               {"display", c == "hue" ? QString() : QStringLiteral("strength")}};
        }
    }
    for (const auto &entry : {QPair<const char *, const char *>("threshold", "Protect neutrals"), {"chroma_size", "Analysis radius"},
                             {"param_size", "Effect radius"}, {"smoothing_hue", "Hue smoothing"}, {"use_filter", "Guided filter"}})
        out << QVariantMap{{"group", "Color"}, {"op", "colorequal"}, {"field", QLatin1String(entry.first)},
            {"label", tr(entry.second)}, {"suffix", ""}, {"decimals", 2}};
    out << DevelopTools::parameters();
    out << ImageMatch::controls();
    return out;
}

