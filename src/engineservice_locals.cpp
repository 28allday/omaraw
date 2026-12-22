#include "engineservice_worker.h"

void EngineService::addAiSelection(const QImage &mask) {
    QString error;
    if (m_imgid < 0) error = tr("Open a photo first.");
    else if (mask.isNull()) error = tr("The selection could not be read.");
    else if (mask.width() > 4096 || mask.height() > 4096) error = tr("The selection is larger than the supported 4096-pixel edge.");
    else if (cropMode()) error = tr("Close Crop before creating the mask.");
    else if (!maintenanceReady()) error = tr("Wait for the photo to finish rendering, then try again.");
    if (!error.isEmpty()) { emit aiMaskAccepted(false, error); return; }
    editBoundary(); beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "addAiSelection", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(QImage, mask));
    refresh(); requestRender(true);
}

void EngineService::addAiSoftMask(const QImage &mask, const QString &target) {
    QString error;
    if (m_imgid < 0) error = tr("Open a photo first.");
    else if (mask.isNull()) error = tr("The selection could not be read.");
    else if (mask.width() > 4096 || mask.height() > 4096) error = tr("The selection is larger than the supported 4096-pixel edge.");
    else if (cropMode()) error = tr("Close Crop before creating the mask.");
    else if (!maintenanceReady()) error = tr("Wait for the photo to finish rendering, then try again.");
    if (!error.isEmpty()) { emit aiMaskAccepted(false, error); return; }
    editBoundary(); beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "addAiSoftMask", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(QImage, mask), Q_ARG(QString, target));
    refresh(); requestRender(true);
}

void EngineService::requestAiSource(int ticket, const QString &stem) {
    if (m_imgid < 0 || !maintenanceReady()) { emit aiSourceReady(ticket, {}, tr("Wait for the current edit to finish.")); return; }
    ++m_fileOperations;
    QMetaObject::invokeMethod(m_worker, "aiSource", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, m_generation.load()), Q_ARG(int, ticket), Q_ARG(QString, stem));
}

void EngineService::requestAiRefinementSource(int ticket, const QString &path) {
    if (m_imgid < 0 || !maintenanceReady()) { emit aiRefinementSourceReady(ticket, {}, tr("Wait for the current edit to finish.")); return; }
    ++m_fileOperations;
    QMetaObject::invokeMethod(m_worker, "aiRefinementSource", Qt::QueuedConnection, Q_ARG(int, m_imgid),
                             Q_ARG(int, m_generation.load()), Q_ARG(int, ticket), Q_ARG(QString, path));
}

void EngineService::requestAiRepairSource(int ticket,const QString &stem,const QImage &mask) {
    if(m_imgid<0 || !maintenanceReady()) { emit aiRepairSourceReady(ticket,{},tr("Wait for the current edit to finish.")); return; }
    ++m_fileOperations;
    QMetaObject::invokeMethod(m_worker,"aiRepairSource",Qt::QueuedConnection,Q_ARG(int,m_imgid),Q_ARG(int,m_generation.load()),Q_ARG(int,ticket),Q_ARG(QString,stem),Q_ARG(QImage,mask));
}
void EngineService::previewAiRepair(int ticket,const QString &patch) {
    ++m_fileOperations;
    QMetaObject::invokeMethod(m_worker,"aiRepairPreview",Qt::QueuedConnection,Q_ARG(int,m_imgid),Q_ARG(int,m_generation.load()),Q_ARG(int,ticket),Q_ARG(QString,patch));
}
void EngineService::applyAiRepair(const QString &key) {
    if(key.size()!=64 || m_imgid<0 || !maintenanceReady()) return;
    QMetaObject::invokeMethod(m_worker,[worker=m_worker,key]{worker->draftRepairs.remove(key);},Qt::QueuedConnection);
    applyValues({QVariantMap{{"op","omarawrepair"},{"field","file"},{"text",key},{"enabled",true}}});
}
void EngineService::discardAiRepair(const QString &key) {
    QMetaObject::invokeMethod(m_worker,[worker=m_worker,key]{worker->discardRepair(key);},Qt::QueuedConnection);
}
void EngineService::exportAiRepair(int ticket,const QString &key,const QString &stem) {
    ++m_fileOperations;
    QMetaObject::invokeMethod(m_worker,"aiRepairExport",Qt::QueuedConnection,Q_ARG(int,m_imgid),Q_ARG(int,ticket),Q_ARG(QString,key),Q_ARG(QString,stem));
}

void EngineService::prepareAiCopy(int ticket, const QString &source, const QString &destination) {
    ++m_fileOperations;
    QMetaObject::invokeMethod(m_worker, [worker=m_worker, ticket, source, destination] {
        QString error; Metadata::copyProcessedMetadata(source, destination, &error);
        emit worker->aiCopyPrepared(ticket, error);
    }, Qt::QueuedConnection);
}

void EngineService::openDenoiseCopy(const QString &path) {
    load(path, 0);
    // The edit was prepared before the catalogue import. Publish its first
    // rendered thumbnail and edit badge just like an edit made in Develop.
    m_dirty = true;
    if (m_imgid >= 0 && !m_busy) requestRender();
}

void EngineService::prepareDenoiseCopy(const QString &path, const QVariantList &values) {
    ++m_fileOperations;
    QMetaObject::invokeMethod(m_worker, [worker=m_worker, path, values] {
        worker->prepareDenoiseCopy(path, values);
    }, Qt::QueuedConnection);
}

void EngineService::renderDenoisePreview(int ticket, const std::shared_ptr<QTemporaryDir> &directory,
                                         const QString &source, const QVariantList &values) {
    ++m_fileOperations;
    // Keep scratch files alive through cancellation/navigation until the worker
    // has finished reading them. The service rejects obsolete ticket results.
    QMetaObject::invokeMethod(m_worker, [worker=m_worker, ticket, directory, source, values] {
        worker->denoisePreview(ticket, directory->path(), source, values);
    }, Qt::QueuedConnection);
}

void EngineService::setPenPath(int index, const QVariantList &nodes, double feather) {
    if (m_imgid < 0 || m_activeLocal < 0 || nodes.size() < 3 || nodes.size() > 512) return;
    editBoundary(); beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    m_dirty = true;
    for (int i = 0; i < m_locals.size(); ++i) {
        auto local = m_locals[i].toMap();
        if (local.value("priority").toInt() != m_activeLocal) continue;
        auto shapes = local.value("shapes").toList();
        if (index < 0 || index >= shapes.size()) break;
        auto shape = shapes[index].toMap();
        if (shape.value("shape").toInt() != 4) return;
        shape["displayPoints"] = nodes; shape["border"] = feather;
        shapes[index] = shape; local["shapes"] = shapes; m_locals[i] = local;
    }
    emit localsChanged();
    QMetaObject::invokeMethod(m_worker, "setPenPath", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, m_activeLocal), Q_ARG(int, index),
                              Q_ARG(QVariantList, nodes), Q_ARG(double, feather));
    refresh(); requestRender(true);
}

