#include "denoiseservice.h"
#include "airuntime.h"
#include "engineservice.h"
#include "aiservice.h"
#include "metadata.h"
#include "colourpipeline.h"
#include "displaycolour.h"
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTemporaryFile>
#include <QUrl>
#include <QDateTime>
#include <QPointer>
#include <QThreadPool>
#include <cerrno>
#include <cmath>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

DenoiseService::DenoiseService(EngineService *engine) : QObject(engine), m_engine(engine) {
    m_process.setUnixProcessParameters(QProcess::UnixProcessFlag::CreateNewSession);
    m_timeout.setSingleShot(true);
    connect(&m_timeout, &QTimer::timeout, this, [this] { stop(); fail(tr("AI denoise timed out. Try CPU processing.")); });
    connect(&m_process, &QProcess::readyReadStandardOutput, this, &DenoiseService::readOutput);
    connect(&m_process, &QProcess::readyReadStandardError, this, [this] { m_errors += m_process.readAllStandardError(); m_errors = m_errors.right(4096); });
    connect(&m_process, &QProcess::finished, this, &DenoiseService::finished);
    connect(&m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart && m_busy) fail(tr("Could not start AI denoise: %1").arg(m_process.errorString()));
    });
    connect(engine, &EngineService::imageChanged, this, [this] {
        // Settings belong to the selected photo even before its first request,
        // and after cancellation has discarded the worker's source identity.
        if (m_photoId == m_engine->imageId() && m_photoPath == m_engine->imagePath()) return;
        m_photoId = m_engine->imageId(); m_photoPath = m_engine->imagePath();
        if (m_busy && !m_installing && !m_finishingCopy) cancel();
        else if (!m_busy && !m_finishingCopy) m_temp.reset();
        clearPreview(); m_image = -1; m_iso = 0; m_x = m_y = .5;
        m_previewArea.clear(); m_navigationPending = false; emit previewAreaChanged();
        m_sensor.clear(); m_model.clear(); m_actualBackend.clear(); emit changed();
    });
    connect(engine, &EngineService::editRevisionChanged, this, [this] {
        if (m_busy && !m_installing && m_request.value("action") == "preview") cancel();
        else if (!before().isEmpty()) { clearPreview(); emit changed(); }
    });
    connect(engine, &EngineService::denoisePreviewReady, this,
        [this](int ticket, const QImage &before, const QImage &after, const QString &error) {
            if (!m_busy || m_installing || ticket != m_serial || m_request.value("action") != "preview") return;
            if (!error.isEmpty() || before.isNull() || after.isNull() || before.size() != after.size()) {
                fail(error.isEmpty() ? tr("Cannot render the denoise comparison.") : error); return;
            }
            { QMutexLocker lock(&m_mutex); m_before = before; m_after = after; }
            const int sw = m_answer.value("sensorWidth").toInt(), sh = m_answer.value("sensorHeight").toInt();
            const int w = m_answer.value("width").toInt(), h = m_answer.value("height").toInt();
            const int x = m_answer.value("left").toInt(), y = m_answer.value("top").toInt();
            const int orientation = m_answer.value("orientation", 1).toInt();
            int dx = x, dy = y;
            switch (orientation) {
            case 2: dx = sw-x-w; break;
            case 3: dx = sw-x-w; dy = sh-y-h; break;
            case 4: dy = sh-y-h; break;
            case 5: dx = y; dy = x; break;
            case 6: dx = sh-y-h; dy = x; break;
            case 7: dx = sh-y-h; dy = sw-x-w; break;
            case 8: dx = y; dy = sw-x-w; break;
            }
            const bool transpose = orientation >= 5;
            m_previewArea = {{"x", dx}, {"y", dy}, {"width", transpose ? h : w}, {"height", transpose ? w : h},
                {"frameWidth", transpose ? sh : sw}, {"frameHeight", transpose ? sw : sh},
                {"sensorWidth", sw}, {"sensorHeight", sh}, {"sensorX", x}, {"sensorY", y}, {"orientation", orientation}};
            emit previewAreaChanged();
            ++m_serial; m_busy = false; m_progress = 1;
            m_status = tr("Preview ready · %1 · %2. Colour adjustments included.").arg(m_model, m_actualBackend);
            emit changed();
            if (m_navigationPending) {
                const auto position = m_pendingPosition;
                m_navigationPending = false;
                previewAt(position.x(), position.y());
            }
        });
    connect(engine, &EngineService::denoiseCopyPrepared, this, [this](const QString &path, const QString &error) {
        if (!m_finishingCopy || path != m_destination) return;
        m_finishingCopy = false;
        m_temp.reset();
        if (!error.isEmpty()) {
            fail(tr("DNG saved at %1, but its edits could not be copied: %2").arg(path, error)); return;
        }
        const QString original = m_source; const int variant = m_variant;
        m_busy = false; m_progress = 1;
        m_status = tr("AI denoise applied. The original is unchanged."); emit changed();
        emit saved(path, original, variant);
    });
    connect(&DisplayColour::instance(), &DisplayColour::changed, this, &DenoiseService::changed);
    m_batchProcess.setUnixProcessParameters(QProcess::UnixProcessFlag::CreateNewSession);
    m_batchTimeout.setSingleShot(true);
    connect(&m_batchTimeout, &QTimer::timeout, this, [this] {
        stopBatchProcess();
        ++m_batchFailed; ++m_batchDone; m_batchItemProgress = 0;
        m_batchStatus = tr("Batch denoise: timed out on %1, continuing…").arg(QFileInfo(m_batchCurrent.source).fileName());
        emit batchChanged();
        startNextBatchItem();
    });
    connect(&m_batchProcess, &QProcess::readyReadStandardOutput, this, &DenoiseService::readBatchOutput);
    connect(&m_batchProcess, &QProcess::readyReadStandardError, this, [this] {
        m_batchErrors += m_batchProcess.readAllStandardError(); m_batchErrors = m_batchErrors.right(4096);
    });
    connect(&m_batchProcess, &QProcess::finished, this, &DenoiseService::batchProcessFinished);
    connect(&m_batchProcess, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart && m_batchBusy) {
            ++m_batchFailed; ++m_batchDone; m_batchItemProgress = 0;
            m_batchStatus = tr("Batch denoise failed to start: %1").arg(m_batchProcess.errorString());
            emit batchChanged();
            startNextBatchItem();
        }
    });
}
DenoiseService::~DenoiseService() { stop(); stopBatchProcess(); }
QString DenoiseService::home() const {
    return AiRuntime::home("OMARAW_DENOISE_HOME", "denoise", "denoise/v1");
}
bool DenoiseService::installed() const {
    QFile ready(home() + "/ready.json"), manifest(":/denoise/models.json");
    if (m_repairRequired || !QFileInfo::exists(home() + "/venv/bin/python") || !ready.open(QIODevice::ReadOnly) || !manifest.open(QIODevice::ReadOnly)) return false;
    const auto expected = QJsonDocument::fromJson(manifest.readAll());
    if (QJsonDocument::fromJson(ready.readAll()) != expected) return false;
    for (const auto &value : expected.object().value("models").toArray()) {
        const auto entry = value.toObject(); QFileInfo f(home() + "/models/" + entry.value("name").toString());
        if (!f.isFile() || f.size() != entry.value("bytes").toInteger()) return false;
    }
    return true;
}
bool DenoiseService::prepareScripts() {
    if (AiRuntime::bundled(home())) return QFileInfo::exists(home() + "/scripts/worker.py");
    if (!QDir().mkpath(home() + "/scripts")) return false;
    for (const QString &name : {"worker.py", "models.json", "LICENSES.txt"}) {
        QFile source(":/denoise/" + name); QSaveFile out(home() + "/scripts/" + name);
        if (!source.open(QIODevice::ReadOnly) || !out.open(QIODevice::WriteOnly)) return false;
        const auto bytes = source.readAll();
        if (out.write(bytes) != bytes.size() || !out.commit()) return false;
    }
    return true;
}
void DenoiseService::clearPreview() {
    { QMutexLocker lock(&m_mutex); m_before = {}; m_after = {}; }
    ++m_serial;
}
bool DenoiseService::mutableSetting() {
    if (m_busy) { emit operationFailed(tr("Wait for AI denoise to finish or cancel it first.")); return false; }
    return true;
}
void DenoiseService::setStrength(double v) {
    if (!mutableSetting()) return;
    if (!std::isfinite(v) || v < 0 || v > 1) { fail(tr("Strength must be between 0 and 1.")); return; }
    if (v == m_strength) return;
    m_strength = v; clearPreview(); emit changed();
}
void DenoiseService::setBackend(const QString &v) {
    if (!mutableSetting()) return;
    if (v != "auto" && v != "cpu") { fail(tr("Denoise backend must be auto or cpu.")); return; }
    m_backend = v; emit changed();
}
void DenoiseService::setIsoOverride(int v) {
    if (!mutableSetting()) return;
    if (v < 0 || v > 10000000) { fail(tr("ISO must be zero (from photo) or a positive value up to 10000000.")); return; }
    if (v == m_iso) return;
    m_iso = v; clearPreview(); emit changed();
}
void DenoiseService::setPreviewX(double v) {
    if (!mutableSetting()) return;
    if (!std::isfinite(v) || v < 0 || v > 1) { fail(tr("Preview position must be between 0 and 1.")); return; }
    if (v == m_x) return;
    m_x = v; clearPreview(); emit changed();
}
void DenoiseService::setPreviewY(double v) {
    if (!mutableSetting()) return;
    if (!std::isfinite(v) || v < 0 || v > 1) { fail(tr("Preview position must be between 0 and 1.")); return; }
    if (v == m_y) return;
    m_y = v; clearPreview(); emit changed();
}
QImage DenoiseService::previewCopy(bool after) const { QMutexLocker lock(&m_mutex); return after ? m_after : m_before; }
QString DenoiseService::before() const {
    return previewCopy(false).isNull() ? QString() : QString("image://engine/_denoise/before/%1/%2").arg(m_serial).arg(DisplayColour::instance().revision());
}
QString DenoiseService::after() const {
    return previewCopy(true).isNull() ? QString() : QString("image://engine/_denoise/after/%1/%2").arg(m_serial).arg(DisplayColour::instance().revision());
}
void DenoiseService::stop() {
    m_timeout.stop(); m_stopping = true;
    if (m_process.state() != QProcess::NotRunning) {
        const auto pid = m_process.processId();
        if (pid > 0) ::kill(-pid, SIGTERM);
        if (!m_process.waitForFinished(500)) { if (pid > 0) ::kill(-pid, SIGKILL); m_process.kill(); m_process.waitForFinished(1000); }
    }
    m_stopping = false;
}
void DenoiseService::reset() {
    if (m_finishingCopy) return;
    cancel();
    setStrength(.6); setIsoOverride(0);
    setPreviewX(.5); setPreviewY(.5);
    clearPreview(); m_status = tr("AI denoise reset."); emit changed();
}

