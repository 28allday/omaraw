#include "engineservice_worker.h"

QVariantMap EngineService::smartPreviewInfo(const QString &path) const { return OfflineStore::previews().info(path); }

void EngineService::setSmartPreviews(const QStringList &paths, bool keep) {
    if (paths.isEmpty()) return;
    if (!m_ready || m_offlineBusy) {
        if (keep) { m_pendingSmartPreviews.append(paths); m_pendingSmartPreviews.removeDuplicates(); }
        return;
    }
    QStringList unique = paths; unique.removeDuplicates();
    invalidateDetails(); m_smartJob = true;
    ++m_fileOperations; m_offlineBusy = true; m_offlineProgress = 0; m_offlineCancel.store(false);
    m_offlineStatus = keep ? tr("Building Smart Previews…") : tr("Checking originals before discarding Smart Previews…");
    emit offlineChanged();
    QMetaObject::invokeMethod(m_worker, "offlineCopies", Qt::QueuedConnection, Q_ARG(QStringList, unique), Q_ARG(bool, keep), Q_ARG(bool, true));
}

void EngineService::refreshSource() {
    m_sourceStamp.clear();
    if (!m_path.isEmpty()) load(m_path, m_variant);
    emit sourceChanged();
}

void EngineService::cancelOfflineCopies() {
    if (!m_offlineBusy) return;
    m_pendingSmartPreviews.clear();
    m_offlineCancel.store(true); m_offlineStatus = m_smartJob ? tr("Cancelling Smart Previews…") : tr("Cancelling offline copies…"); emit offlineChanged();
}

// What the open photo's source looks like: its kind (original, offline copy,
// smart preview, missing) and the file's size and date. A change reopens it.
QString EngineService::sourceStamp(const QString &path, QString *kindOut) const {
    const QFileInfo original(path);
    const auto full = offlineInfo(path), smart = smartPreviewInfo(path);
    const QString kind = original.isFile() && original.isReadable() ? QStringLiteral("original")
        : full.value("available").toBool() ? QStringLiteral("offline-copy")
        : smart.value("available").toBool() ? QStringLiteral("smart-preview") : QStringLiteral("missing");
    if (kindOut) *kindOut = kind;
    return kind + ':' + QString::number(original.size()) + ':' + QString::number(original.lastModified().toMSecsSinceEpoch())
        + ':' + smart.value("path").toString() + ':' + full.value("path").toString();
}

// OmaRAW itself rewrote the file's metadata (in-file XMP): the pixels are the
// same, so the open photo is not reopened as if something else had changed it.
void EngineService::sourceRewritten(const QString &path) {
    const bool open = path == m_path && !m_sourceStamp.isEmpty();
    if (!open && m_lastAuto.path != path) return;
    const QString stamp = sourceStamp(path);
    if (open) m_sourceStamp = stamp;
    if (m_lastAuto.path == path) m_lastAuto.sourceStamp = stamp;
}

// Leaving a photo cancels the render that ends a drag. Its last frame then
// stands in for the thumbnail, so the photo is still marked as edited.
void EngineService::flushEdited() {
    if (!m_dirty || m_imgid < 0 || m_plain.isNull()) return;
    m_dirty = false;
    emit editedRender(m_path, m_variant, m_plain, m_renderFlags);
}

void EngineService::load(const QString &path, int variant) {
    QString kind;
    const QString stamp = sourceStamp(path, &kind);
    // Already open (or opening), or it failed to open and nothing about its
    // file has changed since: trying again every two seconds would only
    // reset the whole view and repeat the same error.
    if (path == m_path && variant == m_variant && (m_imgid >= 0 || m_busy || m_openFailed) && stamp == m_sourceStamp) return;
    // Only a real (re)open forgets what belonged to the photo: the source
    // timer calls load() every two seconds and must not wipe undo groups.
    // Undo groups belong to a photo's history, which outlives this window:
    // the one being left keeps its groups, the one opening gets its own back.
    storeGroups();
    m_innerSteps.clear(); m_groupFrom = -1; m_jumpTarget = -1; m_readIsJump = false;
    for (const QVariant &v : m_savedGroups.value(groupKey(path, variant)).toList()) m_innerSteps.insert(v.toInt());
    m_printHeld.clear();                      // held for the photo it was taken on
    { QMutexLocker l(&m_imageMutex); m_measured = QImage(); }   // no meters from the last photo
    m_openFailed = false;
    m_sourceStamp = stamp;
    if (m_sourceKind != kind) { m_sourceKind = kind; QMetaObject::invokeMethod(this, [this] { emit sourceChanged(); }, Qt::QueuedConnection); }
    if (path == m_path && variant == m_variant && m_snapshotId > 0) {
        // A drive/source change reloads the same photo. Keep its selected
        // snapshot and saved overview while cancelling the old native render;
        // otherwise the source timer dismisses comparison as it goes offline.
        ++m_snapshotGeneration;
        m_snapshotEngineId = -1; m_snapshotFullW = m_snapshotFullH = 0;
        { QMutexLocker lock(&m_imageMutex); m_snapshotView = {}; }
        ++m_snapshotSerial;
        m_snapshotStatus = tr("Snapshot detail unavailable. Showing saved preview.");
        m_detailLayers[1].view = {}; m_detailLayers[1].requestedScale = 0;
        QMetaObject::invokeMethod(m_worker, "clearSnapshot", Qt::QueuedConnection);
        emit snapshotChanged();
    } else clearSnapshotComparison();
    invalidatePreview();
    m_geometryStatus.clear(); emit geometryChanged();
    ColourPipeline::instance().setPrimaryGradeInteractive(this, false);
    for (const auto &connection : std::as_const(m_previewEditors)) disconnect(connection);
    m_previewEditors.clear();
    m_interactivePreviewSized = false;
    m_previewParamsDeferred = false;
    m_editKey.clear();
    m_labMasterKnown = false;
    // An Auto search still under way ends on the photo it started on, and
    // an Undo held for it belonged to that photo.
    cancelAuto();
    m_heldSteps = 0;
    flushEdited();
    m_sinceLoad.start();
    m_path = path;
    m_variant = variant;
    m_imgid = -1;
    m_dirty = false;
    m_toolState.clear(); emit toolStateChanged();
    { QMutexLocker l(&m_imageMutex); m_image = QImage(); m_plain = QImage(); m_original = QImage(); m_viewImage = QImage(); m_displayImage = QImage(); m_originalView = QImage(); m_linearImage = QImage(); }
    rebuildScope(); requestRawClipping();
    setRetouchPreviewScale(-1);
    m_originalRequested = false; ++m_originalGeneration;
    m_originalFullW = m_originalFullH = 0;
    m_detailLayers[1].view = {};
    emit originalChanged();
    m_basecurveOn = false;
    m_params.clear(); m_history.clear(); m_historyEnd = 0; m_locals.clear(); m_activeLocal = -1; m_activeShape = 0;
    if (m_fullW || m_fullH) { m_fullW = m_fullH = 0; emit fullSizeChanged(); }
    if (!m_lensProfile.isEmpty()) { m_lensProfile.clear(); emit lensProfileChanged(); }
    if (!m_cameraProfileState.isEmpty()) { m_cameraProfileState.clear(); emit cameraProfileStateChanged(); }
    if (!m_lensCandidates.isEmpty()) { m_lensCandidates.clear(); emit lensCandidatesChanged(); }
    emit imageChanged();
    // The tools keep the last photo's rows until these are read, a moment
    // later: emptied here, every slider was taken down and built again.
    if (!m_ready || path.isEmpty()) paramsTouched();
    emit historyChanged(); emit renderedChanged(); emit localsChanged(); emit activeLocalChanged(); emit activeShapeChanged();
    rebuildMask();
    if (!m_ready || path.isEmpty()) return;
    ++m_pending; setBusy(true);
    QMetaObject::invokeMethod(m_worker, "open", Qt::QueuedConnection, Q_ARG(QString, path), Q_ARG(int, variant));
}

void EngineService::duplicateImage(const QString &path, int variant) {
    if (!m_ready) { emit imageDuplicated(path, variant, -1, tr("engine not ready")); return; }
    ++m_fileOperations;
    QMetaObject::invokeMethod(m_worker, "duplicate", Qt::QueuedConnection, Q_ARG(QString, path), Q_ARG(int, variant));
}

void EngineService::removeImage(const QString &path, int variant) {
    if (!m_ready) { emit imageRemoved(path, variant, tr("engine not ready")); return; }
    ++m_fileOperations;
    QMetaObject::invokeMethod(m_worker, "remove", Qt::QueuedConnection, Q_ARG(QString, path), Q_ARG(int, variant));
}

void EngineService::relinkFolder(const QString &oldDir, const QString &newDir) {
    if (!m_ready) { emit folderRelinked(oldDir, newDir, QString()); return; } // nothing to move yet
    ++m_fileOperations;
    QMetaObject::invokeMethod(m_worker, "relink", Qt::QueuedConnection, Q_ARG(QString, oldDir), Q_ARG(QString, newDir));
}

void EngineService::moveImage(const QString &oldPath, const QString &newPath) {
    if (!m_ready) { emit imageMoved(oldPath, newPath, QString()); return; }   // nothing to carry yet
    ++m_fileOperations;
    QMetaObject::invokeMethod(m_worker, "move", Qt::QueuedConnection, Q_ARG(QString, oldPath), Q_ARG(QString, newPath));
}

void EngineService::swapVersions(const QString &path, int a, int b) {
    if (!m_ready) { emit versionsSwapped(path, a, b, tr("engine not ready")); return; }
    ++m_fileOperations;
    QMetaObject::invokeMethod(m_worker, "swap", Qt::QueuedConnection, Q_ARG(QString, path), Q_ARG(int, a), Q_ARG(int, b));
}