void EngineService::setShape(int index, double cx, double cy, double a, double b, double rotation, double opacity, bool separateEdit) {
    if (separateEdit) editBoundary(); else editBoundary(QStringLiteral("shape%1").arg(index));
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0 || m_activeLocal < 0) return;
    m_dirty = true;
    // Optimistic, like setLocalMask: the drag must not snap back mid-gesture.
    for (int i = 0; i < m_locals.size(); ++i) {
        QVariantMap l = m_locals[i].toMap();
        if (l.value(QStringLiteral("priority")).toInt() != m_activeLocal) continue;
        QVariantList sh = l.value(QStringLiteral("shapes")).toList();
        if (index < 0 || index >= sh.size()) break;
        QVariantMap m = sh[index].toMap();
        m[QStringLiteral("cx")] = cx; m[QStringLiteral("cy")] = cy; m[QStringLiteral("opacity")] = opacity;
        if (m.value(QStringLiteral("shape")).toInt() == 2) { m[QStringLiteral("compression")] = a; m[QStringLiteral("rotation")] = rotation; }
        else if (m.value(QStringLiteral("shape")).toInt() == 1) { m[QStringLiteral("radius")] = a; m[QStringLiteral("border")] = b; }
        else if (m.value(QStringLiteral("shape")).toInt() == 4) { m[QStringLiteral("border")] = a; }
        sh[index] = m;
        l[QStringLiteral("shapes")] = sh;
        m_locals[i] = l;
    }
    emit localsChanged();
    QMetaObject::invokeMethod(m_worker, "setShape", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, m_activeLocal), Q_ARG(int, index),
                              Q_ARG(double, cx), Q_ARG(double, cy), Q_ARG(double, a), Q_ARG(double, b), Q_ARG(double, rotation), Q_ARG(double, opacity), Q_ARG(bool, separateEdit));
    refresh();
    requestRender(true);
}

void EngineService::setShapeCombine(int index, int combine, bool inverse) {
    editBoundary();
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0 || m_activeLocal < 0) return;
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "setShapeCombine", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, m_activeLocal),
                              Q_ARG(int, index), Q_ARG(int, combine), Q_ARG(bool, inverse));
    refresh();
    requestRender(true);
}

void EngineService::setRange(int channel, bool active, bool inverse, double p0, double p1, double p2, double p3) {
    editBoundary(QStringLiteral("range%1").arg(channel));
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0 || m_activeLocal < 0) return;
    m_dirty = true;
    // Optimistic, so dragging a range node does not fight the engine.
    for (int i = 0; i < m_locals.size(); ++i) {
        QVariantMap l = m_locals[i].toMap();
        if (l.value(QStringLiteral("priority")).toInt() != m_activeLocal) continue;
        QVariantList rs = l.value(QStringLiteral("ranges")).toList();
        for (int k = 0; k < rs.size(); ++k) {
            QVariantMap r = rs[k].toMap();
            if (r.value(QStringLiteral("channel")).toInt() != channel) continue;
            r[QStringLiteral("active")] = active; r[QStringLiteral("inverse")] = inverse;
            r[QStringLiteral("p0")] = p0; r[QStringLiteral("p1")] = p1; r[QStringLiteral("p2")] = p2; r[QStringLiteral("p3")] = p3;
            rs[k] = r;
        }
        l[QStringLiteral("ranges")] = rs;
        m_locals[i] = l;
    }
    emit localsChanged();
    QMetaObject::invokeMethod(m_worker, "setRange", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, m_activeLocal), Q_ARG(int, channel),
                              Q_ARG(bool, active), Q_ARG(bool, inverse), Q_ARG(double, p0), Q_ARG(double, p1), Q_ARG(double, p2), Q_ARG(double, p3));
    refresh();
    requestRender();
}

void EngineService::setMaskRefine(double blur, double feather, int guide, double contrast, double brightness) {
    editBoundary(QStringLiteral("mask-refine"));
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0 || m_activeLocal < 0) return;
    m_dirty = true;
    // Optimistic, so the sliders and the preview move together.
    for (int i = 0; i < m_locals.size(); ++i) {
        QVariantMap l = m_locals[i].toMap();
        if (l.value(QStringLiteral("priority")).toInt() != m_activeLocal) continue;
        l[QStringLiteral("blur")] = blur; l[QStringLiteral("feather")] = feather; l[QStringLiteral("guide")] = guide;
        l[QStringLiteral("maskContrast")] = contrast; l[QStringLiteral("maskBrightness")] = brightness;
        m_locals[i] = l;
    }
    emit localsChanged();
    QMetaObject::invokeMethod(m_worker, "setMaskRefine", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, m_activeLocal),
                              Q_ARG(double, blur), Q_ARG(double, feather), Q_ARG(int, guide), Q_ARG(double, contrast), Q_ARG(double, brightness));
    refresh();
    requestRender();
}

void EngineService::addSpot(int algorithm, double cx, double cy, double radius, double border, double sx, double sy) {
    editBoundary();
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0) return;
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "addSpot", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, algorithm),
                              Q_ARG(double, cx), Q_ARG(double, cy), Q_ARG(double, radius), Q_ARG(double, border), Q_ARG(double, sx), Q_ARG(double, sy));
    refresh();
    requestRender(true);
}

void EngineService::setSpot(int index, double cx, double cy, double radius, double border, double sx, double sy, double opacity) {
    editBoundary(QStringLiteral("spot%1").arg(index));
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0 || index < 0 || index >= m_spots.size()) return;
    m_dirty = true;
    // Optimistic: the overlay follows the drag.
    QVariantMap m = m_spots[index].toMap();
    m[QStringLiteral("cx")] = cx; m[QStringLiteral("cy")] = cy; m[QStringLiteral("radius")] = radius; m[QStringLiteral("border")] = border;
    m[QStringLiteral("sx")] = sx; m[QStringLiteral("sy")] = sy; m[QStringLiteral("opacity")] = opacity;
    m_spots[index] = m;
    emit spotsChanged();
    QMetaObject::invokeMethod(m_worker, "setSpot", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, index),
                              Q_ARG(double, cx), Q_ARG(double, cy), Q_ARG(double, radius), Q_ARG(double, border), Q_ARG(double, sx), Q_ARG(double, sy), Q_ARG(double, opacity));
    refresh();
    requestRender(true);
}