void DenoiseService::cancel() {
    if (m_finishingCopy) return; // The published copy is being registered; finish this short step.
    m_navigationPending = false;
    stop(); m_busy = false; m_installing = false; m_temp.reset(); clearPreview();
    m_image = -1; m_answer.clear(); m_progress = 0; m_status = tr("AI denoise cancelled."); emit changed();
}
void DenoiseService::fail(const QString &message) {
    m_navigationPending = false;
    m_timeout.stop(); m_busy = false; m_installing = false; m_temp.reset(); m_status = message; emit changed(); emit operationFailed(message);
}
void DenoiseService::install() {
    if (!mutableSetting()) return;
    m_status = installed() ? tr("AI denoise is included and ready.")
                          : tr("Reinstall the OmaRAW package to restore its included denoise tools.");
    emit changed();
}
void DenoiseService::preview() { start("preview"); }
void DenoiseService::previewAt(double x, double y) {
    if (!std::isfinite(x) || !std::isfinite(y) || m_previewArea.isEmpty()) return;
    x = qBound(0.0, x, 1.0); y = qBound(0.0, y, 1.0);
    if (m_busy) {
        if (!m_installing && m_request.value("action") == "preview") {
            m_pendingPosition = QPointF(x, y); m_navigationPending = true;
        }
        return;
    }
    // Navigation is expressed in the upright picture, while the worker crops
    // the unrotated sensor. Before and After always share this same region.
    double sx = x, sy = y;
    switch (m_previewArea.value("orientation", 1).toInt()) {
    case 2: sx = 1-x; break;
    case 3: sx = 1-x; sy = 1-y; break;
    case 4: sy = 1-y; break;
    case 5: sx = y; sy = x; break;
    case 6: sx = y; sy = 1-x; break;
    case 7: sx = 1-y; sy = 1-x; break;
    case 8: sx = 1-y; sy = x; break;
    }
    const int w = m_previewArea.value("sensorWidth").toInt(), h = m_previewArea.value("sensorHeight").toInt();
    if (w <= 0 || h <= 0) return;
    const double halfW = qMin(512, w)/2.0, halfH = qMin(512, h)/2.0;
    sx = qBound(halfW, sx*w, w-halfW)/w; sy = qBound(halfH, sy*h, h-halfH)/h;
    if (!before().isEmpty() && qAbs(sx*w-m_previewArea.value("sensorX").toDouble()-halfW) < 1
        && qAbs(sy*h-m_previewArea.value("sensorY").toDouble()-halfH) < 1) return;
    m_x = sx; m_y = sy;
    start("preview", {}, true);
}
void DenoiseService::apply() {
    if (!mutableSetting()) return;
    const QFileInfo source(m_engine->imagePath());
    if (m_engine->imageId() < 0 || !source.isFile()) { fail(tr("Open an original RAW photo to apply AI denoise.")); return; }
    const QString stem = source.absolutePath() + '/' + source.completeBaseName() + "-denoised";
    for (int number = 0; number < 10000; ++number) {
        const QString destination = stem + (number ? '-' + QString::number(number) : QString()) + ".dng";
        bool used = QFileInfo::exists(destination) || QFileInfo(destination).isSymLink();
        for (const auto &sidecar : Metadata::sidecarNames(destination))
            used = used || QFileInfo::exists(sidecar) || QFileInfo(sidecar).isSymLink();
        if (!used) { saveCopy(destination); return; }
    }
    fail(tr("Could not find an unused DNG name. Choose Save copy as…"));
}
void DenoiseService::saveCopy(const QString &fileOrUrl) {
    if (!mutableSetting()) return;
    const QUrl url(fileOrUrl);
    if (!url.scheme().isEmpty() && !url.isLocalFile()) { fail(tr("Choose a local DNG filename.")); return; }
    const QFileInfo file(url.isLocalFile() ? url.toLocalFile() : fileOrUrl);
    if (fileOrUrl.isEmpty() || file.suffix().compare("dng", Qt::CaseInsensitive) != 0) { fail(tr("Choose a .dng filename.")); return; }
    if (file.exists() || file.isSymLink()) { fail(tr("That file already exists. Choose a new DNG filename.")); return; }
    for (const auto &sidecar : Metadata::sidecarNames(file.absoluteFilePath()))
        if (QFileInfo::exists(sidecar) || QFileInfo(sidecar).isSymLink()) { fail(tr("A sidecar already uses that name. Choose a new DNG filename.")); return; }
    if (!QFileInfo(file.absolutePath()).isDir()) { fail(tr("The destination folder does not exist.")); return; }
    start("save", file.absoluteFilePath());
}
void DenoiseService::start(const QString &action, const QString &destination, bool keepPreview) {
    if (!mutableSetting()) return;
    if (!installed()) { fail(tr("The included denoise tools are missing or damaged. Reinstall the OmaRAW package.")); return; }
    if (m_engine->imageId() < 0 || !m_engine->maintenanceReady() || static_cast<AiService *>(m_engine->ai())->busy()) {
        fail(tr("Open a RAW photo and wait for processing to finish.")); return;
    }
    const QString source = m_engine->imagePath();
    if (!Metadata::isRawExtension(QFileInfo(source).suffix().toLower())) { fail(tr("AI denoise needs a Bayer or X-Trans RAW photo.")); return; }
    AssetRecord record;
    if (!QFileInfo(source).isFile() || !Metadata::read(source, record)) { fail(tr("The original RAW must be online to denoise it.")); return; }
    const int iso = m_iso ? m_iso : record.iso;
    if (!prepareScripts()) { fail(tr("Cannot write the local denoise folder.")); return; }
    const QString cache = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    if (!QDir().mkpath(cache)) { fail(tr("Cannot create the denoise cache folder.")); return; }
    m_temp = std::make_shared<QTemporaryDir>(cache + "/denoise-XXXXXX");
    if (!m_temp->isValid()) { fail(tr("Cannot create the denoise working folder.")); return; }
    m_source = source; m_image = m_engine->imageId(); m_variant = m_engine->imageVariant();
    const QFileInfo stat(source); m_sourceSize = stat.size(); m_sourceModified = stat.lastModified().toMSecsSinceEpoch();
    m_destination = destination; m_retried = false; m_actualBackend.clear();
    m_sensor.clear(); m_model.clear();
    m_request = {{"action", action}, {"image", source}, {"directory", m_temp->path()}, {"strength", m_strength},
                 {"iso", iso}, {"backend", m_backend}, {"x", m_x}, {"y", m_y}, {"make", record.make}, {"model", record.model}};
    const auto calibration = m_engine->toolState().value("denoiseCalibration").toMap();
    if (!calibration.isEmpty()) m_request.insert("calibration", calibration);
    if (QFileInfo::exists(m_engine->rawCameraDatabase())) m_request.insert("cameraDatabase", m_engine->rawCameraDatabase());
    m_finishingCopy = false;
    if (action == "save") {
        m_copyValues = m_engine->currentValues(true);
        m_copyValues += m_engine->toolState().value("whiteBalanceParams").toList();
        m_copyValues += m_engine->toolState().value("denoiseExposureParams").toList();
        m_copyValues << QVariantMap{{"denoiseCrop", m_engine->crop()}};
        const auto lens = m_engine->lensProfile();
        if (lens.value("overridden").toBool()) m_copyValues << QVariantMap{{"denoiseLensOverride", lens.value("lens")}};
    }
    if (action == "preview") {
        if (keepPreview) ++m_serial; else clearPreview();
        m_previewValues = m_engine->currentValues();
        m_previewValues += m_engine->toolState().value("whiteBalanceParams").toList();
        m_previewValues += m_engine->toolState().value("denoiseExposureParams").toList();
        m_request.insert("developPreview", true);
    }
    m_busy = true; m_progress = 0; m_status = tr("Preparing AI denoise…"); emit changed(); launch();
}
void DenoiseService::launch() {
    m_output.clear(); m_errors.clear(); m_answer.clear();
    QSaveFile request(m_temp->filePath("request.json"));
    const auto data = QJsonDocument::fromVariant(m_request).toJson(QJsonDocument::Compact);
    if (!request.open(QIODevice::WriteOnly) || request.write(data) != data.size() || !request.commit()) { fail(tr("Cannot write the denoise request.")); return; }
    m_timeout.start(5 * 60 * 1000);
    m_process.start(home() + "/venv/bin/python", {"-I", "-B", home() + "/scripts/worker.py", "--home", home(), "--request", request.fileName()});
}
void DenoiseService::readOutput() {
    m_output += m_process.readAllStandardOutput();
    if (m_output.size() > 65536) { stop(); fail(tr("Invalid response from AI denoise worker.")); return; }
    while (m_output.contains('\n')) {
        const int end = m_output.indexOf('\n'); const auto line = m_output.left(end); m_output.remove(0, end+1);
        const auto answer = QJsonDocument::fromJson(line).object();
        if (answer.value("event") == "progress") {
            m_status = answer.value("message").toString(); m_progress = answer.value("progress").toDouble(m_progress);
            if (!m_installing) m_timeout.start(5 * 60 * 1000);
            emit changed();
        } else if (answer.value("event") == "sensor") {
            m_sensor = answer.value("sensor").toString(); m_model = answer.value("model").toString();
            emit changed();
        } else if (answer.contains("ok")) m_answer = answer.toVariantMap();
    }
}
void DenoiseService::finished(int code, QProcess::ExitStatus exit) {
    if (m_stopping || !m_busy) return;
    readOutput(); m_timeout.stop();
    if (m_installing) {
        m_installing = false;
        if (code == 0 && m_answer.value("ok").toBool()) m_repairRequired = false;
        if (code == 0 && installed()) { m_busy = false; m_status = tr("AI denoise is ready."); emit changed(); }
        else fail(tr("AI denoise setup failed: %1").arg(m_answer.value("error", m_errors.right(1500)).toString()));
        return;
    }
    if ((exit == QProcess::CrashExit || (code != 0 && m_answer.isEmpty())) && !m_retried && m_request.value("backend") == "auto") {
        m_retried = true; m_request["backend"] = "cpu"; m_status = tr("GPU processing stopped. Retrying on CPU…"); emit changed(); launch(); return;
    }
    if (code != 0 || !m_answer.value("ok").toBool()) {
        if (m_answer.value("repair_required").toBool()) m_repairRequired = true;
        fail(m_answer.value("error", tr("AI denoise stopped unexpectedly. Try CPU processing.")).toString()); return;
    }
    const QFileInfo source(m_source);
    if (m_image != m_engine->imageId() || !source.isFile() || source.size() != m_sourceSize || source.lastModified().toMSecsSinceEpoch() != m_sourceModified) {
        fail(tr("The source photo changed. Run denoise again.")); return;
    }
    m_actualBackend = m_retried ? tr("CPU (GPU worker stopped)") : m_answer.value("backend").toString();
    if (m_request.value("action") == "preview") {
        m_status = tr("Applying your colour adjustments to the comparison…"); emit changed();
        if (m_busy && m_temp) m_engine->renderDenoisePreview(m_serial, m_temp, m_source, m_previewValues);
        return;
    }
    const QString generated = m_temp->filePath("denoised.dng");
    const QString sourcePath = m_source, destPath = m_destination;
    const auto tempKeep = m_temp;
    const int ticket = ++m_serial;
    m_status = tr("Saving denoised DNG copy…"); emit changed();
    QPointer<DenoiseService> self(this);
    QThreadPool::globalInstance()->start([self, ticket, tempKeep, sourcePath, generated, destPath] {
        QString err;
        if (!Metadata::copyDenoiseMetadata(sourcePath, generated, &err)) {
            err = DenoiseService::tr("Cannot preserve camera metadata: %1").arg(err);
        } else {
            // Stage on the destination filesystem. Publish atomically without
            // overwriting existing names; fall back to renameat2(RENAME_NOREPLACE)
            // on filesystems without hard links (FAT32/exFAT).
            QTemporaryFile stage(QFileInfo(destPath).absolutePath() + "/.omaraw-denoise-XXXXXX.dng");
            QFile input(generated);
            if (!stage.open() || !input.open(QIODevice::ReadOnly)) {
                err = DenoiseService::tr("Cannot prepare the DNG copy in the destination folder.");
            } else {
                while (!input.atEnd()) {
                    const auto bytes = input.read(1024 * 1024);
                    if (bytes.isEmpty() || stage.write(bytes) != bytes.size()) {
                        err = DenoiseService::tr("Could not write the DNG copy. Check free disk space.");
                        break;
                    }
                }
                if (err.isEmpty() && (!stage.flush() || ::fsync(stage.handle()))) {
                    err = DenoiseService::tr("Could not write the DNG copy. Check free disk space.");
                }
                if (err.isEmpty()) {
                    const mode_t mask = ::umask(0); ::umask(mask);
                    ::fchmod(stage.handle(), 0666 & ~mask);
                }
                if (err.isEmpty()) {
                    for (const auto &sidecar : Metadata::sidecarNames(destPath))
                        if (QFileInfo::exists(sidecar) || QFileInfo(sidecar).isSymLink()) {
                            err = DenoiseService::tr("A sidecar now uses that name. Choose a new DNG filename.");
                            break;
                        }
                }
                if (err.isEmpty()) {
                    const QByteArray fromB = QFile::encodeName(stage.fileName());
                    const QByteArray toB = QFile::encodeName(destPath);
                    if (::link(fromB.constData(), toB.constData()) != 0) {
                        const int linkErr = errno;
                        bool published = false;
                        if (linkErr == EOPNOTSUPP || linkErr == EPERM || linkErr == ENOSYS) {
#ifdef SYS_renameat2
                            if (::syscall(SYS_renameat2, AT_FDCWD, fromB.constData(), AT_FDCWD, toB.constData(), 1 /* RENAME_NOREPLACE */) == 0) {
                                stage.setAutoRemove(false);
                                published = true;
                            } else if (errno == EINVAL || errno == ENOSYS) {
                                // Filesystem lacks RENAME_NOREPLACE (e.g. older exFAT/FUSE): check unused and rename.
                                const QFileInfo dstInfo(destPath);
                                if (!dstInfo.exists() && !dstInfo.isSymLink() && ::rename(fromB.constData(), toB.constData()) == 0) {
                                    stage.setAutoRemove(false);
                                    published = true;
                                }
                            }
#endif
                        }
                        if (!published)
                            err = DenoiseService::tr("Cannot save the DNG copy. Check disk space, permissions and that the filename is unused.");
                    }
                }
            }
        }
        if (!self) return;
        QMetaObject::invokeMethod(self, [self, ticket, err, destPath] {
            if (!self || !self->m_busy || ticket != self->m_serial) return;
            if (!err.isEmpty()) { self->fail(err); return; }
            self->m_finishingCopy = true;
            self->m_status = DenoiseService::tr("Keeping your edits on the denoised copy…");
            emit self->changed();
            self->m_engine->prepareDenoiseCopy(destPath, self->m_copyValues);
        }, Qt::QueuedConnection);
    });
}