void EngineService::pushProof() {
    QMetaObject::invokeMethod(m_worker, "setProof", Qt::QueuedConnection,
                              // False colour replaces the picture, so the gamut warning's
                              // paint would only be counted as a colour band at 100%.
                              Q_ARG(QString, proofing() ? m_proofProfile : QString()), Q_ARG(int, m_proofIntent), Q_ARG(bool, m_proofGamut && m_scopeMode != 4));
    emit proofChanged();
    requestRender();
    requestSnapshot();
    if (m_originalRequested) requestOriginal();
}

void EngineService::setProofOn(bool on) {
    { QMutexLocker l(&m_imageMutex); if (on == m_proofOn) return; m_proofOn = on; }
    pushProof();
}

void EngineService::setProofProfile(const QString &pathOrUrl) {
    QString p = pathOrUrl;
    if (p.startsWith(QLatin1String("file:"))) p = QUrl(p).toLocalFile();
    {
        QMutexLocker l(&m_imageMutex);
        if (p == m_proofProfile) return;
        m_proofProfile = p;
        if (!p.isEmpty()) m_proofOn = true;
    }
    m_proofName = Proof::profileName(p);
    pushProof();
}

void EngineService::setProofIntent(int i) { i = qBound(0, i, 3); if (i == m_proofIntent) return; m_proofIntent = i; pushProof(); }
void EngineService::setProofGamutWarning(bool on) { if (on == m_proofGamut) return; m_proofGamut = on; pushProof(); }

QString EngineService::originalSource() const {
    if (m_imgid < 0 || m_original.isNull()) return QString();
    return QStringLiteral("image://engine-original/%1?g=%2&display=%3").arg(m_imgid).arg(m_originalSerial).arg(DisplayColour::instance().revision())
        + (m_scopeMode == 4 ? QStringLiteral("&scope=false") : QString());
}

void EngineService::renderOriginal() {
    if (m_imgid < 0 || !m_ready) return;
    clearSnapshotComparison();
    requestOriginal();
}

void EngineService::requestOriginal() {
    if (m_imgid < 0 || !m_ready) return;
    m_originalRequested = true; ++m_originalGeneration;
    ++m_pending; setBusy(true);
    const double f = m_zoom > 0 ? m_zoom : 1.0;
    int w = qMax(1, int(m_viewW * f)), h = qMax(1, int(m_viewH * f));
    const int cap = 4096;
    if (qMax(w, h) > cap) { const double s = double(cap) / qMax(w, h); w = int(w * s); h = int(h * s); }
    QMetaObject::invokeMethod(m_worker, "renderOriginal", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, m_originalGeneration), Q_ARG(int, w), Q_ARG(int, h));
}

QString EngineService::snapshotSource() const {
    return m_snapshotId > 0 && !m_snapshotView.isNull()
        ? QStringLiteral("image://engine/_snapshot/%1?g=%2&display=%3").arg(m_snapshotId).arg(m_snapshotSerial).arg(DisplayColour::instance().revision())
              + (m_scopeMode == 4 ? QStringLiteral("&scope=false") : QString()) : QString();
}
void EngineService::compareSnapshot(int id, const QVariantList &values) {
    if (id <= 0 || values.isEmpty() || m_imgid < 0 || !m_ready) { clearSnapshotComparison(); return; }
    if (id == m_snapshotId) return;
    clearSnapshotComparison();
    m_snapshotId = id; m_snapshotValues = values;
    invalidateDetails();
    requestSnapshot();
}
void EngineService::requestSnapshot() {
    if (!m_snapshotId || m_imgid < 0) return;
    ++m_snapshotGeneration;
    m_snapshotStatus = tr("Loading snapshot detail…");
    emit snapshotChanged();
    ++m_pending; setBusy(true);
    QMetaObject::invokeMethod(m_worker, "renderSnapshot", Qt::QueuedConnection,
        Q_ARG(int, m_imgid), Q_ARG(int, m_snapshotGeneration.load()), Q_ARG(int, m_snapshotId), Q_ARG(QVariantList, m_snapshotValues));
}
void EngineService::clearSnapshotComparison() {
    if (!m_snapshotId) return;
    ++m_snapshotGeneration;
    m_snapshotId = 0; m_snapshotEngineId = -1; m_snapshotValues.clear();
    m_snapshotFullW = m_snapshotFullH = 0; m_snapshotStatus.clear();
    { QMutexLocker lock(&m_imageMutex); m_snapshotView = {}; }
    m_detailLayers[1].view = {}; m_detailLayers[1].requestedScale = 0;
    invalidateDetails();
    QMetaObject::invokeMethod(m_worker, "clearSnapshot", Qt::QueuedConnection);
    emit snapshotChanged();
    rebuildDetails();
}

void EngineService::setMaskShown(bool on) {
    if (on == m_maskShown) return;
    m_maskShown = on;
    emit maskChanged();
    rebuildMask();
}

// Native coverage includes range selection, shape composition, opacity,
// refinement and downstream geometry. Colour/overlay strength stay local.
void EngineService::rebuildMask() {
    if (!m_maskShown || m_activeLocal < 0) {
        m_maskCoverage = QImage();
        m_maskCoverageFor = -1;
        QMutexLocker l(&m_imageMutex);
        if (m_mask.isNull()) return;
        m_mask = QImage();
        l.unlock();
        ++m_maskSerial;
        emit maskSourceChanged();
        return;
    }
    if (m_maskCoverageFor != m_activeLocal || m_maskCoverageSerial != m_renderSerial) {
        if (m_maskCoveragePending || m_imgid < 0) return;
        const QImage render = imageCopy();
        if (render.isNull()) return;
        m_maskCoveragePending = true;
        ++m_pending; setBusy(true);
        QMetaObject::invokeMethod(m_worker, "renderMaskCoverage", Qt::QueuedConnection, Q_ARG(int, m_imgid),
                                  Q_ARG(int, m_activeLocal), Q_ARG(int, m_renderSerial), Q_ARG(int, render.width()), Q_ARG(int, render.height()));
        return;   // paintMask runs when it lands
    }
    paintMask();
}

void EngineService::paintMask() {
    const QImage render = imageCopy();
    if (render.isNull() || !m_maskShown || m_activeLocal < 0) return;
    QImage overlay;
    if (m_maskCoverageFor == m_activeLocal && !m_maskCoverage.isNull()) {
        overlay = QImage(m_maskCoverage.size(), QImage::Format_ARGB32_Premultiplied);
        const QColor colour(m_maskColour);
        for (int y = 0; y < overlay.height(); ++y) {
            const float *coverage = reinterpret_cast<const float *>(m_maskCoverage.constScanLine(y));
            QRgb *row = reinterpret_cast<QRgb *>(overlay.scanLine(y));
            for (int x = 0; x < overlay.width(); ++x) {
                const float a = qBound(0.f, coverage[4*x] * float(m_maskStrength), 1.f);
                row[x] = qRgba(int(colour.red()*a), int(colour.green()*a), int(colour.blue()*a), int(255*a));
            }
        }
    }
    { QMutexLocker l(&m_imageMutex); m_mask = overlay; }
    ++m_maskSerial;
    emit maskSourceChanged();
}

QString EngineService::maskSource() const {
    if (!m_maskShown || m_mask.isNull()) return QString();
    return QStringLiteral("image://mask/%1?g=%2").arg(m_imgid).arg(m_maskSerial);
}

void EngineService::setClippingShown(bool on) {
    if (on == m_clippingShown) return;
    m_clippingShown = on;
    rebuildClipping();
}

QString EngineService::clippingSource() const {
    if (!m_clippingShown || m_clipping.isNull()) return QString();
    return QStringLiteral("image://clipping/%1?g=%2").arg(m_imgid).arg(m_clippingSerial);
}

// Highlights: any channel at the top. Shadows: every channel at the
// bottom. The shares come from a small copy every render; the overlay
// itself is built at render size only while it is showing.
// What the meters read: while soft proofing, the proofed picture without the
// gamut paint (as the histogram and scopes do), otherwise the plain render.
QImage EngineService::meteredImage() const {
    QMutexLocker l(&m_imageMutex);
    if (proofing() && !m_measured.isNull()) return m_measured;
    return m_plain.isNull() ? m_image : m_plain;
}

void EngineService::rebuildClipping() {
    const QImage metered = meteredImage();
    if (metered.isNull()) { m_clipHi = 0; m_clipLo = 0; { QMutexLocker l(&m_imageMutex); m_clipping = QImage(); } emit clippingChanged(); return; }
    const QImage small = metered.convertToFormat(QImage::Format_RGB32).scaled(256, 256, Qt::IgnoreAspectRatio, Qt::FastTransformation);
    long hi = 0, lo = 0;
    for (int y = 0; y < small.height(); ++y) {
        const QRgb *line = reinterpret_cast<const QRgb *>(small.constScanLine(y));
        for (int x = 0; x < small.width(); ++x) {
            const int mx = qMax(qRed(line[x]), qMax(qGreen(line[x]), qBlue(line[x])));
            if (mx >= 254) ++hi;
            else if (mx <= 2) ++lo;
        }
    }
    const double n = double(small.width()) * small.height();
    m_clipHi = 100.0 * hi / n; m_clipLo = 100.0 * lo / n;
    QImage overlay;
    if (m_clippingShown) {
        const QImage src = metered.convertToFormat(QImage::Format_RGB32);
        overlay = QImage(src.size(), QImage::Format_ARGB32_Premultiplied);
        overlay.fill(Qt::transparent);
        const QRgb red = qPremultiply(qRgba(255, 40, 40, 220)), blue = qPremultiply(qRgba(40, 90, 255, 220));
        for (int y = 0; y < src.height(); ++y) {
            const QRgb *in = reinterpret_cast<const QRgb *>(src.constScanLine(y));
            QRgb *out = reinterpret_cast<QRgb *>(overlay.scanLine(y));
            for (int x = 0; x < src.width(); ++x) {
                const int mx = qMax(qRed(in[x]), qMax(qGreen(in[x]), qBlue(in[x])));
                if (mx >= 254) out[x] = red;
                else if (mx <= 2) out[x] = blue;
            }
        }
    }
    { QMutexLocker l(&m_imageMutex); m_clipping = overlay; }
    ++m_clippingSerial;
    emit clippingChanged();
}