void EngineService::setSpotAlgorithm(int index, int algorithm, double blurRadius, double fillBrightness) {
    editBoundary();
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0 || index < 0 || index >= m_spots.size()) return;
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "setSpotAlgorithm", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, index),
                              Q_ARG(int, algorithm), Q_ARG(double, blurRadius), Q_ARG(double, fillBrightness));
    refresh();
    requestRender(true);
}

void EngineService::setCurve(int channel, const QVariantList &xs, const QVariantList &ys, int type) {
    editBoundary(QStringLiteral("curve%1").arg(channel));
    if (m_imgid < 0 || channel < 0 || channel > 2 || xs.size() < 2 || xs.size() != ys.size()) return;
    m_dirty = true;
    // Optimistic: the nodes follow the drag; the sampled curve catches up with the render.
    QVariantList channels = m_curve.value(QStringLiteral("channels")).toList();
    if (channel < channels.size()) {
        QVariantMap c = channels[channel].toMap();
        c[QStringLiteral("xs")] = xs; c[QStringLiteral("ys")] = ys; c[QStringLiteral("count")] = int(xs.size()); c[QStringLiteral("type")] = type;
        channels[channel] = c;
        m_curve[QStringLiteral("channels")] = channels;
        m_curve[QStringLiteral("enabled")] = true;
        emit curveChanged();
    }
    QMetaObject::invokeMethod(m_worker, "setCurve", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, channel),
                              Q_ARG(QVariantList, xs), Q_ARG(QVariantList, ys), Q_ARG(int, type));
    refresh();
    requestRender();
}

void EngineService::setCurveLinked(bool linked) {
    editBoundary();
    if (m_imgid < 0) return;
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "setCurveLinked", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(bool, linked));
    refresh();
    requestRender();
}

QStringList EngineService::pointCurveNames() {
    return {QStringLiteral("luma"), QStringLiteral("rgb"), QStringLiteral("red"), QStringLiteral("green"), QStringLiteral("blue")};
}

void EngineService::setPointCurve(const QString &name, const QVariantList &xs, const QVariantList &ys, int type) {
    const int which = int(pointCurveNames().indexOf(name));
    editBoundary(QStringLiteral("pointcurve-") + name);
    if (m_imgid < 0 || which < 0 || xs.size() < 2 || xs.size() != ys.size()) return;
    m_dirty = true;
    // Optimistic, as setCurve is: the nodes follow the drag.
    const auto drawn = [&](QVariantMap c) {
        c[QStringLiteral("xs")] = xs; c[QStringLiteral("ys")] = ys;
        if (which > 0) { c[QStringLiteral("count")] = int(xs.size()); c[QStringLiteral("type")] = type; }
        return c;
    };
    QVariantList channels = m_curve.value(QStringLiteral("channels")).toList();
    const bool linked = m_curve.value(QStringLiteral("linked"), true).toBool();
    const int at = qMax(0, which - 2);
    if (type < 0) type = channels.value(linked ? 0 : at).toMap().value(QStringLiteral("type"), 2).toInt();
    if (which == 0) {
        QVariantMap luma = drawn(m_curve.value(QStringLiteral("luma")).toMap());
        luma[QStringLiteral("enabled")] = true;
        m_curve[QStringLiteral("luma")] = luma;
        emit curveChanged();
    } else if (channels.size() == 3) {
        // One RGB curve or three separate ones, as oma_engine_curve_draw keeps them.
        if (which > 1 && linked) channels[1] = channels[2] = QVariant(channels[0]);
        channels[at] = drawn(channels[at].toMap());
        m_curve[QStringLiteral("channels")] = channels;
        m_curve[QStringLiteral("linked")] = which == 1;
        m_curve[QStringLiteral("enabled")] = true;
        emit curveChanged();
    }
    QMetaObject::invokeMethod(m_worker, "setPointCurve", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, which),
                              Q_ARG(QVariantList, xs), Q_ARG(QVariantList, ys), Q_ARG(int, type));
    refresh();
    requestRender();
}

void EngineService::resetPointCurve(const QString &name) {
    editBoundary();
    setPointCurve(name, QVariantList{0.0, 1.0}, QVariantList{0.0, 1.0});
}

void EngineService::resetCurve(int channel) {
    editBoundary();
    const QVariantList channels = m_curve.value(QStringLiteral("channels")).toList();
    const int type = channel < channels.size() ? channels[channel].toMap().value(QStringLiteral("type"), 2).toInt() : 2;
    setCurve(channel, QVariantList{0.0, 1.0}, QVariantList{0.0, 1.0}, type);
}

QVariantList EngineService::zoneBands() {
    // Lab hues of the eight XMP-style bands, in turns; swatches are
    // roughly the sRGB colour at that hue.
    struct Band { const char *name, *colour; double degrees; };
    static const Band bands[] = {
        {"Red", "#E5484D", 40}, {"Orange", "#F08C2E", 65}, {"Yellow", "#E5C822", 100}, {"Green", "#3DBF5C", 136},
        // Centres in Lab hue (D50). Measured so each colour falls in the band
        // named after it: sky blue ~271, the chart's blue ~298, pure sRGB blue
        // ~306, purple ~318, magenta ~342 (Blue at 265 and Purple at 306 had
        // saturated blues answering to Purple).
        {"Aqua", "#2FBFBF", 200}, {"Blue", "#3B82F6", 295}, {"Purple", "#8B5CF6", 322}, {"Magenta", "#D946A8", 348},
    };
    QVariantList out;
    for (const Band &b : bands)
        out << QVariantMap{{QStringLiteral("name"), QString::fromLatin1(b.name)}, {QStringLiteral("colour"), QString::fromLatin1(b.colour)}, {QStringLiteral("hue"), b.degrees / 360.0}};
    return out;
}

void EngineService::setZone(int band, int channel, double value) {
    editBoundary(QStringLiteral("zone%1.%2").arg(band).arg(channel));
    if (m_imgid < 0 || channel < 0 || channel > 2 || !m_zones.value(QStringLiteral("found")).toBool()) return;
    QVariantList bands = m_zones.value(QStringLiteral("bands")).toList();
    if (band < 0 || band >= bands.size()) return;
    static const char *keys[] = {"lum", "sat", "shift"};
    static const double scale[] = {400.0, 200.0, 1200.0};
    value = qBound(-100.0, value, 100.0);
    QVariantMap b = bands[band].toMap(); b[QString::fromLatin1(keys[channel])] = value; bands[band] = b;
    // The whole channel is rewritten as the eight band nodes.
    QVariantList xs, ys;
    for (const QVariant &bv : bands) {
        const QVariantMap bm = bv.toMap();
        xs << bm.value(QStringLiteral("hue")).toDouble();
        ys << qBound(0.0, 0.5 + bm.value(QString::fromLatin1(keys[channel])).toDouble() / scale[channel], 1.0);
    }
    m_dirty = true;
    // Optimistic, so the slider holds while the engine renders.
    m_zones[QStringLiteral("bands")] = bands;
    m_zones[QStringLiteral("enabled")] = true;
    emit zonesChanged();
    QMetaObject::invokeMethod(m_worker, "setZones", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, channel), Q_ARG(QVariantList, xs), Q_ARG(QVariantList, ys));
    refresh();
    requestRender();
}