namespace {
QString unusedDenoiseDestination(const QString &sourcePath) {
    const QFileInfo source(sourcePath);
    const QString stem = source.absolutePath() + '/' + source.completeBaseName() + "-denoised";
    for (int number = 0; number < 10000; ++number) {
        const QString destination = stem + (number ? '-' + QString::number(number) : QString()) + ".dng";
        bool used = QFileInfo::exists(destination) || QFileInfo(destination).isSymLink();
        for (const auto &sidecar : Metadata::sidecarNames(destination))
            used = used || QFileInfo::exists(sidecar) || QFileInfo(sidecar).isSymLink();
        if (!used) return destination;
    }
    return {};
}

QString publishDenoisedDng(const QString &sourcePath, const QString &generated, const QString &destPath) {
    QString err;
    if (!Metadata::copyDenoiseMetadata(sourcePath, generated, &err)) {
        return DenoiseService::tr("Cannot preserve camera metadata: %1").arg(err);
    }
    QTemporaryFile stage(QFileInfo(destPath).absolutePath() + "/.omaraw-denoise-XXXXXX.dng");
    QFile input(generated);
    if (!stage.open() || !input.open(QIODevice::ReadOnly))
        return DenoiseService::tr("Cannot prepare the DNG copy in the destination folder.");
    while (!input.atEnd()) {
        const auto bytes = input.read(1024 * 1024);
        if (bytes.isEmpty() || stage.write(bytes) != bytes.size())
            return DenoiseService::tr("Could not write the DNG copy. Check free disk space.");
    }
    if (!stage.flush() || ::fsync(stage.handle()))
        return DenoiseService::tr("Could not write the DNG copy. Check free disk space.");
    const mode_t mask = ::umask(0); ::umask(mask);
    ::fchmod(stage.handle(), 0666 & ~mask);
    for (const auto &sidecar : Metadata::sidecarNames(destPath))
        if (QFileInfo::exists(sidecar) || QFileInfo(sidecar).isSymLink())
            return DenoiseService::tr("A sidecar now uses that name.");
    const QByteArray fromB = QFile::encodeName(stage.fileName());
    const QByteArray toB = QFile::encodeName(destPath);
    if (::link(fromB.constData(), toB.constData()) == 0) return {};
    const int linkErr = errno;
    if (linkErr == EOPNOTSUPP || linkErr == EPERM || linkErr == ENOSYS) {
#ifdef SYS_renameat2
        if (::syscall(SYS_renameat2, AT_FDCWD, fromB.constData(), AT_FDCWD, toB.constData(), 1) == 0) {
            stage.setAutoRemove(false);
            return {};
        } else if (errno == EINVAL || errno == ENOSYS) {
            const QFileInfo dstInfo(destPath);
            if (!dstInfo.exists() && !dstInfo.isSymLink() && ::rename(fromB.constData(), toB.constData()) == 0) {
                stage.setAutoRemove(false);
                return {};
            }
        }
#endif
    }
    return DenoiseService::tr("Cannot save the DNG copy. Check disk space and permissions.");
}
}