QImage ClippingImageProvider::requestImage(const QString &id, QSize *size, const QSize &requestedSize) {
    Q_UNUSED(id) Q_UNUSED(requestedSize)
    const QImage img = m_svc->clippingCopy();
    if (size) *size = img.size();
    return img;
}

QImage MaskImageProvider::requestImage(const QString &id, QSize *size, const QSize &requestedSize) {
    Q_UNUSED(id) Q_UNUSED(requestedSize)
    const QImage img = m_svc->maskCopy();
    if (size) *size = img.size();
    return img;
}

QImage EngineOriginalProvider::requestImage(const QString &id, QSize *size, const QSize &requestedSize) {
    Q_UNUSED(requestedSize)
    const QImage img = id.contains(QLatin1String("scope=false")) ? EngineService::falseColourOf(m_svc->originalViewCopy()) : m_svc->originalViewCopy();
    if (size) *size = img.size();
    return id.contains(QLatin1String("scope=false")) ? img : DisplayColour::instance().convert(img);
}

QString EngineService::renderSource() const {
    if (m_imgid < 0 || m_image.isNull()) return QString();
    return QStringLiteral("image://engine/%1?g=%2&display=%3").arg(m_imgid).arg(m_renderSerial).arg(DisplayColour::instance().revision())
        + (m_scopeMode == 4 ? QStringLiteral("&scope=false") : QString());
}

QImage EngineService::displayCopy() {
    const int revision = DisplayColour::instance().revision();
    QImage view;
    {
        QMutexLocker l(&m_imageMutex);
        if (m_displayRevision == revision && !m_displayImage.isNull()) return m_displayImage;
        view = m_viewImage;
    }
    const QImage display = DisplayColour::instance().convert(view);
    QMutexLocker l(&m_imageMutex);
    if (view.cacheKey() == m_viewImage.cacheKey()) { m_displayImage = display; m_displayRevision = revision; }
    return display;
}

QImage EngineImageProvider::requestImage(const QString &id, QSize *size, const QSize &requestedSize) {
    Q_UNUSED(id) Q_UNUSED(requestedSize)
    if(id.startsWith("_match/")) {
        const QImage img=static_cast<ImageMatchService *>(m_svc->imageMatch())->image(id.section('/',1,1));
        if(size) *size=img.size();
        return DisplayColour::instance().convert(img);
    }
    if (id.startsWith("_denoise/")) {
        const auto img = static_cast<DenoiseService *>(m_svc->denoise())->previewCopy(id.startsWith("_denoise/after/"));
        if (size) *size = img.size();
        return DisplayColour::instance().convert(img);
    }
    if (id.startsWith("_ai/")) {
        const QImage img = static_cast<AiService *>(m_svc->ai())->previewCopy();
        if (size) *size = img.size();
        return DisplayColour::instance().convert(img);
    }
    if (id.startsWith("_snapshot/")) {
        const bool falseColour = id.contains(QLatin1String("scope=false"));
        const QImage img = falseColour ? EngineService::falseColourOf(m_svc->snapshotViewCopy()) : m_svc->snapshotViewCopy();
        if (size) *size = img.size();
        return falseColour ? img : DisplayColour::instance().convert(img);
    }
    if (id.startsWith("_scope/")) {
        const QImage img = m_svc->scopeCopy();
        if (size) *size = img.size();
        return img;
    }
    if (id.startsWith("_rawclip/")) {
        const QImage img = m_svc->rawClippingCopy();
        if (size) *size = img.size();
        return img;
    }
    if(id.startsWith("_retouch/")) {
        const QImage img=m_svc->retouchPreviewCopy();if(size)*size=img.size();return DisplayColour::instance().convert(img);
    }
    if (id.contains(QLatin1String("scope=false"))) { const QImage img = m_svc->falseColourView(); if (size) *size = img.size(); return img; }
    const QImage img = m_svc->displayCopy();
    if (size) *size = img.size();
    return img;
}

void EngineService::setScopeMode(int mode) {
    mode = qBound(0, mode, 4);
    if (mode == m_scopeMode) return;
    const bool repaint = mode == 4 || m_scopeMode == 4;
    m_scopeMode = mode;
    rebuildScope();
    // False colour changes what the viewer's own sources deliver, and
    // whether the proof carries the gamut warning's paint.
    if (repaint && proofing() && m_proofGamut) pushProof();
    if (repaint) { emit renderedChanged(); emit detailChanged(); emit originalChanged(); emit snapshotChanged(); }
}
void EngineService::toggleFalseColour() {
    if (m_scopeMode == 4) { setScopeMode(m_scopeBefore); return; }
    m_scopeBefore = m_scopeMode;
    setScopeMode(4);
}
void EngineService::setScopeExpanded(bool expanded) {
    if (expanded == m_scopeExpanded) return;
    m_scopeExpanded = expanded;
    rebuildScope();
}
void EngineService::setRetouchPreviewScale(int scale) {
    scale=qBound(-1,scale,16);if(scale==m_retouchPreviewScale)return;
    m_retouchPreviewScale=scale;requestRetouchPreview();
}
QString EngineService::retouchPreviewSource() const {
    return m_retouchPreviewScale>=0 && !m_retouchPreviewImage.isNull()?QString("image://engine/_retouch/%1").arg(m_retouchPreviewSerial):QString();
}
void EngineService::requestRetouchPreview() {
    ++m_retouchPreviewSerial;
    {QMutexLocker l(&m_imageMutex);m_retouchPreviewImage=QImage();}
    if(m_retouchPreviewScale>=0 && m_imgid>=0 && !m_image.isNull()) {
        const QSize size=m_image.size().scaled(1200,1200,Qt::KeepAspectRatio);
        QMetaObject::invokeMethod(m_worker,"retouchPreview",Qt::QueuedConnection,Q_ARG(int,m_imgid),Q_ARG(int,m_generation.load()),Q_ARG(int,m_retouchPreviewSerial),Q_ARG(int,m_retouchPreviewScale),Q_ARG(int,size.width()),Q_ARG(int,size.height()));
    }
    emit retouchPreviewChanged();
}
void EngineService::setRawClippingShown(bool shown) {
    if (shown==m_rawClippingShown) return;
    m_rawClippingShown=shown;
    requestRawClipping();
}
QString EngineService::rawClippingSource() const {
    return m_rawClippingShown && !m_rawClippingImage.isNull() ? QString("image://engine/_rawclip/%1").arg(m_rawClippingSerial) : QString();
}
void EngineService::requestRawClipping() {
    ++m_rawClippingSerial;
    { QMutexLocker l(&m_imageMutex); m_rawClippingImage=QImage(); }
    m_rawClippingStatus.clear();
    if (m_rawClippingShown && m_imgid>=0 && !m_image.isNull()) {
        const QSize size=m_image.size().scaled(1000,1000,Qt::KeepAspectRatio);
        m_rawClippingStatus=tr("Reading sensor clipping…");
        QMetaObject::invokeMethod(m_worker,"rawClipping",Qt::QueuedConnection,Q_ARG(int,m_imgid),Q_ARG(int,m_generation.load()),
            Q_ARG(int,m_rawClippingSerial),Q_ARG(int,size.width()),Q_ARG(int,size.height()),Q_ARG(bool,m_cropMode));
    }
    emit rawClippingChanged();
}
QString EngineService::scopeSource() const {
    return m_scopeMode && !m_scopeImage.isNull() ? QString("image://engine/_scope/%1").arg(m_scopeSerial) : QString();
}
// False colour reads the finished view, including proof but excluding
// gamut-warning paint, at both overview and native detail sizes.
QImage EngineService::falseColourOf(const QImage &base) {
    if (base.isNull()) return base;
    return FalseColour::map(base.format() == QImage::Format_ARGB32 || base.format() == QImage::Format_RGB32 ? base : ColourPipeline::srgb8(base));
}
QImage EngineService::falseColourView() const { return falseColourOf(meteredImage()); }
QImage EngineService::falseColourDetail(const QString &key) const {
    const QImage tile = detailImage(key);
    return tile.isNull() ? tile : FalseColour::map(ColourPipeline::srgb8(tile));
}
void EngineService::rebuildScope() {
    if (m_scopeMode == 4) { const QImage base = meteredImage();
        m_falseColourBands = FalseColour::shares(base.format() == QImage::Format_ARGB32 || base.format() == QImage::Format_RGB32 ? base : ColourPipeline::srgb8(base)); }
    else m_falseColourBands.clear();
    const QImage scope = DevelopScopes::render(m_measured.isNull() ? m_image : m_measured, m_scopeMode, m_scopeExpanded);
    { QMutexLocker l(&m_imageMutex); m_scopeImage = scope; }
    ++m_scopeSerial;
    emit scopeChanged();
}

