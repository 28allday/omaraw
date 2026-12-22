#pragma once
#include "engineservice_internal.h"

class EngineWorker : public QObject {
    Q_OBJECT
public:
    int memoryBudgetMiB = 0;
    bool initialized = false;
    QString maskDirectory;
    QSet<QString> draftRepairs;
    QString resolveManagedMask(const QString &path) const {
        static const QRegularExpression name(QStringLiteral("^[0-9a-f]{64}\\.png$"));
        const QString file = QFileInfo(path).fileName();
        const QString local = QDir(maskDirectory).filePath(file);
        return name.match(file).hasMatch() && QFileInfo(local).isFile() ? local : path;
    }
    QString retainManagedMask(const QString &path) const {
        const QString resolved = resolveManagedMask(path);
        const QFileInfo sourceInfo(resolved);
        const QString local = QDir(maskDirectory).filePath(sourceInfo.fileName());
        if (resolved.isEmpty() || sourceInfo.absoluteFilePath() == QFileInfo(local).absoluteFilePath()) return resolved;
        // A preset from another catalogue must bring its asset into this
        // catalogue's recovery boundary. Only OmaRAW-managed PNGs are accepted.
        static const QRegularExpression name(QStringLiteral("^[0-9a-f]{64}\\.png$"));
        QImageReader reader(resolved);
        const QSize size = reader.size();
        if (!name.match(sourceInfo.fileName()).hasMatch() || !size.isValid()
            || size.width() > 4096 || size.height() > 4096 || sourceInfo.size() > 64 * 1024 * 1024) return {};
        QFile source(resolved);
        if (!source.open(QIODevice::ReadOnly) || !QDir().mkpath(maskDirectory)) return {};
        QSaveFile destination(local);
        const QByteArray bytes = source.readAll();
        if (source.error() != QFile::NoError || !destination.open(QIODevice::WriteOnly)
            || destination.write(bytes) != bytes.size() || !destination.commit()) return {};
        return local;
    }
    static QStringList rasterTargets() { return {"exposure", "toneequal", "colorbalancergb", "contrastntexture", "bilat", "sharpen", "atrous", "primaries"}; }
    QString cameraStylePrefix;
    QHash<QString, QVariantMap> cameraStyleCache;
    QVariantMap readToolState(int imgid) {
        QVariantMap out;
#ifdef OMARAW_ENGINE
        out["sceneReferred"] = oma_engine_is_scene_referred(imgid) > 0;
        // A picked/custom illuminant cannot be reconstructed exactly from the
        // temperature/tint controls. Denoise copies and previews retain its xy.
        QVariantList whiteBalanceParams;
        for (const char *field : {"illuminant", "illum_fluo", "illum_led", "adaptation", "x", "y"}) {
            oma_param_info info{};
            if (!oma_engine_param_get(imgid, "channelmixerrgb", field, &info) && info.found)
                whiteBalanceParams << QVariantMap{{"op", "channelmixerrgb"}, {"field", QString::fromLatin1(field)},
                                                  {"value", double(info.value)}, {"enabled", bool(info.enabled)}};
        }
        out["whiteBalanceParams"] = whiteBalanceParams;
        QVariantList exposureParams;
        for (const char *field : {"compensate_exposure_bias", "compensate_hilite_pres"}) {
            oma_param_info info{};
            if (!oma_engine_param_get(imgid, "exposure", field, &info) && info.found)
                exposureParams << QVariantMap{{"op", "exposure"}, {"field", QString::fromLatin1(field)},
                                               {"value", double(info.value)}, {"enabled", bool(info.enabled)}};
        }
        out["denoiseExposureParams"] = exposureParams;
        float cameraMatrix[9]{}, cameraWhite = 0, highlightBias = 0;
        int sensorGeometry[6]{};
        if (!oma_engine_raw_calibration(imgid, cameraMatrix, &cameraWhite, &highlightBias, sensorGeometry)) {
            QVariantList matrix; for (float value : cameraMatrix) matrix << double(value);
            QVariantList geometry; for (int value : sensorGeometry) geometry << value;
            out["denoiseCalibration"] = QVariantMap{{"matrix", matrix}, {"white", double(cameraWhite)}, {"highlightBias", double(highlightBias)}, {"geometry", geometry}};
        }
        QVariantList cameraLookParams;
        for (const char *op : {"sigmoid", "filmicrgb", "basecurve", "colorbalancergb"}) {
            char fields[16384] = {};
            if (oma_engine_camera_look_fields(imgid, op, fields, sizeof fields)) continue;
            for (const auto &field : QByteArray(fields).split('\n')) {
                if (field.isEmpty()) continue;
                oma_param_info info{};
                if (!oma_engine_param_get(imgid, op, field.constData(), &info) && info.found)
                    cameraLookParams << QVariantMap{{"op", QString::fromLatin1(op)}, {"field", QString::fromLatin1(field)},
                                                    {"value", double(info.value)}, {"enabled", bool(info.enabled)}};
            }
        }
        out["cameraLookParams"] = cameraLookParams;
        oma_param_info printBase;
        if (!oma_engine_param_get(imgid, "omarawprint", "base_tone", &printBase) && printBase.found)
            out["printBaseTone"] = int(printBase.value);
        if (printBase.found && printBase.enabled) {
            QVariantList tones;
            for (const char *op : {"sigmoid", "filmicrgb", "basecurve"}) {
                char fields[16384] = {};
                if (oma_engine_tone_fields(imgid, op, fields, sizeof fields)) continue;
                for (const QByteArray &field : QByteArray(fields).split('\n')) {
                    if (field.isEmpty()) continue;
                    oma_param_info info{};
                    if (!oma_engine_param_get(imgid, op, field.constData(), &info) && info.found)
                        tones << QVariantMap{{"op", QString::fromLatin1(op)}, {"field", QString::fromLatin1(field)},
                                             {"value", double(info.value)}, {"enabled", false}};
                }
            }
            out["printToneParams"] = tones;
        }
        float values[800]; int enabled=0;
        const int n=oma_engine_liquify_get(imgid,values,100,&enabled);
        QVariantList warps;
        for(int i=0;i<n && i<100;++i) { QVariantList point; for(int k=0;k<8;++k) point<<double(values[i*8+k]); warps<<QVariant(point); }
        out["warps"]=warps; out["liquifyAvailable"]=n>=0; out["liquifyEnabled"]=enabled!=0;
        char folder[2048]={0},file[2048]={0};
        oma_engine_param_get_string(imgid,"rasterfile","path",folder,sizeof folder);
        oma_engine_param_get_string(imgid,"rasterfile","file",file,sizeof file);
        out["rasterFile"]=file[0]?resolveManagedMask(QDir(QString::fromUtf8(folder)).filePath(QString::fromUtf8(file))):QString();
        QVariantList targets;
        for(const auto &op:rasterTargets()) {int inverse=0;float opacity=1;
            if(oma_engine_raster_get(imgid,op.toLatin1().constData(),&inverse,&opacity)==1)
                targets<<QVariantMap{{"op",op},{"inverse",inverse!=0},{"opacity",double(opacity)}};
        }
        out["rasterTargets"]=targets;
#else
        Q_UNUSED(imgid)
#endif
        return out;
    }
    bool restoreWarps(int imgid, const QVariantList &points, bool enabled) {
#ifdef OMARAW_ENGINE
        if(points.size()>100) return false;
        QVector<float> values;
        for(const auto &point:points) {const auto p=point.toList();if(p.size()!=8)return false;for(const auto &v:p) { bool ok=false;double d=v.toDouble(&ok);if(!ok||!std::isfinite(d))return false;values<<float(d);}}
        return oma_engine_liquify_set(imgid,values.constData(),points.size(),enabled)==0;
#else
        Q_UNUSED(imgid) Q_UNUSED(points) Q_UNUSED(enabled) return false;
#endif
    }
    std::atomic<int> *generation = nullptr;
    bool capturingErrors = false;
    // Reduced-quality fitted previews, owned by the service and read here.
    const std::atomic_bool *reducedPreviews = nullptr;
    const std::atomic_bool *exportFullResolution = nullptr;
    void applyExportResolution() {
#ifdef OMARAW_ENGINE
        if (exportFullResolution) oma_engine_set_export_full_resolution(exportFullResolution->load() ? 1 : 0);
#endif
    }
    std::atomic<int> *detailGeneration = nullptr;
    std::atomic<int> *snapshotGeneration = nullptr;
    int snapshotImage = -1, snapshotSourceImage = -1, snapshotId = 0;
    std::atomic_bool *offlineCancel = nullptr;
    QString proofPath; int proofIntent = 1; bool proofGamut = false;
#include "imagematchworker.inc"
public slots:
    void retouchPreview(int imgid,int gen,int serial,int scale,int width,int height) {
        QImage image;QString error;
#ifdef OMARAW_ENGINE
        PreviewRequest request(generation,gen);float *pixels=nullptr;int w=0,h=0;
        const int rc=request.cancelled()?OMA_ENGINE_CANCELLED:oma_engine_retouch_preview(imgid,scale,width,height,&pixels,&w,&h);
        if(!rc)image=ColourPipeline::srgb8(takeLinear(pixels,w,h));
        else {oma_engine_free(pixels);if(rc!=OMA_ENGINE_CANCELLED)error=QString::fromUtf8(oma_engine_error());}
#else
        Q_UNUSED(scale) Q_UNUSED(width) Q_UNUSED(height)
#endif
        emit retouchPreviewRead(imgid,gen,serial,image,error);
    }
    void toolAction(int imgid, const QString &operation, const QString &action, const QVariantMap &v) {
#ifdef OMARAW_ENGINE
        int rc=-1;
        if(operation=="liquify") {
            if(action=="add") rc=oma_engine_liquify_add(imgid,v.value("type").toInt(),v.value("x").toFloat(),v.value("y").toFloat(),v.value("dx").toFloat(),v.value("dy").toFloat(),v.value("radius",.05).toFloat(),v.value("strength",.5).toFloat());
            else if(action=="clear" || action=="remove") {
                auto state=readToolState(imgid); auto points=state.value("warps").toList();
                if(action=="clear") points.clear();
                else {int i=v.value("index",points.size()-1).toInt();if(i<0||i>=points.size()){emit failed(tr("That Liquify warp is no longer there."));emit toolStateRead(imgid,readToolState(imgid));return;}points.removeAt(i);}
                oma_engine_begin_edit(imgid); rc=restoreWarps(imgid,points,true)?0:-1;
            } else {emit failed(tr("Liquify cannot %1.").arg(action));return;}
        } else if(operation=="rasterfile") {
            const QString target=v.value("target").toString();
            if(!rasterTargets().contains(target)) {emit failed(tr("Choose a supported mask target."));return;}
            QString path=v.value("path").toString();
            if(action=="import") {
                if(path.startsWith("file:")) path=QUrl(path).toLocalFile();
                QImageReader reader(path); reader.setAutoTransform(false);
                const QSize original=reader.size();
                if(!original.isValid() || qint64(original.width())*original.height()>250000000) {emit failed(tr("Cannot read this mask image."));return;}
                if(original.width()>4096 || original.height()>4096) reader.setScaledSize(original.scaled(4096,4096,Qt::KeepAspectRatio));
                QImage mask=reader.read();
                if(mask.isNull()) {emit failed(reader.errorString());return;}
                // Flatten transparent pixels to black: alpha can only reduce
                // selection. Store a managed greyscale PNG so source moves are safe.
                QImage grey(mask.size(),QImage::Format_Grayscale8);
                mask=mask.convertToFormat(QImage::Format_ARGB32);
                for(int y=0;y<mask.height();++y) {const auto *in=reinterpret_cast<const QRgb *>(mask.constScanLine(y));auto *out=grey.scanLine(y);for(int x=0;x<mask.width();++x)out[x]=qGray(in[x])*qAlpha(in[x])/255;}
                QCryptographicHash hash(QCryptographicHash::Sha256);
                for(int y=0;y<grey.height();++y)hash.addData(QByteArrayView(reinterpret_cast<const char *>(grey.constScanLine(y)),grey.width()));
                hash.addData(QByteArray::number(grey.width())+"x"+QByteArray::number(grey.height()));
                QDir().mkpath(maskDirectory);path=QDir(maskDirectory).filePath(QString::fromLatin1(hash.result().toHex())+".png");
                if(!QFileInfo::exists(path)) {QSaveFile output(path);if(!output.open(QIODevice::WriteOnly)||!grey.save(&output,"PNG")||!output.commit()){emit failed(tr("Could not save the imported mask."));return;}}
            } else if(action=="detach") path.clear();
            else if(action!="attach") {emit failed(tr("A mask file cannot %1.").arg(action));return;}
            if (!path.isEmpty()) {
                path = retainManagedMask(path);
                if (path.isEmpty()) { emit failed(tr("Could not retain the preset's mask. Import the mask image again.")); return; }
            }
            rc=oma_engine_raster_set(imgid,path.toUtf8().constData(),target.toLatin1().constData(),v.value("inverse").toBool(),v.value("opacity",1).toFloat());
        } else if(operation=="retouch") {
            if(action=="draw") {
                const auto nodes=v.value("points").toList();if(nodes.isEmpty()||nodes.size()>2048)return;
                QVector<float> xy;
                for(const auto &node:nodes){const auto p=node.toMap();xy<<p.value("x").toFloat()<<p.value("y").toFloat();}
                xy<<v.value("sx").toFloat()<<v.value("sy").toFloat();
                if(oma_engine_mask_coordinates(imgid,xy.data(),nodes.size()+1,0))return;
                oma_param_info scale;oma_engine_param_get(imgid,"retouch","curr_scale",&scale);
                const int index=oma_engine_spot_add_drawn(imgid,v.value("algorithm",2).toInt(),v.value("shape",3).toInt(),xy.constData(),nodes.size(),v.value("radius",.03).toFloat(),v.value("border",.01).toFloat(),xy[nodes.size()*2],xy[nodes.size()*2+1],int(scale.value));
                rc=index<0?-1:0;if(index>=0)emit spotAdded(imgid,index);
            } else if(action=="scale") rc=oma_engine_spot_set_scale(imgid,v.value("index").toInt(),v.value("scale").toInt());
            else if(action=="move") {
                const int index=v.value("index").toInt();oma_spot_info spot;
                if(oma_engine_spot_get(imgid,index,&spot)||!spot.found)return;
                float xy[4]={v.value("x").toFloat(),v.value("y").toFloat(),v.value("sx").toFloat(),v.value("sy").toFloat()};
                if(oma_engine_mask_coordinates(imgid,xy,2,0))return;
                if(oma_engine_begin_edit(imgid))return;
                rc=oma_engine_spot_set(imgid,index,xy[0],xy[1],spot.radius,spot.border,xy[2],xy[3],spot.opacity);
            } else {emit failed(tr("Retouch cannot %1.").arg(action));return;}
        } else if(operation=="negadoctor" && action=="prepare") {
            oma_engine_begin_edit(imgid);
            for(const char *op:{"sigmoid","filmicrgb","basecurve"}) oma_engine_module_set_enabled(imgid,op,0);
            rc=oma_engine_module_set_enabled(imgid,"negadoctor",1);
        } else {emit failed(tr("There is no %1 action \"%2\".").arg(operation,action));return;}
        if(rc) emit failed(QString::fromUtf8(oma_engine_error()));
#else
        Q_UNUSED(imgid) Q_UNUSED(operation) Q_UNUSED(action) Q_UNUSED(v)
#endif
    }
    void rawClipping(int imgid, int gen, int serial, int width, int height, bool uncropped) {
        QImage image; QString status;
#ifdef OMARAW_ENGINE
        PreviewRequest request(generation, gen);
        uint8_t *mask = nullptr;
        int result = request.cancelled() ? OMA_ENGINE_CANCELLED : oma_engine_raw_clipping(imgid, uncropped, width, height, &mask);
        if (!result && mask) {
            image=QImage(width,height,QImage::Format_ARGB32_Premultiplied); image.fill(Qt::transparent);
            const QRgb colour=qPremultiply(qRgba(255,50,190,210));
            for (int y=0;y<height;++y) { auto *row=reinterpret_cast<QRgb *>(image.scanLine(y)); for(int x=0;x<width;++x) if(mask[y*width+x]) row[x]=colour; }
            status=tr("Magenta: sensor clipping (sampled preview)");
        } else if (result==2) status=oma_engine_using_smart_preview(imgid)
            ? tr("Reconnect the original for sensor clipping.") : tr("RAW clipping requires a 16-bit Bayer or X-Trans source.");
        else if (result!=OMA_ENGINE_CANCELLED) status=QString::fromUtf8(oma_engine_error());
        oma_engine_free(mask);
#else
        Q_UNUSED(width) Q_UNUSED(height) Q_UNUSED(uncropped)
#endif
        emit rawClippingRead(imgid,gen,serial,image,status);
    }
    void offlineCopies(const QStringList &paths, bool keep, bool smart) {
        int done = 0, failed = 0;
        QString lastError;
        QElapsedTimer timer; timer.start();
        for (int index = 0; index < paths.size(); ++index) {
            if (offlineCancel && offlineCancel->load()) break;
            const QString path = paths.at(index);
            QString error;
            emit offlineStep(path, index, paths.size(), 0);
            bool ok = false;
#ifdef OMARAW_ENGINE
            const int id = keep ? oma_engine_open(path.toLocal8Bit().constData()) : -1;
            if (keep && id < 0) error = QString::fromUtf8(oma_engine_error());
            else if (smart) ok = keep ? OfflineStore::previews().createPreview(path, id, offlineCancel, &error) : OfflineStore::previews().remove(path, &error);
            else ok = keep ? OfflineStore::instance().create(path, offlineCancel, &error, [&](qint64 bytes, qint64 total) {
                if (timer.elapsed() < 100) return;
                timer.restart();
                emit offlineStep(path, index, paths.size(), total > 0 ? double(bytes) / total : 0);
            }) : OfflineStore::instance().remove(path, &error);
#else
            error = QStringLiteral("No engine");
#endif
            if (offlineCancel && offlineCancel->load() && !ok) break;
            if (ok) ++done;
            else {
                ++failed; lastError = QFileInfo(path).fileName() + ": " + error;
                qWarning().noquote() << (smart ? "Smart Preview failed:" : "Offline copy failed:") << path << error;
            }
        }
        emit offlineDone(done, failed, offlineCancel && offlineCancel->load(), lastError);
    }
    void renderDetail(int imgid, int ticket, const QString &key, const QRect &rect, const QRect &block, double scale, int original, bool uncropped) {
        QImage image;
        QString error;
#ifdef OMARAW_ENGINE
        PreviewRequest request(detailGeneration, ticket);
        if (!request.cancelled()) {
            float *pixels = nullptr; int w = 0, h = 0;
            oma_engine_region_hint(block.x(), block.y(), block.width(), block.height());
            const int rc = oma_engine_render_region_mode(imgid, original, uncropped, rect.x(), rect.y(), rect.width(), rect.height(), scale, &pixels, &w, &h);
            if (request.cancelled() || rc == OMA_ENGINE_CANCELLED) oma_engine_free(pixels);
            else if (rc == 0) {
                image = takeLinear(pixels, w, h);
                if (!proofPath.isEmpty()) image = Proof::apply(image, proofPath, proofIntent, proofGamut, &error);
            } else error = QString::fromUtf8(oma_engine_error());
        }
#else
        Q_UNUSED(imgid) Q_UNUSED(rect) Q_UNUSED(block) Q_UNUSED(scale) Q_UNUSED(original) Q_UNUSED(uncropped)
        error = QStringLiteral("No engine");
#endif
        emit detailRendered(ticket, key, image, error);
    }
    void clearSnapshot() {
#ifdef OMARAW_ENGINE
        oma_engine_comparison_remove(snapshotImage);
#endif
        snapshotImage = snapshotSourceImage = -1; snapshotId = 0;
    }
    void renderSnapshot(int imgid, int ticket, int id, const QVariantList &values) {
        QImage image; QString error; int fw = 0, fh = 0;
#ifdef OMARAW_ENGINE
        PreviewRequest request(snapshotGeneration, ticket);
        if (!request.cancelled()) {
            if (snapshotImage < 0 || snapshotSourceImage != imgid || snapshotId != id) {
                clearSnapshot();
                snapshotImage = oma_engine_comparison_create(imgid);
                if (snapshotImage >= 0) {
                    // Reads carry the disposable image id, so they cannot
                    // replace the live controls. Reject partial restoration.
                    const auto errors = connect(this, &EngineWorker::failed, this,
                        [&error](const QString &message) { if (error.isEmpty()) error = message; }, Qt::DirectConnection);
                    const bool prevCapture = capturingErrors; capturingErrors = true;
                    const auto restoreCapture = qScopeGuard([this, prevCapture] { capturingErrors = prevCapture; });
                    setParams(snapshotImage, values);
                    disconnect(errors);
                    snapshotSourceImage = imgid; snapshotId = id;
                } else error = QString::fromUtf8(oma_engine_error());
            }
            if (error.isEmpty() && !request.cancelled()) {
                float *pixels = nullptr; int w = 0, h = 0;
                if (oma_engine_preview_dimensions(snapshotImage, 2, 0, &fw, &fh) || fw <= 0 || fh <= 0)
                    error = QString::fromUtf8(oma_engine_error());
                else {
                    const double scale = qMin(1.0, 1024.0 / qMax(fw, fh));
                    const int rc = oma_engine_render_region_mode(snapshotImage, 2, 0, 0, 0,
                        qMax(1, int(std::floor(fw * scale))), qMax(1, int(std::floor(fh * scale))), scale, &pixels, &w, &h);
                    if (!rc) {
                        image = takeLinear(pixels, w, h);
                        if (!proofPath.isEmpty()) image = Proof::apply(image, proofPath, proofIntent, proofGamut, &error);
                    } else { oma_engine_free(pixels); if (rc != OMA_ENGINE_CANCELLED) error = QString::fromUtf8(oma_engine_error()); }
                }
            }
            if (!error.isEmpty() || request.cancelled() || image.isNull()) { image = {}; clearSnapshot(); }
        }
#else
        Q_UNUSED(values)
        error = tr("No processing engine");
#endif
        emit snapshotRendered(imgid, ticket, id, snapshotImage, image, fw, fh, error);
    }
    static QVariantMap denoiseValue(const QVariant &value) {
        auto row = value.toMap();
        // RAW's standard camera matrix is embedded in the linear DNG. The
        // DNG decoder stores it in the embedded-matrix slot, not RAW's camera
        // table slot. Copying type 11 verbatim can fall back to linear Rec.709.
        if (row.value("op") == "colorin" && row.value("field") == "type" && row.value("value").toInt() == 11)
            row["value"] = 10;
        return row;
    }
    void prepareDenoiseCopy(const QString &path, const QVariantList &given) {
        QString error;
#ifdef OMARAW_ENGINE
        const int id = oma_engine_open(path.toLocal8Bit().constData());
        if (id < 0) error = QString::fromUtf8(oma_engine_error());
        else {
            // Demosaicing/sensor corrections are already in the linear DNG.
            // Its own rawprepare calibration must remain the float passthrough.
            const QSet<QString> sensorOps{"rawprepare", "demosaic", "rawdenoise", "hotpixels", "cacorrect", "highlights"};
            QVariantList values; QVariantMap crop;
            for (const auto &value : given) {
                const auto row = denoiseValue(value);
                if (row.contains("denoiseCrop")) crop = row.value("denoiseCrop").toMap();
                else if (row.contains("denoiseLensOverride")) {
                    if (oma_engine_lens_override(id, row.value("denoiseLensOverride").toString().toUtf8().constData()))
                        error = QString::fromUtf8(oma_engine_error());
                } else if (!sensorOps.contains(row.value("op").toString())) values << row;
            }
            const auto errors = connect(this, &EngineWorker::failed, this,
                [&error](const QString &message) { if (error.isEmpty()) error = message; }, Qt::DirectConnection);
            const bool prevCapture = capturingErrors; capturingErrors = true;
            const auto restoreCapture = qScopeGuard([this, prevCapture] { capturingErrors = prevCapture; });
            if (error.isEmpty()) setParams(id, values);
            disconnect(errors);
            if (error.isEmpty() && crop.value("found").toBool()) {
                if (oma_engine_crop_set(id, crop.value("cx").toDouble(), crop.value("cy").toDouble(),
                                        crop.value("cw").toDouble(), crop.value("ch").toDouble(),
                                        crop.value("ratioN").toInt(), crop.value("ratioD").toInt()))
                    error = QString::fromUtf8(oma_engine_error());
                else if (!crop.value("enabled").toBool()) oma_engine_module_set_enabled(id, "crop", 0);
            }
        }
#else
        Q_UNUSED(given)
        error = tr("No photo engine is available.");
#endif
        emit denoiseCopyPrepared(path, error);
    }
    void denoisePreview(int ticket, const QString &directory, const QString &source, const QVariantList &given) {
        QImage images[2]; QString error;
#ifdef OMARAW_ENGINE
        // A sensor crop cannot carry whole-frame geometry or spatial masks.
        // Keep the same global colour/tone settings on both linear inputs.
        const QSet<QString> colourOps{"exposure", "temperature", "colorin", "colorout",
            "colorbalancergb", "channelmixerrgb", "shadhi", "hazeremoval", "filmicrgb", "sigmoid", "basecurve", "rgbcurve", "tonecurve",
            "colorzones", "rgblevels", "primaries", "colorequal", "negadoctor",
            "lut3d", "omarawprint", "omarawprofile", "omarawgrade", "monochrome", "toneequal"};
        QVariantList values;
        for (const auto &value : given) {
            const auto row = denoiseValue(value);
            if (colourOps.contains(row.value("op").toString()) || row.value("curveset").toBool() || row.value("lumacurveset").toBool()
                || row.value("tonecurveset").toBool() || row.value("zoneset").toBool()) values << row;
        }
        const auto errors = connect(this, &EngineWorker::failed, this,
            [&error](const QString &message) { if (error.isEmpty()) error = message; }, Qt::DirectConnection);
        const bool prevCapture = capturingErrors; capturingErrors = true;
        const auto restoreCapture = qScopeGuard([this, prevCapture] { capturingErrors = prevCapture; });
        for (int i = 0; i < 2 && error.isEmpty(); ++i) {
            const QString path = directory + (i ? "/after.dng" : "/before.dng");
            if (!Metadata::copyDenoiseMetadata(source, path, &error)) break;
            const int imported = oma_engine_open(path.toLocal8Bit().constData());
            const int id = imported < 0 ? -1 : oma_engine_comparison_create(imported);
            if (imported >= 0) oma_engine_remove(imported);
            if (id < 0) { error = QString::fromUtf8(oma_engine_error()); break; }
            const auto cleanup = qScopeGuard([id] { oma_engine_comparison_remove(id); });
            setParams(id, values);
            // Prevent automatic detail/lens presets from changing the comparison.
            for (const char *op : {"lens", "ashift", "crop", "clipping", "denoiseprofile", "sharpen",
                                  "atrous", "bilat", "diffuse", "grain", "bloom", "omarawhalation"})
                oma_engine_module_set_enabled(id, op, 0);
            float *pixels = nullptr; int w = 0, h = 0;
            if (error.isEmpty() && oma_engine_render(id, 2048, 2048, &pixels, &w, &h) == 0)
                images[i] = takeLinear(pixels, w, h);
            else { oma_engine_free(pixels); if (error.isEmpty()) error = QString::fromUtf8(oma_engine_error()); }
        }
        disconnect(errors);
#else
        Q_UNUSED(directory) Q_UNUSED(source) Q_UNUSED(given)
        error = tr("No photo engine is available.");
#endif
        emit denoisePreviewReady(ticket, images[0], images[1], error);
    }
    void setProof(const QString &path, int intent, bool gamut) { proofPath = path; proofIntent = intent; proofGamut = gamut; }
    void init(const QString &prefix, const QString &configDir, const QString &cacheDir, const QString &library) {
        maskDirectory=QFileInfo(library).absolutePath()+"/masks";
        cameraStylePrefix = prefix;
        cameraStyleCache.clear();
#ifdef OMARAW_ENGINE
        const int rc = oma_engine_init(prefix.toLocal8Bit().constData(), configDir.toLocal8Bit().constData(),
                                       cacheDir.toLocal8Bit().constData(), library.toLocal8Bit().constData());
        initialized = rc == 0;
        if (initialized && memoryBudgetMiB) setMemoryBudget(memoryBudgetMiB);
        emit inited(rc == 0, rc == 0 ? QString::fromUtf8(oma_engine_version()) : QString::fromUtf8(oma_engine_error()));
#else
        Q_UNUSED(prefix) Q_UNUSED(configDir) Q_UNUSED(cacheDir) Q_UNUSED(library)
        emit inited(false, QStringLiteral("built without the darktable engine"));
#endif
    }
    void setMemoryBudget(int mib) {
        memoryBudgetMiB = mib;
#ifdef OMARAW_ENGINE
        if (!initialized) return;
        const auto budget = ResourceBudget::forMemory(mib);
        oma_engine_set_memory_budget(size_t(budget.working) << 20, size_t(budget.sources) << 20,
                                     size_t(budget.contexts) << 20, size_t(budget.overviews) << 20);
#endif
    }
    void open(const QString &path, int variant) {
#ifdef OMARAW_ENGINE
        const int id = oma_engine_open_version(path.toLocal8Bit().constData(), variant);
        emit opened(path, variant, id, id < 0 ? QString::fromUtf8(oma_engine_error()) : QString());
#else
        emit opened(path, variant, -1, QStringLiteral("no engine"));
#endif
    }
    void duplicate(const QString &path, int variant) {
#ifdef OMARAW_ENGINE
        const int id = oma_engine_open_version(path.toLocal8Bit().constData(), variant);
        if (id < 0) { emit duplicated(path, variant, -1, QString::fromUtf8(oma_engine_error())); return; }
        int version = -1;
        const int nid = oma_engine_duplicate(id, &version);
        emit duplicated(path, variant, nid < 0 ? -1 : version, nid < 0 ? QString::fromUtf8(oma_engine_error()) : QString());
#else
        emit duplicated(path, variant, -1, QStringLiteral("no engine"));
#endif
    }
    void remove(const QString &path, int variant) {
#ifdef OMARAW_ENGINE
        const int id = oma_engine_open_version(path.toLocal8Bit().constData(), variant);
        if (id < 0) { emit removed(path, variant, QString::fromUtf8(oma_engine_error())); return; }
        emit removed(path, variant, oma_engine_remove(id) == 0 ? QString() : QString::fromUtf8(oma_engine_error()));
#else
        emit removed(path, variant, QStringLiteral("no engine"));
#endif
    }
    void relink(const QString &oldDir, const QString &newDir) {
#ifdef OMARAW_ENGINE
        QString error;
        if (!OfflineStore::instance().relink(oldDir, newDir, true, &error)) { emit relinked(oldDir, newDir, error); return; }
        int rc = oma_engine_relink_folder(oldDir.toLocal8Bit().constData(), newDir.toLocal8Bit().constData());
        if (!rc && !OfflineStore::previews().relink(oldDir, newDir, true, &error)) {
            oma_engine_relink_folder(newDir.toLocal8Bit().constData(), oldDir.toLocal8Bit().constData()); rc = -1;
        }
        if (rc) OfflineStore::instance().relink(newDir, oldDir, true, nullptr);
        emit relinked(oldDir, newDir, rc == 0 ? QString() : error.isEmpty() ? QString::fromUtf8(oma_engine_error()) : error);
#else
        emit relinked(oldDir, newDir, QStringLiteral("no engine"));
#endif
    }
    void move(const QString &oldPath, const QString &newPath) {
#ifdef OMARAW_ENGINE
        QString error;
        if (!OfflineStore::instance().relink(oldPath, newPath, false, &error)) { emit moved(oldPath, newPath, error); return; }
        int rc = oma_engine_move_image(oldPath.toLocal8Bit().constData(), newPath.toLocal8Bit().constData());
        if (!rc && !OfflineStore::previews().relink(oldPath, newPath, false, &error)) {
            oma_engine_move_image(newPath.toLocal8Bit().constData(), oldPath.toLocal8Bit().constData()); rc = -1;
        }
        if (rc) OfflineStore::instance().relink(newPath, oldPath, false, nullptr);
        emit moved(oldPath, newPath, rc == 0 ? QString() : error.isEmpty() ? QString::fromUtf8(oma_engine_error()) : error);
#else
        emit moved(oldPath, newPath, QStringLiteral("no engine"));
#endif
    }
    void swap(const QString &path, int a, int b) {
#ifdef OMARAW_ENGINE
        const int ia = oma_engine_open_version(path.toLocal8Bit().constData(), a);
        const int ib = ia < 0 ? -1 : oma_engine_open_version(path.toLocal8Bit().constData(), b);
        if (ib < 0) { emit swapped(path, a, b, QString::fromUtf8(oma_engine_error())); return; }
        emit swapped(path, a, b, oma_engine_swap_versions(ia, ib) == 0 ? QString() : QString::fromUtf8(oma_engine_error()));
#else
        emit swapped(path, a, b, QStringLiteral("no engine"));
#endif
    }
    // What the edit holds, for the Library's card badges.
    int editFlags(int imgid) {
        int f = 0;
#ifdef OMARAW_ENGINE
        oma_crop_info ci;
        if (oma_engine_crop_get(imgid, &ci) == 0 && ci.found && ci.enabled) f |= 1;
        if (oma_engine_local_count(imgid, "exposure") > 0) f |= 2;
        if (oma_engine_spot_count(imgid) > 0) f |= 4;
#else
        Q_UNUSED(imgid)
#endif
        return f;
    }
    void render(int imgid, int w, int h, int gen, bool uncropped) {
#ifdef OMARAW_ENGINE
        // Applied on the worker, where the engine's contexts live. The call
        // is a no-op unless the setting actually changed.
        if (reducedPreviews) oma_engine_set_reduced_previews(reducedPreviews->load() ? 1 : 0);
        PreviewRequest request(generation, gen);
        if (request.cancelled()) { emit dropped(); return; }
        QElapsedTimer t; t.start();
        float *buf = nullptr; int rw = 0, rh = 0;
        const int rc = uncropped ? oma_engine_render_uncropped(imgid, w, h, &buf, &rw, &rh)
            : qEnvironmentVariable("OMARAW_PREVIEW_CACHE") == QLatin1String("0")
                ? oma_engine_render(imgid, w, h, &buf, &rw, &rh)
                : oma_engine_render_cached(imgid, w, h, &buf, &rw, &rh);
        const qint64 engineMs = t.elapsed();
        if (request.cancelled() || rc == OMA_ENGINE_CANCELLED) { oma_engine_free(buf); emit dropped(); return; }
        if (rc == 0) {
            // Retain float linear pixels for OCIO, proofing and native detail.
            QImage img = takeLinear(buf, rw, rh);
            QImage copy = ColourPipeline::srgb8(img);
            if (const QByteArray dump = qgetenv("OMARAW_ENGINE_DUMP"); !dump.isEmpty()) {
                copy.save(QString::fromLocal8Bit(dump));
            }
            // The display encodings are made here, off the interface thread:
            // the picture as shown (the plain one unless soft proofing), and
            // what the meters read (the proof without its gamut paint).
            QImage shown = img, shownEncoded = copy, measured = copy;
            if (!proofPath.isEmpty()) {
                QString err;
                shown = Proof::apply(img, proofPath, proofIntent, proofGamut, &err);
                if (!err.isEmpty()) emit proofFailed(err);
                shownEncoded = ColourPipeline::srgb8(shown);
                measured = proofGamut ? ColourPipeline::srgb8(Proof::apply(img, proofPath, proofIntent, false, nullptr)) : shownEncoded;
            }
            int fw = 0, fh = 0;
            if (oma_engine_preview_dimensions(imgid, 0, uncropped, &fw, &fh) != 0) fw = fh = 0;
            // Where a render's time actually goes. Engine work dominates;
            // see docs/PERFORMANCE.md before optimising anything on this side.
            if (qEnvironmentVariableIsSet("OMARAW_RENDER_SPLIT"))
                qWarning("render split: total %lld ms, engine %lld ms, application %lld ms (%dx%d)",
                         t.elapsed(), engineMs, t.elapsed() - engineMs, rw, rh);
            emit rendered(imgid, gen, shown, img, copy, shownEncoded, measured, fw, fh, int(t.elapsed()), editFlags(imgid));
        } else {
            emit dropped();
            emit renderFailed(imgid, gen);
            emit failed(QString::fromUtf8(oma_engine_error()));
        }
#else
        Q_UNUSED(imgid) Q_UNUSED(w) Q_UNUSED(h) Q_UNUSED(gen) Q_UNUSED(uncropped)
        emit dropped(); emit renderFailed(imgid, gen); emit failed(QStringLiteral("no engine"));
#endif
    }
    QVariantMap readCrop(int imgid) {
        QVariantMap out;
#ifdef OMARAW_ENGINE
        oma_crop_info ci;
        if (oma_engine_crop_get(imgid, &ci) != 0 || !ci.found) return out;
        out[QStringLiteral("found")] = true; out[QStringLiteral("enabled")] = ci.enabled != 0;
        out[QStringLiteral("cx")] = double(ci.cx); out[QStringLiteral("cy")] = double(ci.cy);
        out[QStringLiteral("cw")] = double(ci.cw); out[QStringLiteral("ch")] = double(ci.ch);
        out[QStringLiteral("ratioN")] = ci.ratio_n; out[QStringLiteral("ratioD")] = ci.ratio_d;
        out[QStringLiteral("origW")] = ci.orig_w; out[QStringLiteral("origH")] = ci.orig_h;
        out[QStringLiteral("orientation")] = ci.orientation;
        out[QStringLiteral("geometryAvailable")] = oma_engine_geometry_available() != 0;
        out[QStringLiteral("constrain")] = oma_engine_geometry_crop_mode(imgid);
#else
        Q_UNUSED(imgid)
#endif
        return out;
    }
    void setCrop(int imgid, double cx, double cy, double cw, double ch, int ratioN, int ratioD, bool separateEdit) {
#ifdef OMARAW_ENGINE
        if (separateEdit && oma_engine_begin_edit(imgid)) { emit failed(QString::fromUtf8(oma_engine_error())); return; }
        if (oma_engine_crop_set(imgid, float(cx), float(cy), float(cw), float(ch), ratioN, ratioD) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
        emit cropRead(imgid, readCrop(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(cx) Q_UNUSED(cy) Q_UNUSED(cw) Q_UNUSED(ch) Q_UNUSED(ratioN) Q_UNUSED(ratioD) Q_UNUSED(separateEdit)
#endif
    }
    void wbAsShot(int imgid) {
#ifdef OMARAW_ENGINE
        if (oma_engine_wb_as_shot(imgid) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
#else
        Q_UNUSED(imgid)
#endif
    }
    void geometry(int imgid, int gen, int operation, int policy, const QVariantList &guides) {
        QString error;
        bool ok = false;
#ifdef OMARAW_ENGINE
        PreviewRequest request(generation, gen);
        if (!request.cancelled()) {
            float lines[16] = {};
            for (int i = 0; i < guides.size() && i < 4; ++i) {
                const auto line = guides[i].toMap();
                lines[i*4] = float(line.value(QStringLiteral("x0")).toDouble());
                lines[i*4+1] = float(line.value(QStringLiteral("y0")).toDouble());
                lines[i*4+2] = float(line.value(QStringLiteral("x1")).toDouble());
                lines[i*4+3] = float(line.value(QStringLiteral("y1")).toDouble());
            }
            const int rc = oma_engine_geometry(imgid, operation, policy, lines, guides.size());
            ok = rc == 0;
            if (rc && rc != OMA_ENGINE_CANCELLED) error = QString::fromUtf8(oma_engine_error());
        }
#else
        Q_UNUSED(imgid) Q_UNUSED(gen) Q_UNUSED(operation) Q_UNUSED(policy) Q_UNUSED(guides)
        error = QStringLiteral("no engine");
#endif
        emit geometryFinished(imgid, gen, operation, ok, error);
    }
    void exposureMeter(int imgid, int gen, int serial) {
        ExposureMeter::Result result;
        QString error;
#ifdef OMARAW_ENGINE
        float *buf = nullptr; int w = 0, h = 0;
        double black = 0, bias = 0, base = 0;
        if (oma_engine_render_exposure_meter(imgid, &buf, &w, &h, &black, &bias, &base))
            error = QString::fromUtf8(oma_engine_error());
        // Scene whites above 1 are valid RAW highlights. Retain two stops
        // above diffuse white for the tone mapper; rendered files have no
        // such shoulder, so their limit stays below display white.
        else result = ExposureMeter::measure(takeLinear(buf, w, h), black, bias, base,
                                             oma_engine_is_scene_referred(imgid) > 0 ? 4.0 : .98);
#else
        error = tr("No processing engine");
#endif
        emit exposureMeterRead(imgid, gen, serial, result.valid, result.ev, error);
    }
    // The histogram of the picture as `op` receives it: a small render with
    // the module and everything after it switched off for the moment, so the
    // tone mapper is not in it. The curve editor draws it behind the curve
    // so the nodes sit on the tones they act on. The point curve's axis is
    // scene light on a lightness scale — L*/100, mid grey (18%) at 0.5, the
    // engine's "compensate middle grey" — and light past white piles up at
    // the right-hand end, as it does going into the curve. The Luma curve's
    // axis is display values.
    void inputHistogram(int imgid, const QString &op, int serial) {
#ifdef OMARAW_ENGINE
        float *buf = nullptr; int rw = 0, rh = 0;
        if (oma_engine_render_input(imgid, op.toLatin1().constData(), 256, 256, &buf, &rw, &rh) != 0) {
            emit failed(QString::fromUtf8(oma_engine_error()));
            emit inputHistogramRead(imgid, op, serial, {});   // always answered, so the next can be asked
            return;
        }
        const QImage img = takeLinear(buf, rw, rh);
        const bool display = op == QLatin1String("omarawcurve");
        const auto axis = [display](float y) {
            if (!(y > 0.f)) return 0;
            if (display) return std::clamp(int((y <= .0031308f ? 12.92f * y : 1.055f * std::pow(y, 1.f / 2.4f) - .055f) * 64.f), 0, 63);
            const float f = y > 0.008856f ? std::cbrt(y) : 7.787f * y + 16.f / 116.f;
            return std::clamp(int((116.f * f - 16.f) / 100.f * 64.f), 0, 63); };   // 64 bins, as Backend::histogramOf
        QVector<int> bins[3] = {QVector<int>(64, 0), QVector<int>(64, 0), QVector<int>(64, 0)};
        for (int y = 0; y < img.height(); ++y) {
            const float *p = reinterpret_cast<const float *>(img.constScanLine(y));
            for (int x = 0; x < img.width(); ++x, p += 4) for (int c = 0; c < 3; ++c) bins[c][axis(p[c])] += 1;
        }
        QVariantList out;
        for (int c = 0; c < 3; ++c) { QVariantList ch; for (int v : bins[c]) ch << v; out << QVariant(ch); }
        emit inputHistogramRead(imgid, op, serial, out);
#else
        Q_UNUSED(imgid) Q_UNUSED(op) Q_UNUSED(serial)
#endif
    }
    // The neutral's chromaticity as colour calibration will see it: the
    // float render without the module, linear Rec.709 → XYZ (D65) → Bradford to
    // D50 → xy. fx < 0 means the whole picture.
    void wbFromPatch(int imgid, double fx, double fy) {
#ifdef OMARAW_ENGINE
        float *buf = nullptr; int rw = 0, rh = 0;
        if (oma_engine_render_without(imgid, "channelmixerrgb", 320, 240, &buf, &rw, &rh) != 0) { emit failed(QString::fromUtf8(oma_engine_error())); return; }
        QImage img = takeLinear(buf, rw, rh);
        const QImage c = img;
        double R = 0, G = 0, B = 0; int n = 0;
        int x0 = 0, y0 = 0, x1 = c.width(), y1 = c.height();
        if (fx >= 0 && fy >= 0) {
            const int cx = int(fx * c.width()), cy = int(fy * c.height()), r = qMax(2, c.width() / 64);
            x0 = qMax(0, cx - r); x1 = qMin(c.width(), cx + r + 1); y0 = qMax(0, cy - r); y1 = qMin(c.height(), cy + r + 1);
        }
        for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) { const float *p = reinterpret_cast<const float *>(c.constScanLine(y)) + 4*x; R += p[0]; G += p[1]; B += p[2]; ++n; }
        if (n == 0) { emit failed(QStringLiteral("nothing under the picker")); return; }
        R /= n; G /= n; B /= n;
        // sRGB (D65) → XYZ, then Bradford D65 → D50
        const double X65 = 0.4124564 * R + 0.3575761 * G + 0.1804375 * B, Y65 = 0.2126729 * R + 0.7151522 * G + 0.0721750 * B, Z65 = 0.0193339 * R + 0.1191920 * G + 0.9503041 * B;
        const double X = 1.0478112 * X65 + 0.0228866 * Y65 - 0.0501270 * Z65, Y = 0.0295424 * X65 + 0.9904844 * Y65 - 0.0170491 * Z65, Z = -0.0092345 * X65 + 0.0150436 * Y65 + 0.7521316 * Z65;
        const double sum = X + Y + Z;
        if (sum <= 1e-6 || Y < 0.002) { emit failed(QStringLiteral("too dark to read a neutral there")); return; }
        if (oma_engine_wb_set_xy(imgid, float(X / sum), float(Y / sum)) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
#else
        Q_UNUSED(imgid) Q_UNUSED(fx) Q_UNUSED(fy)
#endif
    }
    void renderOriginal(int imgid, int serial, int w, int h) {
#ifdef OMARAW_ENGINE
        float *buf = nullptr; int rw = 0, rh = 0;
        if (oma_engine_render_original(imgid, w, h, &buf, &rw, &rh) == 0) {
            QImage img = takeLinear(buf, rw, rh);
            int fw = 0, fh = 0;
            oma_engine_preview_dimensions(imgid, 1, 0, &fw, &fh);
            QString error;
            if (!proofPath.isEmpty()) img = Proof::apply(img, proofPath, proofIntent, proofGamut, &error);
            emit originalRendered(imgid, serial, img, ColourPipeline::srgb8(img), fw, fh);
            if (!error.isEmpty()) emit failed(error);
        } else { emit dropped(); emit failed(QString::fromUtf8(oma_engine_error())); }
#else
        Q_UNUSED(imgid) Q_UNUSED(serial) Q_UNUSED(w) Q_UNUSED(h)
        emit dropped(); emit failed(QStringLiteral("no engine"));
#endif
    }
    void renderMaskCoverage(int imgid, int priority, int serial, int w, int h) {
#ifdef OMARAW_ENGINE
        float *buf = nullptr; int rw = 0, rh = 0;
        if (oma_engine_render_mask(imgid, "exposure", priority, w, h, &buf, &rw, &rh) == 0) {
            QImage img = takeLinear(buf, rw, rh);
            emit maskCoverageRendered(imgid, priority, serial, img);
        } else {
            // Complete the counted request and release the mask-input guard.
            emit maskCoverageRendered(imgid, priority, serial, QImage());
            emit failed(QString::fromUtf8(oma_engine_error()));
        }
#else
        Q_UNUSED(w) Q_UNUSED(h)
        emit maskCoverageRendered(imgid, priority, serial, QImage());
        emit failed(QStringLiteral("no engine"));
#endif
    }
    void pickRange(int imgid, int priority, int channel, double x, double y) {
#ifdef OMARAW_ENGINE
        float value = 0; oma_range_info range{};
        if (oma_engine_pick_range(imgid, priority, channel, float(x), float(y), &value)
            || oma_engine_range_get(imgid, "exposure", priority, channel, &range)
            || oma_engine_range_set(imgid, "exposure", priority, channel, 1, range.inverse,
                qBound(0.f, value-.15f, 1.f), qBound(0.f, value-.1f, 1.f),
                qBound(0.f, value+.1f, 1.f), qBound(0.f, value+.15f, 1.f)))
            emit failed(QString::fromUtf8(oma_engine_error()));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(channel) Q_UNUSED(x) Q_UNUSED(y)
#endif
    }
    void pickColourRange(int imgid, int priority, double x, double y, double x2, double y2, bool newLocal) {
#ifdef OMARAW_ENGINE
        if (newLocal) priority = oma_engine_local_add(imgid, "exposure", 1, .5f, .5f, .2f, .1f, 0);
        if (priority < 0) { emit failed(QString::fromUtf8(oma_engine_error())); return; }
        float hue = 0, hueSpread = 0, chroma = 0, chromaSpread = 0;
        QString error;
        if (oma_engine_pick_range_area(imgid, priority, 1, x, y, x2, y2, &hue, &hueSpread)
            || oma_engine_pick_range_area(imgid, priority, 2, x, y, x2, y2, &chroma, &chromaSpread))
            error = QString::fromUtf8(oma_engine_error());
        else if (chroma < .001f) error = tr("That area has very little colour. Sample a coloured midtone, or use a luminance range.");
        if (error.isEmpty()) {
            const auto band = ColourRange::hue(hue, qBound(.05, 2.4*double(hueSpread), .65), .025);
            const double radius = qMax(.035, qMax(double(chroma)*.8, double(chromaSpread)*1.5));
            const double low = qMax(double(chroma)*.15, double(chroma)-radius), high = qMin(1.0, double(chroma)+radius);
            if (oma_engine_range_set(imgid, "exposure", priority, 1, 1, band.inverse, band.p0, band.p1, band.p2, band.p3)
                || oma_engine_range_set(imgid, "exposure", priority, 2, 1, 0, qMax(0.0,low-qMax(.002,low*.5)), low, high, qMin(1.0,high+.04)))
                error = QString::fromUtf8(oma_engine_error());
            if (error.isEmpty() && newLocal) {
                if (oma_engine_shape_remove(imgid, "exposure", priority, 0)
                    || oma_engine_local_rename(imgid, "exposure", priority, "Colour range"))
                    error = QString::fromUtf8(oma_engine_error());
            }
        }
        if (!error.isEmpty()) {
            if (newLocal) oma_engine_local_remove(imgid, "exposure", priority);
            emit failed(error);
        } else if (newLocal) emit localAdded(imgid, priority);
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(x) Q_UNUSED(y) Q_UNUSED(x2) Q_UNUSED(y2) Q_UNUSED(newLocal)
#endif
    }
    // A luminosity mask: a whole-picture local selected by brightness alone.
    void addLuminosityLocal(int imgid, double from, double to, double softness, const QString &name) {
#ifdef OMARAW_ENGINE
        const int priority = oma_engine_local_add(imgid, "exposure", 1, .5f, .5f, .2f, .1f, 0);
        if (priority < 0) { emit failed(QString::fromUtf8(oma_engine_error())); return; }
        const auto band = ColourRange::luminance(from, to, softness);
        if (oma_engine_range_set(imgid, "exposure", priority, 0, 1, 0, band.p0, band.p1, band.p2, band.p3)
            || oma_engine_shape_remove(imgid, "exposure", priority, 0)
            || oma_engine_local_rename(imgid, "exposure", priority, name.toUtf8().constData())) {
            const QString error = QString::fromUtf8(oma_engine_error());
            oma_engine_local_remove(imgid, "exposure", priority);
            emit failed(error);
        } else emit localAdded(imgid, priority);
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(from) Q_UNUSED(to) Q_UNUSED(softness) Q_UNUSED(name)
#endif
    }
    // A luminosity mask around the brightness under a click or drag.
    void pickLuminosity(int imgid, double x, double y, double x2, double y2, const QString &name) {
#ifdef OMARAW_ENGINE
        const int priority = oma_engine_local_add(imgid, "exposure", 1, .5f, .5f, .2f, .1f, 0);
        if (priority < 0) { emit failed(QString::fromUtf8(oma_engine_error())); return; }
        float value = 0, spread = 0;
        QString error;
        if (oma_engine_pick_range_area(imgid, priority, 0, x, y, x2, y2, &value, &spread)) error = QString::fromUtf8(oma_engine_error());
        if (error.isEmpty()) {
            const double half = qMax(.08, double(spread) * 1.5);
            const auto band = ColourRange::luminance(double(value) - half, double(value) + half, .1);
            if (oma_engine_range_set(imgid, "exposure", priority, 0, 1, 0, band.p0, band.p1, band.p2, band.p3)
                || oma_engine_shape_remove(imgid, "exposure", priority, 0)
                || oma_engine_local_rename(imgid, "exposure", priority, name.toUtf8().constData()))
                error = QString::fromUtf8(oma_engine_error());
        }
        if (!error.isEmpty()) { oma_engine_local_remove(imgid, "exposure", priority); emit failed(error); }
        else emit localAdded(imgid, priority);
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(x) Q_UNUSED(y) Q_UNUSED(x2) Q_UNUSED(y2) Q_UNUSED(name)
#endif
    }
    void setLuminosityRange(int imgid, int priority, double from, double to, double softness, bool inverse) {
#ifdef OMARAW_ENGINE
        const auto band = ColourRange::luminance(from, to, softness);
        if (oma_engine_range_set(imgid, "exposure", priority, 0, 1, inverse ? 1 : 0, band.p0, band.p1, band.p2, band.p3))
            emit failed(QString::fromUtf8(oma_engine_error()));
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(from) Q_UNUSED(to) Q_UNUSED(softness) Q_UNUSED(inverse)
#endif
    }
    void setColourRange(int imgid, int priority, double width, double softness) {
#ifdef OMARAW_ENGINE
        oma_range_info old{};
        if (oma_engine_range_get(imgid, "exposure", priority, 1, &old)) { emit failed(QString::fromUtf8(oma_engine_error())); return; }
        const double centre = old.inverse ? (old.p0+old.p3)/2.0 + .5 : (old.p1+old.p2)/2.0;
        const auto band = ColourRange::hue(centre, width/360., softness/360.);
        if (oma_engine_range_set(imgid, "exposure", priority, 1, 1, band.inverse, band.p0, band.p1, band.p2, band.p3))
            emit failed(QString::fromUtf8(oma_engine_error()));
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(width) Q_UNUSED(softness)
#endif
    }
    // The read-back that follows a jump says so first, so the service can
    // tell it from an edit's however many jumps are queued behind it.
    void readParamsAfterJump(int imgid, const QVariantList &curated, int target) {
        emit jumpRead(imgid, target);
        readParams(imgid, curated);
    }
    // The curated controls of one photo as the engine has them.
    QVariantList curatedValues(int imgid, const QVariantList &curated) {
        QVariantList out;
#ifdef OMARAW_ENGINE
        QSet<QString> configured;
        const int end = oma_engine_history_end(imgid);
        for (int i = 0; i < end; ++i)
            configured.insert(QString::fromUtf8(oma_engine_history_op(imgid, i)));
        for (const QVariant &v : curated) {
            QVariantMap m = v.toMap();
            oma_param_info info;
            const QString op = m.value(QStringLiteral("op")).toString(), field = m.value(QStringLiteral("field")).toString();
            if (op == QLatin1String("channelmixerrgb") && field == QLatin1String("tint")) {
                // Not a module field: derived from the custom illuminant's xy.
                float t = 0, tint = 0;
                oma_engine_param_get(imgid, "channelmixerrgb", "temperature", &info);
                if (!info.found || oma_engine_wb_get(imgid, &t, &tint) != 0) continue;
                info.value = tint; info.min = -100; info.max = 100; info.def = 0; info.type = 0;
            } else if (isTexture(op, field)) {
                float a = 0; int on = 0;
                memset(&info, 0, sizeof info);
                if (oma_engine_texture_get(imgid, &a, &on) != 0) continue;
                info.found = 1; info.enabled = on; info.value = a; info.min = -100; info.max = 100; info.def = 0; info.type = 0;
            } else {
                oma_engine_param_get(imgid, op.toLatin1().constData(), field.toLatin1().constData(), &info);
            }
            if (!info.found) continue;
            if (m.value(QStringLiteral("kind")).toString() == QLatin1String("file")) {
                char text[1024] = {0};
                oma_engine_param_get_string(imgid, op.toLatin1().constData(), field.toLatin1().constData(), text, sizeof text);
                m[QStringLiteral("text")] = QString::fromUtf8(text);
            }
            if (info.type == 3) {
                // An enum row carries its choices so the panel can show a dropdown.
                QVariantList options;
                const int n = oma_engine_param_enum_count(imgid, op.toLatin1().constData(), field.toLatin1().constData());
                for (int i = 0; i < n; ++i) {
                    int value = 0;
                    const char *label = oma_engine_param_enum_option(imgid, op.toLatin1().constData(), field.toLatin1().constData(), i, &value);
                    if (!label) continue;
                    // The working space must be linear RGB for the scene-referred
                    // tools (exposure, the tone mapper, the print) to be right:
                    // linear Rec. 709, linear Rec. 2020, and darktable's ProPhoto,
                    // which is linear. XYZ, Lab, display, PQ/HLG and the rest are
                    // not offered; a photo already using one still shows it.
                    if (op == QLatin1String("colorin") && field == QLatin1String("type_work")
                        && value != 3 && value != 4 && value != 21 && value != int(info.value)) continue;
                    // A superseded table stays for the photos already on it; new
                    // work is not offered it. The module marks those itself, so a
                    // later revision needs no numbers changed here.
                    if (op == QLatin1String("omarawprint") && field == QLatin1String("stock")
                        && (QByteArray(label).contains("(first version)") || QByteArray(label).contains("(second version)"))
                        && value != int(info.value)) continue;
                    // A camera profile comes in with a preset; chosen here it
                    // would have no tables.
                    if (op == QLatin1String("omarawprint") && field == QLatin1String("stock") && value == 22 && value != int(info.value)) continue;
                    QVariantMap o; o[QStringLiteral("label")] = QString::fromUtf8(label); o[QStringLiteral("value")] = value;
                    options << o;
                }
                if (op == QLatin1String("flip") && field == QLatin1String("orientation")) {
                    // Introspection includes aliases for the same pixel
                    // transform. Offer each once, with rotations before mirrors.
                    QVariantList orientations;
                    for (int value : {-1, 0, 6, 5, 3, 2, 1, 4, 7})
                        for (const auto &option : options)
                            if (option.toMap().value(QStringLiteral("value")).toInt() == value) {
                                orientations << option; break;
                            }
                    options = orientations;
                }
                m[QStringLiteral("options")] = options;
            }
            m[QStringLiteral("value")] = double(info.value);
            m[QStringLiteral("min")] = m.value("uiMin", double(info.min));
            m[QStringLiteral("max")] = m.value("uiMax", double(info.max));
            m[QStringLiteral("def")] = double(info.def);
            // Keep stored/native values intact for presets and bypass. The
            // handle of an unapplied effect rests at no effect; reset uses
            // the same neutral point, not the engine's suggested strength.
            if (zeroEffect(op, field)) {
                m[QStringLiteral("idle")] = 0.0;
                m[QStringLiteral("reset")] = 0.0;
            }
            m[QStringLiteral("configured")] = configured.contains(op);
            m[QStringLiteral("enabled")] = info.enabled != 0;
            m[QStringLiteral("type")] = info.type;
            m[QStringLiteral("module")] = QString::fromUtf8(oma_engine_module_name(imgid, m.value(QStringLiteral("op")).toString().toLatin1().constData()));
            out << m;
        }
#else
        Q_UNUSED(imgid) Q_UNUSED(curated)
#endif
        return out;
    }
    void readParams(int imgid, const QVariantList &curated) {
#ifdef OMARAW_ENGINE
        const QVariantList out = curatedValues(imgid, curated);
        QVariantList hist;
        const int n = oma_engine_history_count(imgid);
        for (int i = 0; i < n; ++i) {
            QVariantMap h;
            h[QStringLiteral("op")] = QString::fromUtf8(oma_engine_history_op(imgid, i));
            h[QStringLiteral("label")] = QString::fromUtf8(oma_engine_history_label(imgid, i));
            h[QStringLiteral("enabled")] = oma_engine_history_enabled(imgid, i) != 0;
            hist << h;
        }
        // Base curve is no curated row, but a print must still park it.
        oma_param_info bc;
        emit basecurveRead(imgid, oma_engine_param_get(imgid, "basecurve", "exposure_stops", &bc) == 0 && bc.found && bc.enabled);
        emit paramsRead(imgid, out, hist, oma_engine_history_end(imgid));
        emit toolStateRead(imgid,readToolState(imgid));
        emit localsRead(imgid, readLocals(imgid));
        emit spotsRead(imgid, readSpots(imgid));
        emit curveRead(imgid, readCurve(imgid));
        emit zonesRead(imgid, readZones(imgid));
        emit cropRead(imgid, readCrop(imgid));
        emit parametricRead(imgid, readParametric(imgid));
        emit lensRead(imgid, readLens(imgid));
        readCameraProfiles(imgid);
#else
        Q_UNUSED(imgid) Q_UNUSED(curated)
#endif
    }
    // Temperature and tint are one setting on the colour calibration
    // module: change the given half, keep the other.
    bool setWhiteBalance(int imgid, const QString &field, double value) {
#ifdef OMARAW_ENGINE
        float t = 5003.f, tint = 0.f;
        // Without the current pair, writing one half would reset the other.
        if (oma_engine_wb_get(imgid, &t, &tint) != 0) return false;
        if (field == QLatin1String("temperature")) t = float(value); else tint = float(value);
        return oma_engine_wb_set(imgid, t, tint) == 0;
#else
        Q_UNUSED(imgid) Q_UNUSED(field) Q_UNUSED(value)
        return false;
#endif
    }
    static bool isWhiteBalance(const QString &op, const QString &field) {
        return op == QLatin1String("channelmixerrgb") && (field == QLatin1String("temperature") || field == QLatin1String("tint"));
    }
    // Texture is not a field of diffuse: one number drives its whole preset.
    static bool isTexture(const QString &op, const QString &field) {
        return op == QLatin1String("diffuse") && field == QLatin1String("texture");
    }
    // The shapes in one local's mask group, in the order they combine.
#ifdef OMARAW_ENGINE
    QVector<oma_path_node> penNodes(int imgid, const QVariantList &nodes, bool displayed) {
        if (nodes.size() < 3 || nodes.size() > 512) return {};
        QVector<float> xy;
        for (const auto &value : nodes) {
            const auto n = value.toMap();
            for (const char *key : {"x", "y", "inX", "inY", "outX", "outY"}) {
                bool ok = false; const double v = n.value(QLatin1String(key)).toDouble(&ok);
                if (!ok || !std::isfinite(v) || std::abs(v) > 8) return {};
                xy << float(v);
            }
        }
        if (displayed && oma_engine_mask_coordinates(imgid, xy.data(), nodes.size()*3, 0)) return {};
        QVector<oma_path_node> out;
        for (int i = 0; i < xy.size(); i += 6) out << oma_path_node{xy[i],xy[i+1],xy[i+2],xy[i+3],xy[i+4],xy[i+5]};
        return out;
    }
#endif
    QVariantList readShapes(int imgid, int priority) {
        QVariantList out;
#ifdef OMARAW_ENGINE
        const int n = oma_engine_shape_count(imgid, "exposure", priority);
        for (int i = 0; i < n; ++i) {
            oma_shape_info si;
            if (oma_engine_shape_get(imgid, "exposure", priority, i, &si) != 0 || !si.found) continue;
            QVariantMap m;
            m[QStringLiteral("index")] = i;
            m[QStringLiteral("shape")] = si.shape;
            m[QStringLiteral("combine")] = si.combine;
            m[QStringLiteral("inverse")] = si.inverse != 0;
            m[QStringLiteral("cx")] = double(si.cx); m[QStringLiteral("cy")] = double(si.cy);
            m[QStringLiteral("radius")] = double(si.radius); m[QStringLiteral("border")] = double(si.border);
            m[QStringLiteral("rotation")] = double(si.rotation); m[QStringLiteral("compression")] = double(si.compression);
            m[QStringLiteral("opacity")] = double(si.opacity);
            m[QStringLiteral("size")] = double(si.size); m[QStringLiteral("hardness")] = double(si.hardness);
            m[QStringLiteral("flow")] = double(si.density);
            m[QStringLiteral("enabled")] = si.enabled != 0;
            m[QStringLiteral("name")] = QString::fromUtf8(si.name);
            if (si.shape == OMA_SHAPE_BRUSH) {
                // The overlay draws the stroke, so the nodes ride along.
                QVector<float> buf(si.points * 2);
                const int got = oma_engine_shape_brush_points(imgid, "exposure", priority, i, buf.data(), si.points);
                QVariantList pts;
                for (int k = 0; k < got; ++k) pts << QVariantMap{{QStringLiteral("x"), double(buf[k * 2])}, {QStringLiteral("y"), double(buf[k * 2 + 1])}};
                m[QStringLiteral("points")] = pts;
            } else if (si.shape == OMA_SHAPE_PATH) {
                QVector<oma_path_node> nodes(qBound(0, si.points, 512));
                const int got = oma_engine_shape_path_nodes(imgid, "exposure", priority, i, nodes.data(), nodes.size());
                QVariantList raw, shown; QVector<float> xy;
                for (int k = 0; k < got; ++k) {
                    const auto &p = nodes[k];
                    raw << QVariantMap{{"x",p.x},{"y",p.y},{"inX",p.in_x},{"inY",p.in_y},{"outX",p.out_x},{"outY",p.out_y}};
                    xy << p.x << p.y << p.in_x << p.in_y << p.out_x << p.out_y;
                }
                if (got > 0 && !oma_engine_mask_coordinates(imgid, xy.data(), got*3, 1))
                    for (int k = 0; k < xy.size(); k += 6)
                        shown << QVariantMap{{"x",xy[k]},{"y",xy[k+1]},{"inX",xy[k+2]},{"inY",xy[k+3]},{"outX",xy[k+4]},{"outY",xy[k+5]}};
                m["points"] = raw; m["displayPoints"] = shown;
            }
            out << m;
        }
#else
        Q_UNUSED(imgid) Q_UNUSED(priority)
#endif
        return out;
    }
    // The three parametric range channels of one local, in UI order.
    QVariantList readRanges(int imgid, int priority) {
        QVariantList out;
#ifdef OMARAW_ENGINE
        static const char *names[] = { "luma", "hue", "chroma" };
        for (int ch = 0; ch < 3; ++ch) {
            oma_range_info ri;
            if (oma_engine_range_get(imgid, "exposure", priority, ch, &ri) != 0) continue;
            QVariantMap m;
            m[QStringLiteral("channel")] = ch;
            m[QStringLiteral("name")] = QString::fromLatin1(names[ch]);
            m[QStringLiteral("active")] = ri.active != 0;
            m[QStringLiteral("inverse")] = ri.inverse != 0;
            m[QStringLiteral("p0")] = double(ri.p0); m[QStringLiteral("p1")] = double(ri.p1);
            m[QStringLiteral("p2")] = double(ri.p2); m[QStringLiteral("p3")] = double(ri.p3);
            out << m;
        }
#else
        Q_UNUSED(imgid) Q_UNUSED(priority)
#endif
        return out;
    }
    QVariantList readSpots(int imgid) {
        QVariantList out;
#ifdef OMARAW_ENGINE
        const int n = oma_engine_spot_count(imgid);
        for (int i = 0; i < n; ++i) {
            oma_spot_info si;
            if (oma_engine_spot_get(imgid, i, &si) != 0 || !si.found) continue;
            QVariantMap m;
            m[QStringLiteral("index")] = i;
            m[QStringLiteral("algorithm")] = si.algorithm;
            m[QStringLiteral("cx")] = double(si.cx); m[QStringLiteral("cy")] = double(si.cy);
            m[QStringLiteral("radius")] = double(si.radius); m[QStringLiteral("border")] = double(si.border);
            m[QStringLiteral("sx")] = double(si.sx); m[QStringLiteral("sy")] = double(si.sy);
            m[QStringLiteral("opacity")] = double(si.opacity);
            m[QStringLiteral("blurRadius")] = double(si.blur_radius); m[QStringLiteral("fillBrightness")] = double(si.fill_brightness);
            m["shape"]=si.shape; m["scale"]=si.scale;
            float view[4]={si.cx,si.cy,si.sx,si.sy};
            if(!oma_engine_mask_coordinates(imgid,view,2,1)){m["displayCx"]=view[0];m["displayCy"]=view[1];m["displaySx"]=view[2];m["displaySy"]=view[3];}
            if(si.shape==3 || si.shape==4) {
                QVector<float> points(qMin(si.points,2048)*2);
                const int got=oma_engine_spot_points(imgid,i,points.data(),points.size()/2);
                QVariantList raw,shown;
                for(int k=0;k<got && k<points.size()/2;++k)raw<<QVariantMap{{"x",points[k*2]},{"y",points[k*2+1]}};
                m["points"]=raw;
                if(got>0 && got<=points.size()/2 && !oma_engine_mask_coordinates(imgid,points.data(),got,1))
                    for(int k=0;k<got;++k)shown<<QVariantMap{{"x",points[k*2]},{"y",points[k*2+1]}};
                m["displayPoints"]=shown;
            }
            out << m;
        }
#else
        Q_UNUSED(imgid)
#endif
        return out;
    }
    QVariantMap readCurve(int imgid) {
        QVariantMap out;
#ifdef OMARAW_ENGINE
        QVariantList channels;
        for (int ch = 0; ch < 3; ++ch) {
            oma_curve_info ci;
            if (oma_engine_curve_get(imgid, ch, &ci) != 0 || !ci.found) return out;
            QVariantMap c;
            QVariantList xs, ys, samples;
            for (int i = 0; i < ci.count; ++i) { xs << double(ci.x[i]); ys << double(ci.y[i]); }
            float y[65];
            if (oma_engine_curve_sample(imgid, ch, y, 65) == 0) for (float v : y) samples << double(v);
            c[QStringLiteral("count")] = ci.count; c[QStringLiteral("type")] = ci.type;
            c[QStringLiteral("xs")] = xs; c[QStringLiteral("ys")] = ys; c[QStringLiteral("samples")] = samples;
            channels << c;
            if (ch == 0) { out[QStringLiteral("enabled")] = ci.enabled != 0; out[QStringLiteral("linked")] = ci.linked != 0; }
        }
        out[QStringLiteral("found")] = true;
        out[QStringLiteral("channels")] = channels;
        out[QStringLiteral("luma")] = readLumaCurve(imgid);
#else
        Q_UNUSED(imgid)
#endif
        return out;
    }
    QVariantMap readLumaCurve(int imgid) {
#ifdef OMARAW_ENGINE
        oma_curve_info ci;
        if (oma_engine_luma_curve_get(imgid, &ci) != 0 || !ci.found) return {};
        QVariantList xs, ys, samples;
        for (int i = 0; i < ci.count; ++i) { xs << double(ci.x[i]); ys << double(ci.y[i]); }
        float y[65];
        if (oma_engine_luma_curve_sample(imgid, y, 65) == 0) for (float v : y) samples << double(v);
        return {{QStringLiteral("found"), true}, {QStringLiteral("enabled"), ci.enabled != 0}, {QStringLiteral("type"), ci.type},
                {QStringLiteral("xs"), xs}, {QStringLiteral("ys"), ys}, {QStringLiteral("samples"), samples}};
#else
        Q_UNUSED(imgid)
        return {};
#endif
    }
    // Band value from a channel's nodes: linear between the two nodes around
    // the band's hue, periodic in hue. Exact when the panel wrote them.
    static double zoneValueAt(const QVariantList &xs, const QVariantList &ys, double hue) {
        const int n = int(xs.size());
        if (n == 0) return 0.5;
        if (n == 1) return ys[0].toDouble();
        int i = 0;
        while (i < n && xs[i].toDouble() < hue) ++i;
        double x0, y0, x1, y1;
        if (i == 0) { x0 = xs[n - 1].toDouble() - 1.0; y0 = ys[n - 1].toDouble(); x1 = xs[0].toDouble(); y1 = ys[0].toDouble(); }
        else if (i == n) { x0 = xs[n - 1].toDouble(); y0 = ys[n - 1].toDouble(); x1 = xs[0].toDouble() + 1.0; y1 = ys[0].toDouble(); }
        else { x0 = xs[i - 1].toDouble(); y0 = ys[i - 1].toDouble(); x1 = xs[i].toDouble(); y1 = ys[i].toDouble(); }
        const double t = x1 > x0 ? (hue - x0) / (x1 - x0) : 0.0;
        return y0 + (y1 - y0) * t;
    }
    QVariantMap readZones(int imgid) {
        QVariantMap out;
#ifdef OMARAW_ENGINE
        oma_zones_info zi;
        if (oma_engine_zones_get(imgid, &zi) != 0 || !zi.found) return out;
        QVariantList channels;
        for (int ch = 0; ch < 3; ++ch) {
            QVariantList xs, ys;
            for (int i = 0; i < zi.count[ch]; ++i) { xs << double(zi.x[ch][i]); ys << double(zi.y[ch][i]); }
            channels << QVariantMap{{QStringLiteral("xs"), xs}, {QStringLiteral("ys"), ys}};
        }
        QVariantList bands;
        for (const QVariant &bv : EngineService::zoneBands()) {
            QVariantMap b = bv.toMap();
            const double hue = b.value(QStringLiteral("hue")).toDouble();
            const QVariantMap c0 = channels[0].toMap(), c1 = channels[1].toMap(), c2 = channels[2].toMap();
            // Rounded to a hundredth: the module keeps single-precision nodes.
            auto v = [](double d) { return std::round(d * 100.0) / 100.0; };
            b[QStringLiteral("lum")] = v((zoneValueAt(c0.value(QStringLiteral("xs")).toList(), c0.value(QStringLiteral("ys")).toList(), hue) - 0.5) * 400.0);
            b[QStringLiteral("sat")] = v((zoneValueAt(c1.value(QStringLiteral("xs")).toList(), c1.value(QStringLiteral("ys")).toList(), hue) - 0.5) * 200.0);
            b[QStringLiteral("shift")] = v((zoneValueAt(c2.value(QStringLiteral("xs")).toList(), c2.value(QStringLiteral("ys")).toList(), hue) - 0.5) * 1200.0);
            bands << b;
        }
        out[QStringLiteral("found")] = true;
        out[QStringLiteral("enabled")] = zi.enabled != 0;
        out[QStringLiteral("bands")] = bands;
        out[QStringLiteral("channels")] = channels;
#else
        Q_UNUSED(imgid)
#endif
        return out;
    }
    // An unknown node layout reads by interpolation at the region nodes.
    QVariantMap readParametric(int imgid) {
        QVariantMap out;
#ifdef OMARAW_ENGINE
        oma_curve_info ci;
        if (oma_engine_lcurve_get(imgid, &ci) != 0 || !ci.found) return out;
        QVariantList xs, ys;
        for (int i = 0; i < ci.count; ++i) { xs << double(ci.x[i]); ys << double(ci.y[i]); }
        static const char *keys[] = {"highlights", "lights", "darks", "shadows"};
        for (int r = 0; r < 4; ++r) {
            const double y = ci.count >= 2 ? zoneValueAt(xs, ys, kRegionX[r]) : kRegionX[r];
            out[QString::fromLatin1(keys[r])] = std::round((y - kRegionX[r]) / kRegionScale * 100.0 * 100.0) / 100.0;
        }
        out[QStringLiteral("found")] = true; out[QStringLiteral("enabled")] = ci.enabled != 0;
        out[QStringLiteral("xs")] = xs; out[QStringLiteral("ys")] = ys;
        // The module's colour curves travel with it: Lab a, then b.
        QVariantList ab;
        for (int ch = 1; ch <= 2; ++ch) {
            oma_curve_info lab;
            if (oma_engine_labcurve_get(imgid, ch, &lab) != 0 || !lab.found) { ab.clear(); break; }
            QVariantList lx, ly, samples;
            for (int i = 0; i < lab.count; ++i) { lx << double(lab.x[i]); ly << double(lab.y[i]); }
            float y[65];
            if (oma_engine_labcurve_sample(imgid, ch, y, 65) == 0) for (float v : y) samples << double(v);
            ab << QVariantMap{{QStringLiteral("xs"), lx}, {QStringLiteral("ys"), ly}, {QStringLiteral("samples"), samples}, {QStringLiteral("type"), lab.type}};
            out[QStringLiteral("labMode")] = lab.linked == 0;
        }
        out[QStringLiteral("ab")] = ab;
#else
        Q_UNUSED(imgid)
#endif
        return out;
    }
    void setLabCurve(int imgid, int channel, const QVariantList &xs, const QVariantList &ys, int type) {
#ifdef OMARAW_ENGINE
        float x[OMA_CURVE_MAX], y[OMA_CURVE_MAX];
        const int n = qMin(int(qMin(xs.size(), ys.size())), int(OMA_CURVE_MAX));
        for (int i = 0; i < n; ++i) { x[i] = float(xs[i].toDouble()); y[i] = float(ys[i].toDouble()); }
        if (oma_engine_labcurve_set(imgid, channel, x, y, n, type) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
        emit parametricRead(imgid, readParametric(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(channel) Q_UNUSED(xs) Q_UNUSED(ys) Q_UNUSED(type)
#endif
    }
    void setLabCurves(int imgid, const QVariantList &xa, const QVariantList &ya, const QVariantList &xb, const QVariantList &yb, int type) {
#ifdef OMARAW_ENGINE
        float ax[OMA_CURVE_MAX], ay[OMA_CURVE_MAX], bx[OMA_CURVE_MAX], by[OMA_CURVE_MAX];
        const int na = qMin(int(qMin(xa.size(), ya.size())), int(OMA_CURVE_MAX)), nb = qMin(int(qMin(xb.size(), yb.size())), int(OMA_CURVE_MAX));
        for (int i = 0; i < na; ++i) { ax[i] = float(xa[i].toDouble()); ay[i] = float(ya[i].toDouble()); }
        for (int i = 0; i < nb; ++i) { bx[i] = float(xb[i].toDouble()); by[i] = float(yb[i].toDouble()); }
        if (oma_engine_labcurves_set(imgid, ax, ay, na, bx, by, nb, type) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
        emit parametricRead(imgid, readParametric(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(xa) Q_UNUSED(ya) Q_UNUSED(xb) Q_UNUSED(yb) Q_UNUSED(type)
#endif
    }
    void setLCurve(int imgid, const QVariantList &xs, const QVariantList &ys) {
#ifdef OMARAW_ENGINE
        float x[OMA_CURVE_MAX], y[OMA_CURVE_MAX];
        const int n = qMin(int(qMin(xs.size(), ys.size())), int(OMA_CURVE_MAX));
        for (int i = 0; i < n; ++i) { x[i] = float(xs[i].toDouble()); y[i] = float(ys[i].toDouble()); }
        if (oma_engine_lcurve_set(imgid, x, y, n) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
        emit parametricRead(imgid, readParametric(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(xs) Q_UNUSED(ys)
#endif
    }
    void setZones(int imgid, int channel, const QVariantList &xs, const QVariantList &ys) {
#ifdef OMARAW_ENGINE
        float x[OMA_CURVE_MAX], y[OMA_CURVE_MAX];
        const int n = qMin(int(qMin(xs.size(), ys.size())), int(OMA_CURVE_MAX));
        for (int i = 0; i < n; ++i) { x[i] = float(xs[i].toDouble()); y[i] = float(ys[i].toDouble()); }
        if (oma_engine_zones_set(imgid, channel, x, y, n) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
        emit zonesRead(imgid, readZones(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(channel) Q_UNUSED(xs) Q_UNUSED(ys)
#endif
    }
    void setCurve(int imgid, int channel, const QVariantList &xs, const QVariantList &ys, int type) {
#ifdef OMARAW_ENGINE
        float x[OMA_CURVE_MAX], y[OMA_CURVE_MAX];
        const int n = qMin(int(qMin(xs.size(), ys.size())), int(OMA_CURVE_MAX));
        for (int i = 0; i < n; ++i) { x[i] = float(xs[i].toDouble()); y[i] = float(ys[i].toDouble()); }
        if (oma_engine_curve_set(imgid, channel, x, y, n, type) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
        emit curveRead(imgid, readCurve(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(channel) Q_UNUSED(xs) Q_UNUSED(ys) Q_UNUSED(type)
#endif
    }
    void setCurveLinked(int imgid, bool linked) {
#ifdef OMARAW_ENGINE
        if (oma_engine_curve_set_linked(imgid, linked ? 1 : 0) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
        emit curveRead(imgid, readCurve(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(linked)
#endif
    }
    // which: as EngineService::pointCurveNames().
    void setPointCurve(int imgid, int which, const QVariantList &xs, const QVariantList &ys, int type) {
#ifdef OMARAW_ENGINE
        if (!writePointCurve(imgid, which, xs, ys, type)) emit failed(QString::fromUtf8(oma_engine_error()));
        emit curveRead(imgid, readCurve(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(which) Q_UNUSED(xs) Q_UNUSED(ys) Q_UNUSED(type)
#endif
    }
#ifdef OMARAW_ENGINE
    static bool writePointCurve(int imgid, int which, const QVariantList &xs, const QVariantList &ys, int type) {
        float x[OMA_CURVE_MAX], y[OMA_CURVE_MAX];
        const int n = qMin(int(qMin(xs.size(), ys.size())), int(OMA_CURVE_MAX));
        for (int i = 0; i < n; ++i) { x[i] = float(xs[i].toDouble()); y[i] = float(ys[i].toDouble()); }
        return (which == 0 ? oma_engine_luma_curve_set(imgid, x, y, n) : oma_engine_curve_draw(imgid, which - 1, x, y, n, type)) == 0;
    }
#endif
    void addSpot(int imgid, int algorithm, double cx, double cy, double radius, double border, double sx, double sy) {
#ifdef OMARAW_ENGINE
        float xy[4]={float(cx),float(cy),float(sx),float(sy)};
        if(oma_engine_mask_coordinates(imgid,xy,2,0))return;
        oma_param_info scale;oma_engine_param_get(imgid,"retouch","curr_scale",&scale);
        const int i = oma_engine_spot_add_drawn(imgid, algorithm, 1, xy, 1, float(radius), float(border), xy[2], xy[3],int(scale.value));
        if (i < 0) emit failed(QString::fromUtf8(oma_engine_error()));
        else emit spotAdded(imgid, i);
        emit spotsRead(imgid, readSpots(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(algorithm) Q_UNUSED(cx) Q_UNUSED(cy) Q_UNUSED(radius) Q_UNUSED(border) Q_UNUSED(sx) Q_UNUSED(sy)
#endif
    }
    void setSpot(int imgid, int index, double cx, double cy, double radius, double border, double sx, double sy, double opacity) {
#ifdef OMARAW_ENGINE
        if (oma_engine_spot_set(imgid, index, float(cx), float(cy), float(radius), float(border), float(sx), float(sy), float(opacity)) != 0)
            emit failed(QString::fromUtf8(oma_engine_error()));
        emit spotsRead(imgid, readSpots(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(index) Q_UNUSED(cx) Q_UNUSED(cy) Q_UNUSED(radius) Q_UNUSED(border) Q_UNUSED(sx) Q_UNUSED(sy) Q_UNUSED(opacity)
#endif
    }
    void setSpotAlgorithm(int imgid, int index, int algorithm, double blurRadius, double fillBrightness) {
#ifdef OMARAW_ENGINE
        if (oma_engine_spot_set_algorithm(imgid, index, algorithm, float(blurRadius), float(fillBrightness)) != 0)
            emit failed(QString::fromUtf8(oma_engine_error()));
        emit spotsRead(imgid, readSpots(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(index) Q_UNUSED(algorithm) Q_UNUSED(blurRadius) Q_UNUSED(fillBrightness)
#endif
    }
    void removeSpot(int imgid, int index) {
#ifdef OMARAW_ENGINE
        if (oma_engine_spot_remove(imgid, index) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
        emit spotsRead(imgid, readSpots(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(index)
#endif
    }
    QVariantList readLocals(int imgid) {
        QVariantList out;
#ifdef OMARAW_ENGINE
        const int n = oma_engine_local_count(imgid, "exposure");
        for (int i = 0; i < n; ++i) {
            oma_local_info li;
            if (oma_engine_local_get(imgid, "exposure", i, &li) != 0 || !li.found) continue;
            QVariantMap m;
            m[QStringLiteral("priority")] = li.priority;
            m[QStringLiteral("name")] = QString::fromUtf8(li.name);
            m[QStringLiteral("shape")] = li.shape;
            m[QStringLiteral("cx")] = double(li.cx); m[QStringLiteral("cy")] = double(li.cy);
            m[QStringLiteral("radius")] = double(li.radius); m[QStringLiteral("border")] = double(li.border);
            m[QStringLiteral("rotation")] = double(li.rotation); m[QStringLiteral("compression")] = double(li.compression);
            m[QStringLiteral("opacity")] = double(li.opacity);
            m[QStringLiteral("enabled")] = li.enabled != 0;
            m[QStringLiteral("shapes")] = readShapes(imgid, li.priority);
            m[QStringLiteral("ranges")] = readRanges(imgid, li.priority);
            m[QStringLiteral("maskInverted")] = oma_engine_mask_get_invert(imgid, "exposure", li.priority) == 1;
            oma_refine_info rf;
            if (oma_engine_refine_get(imgid, "exposure", li.priority, &rf) == 0) {
                m[QStringLiteral("blur")] = double(rf.blur); m[QStringLiteral("feather")] = double(rf.feather);
                m[QStringLiteral("guide")] = rf.guide;
                m[QStringLiteral("maskContrast")] = double(rf.contrast); m[QStringLiteral("maskBrightness")] = double(rf.brightness);
            }
            oma_param_info pi;
            for (const char *f : {"exposure", "black"}) {
                if (oma_engine_param_get_instance(imgid, "exposure", li.priority, f, &pi) == 0 && pi.found) m[QString::fromLatin1(f)] = double(pi.value);
            }
            int nf = 0; const StackField *sf = stackFields(&nf);
            for (int k = 0; k < nf; ++k) {
                const bool found = oma_engine_stack_param_get(imgid, "exposure", li.priority, sf[k].op, sf[k].field, &pi) == 0 && pi.found;
                m[QString::fromLatin1(sf[k].key)] = found ? double(pi.value) : 0.0;
            }
            out << m;
        }
#else
        Q_UNUSED(imgid)
#endif
        return out;
    }
    void addLocal(int imgid, int shape) {
#ifdef OMARAW_ENGINE
        const int p = shape == 1 ? oma_engine_local_add(imgid, "exposure", 1, 0.5f, 0.5f, 0.2f, 0.1f, 0.f)
                                 : oma_engine_local_add(imgid, "exposure", 2, 0.5f, 0.3f, 0.5f, 0.f, 0.f);
        if (p < 0) emit failed(QString::fromUtf8(oma_engine_error()));
        emit localAdded(imgid, p);
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(shape)
#endif
    }
    void setLocalMask(int imgid, int priority, double cx, double cy, double a, double b, double rotation, double opacity) {
#ifdef OMARAW_ENGINE
        if (oma_engine_local_set_mask(imgid, "exposure", priority, float(cx), float(cy), float(a), float(b), float(rotation), float(opacity)) != 0)
            emit failed(QString::fromUtf8(oma_engine_error()));
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(cx) Q_UNUSED(cy) Q_UNUSED(a) Q_UNUSED(b) Q_UNUSED(rotation) Q_UNUSED(opacity)
#endif
    }
    void setLocalParam(int imgid, int priority, const QString &field, double value) {
#ifdef OMARAW_ENGINE
        oma_param_info anchor{};
        if (oma_engine_param_get_instance(imgid, "exposure", priority, "exposure", &anchor) == 0
            && anchor.found && !anchor.enabled)
            oma_engine_local_set_enabled(imgid, "exposure", priority, 1);
        const StackField *sf = stackField(field);
        const int rc = sf ? oma_engine_stack_param_set(imgid, "exposure", priority, sf->op, sf->field, float(value))
                          : oma_engine_param_set_instance(imgid, "exposure", priority, field.toLatin1().constData(), float(value));
        if (rc != 0) emit failed(QString::fromUtf8(oma_engine_error()));
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(field) Q_UNUSED(value)
#endif
    }
    void setLocalColour(int imgid, int priority, double warmth, double tint) {
#ifdef OMARAW_ENGINE
        oma_param_info anchor{};
        if (oma_engine_param_get_instance(imgid, "exposure", priority, "exposure", &anchor) == 0
            && anchor.found && !anchor.enabled)
            oma_engine_local_set_enabled(imgid, "exposure", priority, 1);
        // Both axes land before read-back or rendering. The service groups
        // the pair into one gesture, including the first stack creation.
        if (oma_engine_stack_param_set(imgid, "exposure", priority, "colorbalancergb", "omaraw_warmth", float(warmth))
            || oma_engine_stack_param_set(imgid, "exposure", priority, "colorbalancergb", "omaraw_tint", float(tint)))
            emit failed(QString::fromUtf8(oma_engine_error()));
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(warmth) Q_UNUSED(tint)
#endif
    }
    void setLocalEnabled(int imgid, int priority, bool on) {
#ifdef OMARAW_ENGINE
        if (oma_engine_local_set_enabled(imgid, "exposure", priority, on ? 1 : 0) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(on)
#endif
    }
    void removeLocal(int imgid, int priority) {
#ifdef OMARAW_ENGINE
        // A step on top (the local goes off and lets go of its mask), so Undo
        // brings it back.
        if (oma_engine_local_remove(imgid, "exposure", priority) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority)
#endif
    }
    void addShape(int imgid, int priority, int shape) {
#ifdef OMARAW_ENGINE
        const int i = shape == OMA_SHAPE_CIRCLE ? oma_engine_shape_add(imgid, "exposure", priority, shape, 0.5f, 0.5f, 0.2f, 0.1f, 0.f)
                                                : oma_engine_shape_add(imgid, "exposure", priority, shape, 0.5f, 0.3f, 0.5f, 0.f, 0.f);
        if (i < 0) emit failed(QString::fromUtf8(oma_engine_error()));
        else emit shapeAdded(imgid, priority, i);
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(shape)
#endif
    }
    void addBrushStroke(int imgid, int priority, const QVariantList &nodes, double size, double hardness, double flow) {
#ifdef OMARAW_ENGINE
        QVector<float> pts;
        for (const QVariant &v : nodes) { const QVariantMap m = v.toMap(); pts << float(m.value(QStringLiteral("x")).toDouble()) << float(m.value(QStringLiteral("y")).toDouble()); }
        if (pts.isEmpty()) return;
        const int i = oma_engine_shape_add_brush(imgid, "exposure", priority, pts.constData(), pts.size() / 2, float(size), float(hardness), float(flow));
        if (i < 0) emit failed(QString::fromUtf8(oma_engine_error()));
        else emit shapeAdded(imgid, priority, i);
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(nodes) Q_UNUSED(size) Q_UNUSED(hardness) Q_UNUSED(flow)
#endif
    }
    void addPenPath(int imgid, int priority, const QVariantList &nodes, double feather, bool newLocal) {
#ifdef OMARAW_ENGINE
        const auto path = penNodes(imgid, nodes, true);
        if (path.isEmpty() || !std::isfinite(feather) || feather < 0 || feather > 1) { emit failed(tr("A pen mask needs at least three valid points.")); return; }
        int index = 0;
        if (newLocal) priority = oma_engine_local_add_path(imgid, "exposure", path.constData(), path.size(), float(feather));
        else index = oma_engine_shape_add_path(imgid, "exposure", priority, path.constData(), path.size(), float(feather));
        if (priority < 0 || index < 0) emit failed(QString::fromUtf8(oma_engine_error()));
        else {
            if (newLocal) emit localAdded(imgid, priority);
            emit shapeAdded(imgid, priority, index);
        }
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(nodes) Q_UNUSED(feather) Q_UNUSED(newLocal)
#endif
    }
    void addAiSelection(int imgid, const QImage &selection) {
#ifdef OMARAW_ENGINE
        const QImage mask = selection.convertToFormat(QImage::Format_Grayscale8);
        const int priority = oma_engine_local_add_selection(imgid, mask.constBits(), mask.width(), mask.height(), mask.bytesPerLine());
        const QString error = priority < 0 ? QString::fromUtf8(oma_engine_error()) : QString();
        if (priority >= 0) { emit localAdded(imgid, priority); emit shapeAdded(imgid, priority, 0); }
        emit localsRead(imgid, readLocals(imgid)); emit aiMaskAccepted(imgid, priority >= 0, error);
#else
        Q_UNUSED(imgid) Q_UNUSED(selection)
        emit aiMaskAccepted(imgid, false, tr("No photo engine is available."));
#endif
    }
    void addAiSoftMask(int imgid, const QImage &selection, const QString &target) {
#ifdef OMARAW_ENGINE
        const QString op = rasterTargets().contains(target) ? target : QStringLiteral("exposure");
        const QImage mask = selection.convertToFormat(QImage::Format_Grayscale8);
        uint8_t *projected = nullptr; int pw = 0, ph = 0;
        if (oma_engine_raster_project_mask(imgid, mask.constBits(), mask.width(), mask.height(),
                                           mask.bytesPerLine(), &projected, &pw, &ph)) {
            emit aiMaskAccepted(imgid, false, QString::fromUtf8(oma_engine_error()));
            return;
        }
        QImage grey(pw, ph, QImage::Format_Grayscale8);
        for (int y = 0; y < ph; ++y) std::memcpy(grey.scanLine(y), projected + size_t(y) * size_t(pw), size_t(pw));
        oma_engine_free(projected);
        QCryptographicHash hash(QCryptographicHash::Sha256);
        for (int y = 0; y < grey.height(); ++y)
            hash.addData(QByteArrayView(reinterpret_cast<const char *>(grey.constScanLine(y)), grey.width()));
        hash.addData(QByteArray::number(grey.width()) + "x" + QByteArray::number(grey.height()));
        QDir().mkpath(maskDirectory);
        const QString path = QDir(maskDirectory).filePath(QString::fromLatin1(hash.result().toHex()) + ".png");
        if (!QFileInfo::exists(path)) {
            QSaveFile output(path);
            if (!output.open(QIODevice::WriteOnly) || !grey.save(&output, "PNG") || !output.commit()) {
                emit aiMaskAccepted(imgid, false, tr("Could not save the soft raster mask."));
                return;
            }
        }
        const int rc = oma_engine_raster_set(imgid, path.toUtf8().constData(), op.toLatin1().constData(), 0, 1.f);
        if (rc) {
            emit aiMaskAccepted(imgid, false, QString::fromUtf8(oma_engine_error()));
            return;
        }
        emit toolStateRead(imgid, readToolState(imgid));
        emit aiMaskAccepted(imgid, true, {});
#else
        Q_UNUSED(imgid) Q_UNUSED(selection) Q_UNUSED(target)
        emit aiMaskAccepted(imgid, false, tr("No photo engine is available."));
#endif
    }
    void aiRepairSource(int imgid, int gen, int ticket, const QString &stem, const QImage &selection) {
        QString error;
#ifdef OMARAW_ENGINE
        const QImage mask=selection.convertToFormat(QImage::Format_Grayscale8);
        if(generation && gen!=generation->load()) error=tr("The photo changed.");
        else if(oma_engine_repair_source(imgid,(stem+".ors").toUtf8().constData(),(stem+".pgm").toUtf8().constData(),mask.constBits(),mask.width(),mask.height(),mask.bytesPerLine()))
            error=QString::fromUtf8(oma_engine_error());
#else
        Q_UNUSED(imgid) Q_UNUSED(gen) Q_UNUSED(selection)
        error=tr("No photo engine is available.");
#endif
        emit aiRepairSourceReady(ticket,stem+".ors",error);
    }
    QString repairDirectory() const { return QFileInfo(maskDirectory).absolutePath()+"/repairs"; }
    void discardRepair(const QString &key) {
        if(draftRepairs.remove(key)) QFile::remove(repairDirectory()+"/"+key+".orp");
    }
    void aiRepairPreview(int imgid,int gen,int ticket,const QString &patch) {
        QString error,key; QImage image;
#ifdef OMARAW_ENGINE
        QFile input(patch); QCryptographicHash hash(QCryptographicHash::Sha256);
        if(generation && gen!=generation->load()) error=tr("The photo changed.");
        else if(!input.open(QIODevice::ReadOnly) || !hash.addData(&input)) error=tr("Cannot read the generated repair.");
        else {
            key=QString::fromLatin1(hash.result().toHex());
            const QString destination=repairDirectory()+"/"+key+".orp";
            if(!QFileInfo::exists(destination)) {
                QDir().mkpath(repairDirectory()); QSaveFile out(destination); input.seek(0);
                bool ok=out.open(QIODevice::WriteOnly);
                while(ok && !input.atEnd()) { const auto bytes=input.read(1024*1024); ok=!bytes.isEmpty() && out.write(bytes)==bytes.size(); }
                if(!ok || !out.commit()) error=tr("Cannot save the generated repair.");
                else draftRepairs.insert(key);
            }
            if(error.isEmpty()) {
                const int copy=oma_engine_comparison_create(imgid);
                if(copy<0 || oma_engine_param_set_string(copy,"omarawrepair","file",key.toUtf8().constData()) || oma_engine_repair_check(copy))
                    error=QString::fromUtf8(oma_engine_error());
                else {
                    float *pixels=nullptr; int w=0,h=0;
                    if(oma_engine_render(copy,1600,1600,&pixels,&w,&h)) error=QString::fromUtf8(oma_engine_error());
                    else image=takeLinear(pixels,w,h);
                }
                if(copy>=0) oma_engine_comparison_remove(copy);
            }
        }
#else
        Q_UNUSED(imgid) Q_UNUSED(gen) Q_UNUSED(patch)
        error=tr("No photo engine is available.");
#endif
        if(!error.isEmpty()) discardRepair(key);
        emit aiRepairReady(ticket,key,image,error);
    }
    void aiRepairExport(int imgid,int ticket,const QString &key,const QString &stem) {
        QString error,path;
#ifdef OMARAW_ENGINE
        const int copy=oma_engine_comparison_create(imgid);
        if(copy<0 || oma_engine_param_set_string(copy,"omarawrepair","file",key.toUtf8().constData()) || oma_engine_repair_check(copy))
            error=QString::fromUtf8(oma_engine_error());
        else {
            char output[4096]={}; oma_engine_set_export_full_resolution(1);
            if(oma_engine_export_profile(copy,stem.toUtf8().constData(),"tiff",0,0,100,16,0,0,nullptr,0,1,output,sizeof output)) error=QString::fromUtf8(oma_engine_error());
            else path=QString::fromUtf8(output);
            applyExportResolution();
        }
        if(copy>=0) oma_engine_comparison_remove(copy);
#else
        Q_UNUSED(imgid) Q_UNUSED(key) Q_UNUSED(stem)
        error=tr("No photo engine is available.");
#endif
        emit aiSourceReady(ticket,path,error);
    }
    void aiSource(int imgid, int gen, int ticket, const QString &stem) {
        QString path, error;
#ifdef OMARAW_ENGINE
        if (generation && gen != generation->load()) error = tr("The photo changed.");
        else {
            oma_engine_set_export_full_resolution(1);
            char out[4096] = {0};
            const int rc = oma_engine_export_profile(imgid, stem.toLocal8Bit().constData(), "tiff", 0, 0, 100, 16,
                                                      OMA_META_EXIF | OMA_META_METADATA | OMA_META_GEOTAG | OMA_META_TAG, 0, nullptr, 0, 1, out, sizeof out);
            applyExportResolution();
            if (rc) error = QString::fromUtf8(oma_engine_error()); else path = QString::fromLocal8Bit(out);
        }
#else
        Q_UNUSED(imgid) Q_UNUSED(gen) Q_UNUSED(stem)
        error = tr("No photo engine is available.");
#endif
        emit aiSourceReady(ticket, path, error);
    }
    void aiRefinementSource(int imgid, int gen, int ticket, const QString &path) {
        QString error;
#ifdef OMARAW_ENGINE
        float *pixels = nullptr; int width = 0, height = 0;
        if (generation && gen != generation->load()) error = tr("The photo changed.");
        else {
            // Refinement needs real image detail, independent of the fitted
            // viewport and its reduced-preview setting. Keep memory bounded.
            oma_engine_set_reduced_previews(0);
            const int rc = oma_engine_render(imgid, 4096, 4096, &pixels, &width, &height);
            if (reducedPreviews) oma_engine_set_reduced_previews(reducedPreviews->load() ? 1 : 0);
            if (rc) { oma_engine_free(pixels); error = QString::fromUtf8(oma_engine_error()); }
            else {
                const QImage source = ColourPipeline::srgb8(takeLinear(pixels, width, height));
                QSaveFile file(path);
                if (!file.open(QIODevice::WriteOnly) || !source.save(&file, "PNG") || !file.commit())
                    error = tr("Cannot save the detailed refinement source.");
            }
        }
#else
        Q_UNUSED(imgid) Q_UNUSED(gen)
        error = tr("No photo engine is available.");
#endif
        emit aiRefinementSourceReady(ticket, path, error);
    }
    void setPenPath(int imgid, int priority, int index, const QVariantList &nodes, double feather) {
#ifdef OMARAW_ENGINE
        const auto path = penNodes(imgid, nodes, true);
        if (path.isEmpty() || !std::isfinite(feather) || feather < 0 || feather > 1) { emit failed(tr("A pen mask needs at least three valid points.")); return; }
        if (oma_engine_begin_edit(imgid) || oma_engine_shape_set_path(imgid, "exposure", priority, index, path.constData(), path.size(), float(feather)))
            emit failed(QString::fromUtf8(oma_engine_error()));
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(index) Q_UNUSED(nodes) Q_UNUSED(feather)
#endif
    }
    void setShape(int imgid, int priority, int index, double cx, double cy, double a, double b, double rotation, double opacity, bool separateEdit) {
#ifdef OMARAW_ENGINE
        if (separateEdit && oma_engine_begin_edit(imgid)) { emit failed(QString::fromUtf8(oma_engine_error())); return; }
        if (oma_engine_shape_set(imgid, "exposure", priority, index, float(cx), float(cy), float(a), float(b), float(rotation), float(opacity)) != 0)
            emit failed(QString::fromUtf8(oma_engine_error()));
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(index) Q_UNUSED(cx) Q_UNUSED(cy) Q_UNUSED(a) Q_UNUSED(b) Q_UNUSED(rotation) Q_UNUSED(opacity) Q_UNUSED(separateEdit)
#endif
    }
    void setShapeCombine(int imgid, int priority, int index, int combine, bool inverse) {
#ifdef OMARAW_ENGINE
        if (oma_engine_shape_set_combine(imgid, "exposure", priority, index, combine, inverse ? 1 : 0) != 0)
            emit failed(QString::fromUtf8(oma_engine_error()));
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(index) Q_UNUSED(combine) Q_UNUSED(inverse)
#endif
    }
    void setRange(int imgid, int priority, int channel, bool active, bool inverse, double p0, double p1, double p2, double p3) {
#ifdef OMARAW_ENGINE
        if (oma_engine_range_set(imgid, "exposure", priority, channel, active ? 1 : 0, inverse ? 1 : 0,
                                 float(p0), float(p1), float(p2), float(p3)) != 0)
            emit failed(QString::fromUtf8(oma_engine_error()));
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(channel) Q_UNUSED(active) Q_UNUSED(inverse) Q_UNUSED(p0) Q_UNUSED(p1) Q_UNUSED(p2) Q_UNUSED(p3)
#endif
    }
    void setMaskRefine(int imgid, int priority, double blur, double feather, int guide, double contrast, double brightness) {
#ifdef OMARAW_ENGINE
        oma_refine_info rf; rf.blur = float(blur); rf.feather = float(feather); rf.guide = guide; rf.contrast = float(contrast); rf.brightness = float(brightness);
        if (oma_engine_refine_set(imgid, "exposure", priority, &rf) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(blur) Q_UNUSED(feather) Q_UNUSED(guide) Q_UNUSED(contrast) Q_UNUSED(brightness)
#endif
    }
    void setMaskInverted(int imgid, int priority, bool on) {
#ifdef OMARAW_ENGINE
        if (oma_engine_mask_set_invert(imgid, "exposure", priority, on ? 1 : 0) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(on)
#endif
    }
    void removeShape(int imgid, int priority, int index) {
#ifdef OMARAW_ENGINE
        if (oma_engine_shape_remove(imgid, "exposure", priority, index) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(index)
#endif
    }
    void duplicateShape(int imgid, int priority, int index) {
#ifdef OMARAW_ENGINE
        const int i = oma_engine_shape_duplicate(imgid, "exposure", priority, index);
        if (i < 0) emit failed(QString::fromUtf8(oma_engine_error()));
        else emit shapeAdded(imgid, priority, i);
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(index)
#endif
    }
    void moveShape(int imgid, int priority, int from, int to) {
#ifdef OMARAW_ENGINE
        if (oma_engine_shape_move(imgid, "exposure", priority, from, to) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
        else emit shapeAdded(imgid, priority, to);
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(from) Q_UNUSED(to)
#endif
    }
    void setShapeEnabled(int imgid, int priority, int index, bool on) {
#ifdef OMARAW_ENGINE
        if (oma_engine_shape_set_enabled(imgid, "exposure", priority, index, on ? 1 : 0) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(index) Q_UNUSED(on)
#endif
    }
    void renameShape(int imgid, int priority, int index, const QString &name) {
#ifdef OMARAW_ENGINE
        if (oma_engine_shape_rename(imgid, "exposure", priority, index, name.toUtf8().constData()) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(index) Q_UNUSED(name)
#endif
    }
    void setBrush(int imgid, int priority, int index, double size, double hardness, double flow) {
#ifdef OMARAW_ENGINE
        if (oma_engine_shape_set_brush(imgid, "exposure", priority, index, float(size), float(hardness), float(flow)) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(index) Q_UNUSED(size) Q_UNUSED(hardness) Q_UNUSED(flow)
#endif
    }
    void renameLocal(int imgid, int priority, const QString &name) {
#ifdef OMARAW_ENGINE
        if (oma_engine_local_rename(imgid, "exposure", priority, name.toUtf8().constData()) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(priority) Q_UNUSED(name)
#endif
    }
    // A saved or copied local row, rebuilt as a new local on `imgid`.
    void pasteLocal(int imgid, const QVariantMap &row) {
#ifdef OMARAW_ENGINE
        const int p = buildLocal(imgid, row);
        if (p > 0) emit localAdded(imgid, p);
        emit localsRead(imgid, readLocals(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(row)
#endif
    }
    void setParamString(int imgid, const QString &op, const QString &field, const QString &value) {
#ifdef OMARAW_ENGINE
        if (oma_engine_param_set_string(imgid, op.toLatin1().constData(), field.toLatin1().constData(), value.toUtf8().constData()) != 0)
            emit failed(QString::fromUtf8(oma_engine_error()));
#else
        Q_UNUSED(imgid) Q_UNUSED(op) Q_UNUSED(field) Q_UNUSED(value)
#endif
    }
    void setParam(int imgid, const QString &op, const QString &field, double value) {
#ifdef OMARAW_ENGINE
        if (isWhiteBalance(op, field)) { if (!setWhiteBalance(imgid, field, value)) emit failed(QString::fromUtf8(oma_engine_error())); return; }
        if (isTexture(op, field)) { if (oma_engine_texture_set(imgid, float(value)) != 0) emit failed(QString::fromUtf8(oma_engine_error())); return; }
        if (oma_engine_param_set(imgid, op.toLatin1().constData(), field.toLatin1().constData(), float(value)) != 0)
            emit failed(QString::fromUtf8(oma_engine_error()));
#else
        Q_UNUSED(imgid) Q_UNUSED(op) Q_UNUSED(field) Q_UNUSED(value)
#endif
    }
#ifdef OMARAW_ENGINE
    // One local from a saved row: the first shape with the instance, the
    // rest appended in order, then operators, ranges, switches, values and
    // the name. Returns the new instance's priority, or -1.
    int buildLocal(int imgid, const QVariantMap &m) {
        const QVariantList saved = m.value(QStringLiteral("shapes")).toList();
        const bool pen = !saved.isEmpty() && saved.first().toMap().value("shape").toInt() == OMA_SHAPE_PATH;
        const auto firstPath = pen ? penNodes(imgid, saved.first().toMap().value("points").toList(), false) : QVector<oma_path_node>();
        if (pen && firstPath.isEmpty()) { emit failed(tr("The saved pen mask has invalid points.")); return -1; }
        const int shape = pen ? OMA_SHAPE_PATH : m.value(QStringLiteral("shape")).toInt() == 2 ? 2 : 1;
        const int p = pen ? oma_engine_local_add_path(imgid, "exposure", firstPath.constData(), firstPath.size(), saved.first().toMap().value("border").toFloat()) : shape == 1
            ? oma_engine_local_add(imgid, "exposure", 1, float(m.value(QStringLiteral("cx")).toDouble()), float(m.value(QStringLiteral("cy")).toDouble()),
                                   float(m.value(QStringLiteral("radius")).toDouble()), float(m.value(QStringLiteral("border")).toDouble()), 0.f)
            : oma_engine_local_add(imgid, "exposure", 2, float(m.value(QStringLiteral("cx")).toDouble()), float(m.value(QStringLiteral("cy")).toDouble()),
                                   float(m.value(QStringLiteral("compression")).toDouble()), 0.f, float(m.value(QStringLiteral("rotation")).toDouble()));
        if (p < 0) { emit failed(QString::fromUtf8(oma_engine_error())); return -1; }
        if (pen) {
            const auto sm = saved.first().toMap();
            oma_engine_shape_set(imgid, "exposure", p, 0, firstPath[0].x, firstPath[0].y, sm.value("border").toFloat(), 0, 0, sm.value("opacity", 1.0).toFloat());
        } else oma_engine_local_set_mask(imgid, "exposure", p, float(m.value(QStringLiteral("cx")).toDouble()), float(m.value(QStringLiteral("cy")).toDouble()),
                                  float(m.value(shape == 1 ? QStringLiteral("radius") : QStringLiteral("compression")).toDouble()),
                                  float(m.value(QStringLiteral("border")).toDouble()), float(m.value(QStringLiteral("rotation")).toDouble()),
                                  float(m.value(QStringLiteral("opacity"), 1.0).toDouble()));
        // Shapes beyond the first, in their saved order, then every
        // shape's combine and inversion (shape 0 keeps its union).
        for (int k = 1; k < saved.size(); ++k) {
            const QVariantMap sm = saved[k].toMap();
            const int st = sm.value(QStringLiteral("shape")).toInt();
            int idx = -1;
            if (st == OMA_SHAPE_PATH) {
                const auto path = penNodes(imgid, sm.value("points").toList(), false);
                if (path.isEmpty()) { emit failed(tr("The saved pen mask has invalid points.")); continue; }
                idx = oma_engine_shape_add_path(imgid, "exposure", p, path.constData(), path.size(), sm.value("border").toFloat());
            } else if (st == OMA_SHAPE_BRUSH) {
                QVector<float> pts;
                for (const QVariant &nv : sm.value(QStringLiteral("points")).toList()) {
                    const QVariantMap n = nv.toMap();
                    pts << float(n.value(QStringLiteral("x")).toDouble()) << float(n.value(QStringLiteral("y")).toDouble());
                }
                if (pts.isEmpty()) continue;
                idx = oma_engine_shape_add_brush(imgid, "exposure", p, pts.constData(), pts.size() / 2,
                                                 float(sm.value(QStringLiteral("size")).toDouble()),
                                                 float(sm.value(QStringLiteral("hardness"), 0.6).toDouble()),
                                                 float(sm.value(QStringLiteral("flow"), 1.0).toDouble()));
            } else if (st == OMA_SHAPE_GRADIENT) {
                idx = oma_engine_shape_add(imgid, "exposure", p, st, float(sm.value(QStringLiteral("cx")).toDouble()), float(sm.value(QStringLiteral("cy")).toDouble()),
                                           float(sm.value(QStringLiteral("compression")).toDouble()), 0.f, float(sm.value(QStringLiteral("rotation")).toDouble()));
            } else {
                idx = oma_engine_shape_add(imgid, "exposure", p, OMA_SHAPE_CIRCLE, float(sm.value(QStringLiteral("cx")).toDouble()), float(sm.value(QStringLiteral("cy")).toDouble()),
                                           float(sm.value(QStringLiteral("radius")).toDouble()), float(sm.value(QStringLiteral("border")).toDouble()), 0.f);
            }
            if (idx < 0) { emit failed(QString::fromUtf8(oma_engine_error())); continue; }
            if (st != OMA_SHAPE_BRUSH)
                oma_engine_shape_set(imgid, "exposure", p, idx, float(sm.value(QStringLiteral("cx")).toDouble()), float(sm.value(QStringLiteral("cy")).toDouble()),
                                     float(sm.value(st == OMA_SHAPE_PATH ? QStringLiteral("border") : st == OMA_SHAPE_GRADIENT ? QStringLiteral("compression") : QStringLiteral("radius")).toDouble()),
                                     float(sm.value(QStringLiteral("border")).toDouble()), float(sm.value(QStringLiteral("rotation")).toDouble()),
                                     float(sm.value(QStringLiteral("opacity"), 1.0).toDouble()));
        }
        for (int k = 0; k < saved.size(); ++k) {
            const QVariantMap sm = saved[k].toMap();
            oma_engine_shape_set_combine(imgid, "exposure", p, k, sm.value(QStringLiteral("combine")).toInt(),
                                         sm.value(QStringLiteral("inverse")).toBool() ? 1 : 0);
            if (sm.contains(QStringLiteral("enabled")) && !sm.value(QStringLiteral("enabled")).toBool())
                oma_engine_shape_set_enabled(imgid, "exposure", p, k, 0);
            if (!sm.value(QStringLiteral("name")).toString().isEmpty())
                oma_engine_shape_rename(imgid, "exposure", p, k, sm.value(QStringLiteral("name")).toString().toUtf8().constData());
        }
        // Ranges before any shape drop: a mask with no drawn shape is
        // only legal while a range is holding it.
        for (const QVariant &rv : m.value(QStringLiteral("ranges")).toList()) {
            const QVariantMap r = rv.toMap();
            oma_engine_range_set(imgid, "exposure", p, r.value(QStringLiteral("channel")).toInt(),
                                 r.value(QStringLiteral("active")).toBool() ? 1 : 0,
                                 r.value(QStringLiteral("inverse")).toBool() ? 1 : 0,
                                 float(r.value(QStringLiteral("p0")).toDouble()), float(r.value(QStringLiteral("p1")).toDouble()),
                                 float(r.value(QStringLiteral("p2"), 1.0).toDouble()), float(r.value(QStringLiteral("p3"), 1.0).toDouble()));
        }
        if (m.contains(QStringLiteral("shapes")) && saved.isEmpty()) oma_engine_shape_remove(imgid, "exposure", p, 0);
        if (m.value(QStringLiteral("maskInverted")).toBool()) oma_engine_mask_set_invert(imgid, "exposure", p, 1);
        if (m.value(QStringLiteral("blur")).toDouble() > 0 || m.value(QStringLiteral("feather")).toDouble() > 0
            || m.value(QStringLiteral("maskContrast")).toDouble() != 0 || m.value(QStringLiteral("maskBrightness")).toDouble() != 0) {
            oma_refine_info rf;
            rf.blur = float(m.value(QStringLiteral("blur")).toDouble()); rf.feather = float(m.value(QStringLiteral("feather")).toDouble());
            rf.guide = m.value(QStringLiteral("guide")).toInt();
            rf.contrast = float(m.value(QStringLiteral("maskContrast")).toDouble()); rf.brightness = float(m.value(QStringLiteral("maskBrightness")).toDouble());
            oma_engine_refine_set(imgid, "exposure", p, &rf);
        }
        for (const char *f : {"exposure", "black"})
            if (m.contains(QString::fromLatin1(f))) oma_engine_param_set_instance(imgid, "exposure", p, f, float(m.value(QString::fromLatin1(f)).toDouble()));
        // Stack members only where the saved value is not the neutral one,
        // so a plain local does not come back with seven empty instances.
        int nf = 0; const StackField *sf = stackFields(&nf);
        for (int k = 0; k < nf; ++k) {
            const QString key = QString::fromLatin1(sf[k].key);
            if (m.contains(key) && qAbs(m.value(key).toDouble()) > 1e-6)
                oma_engine_stack_param_set(imgid, "exposure", p, sf[k].op, sf[k].field, float(m.value(key).toDouble()));
        }
        if (m.contains(QStringLiteral("enabled")) && !m.value(QStringLiteral("enabled")).toBool()) oma_engine_local_set_enabled(imgid, "exposure", p, 0);
        if (!m.value(QStringLiteral("name")).toString().isEmpty())
            oma_engine_local_rename(imgid, "exposure", p, m.value(QStringLiteral("name")).toString().toUtf8().constData());
        return p;
    }
#endif
    void setPrimaryGrade(int imgid, const QString &zone, double hue, double chroma,
                          double luminance, bool separateEdit) {
#ifdef OMARAW_ENGINE
        if (separateEdit && oma_engine_begin_edit(imgid)) { emit failed(QString::fromUtf8(oma_engine_error())); return; }
        const char *suffixes[] = { "_H", "_C", "_Y" };
        const double values[] = { hue, chroma, luminance };
        for (int i = 0; i < 3; ++i)
            if (oma_engine_param_set(imgid, "omarawgrade", (zone + suffixes[i]).toLatin1().constData(), float(values[i])))
                emit failed(QString::fromUtf8(oma_engine_error()));
#else
        Q_UNUSED(imgid) Q_UNUSED(zone) Q_UNUSED(hue) Q_UNUSED(chroma) Q_UNUSED(luminance) Q_UNUSED(separateEdit)
#endif
    }
    // A preset's camera profile (a XMP film look's DCP) names the
    // profile, not a file: the one for this photo's camera is found in the
    // person's profiles folder and baked into print tables, then shown the
    // way a print stock is, in place of the tone mapper. Not found, the
    // rest of the preset still applies and the status line says why.
    QVariantList withCameraProfile(int imgid, const QVariantList &given) {
        const auto isProfile = [](const QVariantMap &m) {
            return m.value(QStringLiteral("op")) == QLatin1String("omarawprint") && m.value(QStringLiteral("field")) == QLatin1String("cameraprofile");
        };
        if (std::none_of(given.cbegin(), given.cend(), [&](const QVariant &v) { return isProfile(v.toMap()); })) return given;
        // The converted preset's curves follow the profile, on its display
        // values: they are baked into the profile's tables, and the photo's
        // own curves are left straight so they are not applied twice.
        QVariantList curves;
        for (const QVariant &v : given)
            if (v.toMap().value(QStringLiteral("curveset")).toBool() || v.toMap().value(QStringLiteral("tonecurveset")).toBool()) curves << v;
        QVariantList front, out, back;
        bool baked = false;
        for (const QVariant &v : given) {
            const QVariantMap m = v.toMap();
            if (!isProfile(m)) { out << v; continue; }
            const QString profile = m.value(QStringLiteral("name")).toString();
            QString camera, exif, error;
            bool scene = false;
#ifdef OMARAW_ENGINE
            char normalised[256] = {0}, fromExif[256] = {0};
            oma_engine_camera(imgid, normalised, sizeof normalised, fromExif, sizeof fromExif);
            camera = QString::fromUtf8(normalised).simplified(); exif = QString::fromUtf8(fromExif).simplified();
            scene = oma_engine_is_scene_referred(imgid) > 0;
#endif
            if (!scene) {
                emit notice(tr("Camera profiles require a RAW photo. The current rendering was kept."));
                continue;
            }
            const QString source = m.value(QStringLiteral("source")).toString();
            const QString tables = source.isEmpty() ? CameraProfiles::tablesFor(camera, exif, profile, curves, &error)
                                                    : CameraProfiles::tablesFromFile(source, camera, exif, curves, &error);
            if (tables.isEmpty()) { emit notice(tr("Camera profile \"%1\" not applied: %2").arg(profile, error)); continue; }
            baked = true;
            const auto row = [](const char *field, const QVariant &value) {
                return QVariantMap{{QStringLiteral("op"), QStringLiteral("omarawprint")}, {QStringLiteral("field"), QString::fromLatin1(field)}, {QStringLiteral("value"), value}};
            };
            // The print first, so it is switched on while the tone mapper it
            // replaces is still on and remembers it; then the tone mappers off.
            front << QVariantMap{{QStringLiteral("op"), QStringLiteral("omarawprint")}, {QStringLiteral("field"), QStringLiteral("profile")}, {QStringLiteral("text"), tables}}
                  << row("stock", 22) << row("strength", 100.0) << row("white", 0) << row("paper", 1)
                  << row("trim_r", 0.0) << row("trim_g", 0.0) << row("trim_b", 0.0) << row("gain_r", 1.0) << row("gain_g", 1.0) << row("gain_b", 1.0)
                  << QVariantMap{{QStringLiteral("op"), QStringLiteral("omarawprint")}, {QStringLiteral("enabled"), true}};
            for (const char *tone : {"sigmoid", "filmicrgb", "basecurve"})
                back << QVariantMap{{QStringLiteral("op"), QString::fromLatin1(tone)}, {QStringLiteral("enabled"), false}};
        }
        if (baked && !curves.isEmpty()) {
            const QVariantList straight{0.0, 1.0};
            const QVariantMap line{{QStringLiteral("xs"), straight}, {QStringLiteral("ys"), straight}, {QStringLiteral("type"), 2}};
            QVariantList kept;
            for (const QVariant &v : std::as_const(out)) {
                const QVariantMap m = v.toMap();
                if (m.value(QStringLiteral("curveset")).toBool())
                    kept << QVariantMap{{QStringLiteral("curveset"), true}, {QStringLiteral("enabled"), false}, {QStringLiteral("linked"), true}, {QStringLiteral("channels"), QVariantList{line, line, line}}};
                else if (m.value(QStringLiteral("tonecurveset")).toBool())
                    kept << QVariantMap{{QStringLiteral("tonecurveset"), true}, {QStringLiteral("enabled"), false}, {QStringLiteral("xs"), straight}, {QStringLiteral("ys"), straight}};
                else kept << v;
            }
            out = kept;
        }
        return front + out + back;
    }

    QVariantList presetSnapshot(int imgid) {
        return PresetState::snapshot(curatedValues(imgid, EngineService::curatedParams()), readToolState(imgid),
                                    readLocals(imgid), readSpots(imgid), readCurve(imgid),
                                    readParametric(imgid), readZones(imgid), true);
    }
    void replacePreset(int imgid, const QVariantList &recipe) {
#ifdef OMARAW_ENGINE
        if (recipe.isEmpty()) return;
        // Nested wrappers are not preset parameters and must never recurse.
        for (const auto &v : recipe) if (v.toMap().contains("preset")) {
            emit failed(tr("Invalid nested preset.")); return;
        }
        char *json=nullptr;
        const int found=oma_engine_preset_state_get(imgid, &json);
        if (found<0) { emit failed(tr("Could not read the photo's previous preset.")); return; }
        const auto previous=QJsonDocument::fromJson(json ? QByteArray(json) : QByteArray()).toVariant().toMap();
        oma_engine_free(json);
        const auto equal=[](const QVariant &a, const QVariant &b) {
            return QJsonDocument::fromVariant(a).toJson(QJsonDocument::Compact)==QJsonDocument::fromVariant(b).toJson(QJsonDocument::Compact);
        };
        const auto owned=PresetState::owners(recipe);
        const auto before=presetSnapshot(imgid);
        if (equal(previous.value("recipe"), recipe) && equal(previous.value("applied"), PresetState::select(before, owned))) return;
        const int from=oma_engine_history_end(imgid);
        QString error;
        const auto errors=connect(this, &EngineWorker::failed, this, [&error](const QString &m) { if (error.isEmpty()) error=m; }, Qt::DirectConnection);
        const auto disconnected=qScopeGuard([&] { disconnect(errors); });
        const auto rollback=qScopeGuard([&] {
            if (!error.isEmpty() && oma_engine_history_set_end(imgid, from)) emit failed(QString::fromUtf8(oma_engine_error()));
        });
        const auto previousBaseline=previous.value("baseline").toList();
        // Do not rewrite unchanged tools: setters can enable a disabled tool
        // temporarily and otherwise add redundant history on every switch.
        QSet<QString> changed;
        for (const auto &v : previousBaseline) {
            const auto op=PresetState::owner(v.toMap());
            if (!equal(PresetState::select(previousBaseline,{op}),PresetState::select(before,{op}))) changed.insert(op);
        }
        const auto restore=PresetState::select(previousBaseline,changed);
        if (!restore.isEmpty()) setParams(imgid, restore);
        if (!error.isEmpty()) return;
        const auto restored=presetSnapshot(imgid);
        const auto baseline=PresetState::select(restored, owned);
        // Clicking History can stop inside the restoration/application group.
        // That partial state owns both sides until the complete recipe lands.
        auto transitionOwners=owned;
        transitionOwners.unite(PresetState::owners(previousBaseline));
        const QVariantMap transition{{"version",1},{"baseline",PresetState::select(restored,transitionOwners)}};
        const auto transitionJson=QJsonDocument::fromVariant(transition).toJson(QJsonDocument::Compact);
        const auto isOn=[imgid](const QString &op) {
            const char *field=op=="sigmoid" ? "middle_grey_contrast" : op=="filmicrgb" ? "contrast" : op=="basecurve" ? "exposure_stops" : "stock";
            oma_param_info info={};
            return !oma_engine_param_get(imgid,op.toLatin1().constData(),field,&info) && info.found && info.enabled;
        };
        setParams(imgid, withToneMapperRules(recipe, isOn, nullptr));
        if (!error.isEmpty()) return;
        const QVariantMap state{{"version",1},{"recipe",recipe},{"baseline",baseline},{"applied",PresetState::select(presetSnapshot(imgid),owned)}};
        const auto saved=QJsonDocument::fromVariant(state).toJson(QJsonDocument::Compact);
        if (oma_engine_preset_state_put(imgid,from,saved.constData(),transitionJson.constData())) emit failed(tr("Could not save the photo's preset state."));
#else
        Q_UNUSED(imgid) Q_UNUSED(recipe)
#endif
    }

    void setParams(int imgid, const QVariantList &given) {
        if (given.size()==1 && given.first().toMap().contains("preset")) {
            replacePreset(imgid,given.first().toMap().value("preset").toList()); return;
        }
        QVariantList values;
#ifdef OMARAW_ENGINE
        // Saved camera looks must never silently carry another body's tables.
        oma_param_info requestedStock = {};
        oma_engine_param_get(imgid, "omarawprint", "stock", &requestedStock);
        bool cameraLook = int(requestedStock.value) == 22, printOn = requestedStock.enabled;
        for (const auto &value : given) {
            const auto row = value.toMap();
            if (row.value("op") != "omarawprint") continue;
            if (row.value("field") == "stock") cameraLook = row.value("value").toInt() == 22;
            if (row.contains("enabled")) printOn = row.value("enabled").toBool();
        }
        for (const auto &value : given) {
            const auto row = value.toMap();
            if (!cameraLook || !printOn || row.value("op") != "omarawprint" || row.value("field") != "profile" || row.value("text").toString().isEmpty()) continue;
            const auto details = CameraProfiles::tableDetails(row.value("text").toString());
            if (details.isEmpty()) continue; // Older tables did not have identification sidecars.
            char camera[256] = {}, exif[256] = {};
            oma_engine_camera(imgid, camera, sizeof camera, exif, sizeof exif);
            if (oma_engine_is_scene_referred(imgid) <= 0 || !CameraProfiles::matchesCamera(details.value("camera").toString(), QString::fromUtf8(camera), QString::fromUtf8(exif))) {
                emit failed(tr("These camera-profile settings belong to %1. Choose a profile for this photo's camera instead.").arg(details.value("camera").toString()));
                return;
            }
        }
#endif
        // Camera-linear DNGs need the same starting exposure as mosaic RAWs,
        // even though they have already been demosaiced.
        int raw = -1;
        const auto isRaw = [&] {
#ifdef OMARAW_ENGINE
            if (raw < 0) raw = oma_engine_is_scene_referred(imgid) > 0;
#endif
            return raw > 0;
        };
        for (const QVariant &v : withCameraProfile(imgid, given)) {
            // A XMP preset's exposure is relative to the starting
            // exposure, which is +0.7 on a RAW and 0 on anything else.
            if (v.toMap().value(QStringLiteral("fromStart")).toBool()) {
                QVariantMap row = v.toMap();
                row.remove(QStringLiteral("fromStart"));
                if (isRaw()) row[QStringLiteral("value")] = row.value(QStringLiteral("value")).toDouble() + 0.7;
                values << row;
                continue;
            }
            values << v;
            const QVariantMap row = v.toMap();
            if (row.value("op") == "omarawprint" && row.value("field") == "base_tone" && row.value("enabled").toBool())
                for (const QVariant &tone : row.value("toneParams").toList()) {
                    QVariantMap m = tone.toMap();
                    const QString op = m.value("op").toString();
                    if (op == "sigmoid" || op == "filmicrgb" || op == "basecurve") {
                        m["enabled"] = false; values << m;
                    }
                }
        }
#ifdef OMARAW_ENGINE
        if (oma_engine_begin_edit(imgid)) { emit failed(QString::fromUtf8(oma_engine_error())); return; }
        for(const auto &value:values) {
            const auto row=value.toMap();
            if(row.value("liquifyset").toBool() && !restoreWarps(imgid,row.value("warps").toList(),row.value("enabled").toBool())) emit failed(tr("Invalid Liquify settings."));
            if(row.value("rasterset").toBool()) {
                const auto targets=row.value("targets").toList();
                const QString path=targets.isEmpty()?QString():retainManagedMask(row.value("path").toString());
                if(!targets.isEmpty() && !QFileInfo::exists(path)) {emit failed(tr("The preset's external mask file is unavailable."));continue;}
                for(const auto &op:rasterTargets()) {
                    QVariantMap target;
                    for(const auto &t:targets)if(t.toMap().value("op")==op)target=t.toMap();
                    if(!target.isEmpty() || oma_engine_raster_get(imgid,op.toLatin1().constData(),nullptr,nullptr)==1)
                        if(oma_engine_raster_set(imgid,target.isEmpty()?"":path.toUtf8().constData(),op.toLatin1().constData(),target.value("inverse").toBool(),target.value("opacity",1).toFloat())) emit failed(QString::fromUtf8(oma_engine_error()));
                }
            }
        }
        // Apply each RGB levels triple atomically so preset order cannot create
        // a zero-width interval or clamp away a valid black/white point.
        for(int ch=0;ch<3;++ch) {
            float next[3]; bool changed=false;
            for(int i=0;i<3;++i) {
                const QString field=QString("levels[%1][%2]").arg(ch).arg(i); oma_param_info info;
                oma_engine_param_get(imgid,"rgblevels",field.toLatin1().constData(),&info);next[i]=info.value;
                for(const auto &v:values){const auto p=v.toMap();if(p.value("op")=="rgblevels"&&p.value("field")==field){next[i]=p.value("value").toFloat();changed=true;}}
            }
            if(changed && oma_engine_levels_set(imgid,ch,next[0],next[1],next[2])) emit failed(tr("RGB levels require black < midpoint < white."));
        }
        // A spotset row replaces the retouch spots wholesale, like the locals.
        for (const QVariant &v : values) {
            const QVariantMap m = v.toMap();
            if (!m.value(QStringLiteral("spotset")).toBool()) continue;
            while (oma_engine_spot_count(imgid) > 0) if (oma_engine_spot_remove(imgid, 0) != 0) break;
            for (const QVariant &sv : m.value(QStringLiteral("spots")).toList()) {
                const QVariantMap sp = sv.toMap();
                const int shape=sp.value("shape",1).toInt(); QVector<float> xy;
                if(shape==1) xy<<sp.value("cx").toFloat()<<sp.value("cy").toFloat();
                else for(const auto &p:sp.value("points").toList()) xy<<p.toMap().value("x").toFloat()<<p.toMap().value("y").toFloat();
                const int i=oma_engine_spot_add_drawn(imgid,sp.value("algorithm",2).toInt(),shape,xy.constData(),xy.size()/2,
                    sp.value("radius",.03).toFloat(),sp.value("border",.01).toFloat(),sp.value("sx").toFloat(),sp.value("sy").toFloat(),sp.value("scale",0).toInt());
                if (i < 0) { emit failed(QString::fromUtf8(oma_engine_error())); continue; }
                oma_engine_spot_set_algorithm(imgid, i, sp.value(QStringLiteral("algorithm"), 2).toInt(),
                                              float(sp.value(QStringLiteral("blurRadius")).toDouble()), float(sp.value(QStringLiteral("fillBrightness")).toDouble()));
                if (sp.contains(QStringLiteral("opacity")))
                    oma_engine_spot_set(imgid, i, float(sp.value(QStringLiteral("cx")).toDouble()), float(sp.value(QStringLiteral("cy")).toDouble()),
                                        float(sp.value(QStringLiteral("radius")).toDouble()), float(sp.value(QStringLiteral("border")).toDouble()),
                                        float(sp.value(QStringLiteral("sx")).toDouble()), float(sp.value(QStringLiteral("sy")).toDouble()),
                                        float(sp.value(QStringLiteral("opacity"), 1.0).toDouble()));
            }
            emit spotsRead(imgid, readSpots(imgid));
        }
        // A curveset row replaces the tone curve wholesale.
        for (const QVariant &v : values) {
            const QVariantMap m = v.toMap();
            if (!m.value(QStringLiteral("curveset")).toBool()) continue;
            const QVariantList channels = m.value(QStringLiteral("channels")).toList();
            oma_engine_curve_set_linked(imgid, m.value(QStringLiteral("linked"), true).toBool() ? 1 : 0);
            for (int ch = 0; ch < channels.size() && ch < 3; ++ch) {
                const QVariantMap c = channels[ch].toMap();
                const QVariantList xs = c.value(QStringLiteral("xs")).toList(), ys = c.value(QStringLiteral("ys")).toList();
                float x[OMA_CURVE_MAX], y[OMA_CURVE_MAX];
                const int n = qMin(int(qMin(xs.size(), ys.size())), int(OMA_CURVE_MAX));
                if (n < 2) continue;
                for (int i = 0; i < n; ++i) { x[i] = float(xs[i].toDouble()); y[i] = float(ys[i].toDouble()); }
                if (oma_engine_curve_set(imgid, ch, x, y, n, c.value(QStringLiteral("type"), 2).toInt()) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
            }
            if (m.contains(QStringLiteral("enabled")) && !m.value(QStringLiteral("enabled")).toBool()) oma_engine_module_set_enabled(imgid, "rgbcurve", 0);
            emit curveRead(imgid, readCurve(imgid));
        }
        // A lumacurveset row replaces the Luma curve. Rows saved before it
        // existed have none and leave it alone.
        for (const QVariant &v : values) {
            const QVariantMap m = v.toMap();
            if (!m.value(QStringLiteral("lumacurveset")).toBool()) continue;
            if (!writePointCurve(imgid, 0, m.value(QStringLiteral("xs")).toList(), m.value(QStringLiteral("ys")).toList(), 0))
                emit failed(QString::fromUtf8(oma_engine_error()));
            if (m.contains(QStringLiteral("enabled")) && !m.value(QStringLiteral("enabled")).toBool()) oma_engine_module_set_enabled(imgid, "omarawcurve", 0);
            emit curveRead(imgid, readCurve(imgid));
        }
        // A tonecurveset row replaces the parametric curve wholesale.
        for (const QVariant &v : values) {
            const QVariantMap m = v.toMap();
            if (!m.value(QStringLiteral("tonecurveset")).toBool()) continue;
            const QVariantList xs = m.value(QStringLiteral("xs")).toList(), ys = m.value(QStringLiteral("ys")).toList();
            float x[OMA_CURVE_MAX], y[OMA_CURVE_MAX];
            const int n = qMin(int(qMin(xs.size(), ys.size())), int(OMA_CURVE_MAX));
            if (n >= 2) {
                for (int i = 0; i < n; ++i) { x[i] = float(xs[i].toDouble()); y[i] = float(ys[i].toDouble()); }
                if (oma_engine_lcurve_set(imgid, x, y, n) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
            }
            // Rows saved before the colour curves existed leave them alone.
            const QVariantList ab = m.value(QStringLiteral("ab")).toList();
            for (int ch = 1; ch <= 2 && ab.size() == 2; ++ch) {
                const QVariantMap c = ab[ch - 1].toMap();
                const QVariantList lx = c.value(QStringLiteral("xs")).toList(), ly = c.value(QStringLiteral("ys")).toList();
                const int ln = qMin(int(qMin(lx.size(), ly.size())), int(OMA_CURVE_MAX));
                if (ln < 2) continue;
                for (int i = 0; i < ln; ++i) { x[i] = float(lx[i].toDouble()); y[i] = float(ly[i].toDouble()); }
                if (oma_engine_labcurve_set(imgid, ch, x, y, ln, c.value(QStringLiteral("type"), 2).toInt()) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
            }
            if (m.contains(QStringLiteral("enabled")) && !m.value(QStringLiteral("enabled")).toBool()) oma_engine_module_set_enabled(imgid, "tonecurve", 0);
            emit parametricRead(imgid, readParametric(imgid));
        }
        // A zoneset row replaces the colour zones wholesale.
        for (const QVariant &v : values) {
            const QVariantMap m = v.toMap();
            if (!m.value(QStringLiteral("zoneset")).toBool()) continue;
            const QVariantList channels = m.value(QStringLiteral("channels")).toList();
            for (int ch = 0; ch < channels.size() && ch < 3; ++ch) {
                const QVariantMap c = channels[ch].toMap();
                const QVariantList xs = c.value(QStringLiteral("xs")).toList(), ys = c.value(QStringLiteral("ys")).toList();
                float x[OMA_CURVE_MAX], y[OMA_CURVE_MAX];
                const int n = qMin(int(qMin(xs.size(), ys.size())), int(OMA_CURVE_MAX));
                if (n < 2) continue;
                for (int i = 0; i < n; ++i) { x[i] = float(xs[i].toDouble()); y[i] = float(ys[i].toDouble()); }
                if (oma_engine_zones_set(imgid, ch, x, y, n) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
            }
            if (m.contains(QStringLiteral("enabled")) && !m.value(QStringLiteral("enabled")).toBool()) oma_engine_module_set_enabled(imgid, "colorzones", 0);
            emit zonesRead(imgid, readZones(imgid));
        }
        // Local rows replace the locals wholesale: the saved state is the whole set.
        bool hasLocals = false;
        for (const QVariant &v : values)
            if (v.toMap().value(QStringLiteral("local")).toBool() || v.toMap().value(QStringLiteral("localset")).toBool()) hasLocals = true;
        if (hasLocals) {
            oma_local_info li;
            while (oma_engine_local_count(imgid, "exposure") > 0 && oma_engine_local_get(imgid, "exposure", 0, &li) == 0 && li.found)
                if (oma_engine_local_remove(imgid, "exposure", li.priority) != 0) break;
            for (const QVariant &v : values) {
                const QVariantMap m = v.toMap();
                if (!m.value(QStringLiteral("local")).toBool()) continue;
                buildLocal(imgid, m);
            }
            emit localsRead(imgid, readLocals(imgid));
        }
        // In the order the rows name them (the last state of each wins), so
        // the history reads as asked: a print switched on before the tone
        // mapper it parks, not alphabetically.
        QStringList enabledOrder;
        QHash<QString, bool> enabledStates;
        for (const QVariant &v : values) {
            const QVariantMap m = v.toMap();
            if (m.value(QStringLiteral("local")).toBool() || m.value(QStringLiteral("localset")).toBool() || m.value(QStringLiteral("spotset")).toBool() || m.value(QStringLiteral("curveset")).toBool() || m.value(QStringLiteral("lumacurveset")).toBool() || m.value(QStringLiteral("zoneset")).toBool() || m.value(QStringLiteral("tonecurveset")).toBool()) continue;
            const QString op = m.value(QStringLiteral("op")).toString(), field = m.value(QStringLiteral("field")).toString();
            if (op.isEmpty()) continue;
            if (m.contains(QStringLiteral("enabled"))) {
                if (!enabledStates.contains(op)) enabledOrder << op;
                enabledStates[op] = m.value(QStringLiteral("enabled")).toBool();
            }
            if(op=="rgblevels" && field.startsWith("levels[")) continue;
            // A file row (a LUT's, a camera profile's tables) carries its path.
            if (m.contains(QStringLiteral("text"))) {
                if (oma_engine_param_set_string(imgid, op.toLatin1().constData(), field.toLatin1().constData(), m.value(QStringLiteral("text")).toString().toUtf8().constData()) != 0)
                    emit failed(QString::fromUtf8(oma_engine_error()));
                continue;
            }
            // Old snapshots did not carry the LUT's path. Leave those alone;
            // new snapshots preserve an explicitly empty path too.
            if (op == QLatin1String("lut3d") && field == QLatin1String("filepath")) continue;
            if (!m.contains(QStringLiteral("value"))) continue;
            if (isWhiteBalance(op, field)) {
                if (!setWhiteBalance(imgid, field, m.value(QStringLiteral("value")).toDouble())) emit failed(QString::fromUtf8(oma_engine_error()));
                continue;
            }
            if (isTexture(op, field)) {
                if (oma_engine_texture_set(imgid, float(m.value(QStringLiteral("value")).toDouble())) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
                continue;
            }
            if (oma_engine_param_set(imgid, op.toLatin1().constData(), field.toLatin1().constData(),
                                     float(m.value(QStringLiteral("value")).toDouble())) != 0)
                emit failed(QString::fromUtf8(oma_engine_error()));
        }
        // Disabled modules retain their saved values, ready for a later
        // toggle. Apply each final state after all of its parameters.
        for (const QString &op : std::as_const(enabledOrder))
            if (oma_engine_module_set_enabled(imgid, op.toLatin1().constData(), enabledStates.value(op) ? 1 : 0) != 0)
                emit failed(QString::fromUtf8(oma_engine_error()));
        // Capture sharpening switched on with the automatic radius (0): measure
        // it once over the whole frame and keep it, so the fitted preview,
        // the 100% tiles and the export all sharpen with the same radius.
        bool captureOn = false, captureAuto = false;
        for (const QVariant &v : values) {
            const QVariantMap m = v.toMap();
            if (m.value(QStringLiteral("op")) != QLatin1String("demosaic")) continue;
            if (m.value(QStringLiteral("field")) == QLatin1String("cs_enabled")) captureOn = m.value(QStringLiteral("value")).toDouble() > 0.5;
            if (m.value(QStringLiteral("field")) == QLatin1String("cs_radius")) captureAuto = m.value(QStringLiteral("value")).toDouble() <= 0;
        }
        if (captureOn && captureAuto) {
            float radius = 0.f;
            if (oma_engine_measure_capture_radius(imgid, &radius) == 0 && radius > 0.f)
                oma_engine_param_set(imgid, "demosaic", "cs_radius", radius);
        }
#else
        Q_UNUSED(imgid) Q_UNUSED(values)
#endif
    }
    void resetModule(int imgid, const QString &op, const QStringList &fields) {
#ifdef OMARAW_ENGINE
        QList<QByteArray> names; for (const auto &field : fields) names << field.toLatin1();
        QVector<const char *> pointers; for (const auto &name : names) pointers << name.constData();
        if (oma_engine_module_reset(imgid, op.toLatin1().constData(), pointers.constData(), pointers.size()))
            emit failed(QString::fromUtf8(oma_engine_error()));
#else
        Q_UNUSED(imgid) Q_UNUSED(op) Q_UNUSED(fields)
#endif
    }
    void setEnabled(int imgid, const QString &op, bool on) {
#ifdef OMARAW_ENGINE
        if (oma_engine_module_set_enabled(imgid, op.toLatin1().constData(), on ? 1 : 0) != 0)
            emit failed(QString::fromUtf8(oma_engine_error()));
#else
        Q_UNUSED(imgid) Q_UNUSED(op) Q_UNUSED(on)
#endif
    }
    void readCameraProfiles(int imgid) {
        QVariantMap state;
#ifdef OMARAW_ENGINE
        char camera[256] = {}, exif[256] = {}, tables[1024] = {};
        oma_engine_camera(imgid, camera, sizeof camera, exif, sizeof exif);
        const QString body = QString::fromUtf8(camera).simplified(), original = QString::fromUtf8(exif).simplified();
        const bool raw = oma_engine_is_scene_referred(imgid) > 0;
        state = {{"camera", body.isEmpty() ? original : body}, {"exifCamera", original}, {"raw", raw}, {"folder", CameraProfiles::folder()}};
        state["profiles"] = raw ? CameraProfiles::available(body, original) : QVariantList();
        if (raw) {
            const QString key = body + '\n' + original;
            if (!cameraStyleCache.contains(key)) cameraStyleCache.insert(key, CameraStyles::forCamera(imgid, cameraStylePrefix, body, original));
            auto style = cameraStyleCache.value(key);
            bool applied = !style.isEmpty();
            for (const auto &v : style.value("values").toList()) {
                const auto row = v.toMap();
                const QByteArray op = row.value("op").toString().toLatin1();
                if (!row.contains("field")) {
                    if (bool(oma_engine_module_enabled(imgid, op.constData())) != row.value("enabled").toBool()) applied = false;
                    continue;
                }
                oma_param_info info{};
                if (oma_engine_param_get(imgid, op.constData(), row.value("field").toString().toLatin1().constData(), &info)
                    || !info.found || std::abs(info.value - row.value("value").toDouble()) > 1e-5
                    || bool(info.enabled) != row.value("enabled").toBool()) applied = false;
            }
            style["applied"] = applied;
            state["cameraLook"] = style;
        }
        oma_param_info stock = {};
        oma_engine_param_get(imgid, "omarawprint", "stock", &stock);
        oma_engine_param_get_string(imgid, "omarawprint", "profile", tables, sizeof tables);
        const QString path = QString::fromUtf8(tables);
        state["active"] = stock.found && stock.enabled && int(stock.value) == 22;
        state["filmActive"] = stock.found && stock.enabled && int(stock.value) != 22;
        state["tables"] = path;
        state["details"] = path.isEmpty() ? QVariantMap() : CameraProfiles::tableDetails(path);
        state["missing"] = state.value("active").toBool() && !QFileInfo::exists(path);
#else
        Q_UNUSED(imgid)
#endif
        emit cameraProfilesRead(imgid, state);
    }
    QVariantMap readLens(int imgid) {
        QVariantMap out;
#ifdef OMARAW_ENGINE
        oma_lens_info li;
        if (oma_engine_lens_info(imgid, &li) != 0 || !li.found) return out;
        out[QStringLiteral("found")] = true;
        out[QStringLiteral("cameraFound")] = li.camera_found != 0; out[QStringLiteral("lensFound")] = li.lens_found != 0;
        out[QStringLiteral("overridden")] = li.overridden != 0;
        out[QStringLiteral("camera")] = QString::fromUtf8(li.camera); out[QStringLiteral("lens")] = QString::fromUtf8(li.lens);
        out[QStringLiteral("exifCamera")] = QString::fromUtf8(li.exif_camera).trimmed(); out[QStringLiteral("exifLens")] = QString::fromUtf8(li.exif_lens).trimmed();
        char body[256] = {0};
        if (oma_engine_camera(imgid, body, sizeof body, nullptr, 0) == 0) out[QStringLiteral("body")] = QString::fromUtf8(body).simplified();
#else
        Q_UNUSED(imgid)
#endif
        return out;
    }
    void lensCandidates(int imgid) {
        QStringList names;
#ifdef OMARAW_ENGINE
        const int n = oma_engine_lens_candidate_count(imgid);
        if (n < 0) emit failed(QString::fromUtf8(oma_engine_error()));
        char name[256];
        for (int i = 0; i < n; ++i) if (oma_engine_lens_candidate(imgid, i, name, sizeof name) == 0) names << QString::fromUtf8(name);
#endif
        emit lensCandidatesRead(imgid, names);
    }
    void setLens(int imgid, const QString &lens) {
#ifdef OMARAW_ENGINE
        if (oma_engine_lens_override(imgid, lens.toUtf8().constData()) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
        emit lensRead(imgid, readLens(imgid));
#else
        Q_UNUSED(imgid) Q_UNUSED(lens)
#endif
    }
    // Lay saved-state rows on a photo that is not the open one (sync / paste
    // onto a selection), then render it small so its thumbnail follows. The
    // reads setParams emits carry that photo's engine id, which the service
    // ignores for anything but the open image.
    void applyTo(const QString &path, int variant, const QVariantList &values, int edge) {
#ifdef OMARAW_ENGINE
        const int id = oma_engine_open_version(path.toLocal8Bit().constData(), variant);
        if (id < 0) { emit applied(path, variant, false, QString::fromUtf8(oma_engine_error()), QImage(), 0); return; }
        const auto isOn = [id](const QString &op) {
            const char *probe = op == QLatin1String("sigmoid") ? "middle_grey_contrast" : op == QLatin1String("filmicrgb") ? "contrast"
                              : op == QLatin1String("basecurve") ? "exposure_stops" : "stock";
            oma_param_info i; return oma_engine_param_get(id, op.toLatin1().constData(), probe, &i) == 0 && i.found && i.enabled;
        };
        QString error;   // a value the engine refused is a failure, not "applied"
        const auto errors = connect(this, &EngineWorker::failed, this, [&error](const QString &m) { if (error.isEmpty()) error = m; }, Qt::DirectConnection);
        const bool prevCapture = capturingErrors; capturingErrors = true;
        const auto restoreCapture = qScopeGuard([this, prevCapture] { capturingErrors = prevCapture; });
        setParams(id, withToneMapperRules(values, isOn, nullptr));
        disconnect(errors);
        float *buf = nullptr; int rw = 0, rh = 0;
        QImage render;
        if (oma_engine_render(id, edge, edge, &buf, &rw, &rh) == 0) {
            QImage img = takeLinear(buf, rw, rh);
            render = ColourPipeline::srgb8(img);
        }
        emit applied(path, variant, error.isEmpty(), error, render, editFlags(id));
#else
        Q_UNUSED(values) Q_UNUSED(edge)
        emit applied(path, variant, false, QStringLiteral("no engine"), QImage(), 0);
#endif
    }
    // A photo's edit for its sidecar: the engine's own history (exact) and
    // the CRS settings it roughly amounts to. Nothing for a photo the
    // engine has never edited: its sidecar keeps whatever it holds.
    void sidecarEdit(const QString &path, bool raw, const QVariantList &curated) {
#ifdef OMARAW_ENGINE
        const int id = oma_engine_known_version(path.toLocal8Bit().constData(), 0);
        if (id < 0 || oma_engine_history_count(id) <= 0) { emit sidecarEditRead(path, false, QByteArray(), QVariantMap(), QString()); return; }
        char *xmp = oma_engine_edit_xmp(id);
        if (!xmp) { emit sidecarEditRead(path, false, QByteArray(), QVariantMap(), QString::fromUtf8(oma_engine_error())); return; }
        const QByteArray packet(xmp);
        oma_engine_free(xmp);
        emit sidecarEditRead(path, true, packet, XmpPreset::cameraRawFrom(curatedValues(id, curated), readCurve(id), raw), QString());
#else
        Q_UNUSED(raw) Q_UNUSED(curated)
        emit sidecarEditRead(path, false, QByteArray(), QVariantMap(), QStringLiteral("no engine"));
#endif
    }
    // A sidecar's exact edit (OmaRAW's, or darktable's) replaces the photo's.
    void applySidecarEdit(const QString &path, int variant, const QString &sidecar, int edge) {
#ifdef OMARAW_ENGINE
        const int id = oma_engine_open_version(path.toLocal8Bit().constData(), variant);
        if (id < 0) { emit applied(path, variant, false, QString::fromUtf8(oma_engine_error()), QImage(), 0); return; }
        if (oma_engine_apply_edit_xmp(id, sidecar.toLocal8Bit().constData()) != 0) {
            emit applied(path, variant, false, QString::fromUtf8(oma_engine_error()), QImage(), 0); return;
        }
        emit exactHistoryReplaced(path, variant);
        float *buf = nullptr; int rw = 0, rh = 0;
        QImage render;
        if (oma_engine_render(id, edge, edge, &buf, &rw, &rh) == 0) render = ColourPipeline::srgb8(takeLinear(buf, rw, rh));
        emit applied(path, variant, true, QString(), render, editFlags(id));
#else
        Q_UNUSED(sidecar) Q_UNUSED(edge)
        emit applied(path, variant, false, QStringLiteral("no engine"), QImage(), 0);
#endif
    }
    // Move one setting of a photo that is not the open one by `delta`,
    // clamped to [lo, hi] (and to the field's own range), then render it
    // small so its thumbnail follows. The Library's quick adjust.
    // `how` (a figureDisplay kind) makes `delta` a step in the control's
    // figures, as Develop shows them, rather than in engine units.
    void nudge(const QString &path, int variant, const QString &op, const QString &field, double delta, double lo, double hi, int edge, const QString &how) {
#ifdef OMARAW_ENGINE
        const int id = oma_engine_open_version(path.toLocal8Bit().constData(), variant);
        if (id < 0) { emit applied(path, variant, false, QString::fromUtf8(oma_engine_error()), QImage(), 0); return; }
        double cur = 0, def = 0;
        bool figures = false;
        if (isWhiteBalance(op, field)) {
            float t = 5003.f, tint = 0.f;
            oma_engine_wb_get(id, &t, &tint);
            cur = field == QLatin1String("temperature") ? t : tint;
        } else if (isTexture(op, field)) {
            float a = 0; int on = 0;
            oma_engine_texture_get(id, &a, &on);
            cur = on ? a : 0;
        } else {
            oma_param_info info;
            if (oma_engine_param_get(id, op.toLatin1().constData(), field.toLatin1().constData(), &info) != 0 || !info.found) {
                emit applied(path, variant, false, QString::fromUtf8(oma_engine_error()), QImage(), 0);
                return;
            }
            cur = info.enabled ? info.value : offStart(op, field, info.def); def = controlReset(op, field, info.def);
            if (!info.enabled) if (const QString other = offSibling(op, field); !other.isEmpty()) setParam(id, op, other, 0);
            if (info.max > info.min) { lo = qMax(lo, double(info.min)); hi = qMin(hi, double(info.max)); }
            figures = !how.isEmpty() && info.max > info.min;
            if (figures) { lo = info.min; hi = info.max; }
        }
        const double next = figures ? fromFigure(how, toFigure(how, cur, lo, def, hi) + delta, lo, def, hi) : qBound(lo, cur + delta, hi);
        QString error;
        const auto errors = connect(this, &EngineWorker::failed, this, [&error](const QString &m) { if (error.isEmpty()) error = m; }, Qt::DirectConnection);
        const bool prevCapture = capturingErrors; capturingErrors = true;
        const auto restoreCapture = qScopeGuard([this, prevCapture] { capturingErrors = prevCapture; });
        if (op == "bloom" && field == "strength" && next <= 0) setEnabled(id, op, false);
        else setParam(id, op, field, next);
        disconnect(errors);
        // Setting a value switches its module on. For a tone mapper that must
        // follow the same rules as Develop: parked under a print stock, and
        // its rival (Tone vs Film tone) taken off, never both at once.
        const auto on = [id](const char *module, const char *probe) {
            oma_param_info i; return oma_engine_param_get(id, module, probe, &i) == 0 && i.found && i.enabled;
        };
        if (op == QLatin1String("sigmoid") || op == QLatin1String("filmicrgb") || op == QLatin1String("basecurve")) {
            if (on("omarawprint", "stock")) setEnabled(id, op, false);
            else if (op == QLatin1String("sigmoid") && on("filmicrgb", "contrast")) setEnabled(id, QStringLiteral("filmicrgb"), false);
            else if (op == QLatin1String("filmicrgb") && on("sigmoid", "middle_grey_contrast")) setEnabled(id, QStringLiteral("sigmoid"), false);
        }
        float *buf = nullptr; int rw = 0, rh = 0;
        QImage render;
        if (oma_engine_render(id, edge, edge, &buf, &rw, &rh) == 0) {
            QImage img = takeLinear(buf, rw, rh);
            render = ColourPipeline::srgb8(img);
        }
        emit applied(path, variant, error.isEmpty(), error, render, editFlags(id));
#else
        Q_UNUSED(op) Q_UNUSED(field) Q_UNUSED(delta) Q_UNUSED(lo) Q_UNUSED(hi) Q_UNUSED(edge) Q_UNUSED(how)
        emit applied(path, variant, false, QStringLiteral("no engine"), QImage(), 0);
#endif
    }
    // Undo groups: the history end where a group of edits starts and ends,
    // read in queue order, however many items the edits between them add.
    void markUndo(int imgid, bool start) {
#ifdef OMARAW_ENGINE
        emit undoMarked(imgid, start, oma_engine_history_end(imgid));
#else
        emit undoMarked(imgid, start, 0);   // always answered: the service counts marks back in
#endif
    }
    void beginEdit(int imgid) {
#ifdef OMARAW_ENGINE
        oma_engine_begin_edit(imgid);
#else
        Q_UNUSED(imgid)
#endif
    }
    void resetHistory(int imgid, bool start) {
#ifdef OMARAW_ENGINE
        if (oma_engine_history_reset(imgid, start ? 1 : 0) < 0) emit failed(QString::fromUtf8(oma_engine_error()));
        else emit historyReset(imgid);
#else
        Q_UNUSED(imgid) Q_UNUSED(start)
#endif
    }
    void truncateHistory(int imgid) {
#ifdef OMARAW_ENGINE
        if (oma_engine_history_truncate(imgid) != 0) emit failed(QString::fromUtf8(oma_engine_error()));
#else
        Q_UNUSED(imgid)
#endif
    }
    void setHistoryEnd(int imgid, int end) {
#ifdef OMARAW_ENGINE
        if (oma_engine_history_set_end(imgid, end) != 0) { emit jumpFailed(imgid); emit failed(QString::fromUtf8(oma_engine_error())); }
#else
        Q_UNUSED(imgid) Q_UNUSED(end)
#endif
    }
    void exportFile(const QString &src, int variant, const QString &stem, const QString &format, int maxW, int maxH, int quality, int bpp, int meta,
                    const QVariantMap &finishing, const QVariantMap &describe, const QVariantMap &colour,
                    const QString &folder, const QVariantMap &options) {
#ifdef OMARAW_ENGINE
        applyExportResolution();
        const int id = oma_engine_open_version(src.toLocal8Bit().constData(), variant);
        if (id < 0) { emit fileExported(src, stem, false, QString::fromUtf8(oma_engine_error()), QString()); return; }
        char out[4096] = {0};
        const QByteArray icc = colour.value(QStringLiteral("icc")).toByteArray();
        const QByteArray description = QJsonDocument(QJsonObject::fromVariantMap(describe)).toJson(QJsonDocument::Compact);
        // Finishing works on the export's float pixels inside the engine,
        // before the writer quantises them: one encode, metadata untouched.
        struct FinishingJob { Finishing::Options options; QColorSpace output; } job;
        job.options = Finishing::Options::fromMap(finishing);
        {
            const int profile = colour.value(QStringLiteral("profile")).toInt();
            job.output = profile == 1 ? QColorSpace(QColorSpace::AdobeRgb)
                       : profile == 2 ? QColorSpace(QColorSpace::Primaries::ProPhotoRgb, QColorSpace::TransferFunction::Linear)
                       : profile == 3 ? QColorSpace::fromIccProfile(icc) : QColorSpace(QColorSpace::SRgb);
        }
        if (job.options.active())
            oma_engine_set_export_hook([](float *rgba, int w, int h, int, void *data) {
                const auto *j = static_cast<const FinishingJob *>(data);
                Finishing::applyFloat(rgba, w, h, j->options, j->output);
            }, &job);
        // A PSD is the engine's own 16-bit TIFF export, written under a spare
        // name and converted by the app; finishing and the profile ride along.
        const bool psd = format == QLatin1String("psd");
        const QString engineStem = psd ? stem + QStringLiteral("-psd-tmp") : stem;   // the engine says the name it really wrote
        const QString engineFormat = psd ? QStringLiteral("tiff") : format;
        int rc = oma_engine_export_described(id, engineStem.toLocal8Bit().constData(), engineFormat.toLatin1().constData(),
                                        maxW, maxH, quality, psd ? 16 : bpp, meta, colour.value(QStringLiteral("profile")).toInt(),
                                        icc.constData(), icc.size(), colour.value(QStringLiteral("intent")).toInt(), description.constData(), out, sizeof out);
        oma_engine_set_export_hook(nullptr, nullptr);
        QString note, psdError;
        if (rc == 0 && psd) {
            const QString tiff = QString::fromLocal8Bit(out);
            QString target = stem + QStringLiteral(".psd");
            for (int n = 1; QFileInfo::exists(target) && n < 1000; ++n) target = stem + QStringLiteral("_%1.psd").arg(n, 2, 10, QLatin1Char('0'));
            const QString err = Psd::fromTiff(tiff, target, bpp, Metadata::describeFromMap(describe).ppi);
            if (err.isEmpty()) qstrncpy(out, target.toLocal8Bit().constData(), sizeof out);
            else { QFile::remove(tiff); rc = -1; psdError = err; }
        }
        if (rc == 0) {
            // Our name on our output; darktable's history namespace only when asked for.
            const bool history = meta < 0 || (meta & OMA_META_HISTORY);
            if (format != "avif" && format != "jpegxl"
                && !Metadata::stampExport(QString::fromLocal8Bit(out), QStringLiteral("OmaRAW ") + QStringLiteral(OMARAW_VERSION), !history, Metadata::describeFromMap(describe), meta))
                note += (note.isEmpty() ? QString() : QStringLiteral("; ")) + tr("Image exported, but metadata could not be written");
        }
        QString copiedOriginal;
        if (rc == 0 && (options.value(QStringLiteral("copyOriginal")).toBool() || options.value(QStringLiteral("copySidecar")).toBool())) {
            // The source beside its export, never over anything that is there.
            auto place = [](const QString &from, const QString &destFolder, const QString &name = QString()) {
                if (!QFile::exists(from)) return QString();
                const QFileInfo fi(name.isEmpty() ? from : name);
                QString to = destFolder + QLatin1Char('/') + fi.fileName();
                for (int n = 2; QFile::exists(to) && n < 1000; ++n) to = destFolder + QLatin1Char('/') + fi.completeBaseName() + QStringLiteral("-%1").arg(n) + (fi.suffix().isEmpty() ? QString() : QLatin1Char('.') + fi.suffix());
                return QFile::copy(from, to) ? to : QString();
            };
            if (options.value(QStringLiteral("copyOriginal")).toBool()) {
                copiedOriginal = place(OfflineStore::instance().resolve(src), folder, src);
                if (copiedOriginal.isEmpty()) note = tr("exported; the original could not be copied");
            }
            if (options.value(QStringLiteral("copySidecar")).toBool()) {
                // Named after the copy beside it, when there is one (it may be "-2").
                if (!copiedOriginal.isEmpty()) { for (const auto &sc : Metadata::sidecarsFollowing(src, copiedOriginal)) if (!QFile::exists(sc.second)) QFile::copy(sc.first, sc.second); }
                else if (const QString sc = Metadata::existingSidecar(src); !sc.isEmpty()) place(sc, folder);
            }
        }
        emit fileExported(src, QString::fromLocal8Bit(out), rc == 0, rc ? (psdError.isEmpty() ? QString::fromUtf8(oma_engine_error()) : psdError) : note, copiedOriginal);
#else
        Q_UNUSED(variant) Q_UNUSED(format) Q_UNUSED(maxW) Q_UNUSED(maxH) Q_UNUSED(quality) Q_UNUSED(bpp) Q_UNUSED(meta) Q_UNUSED(finishing) Q_UNUSED(describe) Q_UNUSED(colour) Q_UNUSED(folder) Q_UNUSED(options)
        emit fileExported(src, stem, false, QStringLiteral("no engine"), QString());
#endif
    }
    void probeFormats() {
        QStringList have;
#ifdef OMARAW_ENGINE
        for (const char *f : {"jpeg", "tiff", "png", "webp", "avif", "jpegxl"})
            if (oma_engine_format_available(f)) have << QString::fromLatin1(f) + QLatin1Char(':') + QString::fromUtf8(oma_engine_format_extension(f));
        // PSD is written by the app from the engine's 16-bit TIFF export.
        if (oma_engine_format_available("tiff")) have << QStringLiteral("psd:psd");
#endif
        emit formats(have);
    }
    void exportJpeg(int imgid, const QString &path, int maxEdge, int quality) {
#ifdef OMARAW_ENGINE
        applyExportResolution();
        // A quick look at the open photo (the CLI's proofs, the self-test):
        // asked for by its path, so it replaces that file rather than
        // leaving "_01" beside it, and it carries no location or edit history.
        char out[4096] = {0};
        oma_engine_set_export_overwrite(1);
        const int rc = oma_engine_export_meta(imgid, path.toLocal8Bit().constData(), "jpeg", maxEdge, maxEdge, quality, 8,
                                              EngineService::metaFlagsFor(true, false, true, false), out, sizeof out);
        oma_engine_set_export_overwrite(0);
        emit exportDone(rc == 0 ? QString::fromLocal8Bit(out) : path, rc == 0, rc ? QString::fromUtf8(oma_engine_error()) : QString());
#else
        Q_UNUSED(imgid) Q_UNUSED(maxEdge) Q_UNUSED(quality)
        emit exportDone(path, false, QStringLiteral("no engine"));
#endif
    }
signals:
    void exposureMeterRead(int imgid, int gen, int serial, bool valid, double exposure, const QString &error);
    void imageMatchReady(int ticket,const QString &action,const QVariantMap &result,const QString &error);
    void cameraProfilesRead(int imgid, const QVariantMap &state);
    void aiSourceReady(int ticket, const QString &path, const QString &error);
    void aiRefinementSourceReady(int ticket, const QString &path, const QString &error);
    void aiRepairSourceReady(int ticket, const QString &path, const QString &error);
    void aiRepairReady(int ticket, const QString &key, const QImage &preview, const QString &error);
    void aiMaskAccepted(int imgid, bool ok, const QString &error);
    void aiCopyPrepared(int ticket, const QString &error);
    void denoiseCopyPrepared(const QString &path, const QString &error);
    void denoisePreviewReady(int ticket, const QImage &before, const QImage &after, const QString &error);
    void undoMarked(int imgid, bool start, int end);
    void retouchPreviewRead(int imgid,int gen,int serial,const QImage &image,const QString &error);
    void toolStateRead(int imgid, const QVariantMap &state);
    void basecurveRead(int imgid, bool enabled);
    void historyRewritten(int imgid, int end);
    void historyReset(int imgid);
    void sidecarEditRead(const QString &path, bool has, const QByteArray &engineXmp, const QVariantMap &cameraRaw, const QString &error);
    void jumpFailed(int imgid);
    void jumpRead(int imgid, int target);
    void rawClippingRead(int imgid, int gen, int serial, const QImage &image, const QString &status);
    void geometryFinished(int imgid, int gen, int operation, bool ok, const QString &error);
    void offlineStep(const QString &path, int index, int total, double part);
    void offlineDone(int done, int failed, bool cancelled, const QString &error);
    void detailRendered(int ticket, const QString &key, const QImage &image, const QString &error);
    void inited(bool ok, const QString &versionOrError);
    void opened(const QString &path, int variant, int imgid, const QString &error);
    void duplicated(const QString &path, int variant, int newVariant, const QString &error);
    void removed(const QString &path, int variant, const QString &error);
    void swapped(const QString &path, int a, int b, const QString &error);
    void relinked(const QString &oldDir, const QString &newDir, const QString &error);
    void moved(const QString &oldPath, const QString &newPath, const QString &error);
    // `image` is float linear (proofed when proofing); `linear` is unproofed;
    // `plain` is standard sRGB for analysis/cache.
    void rendered(int imgid, int gen, const QImage &image, const QImage &linear, const QImage &plain,
                  const QImage &encoded, const QImage &measured, int fullWidth, int fullHeight, int ms, int flags);
    void proofFailed(const QString &error);
    void paramsRead(int imgid, const QVariantList &params, const QVariantList &history, int historyEnd);
    void localsRead(int imgid, const QVariantList &locals);
    void spotsRead(int imgid, const QVariantList &spots);
    void spotAdded(int imgid, int index);
    void curveRead(int imgid, const QVariantMap &curve);
    void zonesRead(int imgid, const QVariantMap &zones);
    void parametricRead(int imgid, const QVariantMap &parametric);
    void cropRead(int imgid, const QVariantMap &crop);
    void originalRendered(int imgid, int serial, const QImage &image, const QImage &encoded, int width, int height);
    void snapshotRendered(int imgid, int ticket, int id, int comparisonImage, const QImage &image, int width, int height, const QString &error);
    void maskCoverageRendered(int imgid, int priority, int serial, const QImage &image);
    void localAdded(int imgid, int priority);
    void shapeAdded(int imgid, int priority, int index);
    // Errors report diagnostics; only preview completion signals consume
    // the service's pending count. Edits may emit several errors per job.
    void failed(const QString &error);
    void notice(const QString &message);
    void dropped(); // a superseded or failed scheduled preview completed
    void renderFailed(int imgid, int gen); // a failed main preview, not a superseded request
    void exportDone(const QString &path, bool ok, const QString &error);
    void fileExported(const QString &src, const QString &out, bool ok, const QString &error, const QString &copiedOriginal);
    void formats(const QStringList &have);
    void applied(const QString &path, int variant, bool ok, const QString &error, const QImage &render, int flags);
    void exactHistoryReplaced(const QString &path, int variant);
    void lensRead(int imgid, const QVariantMap &lens);
    void inputHistogramRead(int imgid, const QString &op, int serial, const QVariantList &bins);
    void lensCandidatesRead(int imgid, const QStringList &names);
};