int DenoiseService::enqueueBatch(const QStringList &paths, double strength, const QString &backend, int isoOverride) {
    if (!installed()) {
        emit operationFailed(tr("The included denoise tools are missing or damaged. Reinstall the OmaRAW package."));
        return 0;
    }
    const double useStrength = (std::isfinite(strength) && strength >= 0 && strength <= 1) ? strength : m_strength;
    const QString useBackend = (backend == "auto" || backend == "cpu") ? backend : m_backend;
    const int useIso = (isoOverride >= 0 && isoOverride <= 10000000) ? isoOverride : m_iso;
    int added = 0;
    for (const QString &path : paths) {
        const QFileInfo info(path);
        if (!info.isFile() || !Metadata::isRawExtension(info.suffix().toLower())) {
            ++m_batchSkipped;
            continue;
        }
        m_batchQueue.append({info.absoluteFilePath(), useStrength, useBackend, useIso});
        ++added;
    }
    if (!added) {
        if (!m_batchBusy) {
            m_batchStatus = tr("No eligible online RAW photos selected for batch AI denoise.");
            emit batchChanged();
        }
        return 0;
    }
    if (!m_batchBusy) {
        m_batchDone = 0; m_batchTotal = added;
        m_batchSucceeded = 0; m_batchFailed = 0; m_batchItemProgress = 0;
        m_batchBusy = true;
        emit batchChanged();
        startNextBatchItem();
    } else {
        m_batchTotal += added;
        emit batchChanged();
    }
    return added;
}