void EngineService::clearRetainedDetails() {
    QMutexLocker lock(&m_imageMutex);
    m_retainedDetailImages.clear();
    m_retainedDetailTiles[0].clear(); m_retainedDetailTiles[1].clear();
    m_detailCache.setMaxCost(m_detailBudgetKiB);
}
void EngineService::releaseRetainedDetailsIfReady() {
    if (m_retainedDetailImages.isEmpty() || m_busy || m_detailPending) return;
    bool complete = true;
    {
        QMutexLocker lock(&m_imageMutex);
        for (int index = 0; index < 2; ++index)
            for (const auto &rect : m_detailLayers[index].wanted)
                if (!m_detailCache.contains(detailKey(rect, index))) complete = false;
    }
    if (complete) {
        clearRetainedDetails();
        // Refill any outer tiles deferred while both generations shared the
        // budget. The replacement set is already complete and visible.
        QTimer::singleShot(0, this, &EngineService::rebuildDetails);
    }
}
void EngineService::retainVisibleDetails() {
    if (m_retainedDetailImages.isEmpty()) {
        const QVariantList visible[] = {plainDetailTilesFor(0), plainDetailTilesFor(1)};
        QMutexLocker lock(&m_imageMutex);
        int cost = 0;
        for (int index = 0; index < 2; ++index) for (const auto &tile : visible[index]) {
            const QString key = QUrl(tile.toMap().value(QStringLiteral("source")).toString()).path().mid(1);
            const QImage *image = m_detailCache.object(key);
            if (!image) continue;
            const int bytes = int((image->sizeInBytes() + 1023) / 1024);
            if (cost + bytes > m_detailBudgetKiB / 2) continue;
            m_retainedDetailImages.insert(key, *image);
            m_retainedDetailTiles[index] << tile;
            cost += bytes;
        }
        m_detailCache.setMaxCost(m_detailBudgetKiB - cost);
        m_retainedDetailRevision = m_generation.load();
    }
}
void EngineService::invalidateDetails(bool preserve) {
    if (!preserve) clearRetainedDetails();
    else retainVisibleDetails();
    ++m_detailGeneration;
    m_pendingDetailKey.clear();
    m_detailLimited = false;
#ifdef OMARAW_ENGINE
    oma_engine_cancel_preview();
#endif
    for (auto &layer : m_detailLayers) layer.wanted.clear();
    { QMutexLocker lock(&m_imageMutex); m_detailCache.clear(); }
    emit detailChanged();
}

void EngineService::setDetailView(double x, double y, double width, double height, double scale) {
    setDetailLayer(0, x, y, width, height, scale);
}
void EngineService::setViewerActive(QObject *viewer, bool active) {
    if (!viewer) return;
    if (active) { m_activeViewer = viewer; return; }
    // Develop and Output share this service. A hidden viewer must not erase
    // the visible viewer's requests when their visibility signals cross.
    if (m_activeViewer != viewer) return;
    m_activeViewer.clear();
    setDetailView(0, 0, 0, 0, 0);
    setOriginalDetailView(0, 0, 0, 0, 0);
}
void EngineService::setOriginalDetailView(double x, double y, double width, double height, double scale) {
    setDetailLayer(1, x, y, width, height, scale);
}
void EngineService::setDetailLayer(int index, double x, double y, double width, double height, double scale) {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(width) || !std::isfinite(height) || !std::isfinite(scale)) return;
    auto &layer = m_detailLayers[index];
    const QRectF view = QRectF(x, y, qMax(0.0, width), qMax(0.0, height)).intersected(QRectF(0, 0, 1, 1));
    scale = view.isEmpty() ? 0 : qBound(0.0, scale, 1.0);
    if (layer.view == view && qFuzzyCompare(layer.requestedScale, scale)) return;
    // Zoom/pan changes the viewport, not the photo. Keep its last complete
    // detail at the same image coordinates until the new visible set lands.
    // It shares the existing budget with the replacement, just like edits.
    if (scale > 0) retainVisibleDetails();
    else clearRetainedDetails();
    layer.view = view; layer.requestedScale = scale;
    rebuildDetails();
}
QString EngineService::detailKey(const QRect &rect, int index) const {
    return QStringLiteral("%1:%2:%3:%4:%5:%6:%7:%8").arg(index).arg(m_generation.load())
        .arg(index ? m_snapshotGeneration.load() : 0)
        .arg(qRound(m_detailLayers[index].scale * 1000000)).arg(rect.x()).arg(rect.y()).arg(rect.width()).arg(rect.height());
}
void EngineService::rebuildDetails() {
    m_detailLimited = false;
    for (int index = 0; index < 2; ++index) {
        auto &layer = m_detailLayers[index];
        layer.wanted.clear();
        layer.width = index ? (m_snapshotId ? m_snapshotFullW : m_originalFullW) : m_fullW;
        layer.height = index ? (m_snapshotId ? m_snapshotFullH : m_originalFullH) : m_fullH;
        if (m_imgid < 0 || layer.width <= 0 || layer.height <= 0 || layer.view.isEmpty() || layer.requestedScale <= 0 || (index && m_cropMode)) continue;
        layer.scale = qMin(1.0, std::pow(2.0, std::ceil(std::log2(layer.requestedScale))));
        const int width = qMax(1, int(std::floor(layer.width * layer.scale)));
        const int height = qMax(1, int(std::floor(layer.height * layer.scale)));
        const QRect view = QRectF(layer.view.x() * width, layer.view.y() * height, layer.view.width() * width, layer.view.height() * height)
            .toAlignedRect().intersected(QRect(0, 0, width, height));
        for (int y = view.top() / 512 * 512; y <= view.bottom(); y += 512)
            for (int x = view.left() / 512 * 512; x <= view.right(); x += 512)
                layer.wanted << QRect(x, y, qMin(512, width - x), qMin(512, height - y));
        const QPoint centre = view.center();
        std::sort(layer.wanted.begin(), layer.wanted.end(), [centre](const QRect &a, const QRect &b) {
            return (a.center() - centre).manhattanLength() < (b.center() - centre).manhattanLength();
        });
        if (layer.wanted.size() > 120) { layer.wanted.resize(120); m_detailLimited = true; }
    }
    // Both float layers share one cache. A working set larger than that
    // cache endlessly re-renders tiles evicted by the next tile. Keep the
    // nearest native tiles from each view, fairly, within the actual budget.
    // The existing overview remains underneath the unselected outer area.
    QList<QRect> selected[2];
    {
        QMutexLocker lock(&m_imageMutex);
        qint64 remaining = m_detailCache.maxCost();
        const int count = qMax(m_detailLayers[0].wanted.size(), m_detailLayers[1].wanted.size());
        for (int i = 0; i < count; ++i) for (int index = 0; index < 2; ++index) {
            const auto &wanted = m_detailLayers[index].wanted;
            if (i >= wanted.size()) continue;
            const QRect rect = wanted[i];
            const qint64 cost = (qint64(rect.width()) * rect.height() * 16 + 1023) / 1024;
            if (cost > remaining) { m_detailLimited = true; continue; }
            selected[index] << rect; remaining -= cost;
        }
        for (int index = 0; index < 2; ++index) {
            m_detailLayers[index].wanted = std::move(selected[index]);
            // Protect retained visible tiles from older off-screen entries
            // while the newly exposed parts of a pan are being rendered.
            for (const auto &rect : m_detailLayers[index].wanted) m_detailCache.object(detailKey(rect, index));
        }
    }
    // Panning within a tile or revealing the comparison pane can leave the
    // in-flight tile useful. Keep it, including its queued generation,
    // instead of cancelling the pixelpipe and throwing away its cache.
    if (m_detailPending && !m_pendingDetailKey.isEmpty()) {
        bool wanted = false;
        for (int index = 0; index < 2; ++index)
            for (const auto &rect : m_detailLayers[index].wanted)
                if (detailKey(rect, index) == m_pendingDetailKey) wanted = true;
        if (!wanted) {
            ++m_detailGeneration;
            m_pendingDetailKey.clear();
#ifdef OMARAW_ENGINE
            oma_engine_cancel_preview();
#endif
        }
    }
    releaseRetainedDetailsIfReady();
    emit detailChanged();
    renderNextDetail();
}
void EngineService::renderNextDetail() {
    if (previewEditing() || autoRunning()) return;
    if (!m_ready || m_imgid < 0 || m_busy || m_exporting || m_syncPending || m_fileOperations || m_detailPending) return;
    // Alternate corresponding current/before tiles so either side appears
    // progressively, even when both views request many native tiles.
    const int count = qMax(m_detailLayers[0].wanted.size(), m_detailLayers[1].wanted.size());
    for (int i = 0; i < count; ++i) for (int index = 0; index < 2; ++index) {
        const auto &layer = m_detailLayers[index];
        if (i >= layer.wanted.size()) continue;
        const QRect rect = layer.wanted[i];
        const QString key = detailKey(rect, index);
        // Everything this layer still lacks: while a mask is feathered the
        // engine renders that block once and cuts the tiles from it.
        QRect block;
        {
            QMutexLocker lock(&m_imageMutex);
            if (m_detailCache.contains(key)) continue;
            for (const QRect &other : layer.wanted) if (!m_detailCache.contains(detailKey(other, index))) block |= other;
        }
        m_detailPending = true;
        m_pendingDetailKey = key;
        emit detailChanged();
        const bool snapshot = index == 1 && m_snapshotId > 0;
        QMetaObject::invokeMethod(m_worker, "renderDetail", Qt::QueuedConnection, Q_ARG(int, snapshot ? m_snapshotEngineId : m_imgid),
            Q_ARG(int, m_detailGeneration.load()), Q_ARG(QString, key), Q_ARG(QRect, rect), Q_ARG(QRect, block), Q_ARG(double, layer.scale),
            Q_ARG(int, snapshot ? 2 : index), Q_ARG(bool, m_cropMode && index == 0));
        return;
    }
}
QVariantList EngineService::detailTiles() const { return detailTilesFor(0); }
QVariantList EngineService::originalDetailTiles() const { return detailTilesFor(1); }
// The tiles as the viewer asks for them: in false colour the current render's
// tiles are requested under another address, so they are fetched again.
QVariantList EngineService::detailTilesFor(int index) const {
    QVariantList tiles = plainDetailTilesFor(index);
    // Both sides of a comparison: the before tiles are false-coloured too.
    if (m_scopeMode == 4) for (QVariant &tile : tiles) { QVariantMap m = tile.toMap(); m[QStringLiteral("source")] = m.value(QStringLiteral("source")).toString() + QStringLiteral("&scope=false"); tile = m; }
    return tiles;
}
QVariantList EngineService::plainDetailTilesFor(int index) const {
    if (index == 0 && previewEditing()) return {};
    // Pans retain sharp tiles from the same edit. After an edit's overview
    // arrives, old tiles must not cover it while expensive native detail
    // (Texture, denoise, masks) catches up. Before/comparison stays stable.
    if (!m_retainedDetailTiles[index].isEmpty()
        && (index || m_retainedDetailRevision == m_generation.load()
            || m_renderedGeneration != m_generation.load())) return m_retainedDetailTiles[index];
    QVariantList tiles;
    const auto &layer = m_detailLayers[index];
    if (layer.width <= 0 || layer.height <= 0) return tiles;
    QMutexLocker lock(&m_imageMutex);
    // A fitted preview and a native tile differ in sharpness (and may use
    // different RAW sampling). Publishing one tile at a time made the
    // photo appear to crawl. Reveal the requested detail together.
    for (const QRect &rect : layer.wanted)
        if (!m_detailCache.contains(detailKey(rect, index))) return {};
    for (const QRect &rect : layer.wanted) {
        const QString key = detailKey(rect, index);
        if (!m_detailCache.contains(key)) continue;
        const double width = layer.width * layer.scale, height = layer.height * layer.scale;
        tiles << QVariantMap{{QStringLiteral("source"), QStringLiteral("image://engine-detail/") + key + QStringLiteral("?display=") + QString::number(DisplayColour::instance().revision())},
            {QStringLiteral("x"), rect.x() / width}, {QStringLiteral("y"), rect.y() / height},
            {QStringLiteral("width"), rect.width() / width}, {QStringLiteral("height"), rect.height() / height}};
    }
    return tiles;
}

