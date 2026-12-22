#include "engineservice_worker.h"

// ── service ─────────────────────────────────────────────────────────────
EngineService::EngineService(QObject *parent) : QObject(parent) {
    m_ai = new AiService(this);
    m_denoise = new DenoiseService(this);
    m_imageMatch = new ImageMatchService(this);
    connect(&DisplayColour::instance(), &DisplayColour::changed, this, [this] { emit renderedChanged(); emit originalChanged(); emit snapshotChanged(); emit detailChanged(); });
    connect(qApp, &QCoreApplication::aboutToQuit, this, &EngineService::flushEdited);
    m_warmTimer.setSingleShot(true); m_warmTimer.setInterval(150);
    connect(&m_warmTimer, &QTimer::timeout, this, [this] {
        const int longest = qMax(m_viewW, m_viewH);
        if (m_imgid < 0 || m_busy || previewEditing() || m_cropMode || !m_reducedPreviews.load() || longest <= 1024) return;
        m_warmedImage = m_imgid;
        QMetaObject::invokeMethod(m_worker, "warmInteractive", Qt::QueuedConnection, Q_ARG(int, m_imgid),
            Q_ARG(int, int(m_viewW * (1024.0 / longest))), Q_ARG(int, int(m_viewH * (1024.0 / longest))), Q_ARG(int, m_generation.load()));
    });
    m_aheadTimer.setSingleShot(true); m_aheadTimer.setInterval(350);
    connect(&m_aheadTimer, &QTimer::timeout, this, &EngineService::prepareNextAhead);
    m_worker = new EngineWorker;
    connect(m_worker, &EngineWorker::aheadPrepared, this, [this](const QString &path, int variant, bool done) {
        // One interrupted by an edit is tried again once that has rendered.
        if (!done) return;
        m_ahead.removeIf([&](const QVariant &v) { const QVariantMap p = v.toMap(); return p.value(QStringLiteral("path")) == path && p.value(QStringLiteral("variant")).toInt() == variant; });
        prepareNextAhead();
    });
    connect(m_worker,&EngineWorker::imageMatchReady,this,[this](int ticket,const QString &action,const QVariantMap &result,const QString &error) {
        --m_fileOperations;
        if((action=="apply" || action=="undo") && result.value("committed").toBool()) {
            const QString path=result.value("path").toString();const int variant=result.value("variant").toInt();
            emit imageMatchApplied(path,variant);
            const QImage thumbnail=result.value("thumbnail").value<QImage>();
            if(!thumbnail.isNull()) emit editedRender(path,variant,thumbnail,result.value("flags").toInt());
            if(path==m_path && variant==m_variant) {m_dirty=true;refresh();requestRender();}
        }
        emit imageMatchReady(ticket,action,result,error);
        QTimer::singleShot(0, this, &EngineService::renderNextDetail);
    });
    connect(m_worker, &EngineWorker::aiMaskAccepted, this, [this](int imgid, bool ok, const QString &error) {
        if (imgid == m_imgid) emit aiMaskAccepted(ok, error);
    });
    connect(m_worker,&EngineWorker::aiRepairSourceReady,this,[this](int ticket,const QString &path,const QString &error) {
        --m_fileOperations; emit aiRepairSourceReady(ticket,path,error);
        QTimer::singleShot(0, this, &EngineService::renderNextDetail);
    });
    connect(m_worker,&EngineWorker::aiRepairReady,this,[this](int ticket,const QString &key,const QImage &image,const QString &error) {
        --m_fileOperations; emit aiRepairReady(ticket,key,image,error);
        QTimer::singleShot(0, this, &EngineService::renderNextDetail);
    });
    connect(m_worker, &EngineWorker::aiCopyPrepared, this, [this](int ticket, const QString &error) {
        --m_fileOperations; emit aiCopyPrepared(ticket, error);
        QTimer::singleShot(0, this, &EngineService::renderNextDetail);
    });
    connect(m_worker, &EngineWorker::aiSourceReady, this, [this](int ticket, const QString &path, const QString &error) {
        --m_fileOperations; emit aiSourceReady(ticket, path, error);
        QTimer::singleShot(0, this, &EngineService::renderNextDetail);
    });
    connect(m_worker, &EngineWorker::aiRefinementSourceReady, this, [this](int ticket, const QString &path, const QString &error) {
        --m_fileOperations; emit aiRefinementSourceReady(ticket, path, error);
        QTimer::singleShot(0, this, &EngineService::renderNextDetail);
    });
    connect(m_worker, &EngineWorker::denoiseCopyPrepared, this, [this](const QString &path, const QString &error) {
        --m_fileOperations; emit denoiseCopyPrepared(path, error);
        QTimer::singleShot(0, this, &EngineService::renderNextDetail);
    });
    connect(m_worker, &EngineWorker::denoisePreviewReady, this,
        [this](int ticket, const QImage &before, const QImage &after, const QString &error) {
            --m_fileOperations; emit denoisePreviewReady(ticket, before, after, error);
            QTimer::singleShot(0, this, &EngineService::renderNextDetail);
        });
    m_worker->generation = &m_generation;
    m_worker->reducedPreviews = &m_reducedPreviews;
    m_worker->exportFullResolution = &m_exportFullResolution;
    // A measurement run selects the setting by environment before any
    // preferences are loaded; loadSettings() keeps the same rule.
    if (qgetenv("OMARAW_REDUCED_PREVIEWS") == "1") m_reducedPreviews.store(true);
    if (qgetenv("OMARAW_EXPORT_FULL_RESOLUTION") == "1") m_exportFullResolution.store(true);
    m_worker->detailGeneration = &m_detailGeneration;
    m_worker->snapshotGeneration = &m_snapshotGeneration;
    m_worker->offlineCancel = &m_offlineCancel;
    auto *sourceTimer = new QTimer(this);
    sourceTimer->setInterval(2000);
    connect(sourceTimer, &QTimer::timeout, this, [this] {
        if (m_ready && !m_busy && !m_exporting && !m_fileOperations && !m_path.isEmpty()) load(m_path, m_variant);
        if (m_ready && !m_offlineBusy && !m_pendingSmartPreviews.isEmpty()) {
            const QStringList paths = m_pendingSmartPreviews; m_pendingSmartPreviews.clear(); setSmartPreviews(paths, true);
        }
    });
    sourceTimer->start();
    m_worker->moveToThread(&m_thread);
    connect(m_worker, &EngineWorker::undoMarked, this, [this](int imgid, bool start, int end) {
        --m_marksInFlight;
        // Undo/Redo pressed while this mark was on its way run once it lands.
        const auto release = qScopeGuard([this] { releaseHeldSteps(); });
        if (imgid != m_imgid) return;
        if (start) {
            // What was above the start is replaced only if the group records
            // a step; the read-back that shows it (paramsRead) drops those
            // groups. A group that changes nothing keeps Redo's intact.
            m_groupFrom = end;
        } else if (m_groupFrom >= 0) {
            for (int i = m_groupFrom + 1; i < end; ++i) m_innerSteps.insert(i);
            m_groupFrom = -1;
            storeGroups();
        }
    });
    connect(m_worker, &EngineWorker::offlineStep, this, [this](const QString &path, int index, int total, double part) {
        m_offlineProgress = total > 0 ? (index + part) / total : 0;
        m_offlineStatus = (m_smartJob ? tr("Smart Previews %1/%2 · %3") : tr("Offline copies %1/%2 · %3")).arg(index + 1).arg(total).arg(QFileInfo(path).fileName());
        emit offlineChanged();
    });
    connect(m_worker, &EngineWorker::offlineDone, this, [this](int done, int failed, bool cancelled, const QString &error) {
        --m_fileOperations; m_offlineBusy = false;
        if (!cancelled) m_offlineProgress = 1;
        m_offlineStatus = cancelled ? tr("Offline copies cancelled · %1 completed").arg(done)
            : failed ? tr("Offline copies: %1 completed, %2 failed · %3").arg(done).arg(failed).arg(error)
                     : tr("Offline copies updated for %1 originals").arg(done);
        if (m_smartJob) m_offlineStatus = cancelled ? tr("Smart Preview job cancelled · %1 completed").arg(done)
            : failed ? tr("Smart Previews: %1 completed, %2 failed · %3").arg(done).arg(failed).arg(error)
                     : tr("Smart Previews updated for %1 originals").arg(done);
        setStatus(m_offlineStatus);
        refreshSource();
        emit offlineChanged(); emit offlineFinished(done, failed, cancelled);
        QTimer::singleShot(0, this, &EngineService::renderNextDetail);
    });
    connect(m_worker, &EngineWorker::detailRendered, this, [this](int ticket, const QString &key, const QImage &image, const QString &error) {
        m_detailPending = false;
        m_pendingDetailKey.clear();
        if (ticket == m_detailGeneration.load()) {
            if (!image.isNull()) {
                bool retained;
                {
                    QMutexLocker lock(&m_imageMutex);
                    retained = m_detailCache.insert(key, new QImage(image), qMax(1, int((image.sizeInBytes() + 1023) / 1024)));
                }
                if (!retained) {
                    for (auto &layer : m_detailLayers) layer.wanted.clear();
                    m_detailLimited = true;
                }
            } else {
                // Do not endlessly retry a failing module on the same view.
                for (auto &layer : m_detailLayers) layer.wanted.clear();
                m_detailLimited = false;
                if (!error.isEmpty()) setStatus(tr("Detail preview: %1").arg(error));
            }
        }
        releaseRetainedDetailsIfReady();
        emit detailChanged();
        QTimer::singleShot(0, this, &EngineService::renderNextDetail);
    });
    connect(this, &EngineService::busyChanged, this, &EngineService::renderNextDetail);
    connect(this, &EngineService::exportQueueChanged, this, &EngineService::renderNextDetail);
    connect(this, &EngineService::syncChanged, this, &EngineService::renderNextDetail);
    connect(&m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    connect(m_worker, &EngineWorker::inited, this, [this](bool ok, const QString &v) {
        m_available = ok;
        m_ready = ok;
        m_version = ok ? v : QString();
        setStatus(ok ? tr("Ready to develop") : tr("Engine unavailable: %1").arg(v));
        emit availableChanged();
        if (ok) QMetaObject::invokeMethod(m_worker, "probeFormats", Qt::QueuedConnection);
        if (ok && !m_path.isEmpty()) load(m_path);
    });
    connect(m_worker, &EngineWorker::formats, this, [this](const QStringList &have) {
        m_formats = have; notifyExportQueue();
        // Jobs added immediately after startup can arrive before codec
        // discovery. Start those jobs once discovery finishes, while
        // preserving the explicit pause on a recovered queue.
        if (!m_exporting && !m_exportPaused && !m_formats.isEmpty()
            && std::any_of(m_queue.cbegin(), m_queue.cend(), [](const QVariant &v) { return v.toMap().value("status") == "queued"; }))
            exportNext();
    });
    connect(m_worker, &EngineWorker::duplicated, this, [this](const QString &path, int variant, int result, const QString &error) {
        --m_fileOperations;
        if (error.isEmpty() && result >= 0) copyGroups(path, variant, result);
        emit imageDuplicated(path, variant, result, error);
        QTimer::singleShot(0, this, &EngineService::renderNextDetail);
    });
    connect(m_worker, &EngineWorker::relinked, this, [this](const QString &o, const QString &n, const QString &err) {
        --m_fileOperations;
        if (err.isEmpty()) relocateGroups(o, n, true);
        // The loaded image, if it lived there, must be opened again at its new path.
        if (err.isEmpty() && (m_path == o || m_path.startsWith(o + QLatin1Char('/')))) { m_path.clear(); m_imgid = -1; emit imageChanged(); }
        emit folderRelinked(o, n, err);
        QTimer::singleShot(0, this, &EngineService::renderNextDetail);
    });
    connect(m_worker, &EngineWorker::moved, this, [this](const QString &o, const QString &n, const QString &err) {
        --m_fileOperations;
        if (err.isEmpty()) relocateGroups(o, n, false);
        // The open photo keeps its engine id under the new name; the
        // develop was dropped on the worker, so load it again.
        if (err.isEmpty() && m_path == o) { m_path = n; emit imageChanged(); const int v = m_variant; m_imgid = -1; load(n, v); }
        emit imageMoved(o, n, err);
        QTimer::singleShot(0, this, &EngineService::renderNextDetail);
    });
    connect(m_worker, &EngineWorker::removed, this, [this](const QString &path, int variant, const QString &err) {
        --m_fileOperations;
        if (err.isEmpty()) forgetGroups(path, variant);
        if (err.isEmpty() && path == m_path && variant == m_variant) { m_imgid = -1; emit imageChanged(); }
        emit imageRemoved(path, variant, err);
        QTimer::singleShot(0, this, &EngineService::renderNextDetail);
    });
    connect(m_worker, &EngineWorker::applied, this, [this](const QString &path, int variant, bool ok, const QString &err, const QImage &render, int flags) {
        // A partly applied edit still changed the photo: its thumbnail follows.
        if (!render.isNull()) emit editedRender(path, variant, render, flags);
        if (ok) ++m_syncDone;
        else { ++m_syncFailed; setStatus(tr("Could not apply settings to %1: %2").arg(QFileInfo(path).fileName(), err)); }
        --m_syncPending;
        emit syncChanged();
        if (m_syncPending <= 0) {
            m_syncPending = 0;
            if (!m_syncFailed) setStatus(m_syncDone == 1 ? tr("Applied settings to one photo") : tr("Applied settings to %1 photos").arg(m_syncDone));
            emit syncFinished(m_syncDone, m_syncFailed);
        }
    });
    connect(m_worker, &EngineWorker::exactHistoryReplaced, this, [this](const QString &path, int variant) {
        forgetGroups(path, variant);
        if (path == m_path && variant == m_variant && m_imgid >= 0) {
            refresh(); requestRender();
        }
    });
    connect(m_worker, &EngineWorker::swapped, this, [this](const QString &path, int a, int b, const QString &err) {
        --m_fileOperations;
        if (err.isEmpty()) copyGroups(path, a, b, true);
        // The loaded image keeps its engine id; only its version label moved.
        if (err.isEmpty() && path == m_path) { if (m_variant == a) m_variant = b; else if (m_variant == b) m_variant = a; emit imageChanged(); }
        emit versionsSwapped(path, a, b, err);
        QTimer::singleShot(0, this, &EngineService::renderNextDetail);
    });
    connect(m_worker, &EngineWorker::opened, this, [this](const QString &path, int variant, int id, const QString &err) {
        // A superseded open still finished: account for it before deciding
        // whether it matters, or the busy counter never reaches zero.
        --m_pending;
        if (path != m_path || variant != m_variant) { setBusy(m_pending > 0); return; } // user moved on
        if (id < 0) { m_openFailed = true; paramsTouched(); setStatus(tr("Engine could not open %1: %2").arg(QFileInfo(path).fileName(), err)); setBusy(m_pending > 0); return; }
        m_imgid = id;
        m_curveHistogram.clear(); m_curveHistogramSerial = 0; m_curveHistogramInFlight = false;
        emit curveHistogramChanged();
        emit imageChanged();
        refresh();
        requestRender();
        if (m_snapshotId) requestSnapshot();
    });
    connect(m_worker, &EngineWorker::exposureMeterRead, this,
            [this](int imgid, int gen, int serial, bool valid, double exposure, const QString &error) {
        --m_pending;
        if (serial != m_autoSerial || !m_auto.waiting || imgid != m_imgid || gen != m_generation.load()) {
            if (serial == m_autoSerial) cancelAuto();
            setBusy(m_pending > 0); return;
        }
        const AutoRun run = m_auto;
        m_auto = AutoRun();
        if (!valid) {
            setStatus(error.isEmpty() ? tr("Not enough image detail to calculate exposure") : error);
        } else if (!run.restored && !run.needsExposure && qAbs(exposure - run.from) < 0.1) {
            m_lastAuto = {m_path, m_variant, m_historyEnd, run.from, m_sourceStamp};
            setStatus(tr("Exposure is already set"));
        } else {
            // One absolute setting, one undo group, one published render.
            // The meter never writes trial edits or consumes the redo branch.
            beginUndoGroup();
            QVariantList values{QVariantMap{{"op", "exposure"}, {"field", "exposure"}, {"value", exposure}},
                                QVariantMap{{"op", "exposure"}, {"field", "mode"}, {"value", 0}}};
            if (run.restored) values << QVariantMap{{"op", "sigmoid"}, {"enabled", true}};
            m_autoApplying = true;
            applyValues(values);
            m_autoApplying = false;
            endUndoGroup();
            m_lastAuto = {m_path, m_variant, -1, exposure, m_sourceStamp};
            setStatus(tr("Exposure set to %1 EV").arg(exposure, 0, 'f', 2));
        }
        setBusy(m_pending > 0);
    });
    connect(m_worker, &EngineWorker::proofFailed, this, [this](const QString &e) { setStatus(tr("Soft proof: %1").arg(e)); });
    connect(m_worker, &EngineWorker::geometryFinished, this, [this](int imgid, int gen, int operation, bool ok, const QString &error) {
        --m_pending;
        m_geometryBusy = false;
        const bool current = imgid == m_imgid && gen == m_generation.load();
        if (current) {
            m_geometryStatus = ok ? tr("Correction applied. Undo restores the previous geometry.") : error;
            if (ok) { m_dirty = true; refresh(); }
            // Geometry status and drawing instructions can resize the viewer.
            // Catch up to its final bounds after analysis, including failure.
            requestRender();
        }
        emit geometryChanged();
        setBusy(m_pending > 0);
        if (current && (ok || !error.isEmpty())) emit geometryCompleted(operation, ok);
    });
    connect(m_worker, &EngineWorker::rendered, this, [this](int imgid, int gen, const QImage &display, int displayRevision, const QImage &img, const QImage &linear, const QImage &plain,
                                                            const QImage &encoded, const QImage &measured, int fullWidth, int fullHeight, int ms, int flags) {
        --m_pending;
        if (imgid != m_imgid || gen != m_generation.load()) { setBusy(m_pending > 0); return; }
        m_renderedGeneration = gen;
        { QMutexLocker l(&m_imageMutex); m_viewImage = img; m_displayImage = display; m_displayRevision = displayRevision; m_linearImage = linear; m_image = encoded; m_plain = plain; }
        m_renderFlags = flags;
        ++m_renderSerial;
        m_renderMs = ms;
        // The histogram and scopes describe the picture as it will come out,
        // the soft proof included — but never the proof's gamut-warning paint,
        // which is a marker, not a colour of the picture.
        { QMutexLocker l(&m_imageMutex); m_measured = measured.isNull() ? m_image : measured; }
        m_histogram = Backend::histogramOf(m_measured.scaled(256, 256, Qt::KeepAspectRatio));
        rebuildScope();
        // Geometry belongs to this accepted frame, including its crop mode.
        // Publishing sensor dimensions during parameter refresh made the fit
        // view breathe and needlessly reset native zoom/detail requests.
        if (fullWidth > 0 && fullHeight > 0 && (fullWidth != m_fullW || fullHeight != m_fullH)) {
            clearRetainedDetails();
            m_fullW = fullWidth; m_fullH = fullHeight;
            emit fullSizeChanged();
        }
        if (qEnvironmentVariableIsSet("OMARAW_RENDER_SPLIT")) qWarning("shown %lld ms after opening %s", m_sinceLoad.elapsed(), qPrintable(QFileInfo(m_path).fileName()));
        emit renderedChanged();
        rebuildMask();   // the ranges read the render, so it follows every one
        rebuildClipping();
        if (autoRunning()) QTimer::singleShot(0, this, &EngineService::continueAuto);
        requestRawClipping();
        requestRetouchPreview();
        setStatus(tr("Rendered %1 × %2 in %3 ms").arg(img.width()).arg(img.height()).arg(ms));
        // The thumbnail, catalogue row and sidecar follow once a drag ends:
        // its release always renders again.
        if (m_dirty && !previewEditing()) { m_dirty = false; emit editedRender(m_path, m_variant, plain, flags); }
        setBusy(m_pending > 0);
        rebuildDetails();
        if (m_warmedImage != m_imgid && !previewEditing()) m_warmTimer.start();
        if (!m_ahead.isEmpty()) m_aheadTimer.start();
    });
    connect(m_worker, &EngineWorker::rawClippingRead, this, [this](int imgid, int gen, int serial, const QImage &image, const QString &status) {
        if (imgid!=m_imgid || gen!=m_generation.load() || serial!=m_rawClippingSerial || !m_rawClippingShown) return;
        { QMutexLocker l(&m_imageMutex); m_rawClippingImage=image; }
        m_rawClippingStatus=status;
        emit rawClippingChanged();
    });
    connect(m_worker,&EngineWorker::retouchPreviewRead,this,[this](int imgid,int gen,int serial,const QImage &image,const QString &error){
        if(imgid!=m_imgid || gen!=m_generation.load() || serial!=m_retouchPreviewSerial)return;
        {QMutexLocker l(&m_imageMutex);m_retouchPreviewImage=image;}
        emit retouchPreviewChanged();if(!error.isEmpty())setStatus(error);
    });
    connect(m_worker, &EngineWorker::paramsRead, this, [this](int imgid, const QVariantList &p, const QVariantList &h, int end) {
        ++m_receivedParams;
        if (imgid != m_imgid) return;
        ++m_paramsSerial;
        // An edit made below the top of history replaces everything above
        // it, and the new steps reuse those numbers: what was inside an undo
        // group up there is gone. A jump (undo/redo) moves the end without
        // replacing anything, so its own read-back is told apart.
        const bool jumped = m_readIsJump;
        m_readIsJump = false;
        if (jumped) { if (m_jumpTarget == m_readJumpTarget) m_jumpTarget = -1; }
        else if (m_historyEnd < m_history.size() && end == h.size())
            for (auto it = m_innerSteps.begin(); it != m_innerSteps.end();) it = *it > m_historyEnd ? m_innerSteps.erase(it) : std::next(it);
        // One edit made after an Undo can add more than one step: the engine
        // brings the always-on modules' placeholder steps back with it. They
        // change nothing, so Undo takes them with the edit, as one step.
        if (!jumped && m_groupFrom < 0 && m_historyEnd >= 0 && m_historyEnd < m_history.size() && end > m_historyEnd + 1 && end == h.size())
            for (int i = m_historyEnd + 1; i < end; ++i) m_innerSteps.insert(i);
        if (!jumped) storeGroups();
        // Past the end of an old branch, the recorded Lab masters above it are gone.
        if (!jumped && m_historyEnd < m_history.size() && end == h.size()) {
            pruneLabMasters(m_historyEnd);
            // A new branch reuses the deleted rows' numbers. The old Auto
            // result belonged to those edits, not to the numeric index.
            if (m_lastAuto.path == m_path && m_lastAuto.variant == m_variant && m_lastAuto.end > m_historyEnd)
                m_lastAuto = {};
        }
        // A Lab slider's step has landed: remember the master it was set with,
        // so Undo, Redo and reopening show the sliders as they were moved.
        if (!jumped && m_labPending && m_labMasterKnown) { recordLabMaster(end, m_labMaster); }
        if (!jumped) m_labPending = false;
        m_params = p;
        m_history = h;
        m_historyEnd = end;
        if (m_lastAuto.end < 0 && m_lastAuto.path == m_path && !m_auto.waiting && m_undoDepth == 0) m_lastAuto.end = end;
        paramsTouched();
        emit historyChanged();
        if (m_heldSteps) QTimer::singleShot(0, this, &EngineService::releaseHeldSteps);
        if (autoRunning()) QTimer::singleShot(0, this, &EngineService::continueAuto);
    });
    connect(m_worker, &EngineWorker::historyReset, this, [this](int imgid) {
        if (imgid != m_imgid) return;
        // Runs after all earlier worker marks and before the reset read-back.
        // Saved grouping/Lab state must not attach to newly numbered edits.
        const QString key = groupKey(m_path, m_variant);
        const bool groups = m_savedGroups.remove(key) > 0;
        const bool lab = m_savedGroups.remove(QStringLiteral("lab|") + key) > 0;
        if (groups || lab) writeGroupsFile();
        m_innerSteps.clear(); m_groupFrom = -1; m_jumpTarget = -1; m_readIsJump = false;
        m_labMasterKnown = false; m_labPending = false;
        // resetTo already cancelled the old gesture and Auto run. Do not
        // cancel a newer edit/Auto request submitted while reset was queued.
        m_history.clear(); m_historyEnd = 0;
    });
    // History rows were deleted with a removed local: every remembered step
    // number above them is stale. A group still open restarts here.
    connect(m_worker, &EngineWorker::historyRewritten, this, [this](int imgid, int end) {
        if (imgid != m_imgid) return;
        m_lastAuto = {};
        m_innerSteps.clear(); m_jumpTarget = -1;
        if (m_groupFrom >= 0) m_groupFrom = end;
        storeGroups();
    });
    // A jump that did not happen must not make a later edit look like one.
    connect(m_worker, &EngineWorker::jumpFailed, this, [this](int imgid) { if (imgid == m_imgid) m_jumpTarget = -1; });
    connect(m_worker, &EngineWorker::jumpRead, this, [this](int imgid, int target) { if (imgid == m_imgid) { m_readIsJump = true; m_readJumpTarget = target; } });
    connect(m_worker, &EngineWorker::sidecarEditRead, this, &EngineService::sidecarEditReady);
    connect(m_worker, &EngineWorker::basecurveRead, this, [this](int imgid, bool on) { if (imgid == m_imgid) m_basecurveOn = on; });
    connect(m_worker,&EngineWorker::toolStateRead,this,[this](int imgid,const QVariantMap &state){if(imgid==m_imgid){m_toolState=state;emit toolStateChanged();}});
    connect(m_worker, &EngineWorker::spotsRead, this, [this](int imgid, const QVariantList &l) {
        if (imgid != m_imgid) return;
        m_spots = l;
        if (m_activeSpot >= l.size()) setActiveSpot(l.size() - 1);
        emit spotsChanged();
    });
    connect(m_worker, &EngineWorker::spotAdded, this, [this](int imgid, int i) { if (imgid == m_imgid) setActiveSpot(i); });
    connect(m_worker, &EngineWorker::curveRead, this, [this](int imgid, const QVariantMap &c) { if (imgid != m_imgid) return; m_curve = c; emit curveChanged(); });
    connect(m_worker, &EngineWorker::zonesRead, this, [this](int imgid, const QVariantMap &z) { if (imgid != m_imgid) return; m_zones = z; emit zonesChanged(); });
    connect(m_worker, &EngineWorker::parametricRead, this, [this](int imgid, const QVariantMap &p) {
        if (imgid != m_imgid) return;
        m_parametric = p;
        if (m_labImage != imgid) { m_labImage = imgid; m_labMasterKnown = false; }
        refreshLabColour();
        emit parametricChanged();
    });
    connect(m_worker, &EngineWorker::cropRead, this, [this](int imgid, const QVariantMap &c) { if (imgid != m_imgid) return; m_crop = c; emit cropChanged(); });
    connect(m_worker, &EngineWorker::inputHistogramRead, this, [this](int imgid, const QString &op, int serial, const QVariantList &bins) {
        if (imgid != m_imgid || op != QLatin1String("rgbcurve")) return;
        m_curveHistogramInFlight = false;
        if (!bins.isEmpty()) { m_curveHistogram = bins; emit curveHistogramChanged(); }
        else m_curveHistogramSerial = -1;
        // Settings moved on while it was being made: one more, for the latest.
        if (serial != m_paramsSerial) loadCurveHistogram();
    });
    connect(m_worker, &EngineWorker::lensRead, this, [this](int imgid, const QVariantMap &l) { if (imgid != m_imgid || l == m_lensProfile) return; m_lensProfile = l; emit lensProfileChanged(); });
    connect(m_worker, &EngineWorker::cameraProfilesRead, this, [this](int imgid, const QVariantMap &state) {
        if (imgid != m_imgid || state == m_cameraProfileState) return;
        m_cameraProfileState = state; emit cameraProfileStateChanged();
    });
    connect(m_worker, &EngineWorker::lensCandidatesRead, this, [this](int imgid, const QStringList &names) { if (imgid != m_imgid) return; m_lensCandidates = names; emit lensCandidatesChanged(); });
    connect(m_worker, &EngineWorker::localsRead, this, [this](int imgid, const QVariantList &l) {
        if (imgid != m_imgid) return;
        m_locals = l;
        bool stillThere = false;
        for (const QVariant &v : l) if (v.toMap().value(QStringLiteral("priority")).toInt() == m_activeLocal) stillThere = true;
        if (!stillThere) { setActiveLocal(l.isEmpty() ? -1 : l.last().toMap().value(QStringLiteral("priority")).toInt()); setActiveShape(0); }
        // A removed shape must not leave the panel and overlay pointing past
        // the end of the group.
        const int n = shapes().size();
        if (m_activeShape >= n) setActiveShape(qMax(0, n - 1));
        emit localsChanged();
        rebuildMask();
    });
    connect(m_worker, &EngineWorker::originalRendered, this, [this](int imgid, int serial, const QImage &img, const QImage &encoded, int width, int height) {
        --m_pending;
        setBusy(m_pending > 0);
        if (imgid != m_imgid || serial != m_originalGeneration) return;
        { QMutexLocker l(&m_imageMutex); m_originalView = img; m_original = encoded; }
        m_originalFullW = width; m_originalFullH = height;
        ++m_originalSerial;
        emit originalChanged();
        rebuildDetails();
    });
    connect(m_worker, &EngineWorker::snapshotRendered, this, [this](int imgid, int ticket, int id, int comparisonImage,
                                                                   const QImage &image, int width, int height, const QString &error) {
        --m_pending;
        if (imgid == m_imgid && ticket == m_snapshotGeneration.load() && id == m_snapshotId) {
            m_snapshotEngineId = image.isNull() ? -1 : comparisonImage;
            m_snapshotFullW = image.isNull() ? 0 : width; m_snapshotFullH = image.isNull() ? 0 : height;
            { QMutexLocker lock(&m_imageMutex); m_snapshotView = image; }
            ++m_snapshotSerial;
            m_snapshotStatus = image.isNull() ? tr("Snapshot detail unavailable. Showing saved preview.%1")
                .arg(error.isEmpty() ? QString() : " " + error) : QString();
            emit snapshotChanged();
            rebuildDetails();
        }
        setBusy(m_pending > 0);
    });
    connect(m_worker, &EngineWorker::maskCoverageRendered, this, [this](int imgid, int priority, int serial, const QImage &img) {
        --m_pending;
        setBusy(m_pending > 0);
        m_maskCoveragePending = false;
        if (imgid != m_imgid || priority != m_activeLocal || serial != m_renderSerial) { rebuildMask(); return; }
        m_maskCoverage = img;
        m_maskCoverageFor = priority;
        m_maskCoverageSerial = serial;
        paintMask();
    });
    connect(m_worker, &EngineWorker::localAdded, this, [this](int imgid, int p) { if (imgid == m_imgid && p > 0) { setActiveLocal(p); setActiveShape(0); } });
    connect(m_worker, &EngineWorker::shapeAdded, this, [this](int imgid, int p, int i) { if (imgid == m_imgid && p == m_activeLocal) setActiveShape(i); });
    connect(m_worker, &EngineWorker::dropped, this, [this] {
        --m_pending;
        setBusy(m_pending > 0);
    });
    connect(m_worker, &EngineWorker::renderFailed, this, [this](int imgid, int gen) {
        if (imgid == m_imgid && gen == m_generation.load()) {
            m_failedGeneration = gen;
            cancelAuto();
        }
    });
    connect(m_worker, &EngineWorker::failed, m_worker, [this](const QString &e) {
        if (m_worker->capturingErrors) return;
        QMetaObject::invokeMethod(this, [this, e] {
            setStatus(tr("Engine error: %1").arg(e));
            emit engineFailed(e);
        }, Qt::QueuedConnection);
    }, Qt::DirectConnection);
    connect(m_worker, &EngineWorker::notice, this, [this](const QString &message) { setStatus(message); });
    connect(m_worker, &EngineWorker::exportDone, this, [this](const QString &path, bool ok, const QString &err) {
        setStatus(ok ? tr("Exported %1").arg(path) : tr("Export failed: %1").arg(err));
        emit exported(path, ok);
    });
    connect(m_worker, &EngineWorker::fileExported, this, [this](const QString &src, const QString &out, bool ok, const QString &err, const QString &copiedOriginal) {
        for (int i = 0; i < m_queue.size(); ++i) {
            QVariantMap row = m_queue[i].toMap();
            if (row.value(QStringLiteral("file")) != src || row.value(QStringLiteral("status")) != QLatin1String("rendering")) continue;
            // (one row renders at a time, so file + status is enough even with variants)
            row[QStringLiteral("status")] = ok ? QStringLiteral("done") : QStringLiteral("failed");
            row[QStringLiteral("out")] = out;
            row[QStringLiteral("error")] = err;
            if (!copiedOriginal.isEmpty()) row[QStringLiteral("original")] = copiedOriginal;
            m_queue[i] = row;
            break;
        }
        if (ok) ++m_exportDone; else ++m_exportFailed;
        {
            int variant = 0;
            for (const QVariant &v : std::as_const(m_queue)) { const QVariantMap r = v.toMap(); if (r.value(QStringLiteral("file")) == src && r.value(QStringLiteral("out")) == out) { variant = r.value(QStringLiteral("variant")).toInt(); break; } }
            emit sourceExported(src, variant, ok);
        }
        notifyExportQueue();
        exportNext();
    });
    m_thread.start();
}

QObject *EngineService::workerObject() const { return m_worker; }

EngineService::~EngineService() {
    m_imageMatch->cancel();
    m_ai->cancel();
    m_denoise->cancel();
    ColourPipeline::instance().setPrimaryGradeInteractive(this, false);
    m_offlineCancel.store(true);
    invalidatePreview();
    ++m_snapshotGeneration;
    QMetaObject::invokeMethod(m_worker, "clearSnapshot", Qt::BlockingQueuedConnection);
    QMetaObject::invokeMethod(m_worker,[worker=m_worker]{worker->clearMatchReference();},Qt::BlockingQueuedConnection);
    m_thread.quit();
    // A full-resolution encoder may take longer than ten seconds. Never
    // destroy its thread while it still owns an image or writes an output.
    m_thread.wait();
}

void EngineService::start(const QString &prefix, const QString &configDir, const QString &cacheDir, const QString &library) {
    m_rawCameraDatabase = prefix + QStringLiteral("/share/darktable/rawspeed/cameras.xml");
    QDir().mkpath(QFileInfo(library).absolutePath());
    m_queuePath = library + QStringLiteral(".exports.json");
    m_groupsPath = library + QStringLiteral(".undo-groups.json");
    {
        QFile f(m_groupsPath);
        if (f.open(QIODevice::ReadOnly)) m_savedGroups = QJsonDocument::fromJson(f.readAll()).object().toVariantMap();
    }
    m_queueUnreadable = !ExportState::load(m_queuePath, &m_queue, &m_queueError);
    m_exportPaused = std::any_of(m_queue.cbegin(), m_queue.cend(), [](const QVariant &v) { return v.toMap().value("status") == "queued"; });
    notifyExportQueue();
    setStatus(tr("Starting engine…"));
    QMetaObject::invokeMethod(m_worker, "init", Qt::QueuedConnection,
                              Q_ARG(QString, prefix), Q_ARG(QString, configDir), Q_ARG(QString, cacheDir), Q_ARG(QString, library));
}

void EngineService::setStatus(const QString &s) { if (s == m_status) return; m_status = s; emit statusChanged(); }
void EngineService::setBusy(bool b) { if (b == m_busy) return; m_busy = b; emit busyChanged(); }

QVariantMap EngineService::offlineInfo(const QString &path) const { return OfflineStore::instance().info(path); }

void EngineService::setOfflineCopies(const QStringList &paths, bool keep) {
    if (!m_ready || m_offlineBusy || paths.isEmpty()) return;
    QStringList unique = paths; unique.removeDuplicates();
    invalidateDetails();
    m_smartJob = false;
    ++m_fileOperations; m_offlineBusy = true; m_offlineProgress = 0; m_offlineCancel.store(false);
    m_offlineStatus = keep ? tr("Preparing verified offline originals…") : tr("Checking originals before removing offline copies…");
    emit offlineChanged();
    QMetaObject::invokeMethod(m_worker, "offlineCopies", Qt::QueuedConnection, Q_ARG(QStringList, unique), Q_ARG(bool, keep), Q_ARG(bool, false));
}