void DenoiseService::stopBatchProcess() {
    m_batchTimeout.stop(); m_batchStopping = true;
    if (m_batchProcess.state() != QProcess::NotRunning) {
        const auto pid = m_batchProcess.processId();
        if (pid > 0) ::kill(-pid, SIGTERM);
        if (!m_batchProcess.waitForFinished(500)) { if (pid > 0) ::kill(-pid, SIGKILL); m_batchProcess.kill(); m_batchProcess.waitForFinished(1000); }
    }
    m_batchStopping = false;
}

void DenoiseService::cancelBatch() {
    if (!m_batchBusy && m_batchQueue.isEmpty()) return;
    ++m_batchSerial;
    m_batchQueue.clear();
    stopBatchProcess();
    m_batchTemp.reset();
    m_batchBusy = false; m_batchItemProgress = 0;
    m_batchStatus = tr("Batch AI denoise cancelled (%1 completed).").arg(m_batchSucceeded);
    emit batchChanged();
}

void DenoiseService::startNextBatchItem() {
    if (!m_batchBusy) return;
    while (!m_batchQueue.isEmpty()) {
        m_batchCurrent = m_batchQueue.takeFirst();
        const QFileInfo info(m_batchCurrent.source);
        AssetRecord record;
        if (!info.isFile() || !Metadata::read(m_batchCurrent.source, record)) {
            ++m_batchSkipped; ++m_batchDone;
            continue;
        }
        const QString destination = unusedDenoiseDestination(m_batchCurrent.source);
        if (destination.isEmpty()) {
            ++m_batchFailed; ++m_batchDone;
            continue;
        }
        if (!prepareScripts()) {
            ++m_batchFailed; ++m_batchDone;
            continue;
        }
        const QString cache = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
        if (!QDir().mkpath(cache)) { ++m_batchFailed; ++m_batchDone; continue; }
        m_batchTemp = std::make_shared<QTemporaryDir>(cache + "/denoise-batch-XXXXXX");
        if (!m_batchTemp->isValid()) { ++m_batchFailed; ++m_batchDone; continue; }
        m_batchDestination = destination;
        m_batchRetried = false;
        m_batchItemProgress = 0;
        const int iso = m_batchCurrent.isoOverride > 0 ? m_batchCurrent.isoOverride : record.iso;
        m_batchRequest = {{"action", "save"}, {"image", m_batchCurrent.source}, {"directory", m_batchTemp->path()},
                          {"strength", m_batchCurrent.strength}, {"iso", iso}, {"backend", m_batchCurrent.backend},
                          {"make", record.make}, {"model", record.model}};
        if (QFileInfo::exists(m_engine->rawCameraDatabase()))
            m_batchRequest.insert("cameraDatabase", m_engine->rawCameraDatabase());
        m_batchStatus = tr("Batch AI denoise (%1/%2): %3").arg(m_batchDone + 1).arg(m_batchTotal).arg(info.fileName());
        emit batchChanged();
        launchBatchProcess();
        return;
    }
    m_batchBusy = false; m_batchTemp.reset(); m_batchItemProgress = 0;
    m_batchStatus = tr("Batch AI denoise finished: %1 denoised%2%3.")
        .arg(m_batchSucceeded)
        .arg(m_batchFailed ? tr(", %1 failed").arg(m_batchFailed) : QString())
        .arg(m_batchSkipped ? tr(", %1 skipped").arg(m_batchSkipped) : QString());
    const int s = m_batchSucceeded, f = m_batchFailed, sk = m_batchSkipped;
    m_batchSkipped = 0;
    emit batchChanged();
    emit batchFinished(s, f, sk);
}