QImage EngineService::detailImage(const QString &key) const {
    QMutexLocker lock(&m_imageMutex);
    const QImage *image = m_detailCache.object(key);
    return image ? *image : m_retainedDetailImages.value(key);
}
bool EngineService::detailBusy() const {
    if (m_detailPending) return true;
    QMutexLocker lock(&m_imageMutex);
    for (int index = 0; index < 2; ++index)
        for (const QRect &rect : m_detailLayers[index].wanted) if (!m_detailCache.contains(detailKey(rect, index))) return true;
    return false;
}
QImage EngineDetailProvider::requestImage(const QString &id, QSize *size, const QSize &requestedSize) {
    Q_UNUSED(requestedSize)
    if (id.contains(QLatin1String("scope=false"))) { const QImage image = m_service->falseColourDetail(id.section(QLatin1Char('?'), 0, 0)); if (size) *size = image.size(); return image; }
    const QImage image = m_service->detailImage(id.section(QLatin1Char('?'), 0, 0));
    if (size) *size = image.size();
    return DisplayColour::instance().convert(image);
}

void EngineService::setMemoryBudget(int mib) {
    const auto budget = ResourceBudget::forMemory(mib);
    m_detailBudgetKiB = budget.detail * 1024;
    // Settings and pixels stay intact; discard only derived native tiles.
    invalidateDetails();
    QMetaObject::invokeMethod(m_worker, "setMemoryBudget", Qt::QueuedConnection, Q_ARG(int, mib));
    rebuildDetails();
}

void EngineService::loadSettings() {
    // The environment wins, so a measurement run can select the setting
    // without writing to the user's preferences.
    const QByteArray forced = qgetenv("OMARAW_REDUCED_PREVIEWS");
    m_reducedPreviews.store(forced.isEmpty()
        ? QSettings().value(QStringLiteral("develop/reducedPreviews"), true).toBool()
        : forced == "1");
    emit reducedPreviewsChanged();
    const QByteArray full = qgetenv("OMARAW_EXPORT_FULL_RESOLUTION");
    m_exportFullResolution.store(full.isEmpty()
        ? QSettings().value(QStringLiteral("output/fullResolution"), false).toBool()
        : full == "1");
    emit exportFullResolutionChanged();
}

void EngineService::setExportFullResolution(bool on) {
    if (on == m_exportFullResolution.load()) return;
    m_exportFullResolution.store(on);
    QSettings().setValue(QStringLiteral("output/fullResolution"), on);
    emit exportFullResolutionChanged();
}

void EngineService::setReducedPreviews(bool on) {
    if (on == m_reducedPreviews.load()) return;
    m_reducedPreviews.store(on);
    QSettings().setValue(QStringLiteral("develop/reducedPreviews"), on);
    emit reducedPreviewsChanged();
    // The overview on screen was produced under the old setting.
    if (m_imgid >= 0) requestRender();
}

void EngineService::setViewSize(int w, int h) {
    w = qMax(64, w); h = qMax(64, h);
    if (w == m_viewW && h == m_viewH) return;
    m_viewW = w; m_viewH = h;
    // Changing toolbar height or window size must not invalidate an analysis
    // in flight. Its completion renders using these updated bounds.
    if (m_geometryBusy) return;
    // Match the overview to the fitted viewport, independent of zoom.
    // Compare both fitted dimensions so portrait images do not trigger a
    // render simply because they cannot fill a landscape viewport's width.
    QSize bounds(w, h);
    if (qMax(w, h) > 4096) bounds.scale(4096, 4096, Qt::KeepAspectRatio);
    QSize fitted(m_fullW, m_fullH);
    if (fitted.width() > bounds.width() || fitted.height() > bounds.height())
        fitted.scale(bounds, Qt::KeepAspectRatio);
    if (m_imgid >= 0 && (m_image.isNull() || m_image.width() < fitted.width() * 0.9 || m_image.height() < fitted.height() * 0.9))
        requestRender();
}

void EngineService::setZoom(double z) {
    if (!std::isfinite(z)) return;
    // Zero means Fit. Positive scales below Fit are needed for native
    // pixel viewing of small photos and on displays with dense pixels.
    z = qBound(0.0, z, 256.0);
    if (qFuzzyCompare(z, m_zoom)) return;
    m_zoom = z;
    emit zoomChanged();
    // The viewer requests native tiles for its new viewport. Zoom changes
    // no photo settings and does not need another whole-image render.
    if (m_image.isNull() && !m_busy) requestRender();
}

void EngineService::invalidatePreview(bool preserveDetails) {
    invalidateDetails(preserveDetails);
    ++m_generation;
    emit editRevisionChanged();
#ifdef OMARAW_ENGINE
    oma_engine_cancel_preview();
#endif
}

void EngineService::requestRender(bool preserveDetails) {
    if (m_imgid < 0 || !m_ready) return;
    invalidatePreview(preserveDetails);
    const int gen = m_generation.load();
    // Keep a viewport-sized base while visible native tiles provide sharp
    // pixels at higher zoom. A 100% edit must not first render the entire
    // photo at 4096 pixels just to cover the area outside the viewport.
    int w = 0, h = 0;
    // Keep the moving picture inexpensive on large displays. Release restores
    // the normal fitted resolution, followed by native tiles. Exports never
    // use this path, and the full-quality preview preference is respected.
    const bool interactive = previewEditing() && m_reducedPreviews.load();
    const int cap = interactive ? 1024 : 4096;
    if (interactive && qMax(m_viewW, m_viewH) > cap) m_interactivePreviewSized = true;
    viewDimensions(cap, &w, &h);
    QMetaObject::invokeMethod(m_worker, "render", Qt::QueuedConnection,
                              Q_ARG(int, m_imgid), Q_ARG(int, w), Q_ARG(int, h), Q_ARG(int, gen), Q_ARG(bool, m_cropMode), Q_ARG(bool, interactive));
    // After handing it over: everything that watches `busy` reacts first.
    ++m_pending; setBusy(true);
}

void EngineService::whiteBalanceAsShot() {
    editBoundary();
    if (m_imgid < 0) return;
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "wbAsShot", Qt::QueuedConnection, Q_ARG(int, m_imgid));
    refresh();
    requestRender();
}

void EngineService::pickWhiteBalance(double fx, double fy) {
    editBoundary();
    if (m_imgid < 0) return;
    m_dirty = true;
    ++m_pending; setBusy(true);
    QMetaObject::invokeMethod(m_worker, "wbFromPatch", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(double, fx), Q_ARG(double, fy));
    QMetaObject::invokeMethod(m_worker, [this] {
        QMetaObject::invokeMethod(this, [this] {
            --m_pending;
            // Queue the updated preview before publishing idle readiness.
            refresh(); requestRender(); setBusy(m_pending > 0);
        }, Qt::QueuedConnection);
    }, Qt::QueuedConnection);
}

void EngineService::autoExposure() {
    if (m_imgid < 0 || autoRunning()) return;
    emit autoExposureRequested();
    m_auto.requested = true;
    m_auto.imgid = m_imgid;
    if (m_failedGeneration == m_generation.load()) requestRender();
    continueAuto();
}

void EngineService::cancelAuto() {
    ++m_autoSerial;
    m_auto = AutoRun();
}

void EngineService::continueAuto() {
    // Read only once the last edit and parameter read-back agree. A serial
    // and generation prevent a late meter from overwriting a newer edit.
    if (!m_auto.requested || m_renderedGeneration != m_generation.load()
        || m_receivedParams != m_requestedParams) return;
    if (m_auto.imgid != m_imgid || m_image.isNull()) { cancelAuto(); return; }
    m_auto = AutoRun();
    startAutoExposure();
}