void EngineService::setParametric(int region, double value) {
    editBoundary(QStringLiteral("parametric%1").arg(region));
    if (m_imgid < 0 || region < 0 || region > 3 || !m_parametric.value(QStringLiteral("found")).toBool()) return;
    static const char *keys[] = {"highlights", "lights", "darks", "shadows"};
    m_parametric[QString::fromLatin1(keys[region])] = qBound(-100.0, value, 100.0);
    double sliders[4];
    for (int r = 0; r < 4; ++r) sliders[r] = m_parametric.value(QString::fromLatin1(keys[r])).toDouble();
    QVariantList xs, ys;
    ToneRegions::curve(sliders, xs, ys);
    m_dirty = true;
    m_parametric[QStringLiteral("enabled")] = true;
    emit parametricChanged();
    QMetaObject::invokeMethod(m_worker, "setLCurve", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(QVariantList, xs), Q_ARG(QVariantList, ys));
    refresh();
    requestRender();
}

void EngineService::setLabCurve(int channel, const QVariantList &xs, const QVariantList &ys, int type) {
    editBoundary(QStringLiteral("lab-curve%1").arg(channel));
    if (m_imgid < 0 || channel < 1 || channel > 2 || xs.size() < 2 || xs.size() != ys.size() || !m_parametric.value(QStringLiteral("found")).toBool()) return;
    QVariantList ab = m_parametric.value(QStringLiteral("ab")).toList();
    if (ab.size() != 2) return;
    // Shown at once; the engine's own samples replace the editor's preview
    // spline when its read-back lands.
    QVariantMap c = ab[channel - 1].toMap();
    c[QStringLiteral("xs")] = xs; c[QStringLiteral("ys")] = ys; c[QStringLiteral("type")] = type; c[QStringLiteral("samples")] = QVariantList();
    ab[channel - 1] = c;
    m_parametric[QStringLiteral("ab")] = ab; m_parametric[QStringLiteral("enabled")] = true;
    refreshLabColour();
    m_dirty = true;
    emit parametricChanged();
    QMetaObject::invokeMethod(m_worker, "setLabCurve", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, channel), Q_ARG(QVariantList, xs), Q_ARG(QVariantList, ys), Q_ARG(int, type));
    refresh();
    requestRender();
}

// The Lab colour sliders as read from the two curves (see labcolour.h).
void EngineService::refreshLabColour() {
    const QVariantList ab = m_parametric.value(QStringLiteral("ab")).toList();
    if (ab.size() != 2) { m_parametric.remove(QStringLiteral("lab")); return; }
    // Not being dragged: the master comes from the photo's latest Lab step,
    // as it was recorded, so the split reads as the sliders were set.
    if (!m_labMasterKnown && !m_labPending) {
        int last = -1;
        for (int i = 0; i < qMin(m_historyEnd, int(m_history.size())); ++i)
            if (m_history.at(i).toMap().value(QStringLiteral("op")) == QLatin1String("tonecurve")) last = i;
        const QVariantMap masters = m_savedGroups.value(QStringLiteral("lab|") + groupKey(m_path, m_variant)).toMap();
        if (last >= 0 && masters.contains(QString::number(last + 1))) { m_labMaster = masters.value(QString::number(last + 1)).toDouble(); m_labMasterKnown = true; }
    }
    const QVariantMap a = ab[0].toMap(), b = ab[1].toMap();
    m_parametric[QStringLiteral("lab")] = LabColour::sliders(LabColour::read(a.value(QStringLiteral("xs")).toList(), a.value(QStringLiteral("ys")).toList()),
                                                           LabColour::read(b.value(QStringLiteral("xs")).toList(), b.value(QStringLiteral("ys")).toList()),
                                                           &m_labMaster, &m_labMasterKnown);
}

void EngineService::setLabColour(const QString &key, double value) {
    editBoundary(QStringLiteral("lab-colour.") + key);
    QVariantList ab = m_parametric.value(QStringLiteral("ab")).toList();
    if (m_imgid < 0 || ab.size() != 2 || !m_parametric.value(QStringLiteral("found")).toBool()) return;
    QVariantMap lab = m_parametric.value(QStringLiteral("lab")).toMap();
    if (!lab.contains(key) || key == QLatin1String("custom")) return;
    // Moving a slider over curves shaped by hand starts from the sliders' own
    // (neutral) reading of them and replaces the hand-made shape.
    lab[key] = qBound(-100.0, value, 100.0);
    lab[QStringLiteral("custom")] = false;
    if (key == QLatin1String("separation")) { m_labMaster = lab.value(key).toDouble(); m_labMasterKnown = true; }
    const double master = lab.value(QStringLiteral("separation")).toDouble();
    const auto total = [&](const char *family) { return qBound(-100.0, master + lab.value(QString::fromLatin1(family)).toDouble(), 100.0); };
    LabColour::Axis a{total("greens"), total("magentas"), lab.value(QStringLiteral("tintA")).toDouble(), false},
                    b{total("blues"), total("yellows"), lab.value(QStringLiteral("tintB")).toDouble(), false};
    QVariantList xa, ya, xb, yb;
    LabColour::curve(a, xa, ya); LabColour::curve(b, xb, yb);
    const QVariantList *xs[] = {&xa, &xb}, *ys[] = {&ya, &yb};
    for (int ch = 0; ch < 2; ++ch) {
        QVariantMap c = ab[ch].toMap();
        c[QStringLiteral("xs")] = *xs[ch]; c[QStringLiteral("ys")] = *ys[ch]; c[QStringLiteral("type")] = 2; c[QStringLiteral("samples")] = QVariantList();
        ab[ch] = c;
    }
    m_parametric[QStringLiteral("ab")] = ab; m_parametric[QStringLiteral("lab")] = lab; m_parametric[QStringLiteral("enabled")] = true;
    m_labPending = true;
    m_dirty = true;
    emit parametricChanged();
    QMetaObject::invokeMethod(m_worker, "setLabCurves", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(QVariantList, xa), Q_ARG(QVariantList, ya),
                              Q_ARG(QVariantList, xb), Q_ARG(QVariantList, yb), Q_ARG(int, 2));
    refresh();
    requestRender();
}

void EngineService::resetLabColour() {
    editBoundary();
    if (m_imgid < 0 || m_parametric.value("ab").toList().size() != 2) return;
    m_labMaster = 0; m_labMasterKnown = true;
    resetModuleFields("tonecurve", {"tonecurve[1]", "tonecurve[2]", "tonecurve_nodes[1]", "tonecurve_nodes[2]",
        "tonecurve_type[1]", "tonecurve_type[2]", "tonecurve_autoscale_ab"});
}