void DenoiseService::launchBatchProcess() {
    m_batchOutput.clear(); m_batchErrors.clear(); m_batchAnswer.clear();
    QSaveFile request(m_batchTemp->filePath("request.json"));
    const auto data = QJsonDocument::fromVariant(m_batchRequest).toJson(QJsonDocument::Compact);
    if (!request.open(QIODevice::WriteOnly) || request.write(data) != data.size() || !request.commit()) {
        ++m_batchFailed; ++m_batchDone;
        startNextBatchItem();
        return;
    }
    m_batchTimeout.start(5 * 60 * 1000);
    m_batchProcess.start(home() + "/venv/bin/python", {"-I", "-B", home() + "/scripts/worker.py", "--home", home(), "--request", request.fileName()});
}

void DenoiseService::readBatchOutput() {
    m_batchOutput += m_batchProcess.readAllStandardOutput();
    if (m_batchOutput.size() > 65536) {
        stopBatchProcess();
        ++m_batchFailed; ++m_batchDone; m_batchItemProgress = 0;
        emit batchChanged();
        startNextBatchItem();
        return;
    }
    while (m_batchOutput.contains('\n')) {
        const int end = m_batchOutput.indexOf('\n');
        const auto line = m_batchOutput.left(end);
        m_batchOutput.remove(0, end + 1);
        const auto answer = QJsonDocument::fromJson(line).object();
        if (answer.value("event") == "progress") {
            m_batchItemProgress = qBound(0.0, answer.value("progress").toDouble(m_batchItemProgress), 1.0);
            m_batchTimeout.start(5 * 60 * 1000);
            emit batchChanged();
        } else if (answer.contains("ok")) {
            m_batchAnswer = answer.toVariantMap();
        }
    }
}