void EngineService::startAutoExposure() {
    if (m_lastAuto.path == m_path && m_lastAuto.variant == m_variant && m_lastAuto.end == m_historyEnd
        && m_lastAuto.sourceStamp == m_sourceStamp) {
        setStatus(tr("Exposure is already set")); return;
    }
    double current = 0;
    bool exposureOn = false, manual = true;
    for (const QVariant &v : m_params) {
        const QVariantMap m = v.toMap();
        if (m.value("op") != QLatin1String("exposure")) continue;
        if (m.value("field") == QLatin1String("exposure") && m.value("enabled").toBool()) {
            current = m.value("value").toDouble(); exposureOn = true;
        }
        if (m.value("field") == QLatin1String("mode")) manual = m.value("value").toInt() == 0;
    }
    m_auto.imgid = m_imgid; m_auto.from = current; m_auto.waiting = true;
    m_auto.needsExposure = !exposureOn || !manual;
    m_auto.restored = m_toolState.value(QStringLiteral("sceneReferred")).toBool()
        && !moduleEnabled("sigmoid") && !moduleEnabled("filmicrgb") && !m_basecurveOn && !moduleEnabled("omarawprint");
    ++m_pending; setBusy(true);
    setStatus(tr("Calculating exposure…"));
    QMetaObject::invokeMethod(m_worker, "exposureMeter", Qt::QueuedConnection,
        Q_ARG(int, m_imgid), Q_ARG(int, m_generation.load()), Q_ARG(int, ++m_autoSerial));
}

void EngineService::straightenAlong(double x0, double y0, double x1, double y1) {
    if (m_imgid < 0 || m_image.isNull() || !std::isfinite(x0) || !std::isfinite(y0)
        || !std::isfinite(x1) || !std::isfinite(y1)) return;
    const double dx = (x1 - x0) * m_image.width(), dy = (y1 - y0) * m_image.height();
    if (std::hypot(dx, dy) < 4) return;
    double a = std::atan2(dy, dx) * 180.0 / M_PI;      // screen angle, y down
    while (a > 45) a -= 90;                              // a vertical line is a horizontal one turned
    while (a < -45) a += 90;
    // Orientation runs after rotation. Each mirror (including transpose)
    // reverses its handedness, so take the screen angle back to source space.
    const int orientation = m_crop.value(QStringLiteral("orientation")).toInt();
    if (bool(orientation & 1) ^ bool(orientation & 2) ^ bool(orientation & 4)) a = -a;
    editBoundary();
    double current = 0;
    // Only a rotation that is on is in the picture (an undo can leave one listed but off).
    for (const QVariant &v : m_params) { const QVariantMap m = v.toMap(); if (m.value(QStringLiteral("op")) == QLatin1String("ashift") && m.value(QStringLiteral("field")) == QLatin1String("rotation") && m.value(QStringLiteral("enabled")).toBool()) current = m.value(QStringLiteral("value")).toDouble(); }
    // The module's positive rotation turns the un-oriented picture counter-clockwise.
    setParam(QStringLiteral("ashift"), QStringLiteral("rotation"), qBound(-45.0, current + a, 45.0));
}

void EngineService::setCropMode(bool on) {
    if (on == m_cropMode) return;
    m_cropMode = on;
    emit cropModeChanged();
    requestRender();
}

void EngineService::correctGeometry(int operation, int cropPolicy, const QVariantList &guides) {
    if (m_imgid < 0 || !m_ready || m_busy || m_geometryBusy || operation < 0 || operation > 6 || guides.size() > 4) return;
    for (const auto &entry : guides) {
        const auto line = entry.toMap();
        for (const char *field : {"x0", "y0", "x1", "y1"}) {
            bool valid = false;
            const double v = line.value(QLatin1String(field)).toDouble(&valid);
            if (!valid || !std::isfinite(v) || v < 0 || v > 1) return;
        }
    }
    if (cropPolicy == -1) cropPolicy = m_crop.value(QStringLiteral("constrain"), 1).toInt();
    if (cropPolicy < 0 || cropPolicy > 2) return;
    cancelAuto();
    m_lastAuto = {};
    invalidatePreview();
    m_geometryBusy = true;
    m_geometryStatus = tr("Calculating geometry…");
    emit geometryChanged();
    ++m_pending; setBusy(true);
    QMetaObject::invokeMethod(m_worker, "geometry", Qt::QueuedConnection, Q_ARG(int, m_imgid),
        Q_ARG(int, m_generation.load()), Q_ARG(int, operation), Q_ARG(int, cropPolicy), Q_ARG(QVariantList, guides));
}

void EngineService::setCrop(double cx, double cy, double cw, double ch, int ratioN, int ratioD, bool separateEdit) {
    cancelAuto();
    m_lastAuto = {};
    if (!separateEdit) editBoundary(QStringLiteral("crop"));
    if (m_imgid < 0) return;
    m_dirty = true;
    m_crop[QStringLiteral("cx")] = cx; m_crop[QStringLiteral("cy")] = cy; m_crop[QStringLiteral("cw")] = cw; m_crop[QStringLiteral("ch")] = ch;
    m_crop[QStringLiteral("ratioN")] = ratioN; m_crop[QStringLiteral("ratioD")] = ratioD;
    m_crop[QStringLiteral("enabled")] = !(cx <= 0 && cy <= 0 && cw >= 1 && ch >= 1);
    emit cropChanged();
    QMetaObject::invokeMethod(m_worker, "setCrop", Qt::QueuedConnection, Q_ARG(int, m_imgid),
                              Q_ARG(double, cx), Q_ARG(double, cy), Q_ARG(double, cw), Q_ARG(double, ch), Q_ARG(int, ratioN), Q_ARG(int, ratioD), Q_ARG(bool, separateEdit));
    refresh();
    // With the tool open the render shows the whole frame, so the crop itself changes nothing on screen.
    if (!m_cropMode) requestRender();
}

void EngineService::refreshCameraProfiles() {
    CameraProfiles::refresh();
    if (m_ready && m_imgid >= 0) QMetaObject::invokeMethod(m_worker, "readCameraProfiles", Qt::QueuedConnection, Q_ARG(int, m_imgid));
}

bool EngineService::importCameraProfile(const QString &source) {
    const QUrl url(source);
    QString error;
    const QString path = CameraProfiles::importFile(url.isLocalFile() ? url.toLocalFile() : source, &error);
    if (path.isEmpty()) { setStatus(tr("Camera profile not imported: %1").arg(error)); return false; }
    refreshCameraProfiles();
    QFile file(path); CameraProfiles::Dcp profile;
    if (file.open(QIODevice::ReadOnly) && CameraProfiles::parse(file.readAll(), profile, error)) {
        if (m_cameraProfileState.value("raw").toBool() && CameraProfiles::matchesCamera(profile.camera, m_cameraProfileState.value("camera").toString(), m_cameraProfileState.value("exifCamera").toString()))
            return selectCameraProfile(path);
        setStatus(tr("Imported %1 for %2. It will be available on RAW photos from that camera.").arg(profile.name, profile.camera));
    }
    return true;
}

bool EngineService::selectCameraProfile(const QString &key) {
    if (!m_ready || m_imgid < 0) return false;
    if (key.isEmpty()) {
        // Restore the parked tone mapper; keep the previous table for Undo.
        if (moduleEnabled("omarawprint")) setModuleEnabled("omarawprint", false);
        return true;
    }
    if (!m_cameraProfileState.value("raw").toBool()) { setStatus(tr("Camera profiles require a RAW photo.")); return false; }
    const QUrl url(key); const QString path = url.isLocalFile() ? url.toLocalFile() : key;
    // Validation and the expensive bake happen on the engine worker before
    // any edit is made. Rapid photo changes retain the requested image ID.
    applyValues({QVariantMap{{"op", "omarawprint"}, {"field", "cameraprofile"}, {"name", QFileInfo(path).completeBaseName()}, {"source", path}}});
    return true;
}

bool EngineService::applyCameraLook() {
    if (!m_ready || m_imgid < 0 || busy() || !m_cameraProfileState.value("raw").toBool()) return false;
    const auto values = m_cameraProfileState.value("cameraLook").toMap().value("values").toList();
    if (values.isEmpty()) { setStatus(tr("No included camera look is available for this camera.")); return false; }
    applyPresetValues(values);
    setStatus(tr("Camera look applied. Exposure, white balance and local edits were kept. Undo restores the previous look."));
    return true;
}

void EngineService::refresh() {
    if (m_imgid < 0) return;
    // The active controls already show their requested values. Reading every
    // module, menu option, mask and history row between drag samples delays
    // the next visible frame. Read the complete state once on release.
    if (previewEditing()) { m_previewParamsDeferred = true; return; }
    m_previewParamsDeferred = false;
    ++m_requestedParams;
    QMetaObject::invokeMethod(m_worker, "readParams", Qt::QueuedConnection,
                              Q_ARG(int, m_imgid), Q_ARG(QVariantList, curatedParams()));
}

bool EngineService::moduleEnabled(const QString &op) const {
    if (op == QLatin1String("basecurve")) return m_basecurveOn;
    for (const QVariant &v : m_params) { const QVariantMap m = v.toMap(); if (m.value(QStringLiteral("op")) == op) return m.value(QStringLiteral("enabled")).toBool(); }
    return false;
}