void EngineService::resetLabCurve(int channel) {
    editBoundary();
    const QVariantList ab = m_parametric.value(QStringLiteral("ab")).toList();
    if (ab.size() != 2 || channel < 1 || channel > 2) return;
    setLabCurve(channel, QVariantList{0.0, 0.5, 1.0}, QVariantList{0.0, 0.5, 1.0}, ab[channel - 1].toMap().value(QStringLiteral("type"), 2).toInt());
}

void EngineService::resetParametric() {
    editBoundary();
    if (m_imgid < 0 || !m_parametric.value(QStringLiteral("found")).toBool()) return;
    resetModuleFields("tonecurve", {"tonecurve[0]", "tonecurve_nodes[0]", "tonecurve_type[0]"});
}

void EngineService::resetZones() {
    editBoundary();
    if (m_imgid < 0 || !m_zones.value(QStringLiteral("found")).toBool()) return;
    m_dirty = true;
    QVariantList xs, ys;
    for (const QVariant &bv : zoneBands()) { xs << bv.toMap().value(QStringLiteral("hue")).toDouble(); ys << 0.5; }
    for (int ch = 0; ch < 3; ++ch)
        QMetaObject::invokeMethod(m_worker, "setZones", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, ch), Q_ARG(QVariantList, xs), Q_ARG(QVariantList, ys));
    refresh();
    requestRender();
}

void EngineService::resetModuleFields(const QString &op, const QStringList &fields) {
    if (m_imgid < 0) return;
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "resetModule", Qt::QueuedConnection,
        Q_ARG(int, m_imgid), Q_ARG(QString, op), Q_ARG(QStringList, fields));
    refresh(); requestRender();
}

void EngineService::resetModule(const QString &op) {
    editBoundary();
    if (m_imgid < 0) return;
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (op == "tonecurve") {
        // Tone regions share their native module with the independent Lab tool.
        resetParametric();
    } else if (op == "liquify") {
        toolAction(op, "clear", {});
    } else if (op == "retouch") {
        applyValues({QVariantMap{{"spotset", true}, {"spots", QVariantList()}}});
        resetModuleFields(op);
    } else {
        // Disabling a print restores the tone mapper that it replaced.
        if (op == "omarawprint" && moduleEnabled(op)) setModuleEnabled(op, false);
        const bool parked = toneMapperParked(op);
        resetModuleFields(op);
        if (parked) setModuleEnabled(op, false);
    }
}

void EngineService::resetTool(const QString &key) {
    editBoundary();
    if (m_imgid < 0) return;
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (key == "light") {
        resetModule("exposure"); resetModule("shadhi");
        resetModuleFields("colorbalancergb", {"contrast"});
    } else if (key == "colorbalancergb") {
        QStringList fields;
        for (const auto &v : paramsFor(key)) {
            const QString field = v.toMap().value("field").toString();
            if (field != "contrast") fields << field;
        }
        resetModuleFields(key, fields);
    } else if (key == "presence") {
        for (const auto &op : {"bilat", "diffuse", "hazeremoval"}) resetModule(op);
    } else if (key == "curves") {
        resetModule("omarawcurve"); resetModule("rgbcurve"); resetModule("tonecurve");
    } else if (key == "lab") {
        resetLabColour();
    } else if (key == "capture") {
        resetModuleFields("demosaic", {"cs_enabled", "cs_radius"});
    } else if (key == "denoiseprofile") {
        resetModule("denoiseprofile"); resetModule("hotpixels");
    } else if (key == "crop") {
        setCrop(0, 0, 1, 1, 0, 0); resetModuleFields("ashift", {"rotation"});
    } else if (key == "ashift") {
        resetModuleFields("ashift", {"lensshift_v", "lensshift_h"});
    } else if (key == "airemove") {
        if (m_ai->mode() == "remove") m_ai->cancel();
        resetModule("omarawrepair");
    } else if (key == "rasterfile") {
        applyValues({QVariantMap{{"rasterset", true}, {"targets", QVariantList()}}});
        resetModuleFields("rasterfile");
    } else if (key == "colorin") {
        if (m_cameraProfileState.value("active").toBool()) selectCameraProfile({});
        resetModule("colorin");
    } else resetModule(key);
}

void EngineService::drainWorker() {
    if (!m_worker || QThread::currentThread() == workerObject()->thread()) return;
    QMetaObject::invokeMethod(m_worker, [] {}, Qt::BlockingQueuedConnection);
}

QVariantList EngineService::firstEditValues() const {
    const auto has = [this](const char *op) {
        for (const QVariant &v : m_params) if (v.toMap().value(QStringLiteral("op")) == QLatin1String(op)) return true;
        return false;
    };
    QVariantList out;
    // Only a RAW is demosaiced: every photo lists the module, but the engine
    // switches it on for raw files alone.
    bool raw = false;
    for (const QVariant &v : m_params) { const QVariantMap p = v.toMap(); if (p.value(QStringLiteral("op")) == QLatin1String("demosaic")) { raw = p.value(QStringLiteral("enabled")).toBool(); break; } }
    if (!raw) return out;
    const auto row = [](const char *op, const QString &field, double value) { return QVariantMap{{"op", QLatin1String(op)}, {"field", field}, {"value", value}}; };
    // Capture sharpening, radius measured from the photo (0 = let the engine).
    out << row("demosaic", QStringLiteral("cs_enabled"), 1) << row("demosaic", QStringLiteral("cs_radius"), 0);
    // Noise reduction, Colour only at 50 (as NoiseReductionPanel.qml sends it).
    if (has("denoiseprofile")) {
        out << row("denoiseprofile", QStringLiteral("mode"), 4) << row("denoiseprofile", QStringLiteral("wavelet_color_mode"), 1)
            << row("denoiseprofile", QStringLiteral("strength"), 1) << row("denoiseprofile", QStringLiteral("overshooting"), 1);
        for (int b = 0; b < 7; ++b)
            out << row("denoiseprofile", QStringLiteral("y[4][%1]").arg(b), 0) << row("denoiseprofile", QStringLiteral("y[5][%1]").arg(b), 0.5);
    }
    // The lens profile, only when both body and lens are known to the database.
    if (m_lensProfile.value(QStringLiteral("cameraFound")).toBool() && m_lensProfile.value(QStringLiteral("lensFound")).toBool())
        for (const QVariant &v : m_params) {
            const QVariantMap p = v.toMap();
            if (p.value(QStringLiteral("op")) != QLatin1String("lens")) continue;
            out << QVariantMap{{"op", QStringLiteral("lens")}, {"field", p.value(QStringLiteral("field"))}, {"enabled", true}};
            break;
        }
    return out;
}