void DenoiseService::batchProcessFinished(int code, QProcess::ExitStatus exit) {
    if (m_batchStopping || !m_batchBusy) return;
    readBatchOutput(); m_batchTimeout.stop();
    if ((exit == QProcess::CrashExit || (code != 0 && m_batchAnswer.isEmpty()))
        && !m_batchRetried && m_batchRequest.value("backend") == "auto") {
        m_batchRetried = true; m_batchRequest["backend"] = "cpu";
        launchBatchProcess();
        return;
    }
    if (code != 0 || !m_batchAnswer.value("ok").toBool()) {
        if (m_batchAnswer.value("repair_required").toBool()) m_repairRequired = true;
        ++m_batchFailed; ++m_batchDone; m_batchItemProgress = 0;
        emit batchChanged();
        startNextBatchItem();
        return;
    }
    const QString generated = m_batchTemp->filePath("denoised.dng");
    const QString sourcePath = m_batchCurrent.source, destPath = m_batchDestination;
    const auto tempKeep = m_batchTemp;
    const int ticket = ++m_batchSerial;
    QPointer<DenoiseService> self(this);
    QThreadPool::globalInstance()->start([self, ticket, tempKeep, sourcePath, generated, destPath] {
        const QString err = publishDenoisedDng(sourcePath, generated, destPath);
        if (!self) return;
        QMetaObject::invokeMethod(self, [self, ticket, err, sourcePath, destPath] {
            if (!self || !self->m_batchBusy || ticket != self->m_batchSerial) return;
            if (err.isEmpty()) {
                ++self->m_batchSucceeded;
                emit self->batchItemSaved(destPath, sourcePath);
            } else {
                ++self->m_batchFailed;
            }
            ++self->m_batchDone;
            self->m_batchItemProgress = 0;
            emit self->batchChanged();
            self->startNextBatchItem();
        }, Qt::QueuedConnection);
    });
}