// The print is the rendering. Choosing a stock parks whichever tone mapper
// is on, in the same history step, and turning the print off brings it
// back; with nothing remembered, the default tone mapper returns.
bool EngineService::printHandOff(const QString &op, const QString &field, const QVariant &value, bool on) {
    if (op != QLatin1String("omarawprint")) return false;
    const bool wasOn = moduleEnabled(op);
    QVariantList values;
    if (on && !wasOn) {
        QVariantMap row{{QStringLiteral("op"), op}, {QStringLiteral("enabled"), true}};
        if (!field.isEmpty()) { row[QStringLiteral("field")] = field; row[QStringLiteral("value")] = value; }
        values << row;
        m_printHeld.clear();
        for (const char *tm : {"sigmoid", "filmicrgb", "basecurve"})
            if (moduleEnabled(QLatin1String(tm))) { m_printHeld << QLatin1String(tm); values << QVariantMap{{QStringLiteral("op"), QLatin1String(tm)}, {QStringLiteral("enabled"), false}}; }
    } else if (!on && wasOn) {
        values << QVariantMap{{QStringLiteral("op"), op}, {QStringLiteral("enabled"), false}};
        const int baseline = m_toolState.value("printBaseTone", 0).toInt();
        const QStringList tones{"sigmoid", "filmicrgb", "basecurve"};
        for (int i = 0; i < tones.size(); ++i)
            if (baseline & (1 << i)) values << QVariantMap{{"op", tones[i]}, {"enabled", true}};
        m_printHeld.clear();
    } else return false;
    applyValues(values);
    return true;
}

// While a print stock is on, the tone mapper it replaced is parked: its
// sliders still take values (for when the print goes), but it must not come
// back on underneath the print, which would tone-map the picture twice.
bool EngineService::toneMapperParked(const QString &op) const {
    return (op == QLatin1String("sigmoid") || op == QLatin1String("filmicrgb") || op == QLatin1String("basecurve"))
           && moduleEnabled(QStringLiteral("omarawprint"));
}

// Tone (sigmoid) and Film tone (filmic) are alternatives: moving one's
// slider takes the other off, so the picture is never tone-mapped twice.
QString EngineService::rivalToneMapper(const QString &op) const {
    const QString rival = op == QLatin1String("sigmoid") ? QStringLiteral("filmicrgb")
                        : op == QLatin1String("filmicrgb") ? QStringLiteral("sigmoid") : QString();
    return !rival.isEmpty() && moduleEnabled(rival) ? rival : QString();
}

void EngineService::setParam(const QString &op, const QString &field, double value) {
    if (m_imgid < 0) return;
    if (op == QLatin1String("ashift") && !m_geometryStatus.isEmpty()) {
        m_geometryStatus.clear();
        emit geometryChanged();
    }
    editBoundary(op + QLatin1Char('.') + field);
    // Native bloom still glows at strength 0. The UI's zero means bypass,
    // retaining its recipe so the effect switch can restore it later.
    if (op == QLatin1String("bloom") && field == QLatin1String("strength") && value <= 0) {
        if (moduleEnabled(op)) setModuleEnabled(op, false);
        return;
    }
    if (op == QLatin1String("shadhi") && !moduleEnabled(op)) {
        const auto rows = paramsFor(op);
        if (!rows.isEmpty() && !rows.first().toMap().value("configured").toBool()) {
            const QString sibling = offSibling(op, field);
            if (!sibling.isEmpty()) {
                applyValues({QVariantMap{{"op", op}, {"field", sibling}, {"value", 0.0}},
                             QVariantMap{{"op", op}, {"field", field}, {"value", value}}});
                return;
            }
        }
    }
    if (printHandOff(op, field, value, true)) return;
    const bool parked = toneMapperParked(op);
    if (!parked) {
        const QString rival = rivalToneMapper(op);
        if (!rival.isEmpty()) {
            applyValues({QVariantMap{{QStringLiteral("op"), op}, {QStringLiteral("field"), field}, {QStringLiteral("value"), value}},
                         QVariantMap{{QStringLiteral("op"), rival}, {QStringLiteral("enabled"), false}}});
            return;
        }
    }
    // Optimistic local update so the slider does not snap back while the
    // engine catches up.
    for (int i = 0; i < m_params.size(); ++i) {
        QVariantMap m = m_params[i].toMap();
        if (m.value(QStringLiteral("op")) == op && m.value(QStringLiteral("field")) == field) {
            m[QStringLiteral("value")] = value; m[QStringLiteral("enabled")] = !parked; m_params[i] = m;
        }
    }
    // Bumped without telling on purpose: this runs on every step of a slider
    // drag, and the engine's read-back (moments later) bumps and tells. The
    // bump alone keeps paramsFor() from answering from its stale cache.
    ++m_paramsVersion;
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "setParam", Qt::QueuedConnection,
                              Q_ARG(int, m_imgid), Q_ARG(QString, op), Q_ARG(QString, field), Q_ARG(double, value));
    if (parked) QMetaObject::invokeMethod(m_worker, "setEnabled", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(QString, op), Q_ARG(bool, false));
    requestRender(op != QLatin1String("ashift") && op != QLatin1String("lens")
                  && op != QLatin1String("crop") && op != QLatin1String("flip") && op != QLatin1String("clipping"));
    refresh();
}

void EngineService::setParamString(const QString &op, const QString &field, const QString &value) {
    editBoundary();
    if (m_imgid < 0) return;
    for (int i = 0; i < m_params.size(); ++i) {
        QVariantMap m = m_params[i].toMap();
        if (m.value(QStringLiteral("op")) == op && m.value(QStringLiteral("field")) == field) { m[QStringLiteral("text")] = value; m[QStringLiteral("enabled")] = true; m_params[i] = m; }
    }
    paramsTouched();
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "setParamString", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(QString, op), Q_ARG(QString, field), Q_ARG(QString, value));
    refresh();
    requestRender();
}

void EngineService::setPrimaryGradeEditing(QObject *owner, bool active) {
    setPreviewEditing(owner, active);
}

void EngineService::setPreviewEditing(QObject *owner, bool active) {
    if (!owner || (active && m_imgid < 0)) return;
    if (active) {
        if (m_previewEditors.contains(owner)) return;
        const bool alreadyEditing = previewEditing();
        m_previewEditors.insert(owner, connect(owner, &QObject::destroyed, this,
            [this, owner] { setPreviewEditing(owner, false); }));
        if (alreadyEditing) return;
        ColourPipeline::instance().setPrimaryGradeInteractive(this, true);
        // Let an already-running detail finish, but do not start another.
        // Hide old current-image tiles so the live overview remains visible.
        emit detailChanged();
    } else if (m_previewEditors.contains(owner)) {
        disconnect(m_previewEditors.take(owner));
        if (previewEditing()) return;
        ColourPipeline::instance().setPrimaryGradeInteractive(this, false);
        clearRetainedDetails();
        const bool finalRender = m_interactivePreviewSized || m_previewParamsDeferred || m_dirty;
        const bool read = m_previewParamsDeferred;
        // The picture first; the controls already show what was asked.
        if (finalRender) {
            m_interactivePreviewSized = false;
            requestRender();
        }
        if (read) refresh();
        rebuildDetails();
    }
}

void EngineService::setPrimaryGrade(const QString &zone, double hue, double chroma,
                                     double luminance, bool separateEdit) {
    if (m_imgid < 0 || !std::isfinite(hue) || !std::isfinite(chroma) || !std::isfinite(luminance)
        || (zone != "lift" && zone != "gamma" && zone != "gain" && zone != "offset")) return;
    cancelAuto();
    m_lastAuto = {};
    hue = std::fmod(std::fmod(hue, 360.0) + 360.0, 360.0);
    chroma = std::clamp(chroma, 0.0, zone == "lift" || zone == "offset" ? 0.25 : 1.0);
    const double lo = zone == "gamma" ? .25 : zone == "gain" ? 0.0 : zone == "lift" ? -.5 : -1.0;
    const double hi = zone == "gamma" || zone == "gain" ? 4.0 : zone == "lift" ? .5 : 1.0;
    luminance = std::clamp(luminance, lo, hi);
    // Keep the controls responsive while the worker catches up. Read-back is
    // ignored by the active gesture, so it cannot move the handle being held.
    for (auto &v : m_params) {
        auto p = v.toMap();
        if (p.value("op") != "omarawgrade") continue;
        const QString field = p.value("field").toString();
        if (field == zone + "_H") p["value"] = hue;
        if (field == zone + "_C") p["value"] = chroma;
        if (field == zone + "_Y") p["value"] = luminance;
        p["enabled"] = true;
        v = p;
    }
    paramsTouched();
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "setPrimaryGrade", Qt::QueuedConnection,
        Q_ARG(int, m_imgid), Q_ARG(QString, zone), Q_ARG(double, hue), Q_ARG(double, chroma),
        Q_ARG(double, luminance), Q_ARG(bool, separateEdit));
    refresh();
    requestRender(true);
}

void EngineService::applyPresetValues(const QVariantList &values) {
    if (!values.isEmpty()) applyValues({QVariantMap{{"preset", values}}});
}
void EngineService::applyPresetValuesTo(const QVariantList &items, const QVariantList &values) {
    if (!values.isEmpty()) applyValuesTo(items, {QVariantMap{{"preset", values}}});
}