void EngineService::removeSpot(int index) {
    editBoundary();
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0) return;
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "removeSpot", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, index));
    refresh();
    requestRender(true);
}

void EngineService::pickRange(int channel, double fx, double fy) {
    editBoundary();
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0 || m_activeLocal < 0 || channel < 0 || channel > 2) return;
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "pickRange", Qt::QueuedConnection, Q_ARG(int, m_imgid),
                              Q_ARG(int, m_activeLocal), Q_ARG(int, channel), Q_ARG(double, fx), Q_ARG(double, fy));
    refresh();
    requestRender();
}

void EngineService::pickColourRange(double x, double y, double x2, double y2, bool newLocal) {
    if (m_imgid < 0 || (!newLocal && m_activeLocal < 0) || busy() || !std::isfinite(x) || !std::isfinite(y)
        || !std::isfinite(x2) || !std::isfinite(y2)) return;
    editBoundary(); beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "pickColourRange", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, m_activeLocal),
        Q_ARG(double, qBound(0.,x,1.)), Q_ARG(double, qBound(0.,y,1.)), Q_ARG(double, qBound(0.,x2,1.)), Q_ARG(double, qBound(0.,y2,1.)), Q_ARG(bool, newLocal));
    refresh(); requestRender(true);
}

void EngineService::setColourRange(double width, double softness) {
    if (m_imgid < 0 || m_activeLocal < 0 || !std::isfinite(width) || !std::isfinite(softness)) return;
    editBoundary(); beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "setColourRange", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, m_activeLocal),
        Q_ARG(double, qBound(1.,width,360.)), Q_ARG(double, qBound(0.,softness,90.)));
    refresh(); requestRender();
}

void EngineService::addLuminosityMask(const QString &preset) {
    if (m_imgid < 0 || busy()) return;
    for (const auto &p : ColourRange::luminosityPresets) {
        if (preset != QLatin1String(p.key)) continue;
        const QString name = preset == QLatin1String("highlights") ? tr("Highlights")
                           : preset == QLatin1String("midtones") ? tr("Midtones") : tr("Shadows");
        editBoundary(); beginUndoGroup();
        const auto grouped = qScopeGuard([this] { endUndoGroup(); });
        m_dirty = true;
        QMetaObject::invokeMethod(m_worker, "addLuminosityLocal", Qt::QueuedConnection, Q_ARG(int, m_imgid),
            Q_ARG(double, p.from), Q_ARG(double, p.to), Q_ARG(double, p.softness), Q_ARG(QString, name));
        refresh(); requestRender(true);
        return;
    }
}

void EngineService::pickLuminosity(double x, double y, double x2, double y2) {
    if (m_imgid < 0 || busy() || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(x2) || !std::isfinite(y2)) return;
    editBoundary(); beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "pickLuminosity", Qt::QueuedConnection, Q_ARG(int, m_imgid),
        Q_ARG(double, qBound(0.,x,1.)), Q_ARG(double, qBound(0.,y,1.)), Q_ARG(double, qBound(0.,x2,1.)), Q_ARG(double, qBound(0.,y2,1.)),
        Q_ARG(QString, tr("Luminosity")));
    refresh(); requestRender(true);
}

void EngineService::setLuminosityRange(double from, double to, double softness, bool inverse) {
    if (m_imgid < 0 || m_activeLocal < 0 || !std::isfinite(from) || !std::isfinite(to) || !std::isfinite(softness)) return;
    editBoundary(); beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "setLuminosityRange", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, m_activeLocal),
        Q_ARG(double, from), Q_ARG(double, to), Q_ARG(double, softness), Q_ARG(bool, inverse));
    refresh(); requestRender();
}

void EngineService::setMaskInverted(bool on) {
    editBoundary();
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0 || m_activeLocal < 0) return;
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "setMaskInverted", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, m_activeLocal), Q_ARG(bool, on));
    refresh();
    requestRender();
}

QVariantList EngineService::ranges() const {
    for (const QVariant &v : m_locals) {
        const QVariantMap m = v.toMap();
        if (m.value(QStringLiteral("priority")).toInt() == m_activeLocal) return m.value(QStringLiteral("ranges")).toList();
    }
    return {};
}

void EngineService::removeShape(int index) {
    editBoundary();
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0 || m_activeLocal < 0) return;
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "removeShape", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, m_activeLocal), Q_ARG(int, index));
    refresh();
    requestRender();
}

void EngineService::duplicateShape(int index) {
    editBoundary();
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0 || m_activeLocal < 0) return;
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "duplicateShape", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, m_activeLocal), Q_ARG(int, index));
    refresh();
    requestRender();
}

void EngineService::moveShape(int from, int to) {
    editBoundary();
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0 || m_activeLocal < 0 || from == to) return;
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "moveShape", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, m_activeLocal), Q_ARG(int, from), Q_ARG(int, to));
    refresh();
    requestRender();
}

void EngineService::setShapeEnabled(int index, bool on) {
    editBoundary();
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0 || m_activeLocal < 0) return;
    m_dirty = true;
    // Optimistic: the row and the overlay dim at once.
    for (int i = 0; i < m_locals.size(); ++i) {
        QVariantMap l = m_locals[i].toMap();
        if (l.value(QStringLiteral("priority")).toInt() != m_activeLocal) continue;
        QVariantList sh = l.value(QStringLiteral("shapes")).toList();
        if (index < 0 || index >= sh.size()) break;
        QVariantMap m = sh[index].toMap(); m[QStringLiteral("enabled")] = on; sh[index] = m;
        l[QStringLiteral("shapes")] = sh; m_locals[i] = l;
    }
    emit localsChanged();
    QMetaObject::invokeMethod(m_worker, "setShapeEnabled", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, m_activeLocal), Q_ARG(int, index), Q_ARG(bool, on));
    refresh();
    requestRender();
}

void EngineService::renameShape(int index, const QString &name) {
    editBoundary();
    if (m_imgid < 0 || m_activeLocal < 0) return;
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "renameShape", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, m_activeLocal), Q_ARG(int, index), Q_ARG(QString, name));
    refresh();
}