void EngineService::applyValues(const QVariantList &given) {
    editBoundary();
    if (m_imgid < 0 || given.isEmpty()) return;
    if (given.size()==1 && given.first().toMap().contains("preset")) m_printHeld.clear();
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    // A saved look carrying its own local adjustments replaces the photo's
    // (removing them is History like any edit, so Undo brings them back).
    QVariantList effective = given;
    if (!m_locals.isEmpty() && std::any_of(given.cbegin(), given.cend(), [](const QVariant &v) { return v.toMap().value(QStringLiteral("localset")).toBool(); })) {
        QVariantList incoming, current;
        for (const QVariant &v : given) if (v.toMap().value(QStringLiteral("local")).toBool()) incoming << v;
        for (const QVariant &l : std::as_const(m_locals)) { QVariantMap m = l.toMap(); m.remove(QStringLiteral("priority")); m[QStringLiteral("local")] = true; current << m; }
        // The same locals as the photo has: nothing to replace, and replacing
        // them anyway would only add steps that change nothing.
        if (incoming == current) effective.removeIf([](const QVariant &v) { const QVariantMap m = v.toMap(); return m.value(QStringLiteral("local")).toBool() || m.value(QStringLiteral("localset")).toBool(); });
    }
    if (effective.isEmpty()) return;
    QStringList parked;
    const QVariantList values = withToneMapperRules(effective, [this](const QString &op) { return moduleEnabled(op); }, &parked);
    if (!parked.isEmpty()) m_printHeld = parked;
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "setParams", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(QVariantList, values));
    refresh();
    requestRender();
}
void EngineService::toolAction(const QString &operation,const QString &action,const QVariantMap &values) {
    editBoundary();
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if(m_imgid<0) return;
    m_dirty=true;
    QMetaObject::invokeMethod(m_worker,"toolAction",Qt::QueuedConnection,Q_ARG(int,m_imgid),Q_ARG(QString,operation),Q_ARG(QString,action),Q_ARG(QVariantMap,values));
    refresh();
    requestRender(operation == QLatin1String("retouch"));
}

QVariantList EngineService::currentValues(bool withLocals) const {
    return PresetState::snapshot(m_params, m_toolState, m_locals, m_spots, m_curve, m_parametric, m_zones, withLocals);
}

void EngineService::resetParam(const QString &op, const QString &field) {
    editBoundary();
    for (const QVariant &v : m_params) {
        const QVariantMap m = v.toMap();
        if (m.value(QStringLiteral("op")) == op && m.value(QStringLiteral("field")) == field) {
            if (!m.value("enabled").toBool() && m.contains("idle")) return;
            setParam(op, field, m.value("reset", m.value("def")).toDouble());
            return;
        }
    }
}

void EngineService::setModuleEnabled(const QString &op, bool on) {
    editBoundary();
    if (m_imgid < 0) return;
    if (printHandOff(op, QString(), QVariant(), on)) return;
    if (on && toneMapperParked(op)) {
        // The print stock does the tone mapping; this one would do it twice.
        setStatus(tr("The print stock replaces the tone mapper; turn the print off to use it"));
        paramsTouched();   // the eye goes back to what the engine has
        return;
    }
    if (on) {
        const QString rival = rivalToneMapper(op);
        if (!rival.isEmpty()) {
            applyValues({QVariantMap{{QStringLiteral("op"), op}, {QStringLiteral("enabled"), true}},
                         QVariantMap{{QStringLiteral("op"), rival}, {QStringLiteral("enabled"), false}}});
            return;
        }
    }
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "setEnabled", Qt::QueuedConnection,
                              Q_ARG(int, m_imgid), Q_ARG(QString, op), Q_ARG(bool, on));
    refresh();
    requestRender();
}

void EngineService::addLocal(int shape) {
    editBoundary();
    // One step for however many items it writes (a local is a stack of tools).
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0) return;
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "addLocal", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, shape));
    refresh();
    requestRender(true);
}

void EngineService::setLocalMask(int priority, double cx, double cy, double a, double b, double rotation, double opacity) {
    editBoundary();
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0) return;
    // Optimistic: the overlay follows the drag without waiting for the engine.
    for (int i = 0; i < m_locals.size(); ++i) {
        QVariantMap m = m_locals[i].toMap();
        if (m.value(QStringLiteral("priority")).toInt() != priority) continue;
        m[QStringLiteral("cx")] = cx; m[QStringLiteral("cy")] = cy; m[QStringLiteral("opacity")] = opacity;
        if (m.value(QStringLiteral("shape")).toInt() == 1) { m[QStringLiteral("radius")] = a; m[QStringLiteral("border")] = b; }
        else { m[QStringLiteral("compression")] = a; m[QStringLiteral("rotation")] = rotation; }
        m_locals[i] = m;
    }
    emit localsChanged();
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "setLocalMask", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, priority),
                              Q_ARG(double, cx), Q_ARG(double, cy), Q_ARG(double, a), Q_ARG(double, b), Q_ARG(double, rotation), Q_ARG(double, opacity));
    refresh();
    requestRender(true);
}

void EngineService::setLocalParam(int priority, const QString &field, double value) {
    editBoundary(QStringLiteral("local%1.%2").arg(priority).arg(field));
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0) return;
    for (int i = 0; i < m_locals.size(); ++i) {
        QVariantMap m = m_locals[i].toMap();
        if (m.value(QStringLiteral("priority")).toInt() == priority) { m[field] = value; m[QStringLiteral("enabled")] = true; m_locals[i] = m; }
    }
    emit localsChanged();
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "setLocalParam", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, priority), Q_ARG(QString, field), Q_ARG(double, value));
    refresh();
    requestRender(true);
}

void EngineService::setLocalColour(int priority, double warmth, double tint) {
    if (m_imgid < 0 || !std::isfinite(warmth) || !std::isfinite(tint)) return;
    const auto exists = std::any_of(m_locals.cbegin(), m_locals.cend(), [priority](const QVariant &v) {
        return v.toMap().value(QStringLiteral("priority")).toInt() == priority;
    });
    if (!exists) return;
    warmth = std::clamp(warmth, -100., 100.); tint = std::clamp(tint, -100., 100.);
    const QString key = QStringLiteral("local%1.colour").arg(priority);
    // A held wheel remains one gesture even if the user pauses or a RAW
    // preview takes longer than the normal slider merge interval.
    if (previewEditing() && m_editKey == key) m_editClock.restart();
    editBoundary(key);
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    for (auto &v : m_locals) {
        auto m = v.toMap();
        if (m.value(QStringLiteral("priority")).toInt() != priority) continue;
        m[QStringLiteral("warmth")] = warmth; m[QStringLiteral("tint")] = tint;
        m[QStringLiteral("enabled")] = true; v = m;
    }
    emit localsChanged(); m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "setLocalColour", Qt::QueuedConnection,
        Q_ARG(int, m_imgid), Q_ARG(int, priority), Q_ARG(double, warmth), Q_ARG(double, tint));
    refresh(); requestRender(true);
}

void EngineService::setLocalEnabled(int priority, bool on) {
    editBoundary();
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0) return;
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "setLocalEnabled", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, priority), Q_ARG(bool, on));
    refresh();
    requestRender(true);
}

void EngineService::removeLocal(int priority) {
    editBoundary();
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0) return;
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "removeLocal", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, priority));
    refresh();
    requestRender(true);
}

QVariantList EngineService::shapes() const {
    for (const QVariant &v : m_locals) {
        const QVariantMap m = v.toMap();
        if (m.value(QStringLiteral("priority")).toInt() == m_activeLocal) return m.value(QStringLiteral("shapes")).toList();
    }
    return {};
}

void EngineService::addShape(int shape) {
    editBoundary();
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0 || m_activeLocal < 0) return;
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "addShape", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, m_activeLocal), Q_ARG(int, shape));
    refresh();
    requestRender(true);
}

void EngineService::addBrushStroke(const QVariantList &nodes, double size, double hardness, double flow) {
    editBoundary();
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0 || m_activeLocal < 0 || nodes.isEmpty()) return;
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "addBrushStroke", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, m_activeLocal),
                              Q_ARG(QVariantList, nodes), Q_ARG(double, size), Q_ARG(double, hardness), Q_ARG(double, flow));
    refresh();
    requestRender(true);
}

void EngineService::addPenPath(const QVariantList &nodes, double feather, bool newLocal) {
    if (m_imgid < 0 || (!newLocal && m_activeLocal < 0) || nodes.size() < 3 || nodes.size() > 512) return;
    editBoundary(); beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "addPenPath", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, m_activeLocal),
                              Q_ARG(QVariantList, nodes), Q_ARG(double, feather), Q_ARG(bool, newLocal));
    refresh(); requestRender(true);
}

QObject *EngineService::ai() const { return m_ai; }
QObject *EngineService::denoise() const { return m_denoise; }
QObject *EngineService::imageMatch() const { return m_imageMatch; }
void EngineService::viewDimensions(int cap, int *w, int *h) const {
    *w = m_viewW; *h = m_viewH;
    const int longest = qMax(*w, *h);
    if (longest > cap) { const double s = double(cap) / longest; *w = int(*w * s); *h = int(*h * s); }
}

void EngineService::prepareAhead(const QVariantList &photos) {
    m_ahead = photos;
    if (!m_ahead.isEmpty() && !m_busy) m_aheadTimer.start();
}

void EngineService::prepareNextAhead() {
    if (m_ahead.isEmpty() || m_imgid < 0 || !m_ready || m_busy || previewEditing() || m_cropMode || m_viewW <= 0 || m_viewH <= 0) return;
    const QVariantMap photo = m_ahead.first().toMap();
    int w = 0, h = 0;
    viewDimensions(4096, &w, &h);
    QMetaObject::invokeMethod(m_worker, "prepareAhead", Qt::QueuedConnection, Q_ARG(QString, photo.value(QStringLiteral("path")).toString()),
                              Q_ARG(int, photo.value(QStringLiteral("variant")).toInt()), Q_ARG(int, w), Q_ARG(int, h), Q_ARG(int, m_generation.load()));
}

void EngineService::requestImageMatch(int ticket,const QString &action,const QVariantMap &data,const std::shared_ptr<std::atomic<int>> &cancel) {
    if(!m_ready) {emit imageMatchReady(ticket,action,{},tr("Wait for the processing engine."));return;}
    ++m_fileOperations;
    QMetaObject::invokeMethod(m_worker,[worker=m_worker,ticket,action,data,cancel]{worker->matchRequest(ticket,action,data,cancel);},Qt::QueuedConnection);
}