void EngineService::setBrush(int index, double size, double hardness, double flow) {
    editBoundary(QStringLiteral("brush%1").arg(index));
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0 || m_activeLocal < 0) return;
    m_dirty = true;
    for (int i = 0; i < m_locals.size(); ++i) {
        QVariantMap l = m_locals[i].toMap();
        if (l.value(QStringLiteral("priority")).toInt() != m_activeLocal) continue;
        QVariantList sh = l.value(QStringLiteral("shapes")).toList();
        if (index < 0 || index >= sh.size()) break;
        QVariantMap m = sh[index].toMap();
        if (size > 0) m[QStringLiteral("size")] = size;
        if (hardness > 0) m[QStringLiteral("hardness")] = hardness;
        if (flow >= 0) m[QStringLiteral("flow")] = flow;
        sh[index] = m; l[QStringLiteral("shapes")] = sh; m_locals[i] = l;
    }
    emit localsChanged();
    QMetaObject::invokeMethod(m_worker, "setBrush", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, m_activeLocal), Q_ARG(int, index),
                              Q_ARG(double, size), Q_ARG(double, hardness), Q_ARG(double, flow));
    refresh();
    requestRender();
}

void EngineService::renameLocal(int priority, const QString &name) {
    editBoundary();
    if (m_imgid < 0 || name.trimmed().isEmpty()) return;
    m_dirty = true;
    for (int i = 0; i < m_locals.size(); ++i) {
        QVariantMap l = m_locals[i].toMap();
        if (l.value(QStringLiteral("priority")).toInt() == priority) { l[QStringLiteral("name")] = name.trimmed(); m_locals[i] = l; }
    }
    emit localsChanged();
    QMetaObject::invokeMethod(m_worker, "renameLocal", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, priority), Q_ARG(QString, name.trimmed()));
    refresh();
}

void EngineService::copyMask() {
    for (const QVariant &v : m_locals) {
        QVariantMap m = v.toMap();
        if (m.value(QStringLiteral("priority")).toInt() != m_activeLocal) continue;
        m.remove(QStringLiteral("priority"));
        m[QStringLiteral("local")] = true;
        m_maskClipboard = m;
        m_clipW = renderWidth(); m_clipH = renderHeight();
        emit maskClipboardChanged();
        setStatus(tr("Copied the mask of %1").arg(m.value(QStringLiteral("name")).toString()));
        return;
    }
}

void EngineService::pasteMask() {
    editBoundary();
    beginUndoGroup();
    const auto grouped = qScopeGuard([this] { endUndoGroup(); });
    if (m_imgid < 0 || m_maskClipboard.isEmpty()) return;
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "pasteLocal", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(QVariantMap, m_maskClipboard));
    refresh();
    requestRender();
    // Shapes are fractions of the frame, so a different aspect ratio
    // stretches them: say so, and leave the review to the eye.
    const double from = m_clipH > 0 ? double(m_clipW) / m_clipH : 0, to = renderHeight() > 0 ? double(renderWidth()) / renderHeight() : 0;
    if (from > 0 && to > 0 && qAbs(from - to) > 0.02)
        setStatus(tr("Mask pasted onto a differently shaped photo — check the shapes' positions"));
    else
        setStatus(tr("Mask pasted"));
}

// Several items from one action (a preset, a tone-mapper switch, a section
// reset) are one undo step: the ends inside a group are skipped. History's
// own rows still reach every item.
void EngineService::beginUndoGroup() {
    if (m_imgid < 0 || m_undoDepth++ > 0) return;
    ++m_marksInFlight;
    QMetaObject::invokeMethod(m_worker, "markUndo", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(bool, true));
}
void EngineService::endUndoGroup() {
    if (m_undoDepth <= 0 || --m_undoDepth > 0 || m_imgid < 0) return;
    ++m_marksInFlight;
    QMetaObject::invokeMethod(m_worker, "markUndo", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(bool, false));
}
// From a jump still on its way (the read-back lags a render), so quick
// presses each take one more step instead of repeating the same one.
void EngineService::releaseHeldSteps() {
    if (m_marksInFlight > 0 || m_auto.waiting || m_previewParamsDeferred
        || m_receivedParams != m_requestedParams || m_heldSteps == 0) return;
    const int held = m_heldSteps; m_heldSteps = 0;
    for (int i = 0; i < qAbs(held); ++i) held > 0 ? undo() : redo();
}

void EngineService::undo() {
    // Stop a held gesture and read its committed history before choosing a
    // step. The same wait covers Undo immediately after a normal release.
    if (m_previewParamsDeferred) {
        const auto owners = m_previewEditors.keys();
        for (auto *owner : owners) setPreviewEditing(owner, false);
        emit editStateReplaced();
    }
    // A group's end is still on its way back from the worker: until it
    // lands, its inner steps are not known and Undo would take one of them.
    if (m_marksInFlight > 0 || m_auto.waiting || m_receivedParams != m_requestedParams) { ++m_heldSteps; return; }
    int end = (m_jumpTarget >= 0 ? m_jumpTarget : m_historyEnd) - 1;
    while (end > 0 && m_innerSteps.contains(end)) --end;
    if (end >= 0) jumpToHistory(end);
}
void EngineService::redo() {
    if (m_previewParamsDeferred) {
        const auto owners = m_previewEditors.keys();
        for (auto *owner : owners) setPreviewEditing(owner, false);
        emit editStateReplaced();
    }
    if (m_marksInFlight > 0 || m_auto.waiting || m_receivedParams != m_requestedParams) { --m_heldSteps; return; }
    const int count = m_history.size();
    int end = (m_jumpTarget >= 0 ? m_jumpTarget : m_historyEnd) + 1;
    while (end < count && m_innerSteps.contains(end)) ++end;
    if (end <= count) jumpToHistory(end);
}

// Where one History step ends and the next begins. The engine folds an
// edit into the step before it when it is the same adjustment, which is
// right for the samples of one drag and wrong for anything else: Auto and
// then the Exposure slider, or a reset and then its curve, would be one
// step and one Undo would take both. A keyed edit (a slider, a curve point)
// continues its step only while the same control keeps moving; an edit
// without a key is always a step of its own.
QString EngineService::groupKey(const QString &path, int variant) { return path + QLatin1Char('#') + QString::number(variant); }

// The open photo's undo groups, kept beside the engine library so Undo
// takes a reset or a preset back whole after the photo is reopened, even in
// a later session.
void EngineService::storeGroups() {
    if (m_path.isEmpty() || m_groupsPath.isEmpty()) return;
    QList<int> steps(m_innerSteps.cbegin(), m_innerSteps.cend());
    std::sort(steps.begin(), steps.end());
    QVariantList list; for (int i : steps) list << i;
    const QString key = groupKey(m_path, m_variant);
    if (list.isEmpty() ? !m_savedGroups.contains(key) : m_savedGroups.value(key).toList() == list) return;
    if (list.isEmpty()) m_savedGroups.remove(key); else m_savedGroups[key] = list;
    writeGroupsFile();
}

void EngineService::writeGroupsFile() {
    if (m_groupsPath.isEmpty()) return;
    QSaveFile f(m_groupsPath);
    if (f.open(QIODevice::WriteOnly)) { f.write(QJsonDocument(QJsonObject::fromVariantMap(m_savedGroups)).toJson(QJsonDocument::Compact)); f.commit(); }
}

void EngineService::relocateGroups(const QString &oldPath, const QString &newPath, bool folder) {
    storeGroups();
    const auto movedPath = [&](const QString &path) {
        if (path == oldPath) return newPath;
        if (folder && path.startsWith(oldPath + QLatin1Char('/'))) return newPath + path.mid(oldPath.size());
        return path;
    };
    QVariantMap next = m_savedGroups, relocated;
    for (auto it = m_savedGroups.cbegin(); it != m_savedGroups.cend(); ++it) {
        const QString prefix = it.key().startsWith(QLatin1String("lab|")) ? QStringLiteral("lab|") : QString();
        const QString key = it.key().mid(prefix.size());
        const qsizetype separator = key.lastIndexOf(QLatin1Char('#'));
        if (separator < 0) continue;
        const QString path = key.left(separator), target = movedPath(path);
        if (target == path) continue;
        next.remove(it.key());
        relocated[prefix + target + key.mid(separator)] = it.value();
    }
    // Stage both removals and insertions so overlapping folder names cannot
    // erase an entry that was just moved by an earlier iteration.
    for (auto it = relocated.cbegin(); it != relocated.cend(); ++it) next[it.key()] = it.value();
    if (next != m_savedGroups) { m_savedGroups = next; writeGroupsFile(); }
    m_lastAuto.path = movedPath(m_lastAuto.path);
}

void EngineService::copyGroups(const QString &path, int from, int to, bool swap) {
    if (from == to) return;
    storeGroups();
    const QVariantMap before = m_savedGroups;
    const auto transfer = [&](const QString &source, const QString &target) {
        if (before.contains(source)) m_savedGroups[target] = before.value(source);
        else m_savedGroups.remove(target);
    };
    for (const QString &prefix : {QString(), QStringLiteral("lab|")}) {
        const QString a = prefix + groupKey(path, from), b = prefix + groupKey(path, to);
        transfer(a, b);
        if (swap) transfer(b, a);
    }
    if (before != m_savedGroups) writeGroupsFile();
    if (m_lastAuto.path == path) {
        if (swap && m_lastAuto.variant == from) m_lastAuto.variant = to;
        else if (m_lastAuto.variant == to) {
            if (swap) m_lastAuto.variant = from;
            else m_lastAuto = {};
        }
    }
}

void EngineService::forgetGroups(const QString &path, int variant) {
    if (path == m_path && variant == m_variant) {
        emit editStateReplaced();
        m_innerSteps.clear(); m_groupFrom = -1; m_jumpTarget = -1; m_readIsJump = false;
        m_labMasterKnown = false; m_labPending = false;
        cancelAuto();
        m_heldSteps = 0;
    }
    const QString key = groupKey(path, variant);
    const bool groups = m_savedGroups.remove(key) > 0;
    const bool lab = m_savedGroups.remove(QStringLiteral("lab|") + key) > 0;
    if (groups || lab) writeGroupsFile();
    if (m_lastAuto.path == path && m_lastAuto.variant == variant) m_lastAuto = {};
}

// The Lab master slider at a history end, for the open photo (see
// refreshLabColour); kept with the undo groups.
void EngineService::recordLabMaster(int end, double master) {
    if (m_path.isEmpty()) return;
    const QString key = QStringLiteral("lab|") + groupKey(m_path, m_variant);
    QVariantMap masters = m_savedGroups.value(key).toMap();
    masters[QString::number(end)] = master;
    m_savedGroups[key] = masters;
    writeGroupsFile();
}
void EngineService::pruneLabMasters(int end) {
    const QString key = QStringLiteral("lab|") + groupKey(m_path, m_variant);
    if (!m_savedGroups.contains(key)) return;
    QVariantMap masters = m_savedGroups.value(key).toMap();
    bool changed = false;
    for (auto it = masters.begin(); it != masters.end();) { if (it.key().toInt() > end) { it = masters.erase(it); changed = true; } else ++it; }
    if (!changed) return;
    if (masters.isEmpty()) m_savedGroups.remove(key); else m_savedGroups[key] = masters;
    writeGroupsFile();
}

void EngineService::editBoundary(const QString &key) {
    if (m_imgid < 0) return;
    if (!m_autoApplying) {
        cancelAuto();
        // Native edits can merge or renumber rows. A numeric history end
        // alone does not identify the result once another edit is submitted.
        m_lastAuto = {};
    }
    const bool continues = !key.isEmpty() && key == m_editKey && m_editClock.isValid() && m_editClock.elapsed() < 700;
    m_editKey = key; m_editClock.restart();
    if (continues) return;
    QMetaObject::invokeMethod(m_worker, "beginEdit", Qt::QueuedConnection, Q_ARG(int, m_imgid));
}

void EngineService::resetTo(bool start) {
    if (m_imgid < 0) return;
    // A newer replacement supersedes Undo/Redo held for an earlier group.
    // Otherwise the old key press would undo this reset when its mark lands.
    m_heldSteps = 0;
    emit editStateReplaced();
    cancelAuto();
    m_undoDepth = 0;
    m_lastAuto = {};
    m_editKey.clear();
    // The Lab master is remembered only while its slider is being used: from
    // any other state the sliders are read from the curves themselves.
    m_labMasterKnown = false;
    m_dirty = true;
    m_printHeld.clear();
    QMetaObject::invokeMethod(m_worker, "resetHistory", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(bool, start));
    refresh();
    requestRender();
}

void EngineService::jumpHistory(int end) {
    m_heldSteps = 0;
    jumpToHistory(end);
}

void EngineService::jumpToHistory(int end) {
    if (m_imgid < 0) return;
    cancelAuto();
    m_editKey.clear();
    // The Lab master is remembered only while its slider is being used: from
    // any other state the sliders are read from the curves themselves.
    m_labMasterKnown = false;
    m_jumpTarget = end;
    emit historyJumped();
    m_dirty = true;
    QMetaObject::invokeMethod(m_worker, "setHistoryEnd", Qt::QueuedConnection, Q_ARG(int, m_imgid), Q_ARG(int, end));
    ++m_requestedParams;
    QMetaObject::invokeMethod(m_worker, "readParamsAfterJump", Qt::QueuedConnection,
                              Q_ARG(int, m_imgid), Q_ARG(QVariantList, curatedParams()), Q_ARG(int, end));
    requestRender();
}

void EngineService::exportJpeg(const QString &path, int maxEdge, int quality) {
    if (m_imgid < 0) return;
    setStatus(tr("Exporting…"));
    QMetaObject::invokeMethod(m_worker, "exportJpeg", Qt::QueuedConnection,
                              Q_ARG(int, m_imgid), Q_ARG(QString, path), Q_ARG(int, maxEdge), Q_ARG(int, quality));
}

