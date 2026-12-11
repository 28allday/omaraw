#include "hdrmerge.h"
#include "metadata.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QSaveFile>
#include <QTemporaryFile>
#include <QVector>

#include <libraw/libraw.h>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace HdrMerge {
namespace {

constexpr uint64_t kMaxPixels = 110000000ULL;

struct Frame {
    QString path;
    int width = 0;
    int height = 0;
    int orientation = 1;
    bool isRaw = false;
    QString make, model;
    std::array<double, 9> xyzToCamera = {
        3.2404542, -1.5371385, -0.4985314,
        -0.9692660, 1.8760108,  0.0415560,
        0.0556434, -0.2040259,  1.0572252
    };
    std::array<double, 3> asShotNeutral = {1.0, 1.0, 1.0};
    double exposureGain = 0.0; // higher = brighter/longer exposure; 0 = unknown
    std::vector<float> rgb;    // width * height * 3 linear float32 in [0, 1+]
};

int flipToOrientation(int flip) {
    switch (flip) {
    case 0: return 1;
    case 1: return 2;
    case 2: return 4;
    case 3: return 3;
    case 4: return 5;
    case 5: return 8;
    case 6: return 6;
    case 7: return 7;
    default: return 1;
    }
}

bool validMatrix3x3(const std::array<double, 9> &m) {
    double sumAbs = 0.0;
    for (double v : m) {
        if (!std::isfinite(v)) return false;
        sumAbs += std::abs(v);
    }
    if (sumAbs < 1e-6) return false;
    const double det = m[0] * (m[4] * m[8] - m[5] * m[7])
                     - m[1] * (m[3] * m[8] - m[5] * m[6])
                     + m[2] * (m[3] * m[7] - m[4] * m[6]);
    return std::isfinite(det) && std::abs(det) > 1e-8;
}

bool decodeRawFrame(const QString &path, Frame &out, QString *error) {
    LibRaw raw;
    const QByteArray encoded = QFile::encodeName(path);
    if (raw.open_file(encoded.constData()) != LIBRAW_SUCCESS) return false;
    if (raw.unpack() != LIBRAW_SUCCESS) {
        if (error) *error = QObject::tr("Could not unpack RAW file %1.").arg(QFileInfo(path).fileName());
        return false;
    }
    auto &p = raw.imgdata.params;
    p.output_bps = 16;
    p.gamm[0] = 1.0;
    p.gamm[1] = 1.0;
    p.no_auto_bright = 1;
    p.no_auto_scale = 0;
    p.use_camera_wb = 0;
    p.use_auto_wb = 0;
    p.user_mul[0] = p.user_mul[1] = p.user_mul[2] = p.user_mul[3] = 1.0f;
    p.output_color = 0; // raw camera space
    p.user_flip = 0;
    p.user_qual = 3; // AHD

    if (raw.dcraw_process() != LIBRAW_SUCCESS) {
        if (error) *error = QObject::tr("Could not demosaic %1.").arg(QFileInfo(path).fileName());
        return false;
    }
    int errCode = 0;
    libraw_processed_image_t *img = raw.dcraw_make_mem_image(&errCode);
    if (!img || img->type != LIBRAW_IMAGE_BITMAP || img->colors != 3 || img->bits != 16) {
        if (img) LibRaw::dcraw_clear_mem(img);
        if (error) *error = QObject::tr("Unsupported RAW bitmap layout in %1.").arg(QFileInfo(path).fileName());
        return false;
    }
    const int w = img->width, h = img->height;
    if (w <= 0 || h <= 0 || uint64_t(w) * uint64_t(h) > kMaxPixels) {
        LibRaw::dcraw_clear_mem(img);
        if (error) *error = QObject::tr("Image dimensions exceed HDR Merge limit.");
        return false;
    }
    out.width = w;
    out.height = h;
    out.isRaw = true;
    out.orientation = flipToOrientation(raw.imgdata.sizes.flip);
    out.make = QString::fromLatin1(raw.imgdata.idata.make).trimmed();
    out.model = QString::fromLatin1(raw.imgdata.idata.model).trimmed();

    std::array<double, 9> mat{};
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            mat[r * 3 + c] = double(raw.imgdata.color.cam_xyz[r][c]);
    if (validMatrix3x3(mat)) {
        out.xyzToCamera = mat;
    } else {
        std::array<double, 9> cm{};
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                cm[r * 3 + c] = double(raw.imgdata.color.cmatrix[r][c]);
        if (validMatrix3x3(cm)) out.xyzToCamera = cm;
    }

    const double wb0 = raw.imgdata.color.cam_mul[0];
    const double wb1 = raw.imgdata.color.cam_mul[1];
    const double wb2 = raw.imgdata.color.cam_mul[2];
    if (std::isfinite(wb0) && std::isfinite(wb1) && std::isfinite(wb2) && wb0 > 0 && wb1 > 0 && wb2 > 0) {
        out.asShotNeutral = {wb1 / wb0, 1.0, wb1 / wb2};
    }

    const double shutter = raw.imgdata.other.shutter;
    const double aperture = raw.imgdata.other.aperture;
    const double iso = raw.imgdata.other.iso_speed;
    if (std::isfinite(shutter) && shutter > 0 && std::isfinite(aperture) && aperture > 0 && std::isfinite(iso) && iso > 0) {
        // Higher gain = brighter capture (longer shutter, wider aperture, higher ISO)
        out.exposureGain = (shutter * (iso / 100.0)) / (aperture * aperture);
    }

    out.rgb.resize(size_t(w) * size_t(h) * 3);
    const auto *src = reinterpret_cast<const uint16_t *>(img->data);
    constexpr float inv65535 = 1.0f / 65535.0f;
    for (size_t i = 0; i < out.rgb.size(); ++i) out.rgb[i] = float(src[i]) * inv65535;
    LibRaw::dcraw_clear_mem(img);
    return true;
}

bool decodeImageFrame(const QString &path, Frame &out, QString *error) {
    QImage img(path);
    if (img.isNull()) {
        if (error) *error = QObject::tr("Could not read %1.").arg(QFileInfo(path).fileName());
        return false;
    }
    if (uint64_t(img.width()) * uint64_t(img.height()) > kMaxPixels) {
        if (error) *error = QObject::tr("Image dimensions exceed HDR Merge limit.");
        return false;
    }
    QImage rgb16 = img.convertToFormat(QImage::Format_RGBX64);
    out.width = rgb16.width();
    out.height = rgb16.height();
    out.isRaw = false;
    out.orientation = 1;
    out.rgb.resize(size_t(out.width) * size_t(out.height) * 3);
    for (int y = 0; y < out.height; ++y) {
        const auto *row = reinterpret_cast<const uint16_t *>(rgb16.constScanLine(y));
        float *dst = out.rgb.data() + size_t(y) * size_t(out.width) * 3;
        for (int x = 0; x < out.width; ++x) {
            for (int c = 0; c < 3; ++c) {
                const float s = float(row[x * 4 + c]) / 65535.0f;
                dst[x * 3 + c] = (s <= 0.04045f) ? (s / 12.92f) : std::pow((s + 0.055f) / 1.055f, 2.4f);
            }
        }
    }
    AssetRecord rec;
    if (Metadata::read(path, rec)) {
        out.make = rec.make;
        out.model = rec.model;
        if (rec.shutter > 0 && rec.aperture > 0 && rec.iso > 0)
            out.exposureGain = (rec.shutter * (double(rec.iso) / 100.0)) / (rec.aperture * rec.aperture);
    }
    return true;
}

double estimateRelativeGain(const Frame &ref, const Frame &cur) {
    std::vector<float> ratios;
    ratios.reserve(16384);
    const size_t total = size_t(ref.width) * size_t(ref.height);
    const size_t stride = std::max<size_t>(1, total / 16384);
    for (size_t i = 0; i < total; i += stride) {
        const float rG = ref.rgb[i * 3 + 1];
        const float cG = cur.rgb[i * 3 + 1];
        if (rG > 0.04f && rG < 0.80f && cG > 0.04f && cG < 0.80f) {
            ratios.push_back(cG / rG);
        }
    }
    if (ratios.size() < 32) return 1.0;
    std::nth_element(ratios.begin(), ratios.begin() + ratios.size() / 2, ratios.end());
    const double median = double(ratios[ratios.size() / 2]);
    return std::isfinite(median) && median > 1e-4 && median < 1e4 ? median : 1.0;
}

cv::Mat logLumaDownsampled(const Frame &f, int maxEdge, double &scaleOut) {
    const int longEdge = std::max(f.width, f.height);
    scaleOut = longEdge > maxEdge ? double(maxEdge) / double(longEdge) : 1.0;
    const int sw = std::max(16, int(std::round(f.width * scaleOut)));
    const int sh = std::max(16, int(std::round(f.height * scaleOut)));
    cv::Mat green(f.height, f.width, CV_32FC1);
    for (int y = 0; y < f.height; ++y) {
        const float *src = f.rgb.data() + size_t(y) * size_t(f.width) * 3;
        float *dst = green.ptr<float>(y);
        for (int x = 0; x < f.width; ++x)
            dst[x] = 0.2126f * src[x * 3] + 0.7152f * src[x * 3 + 1] + 0.0722f * src[x * 3 + 2];
    }
    cv::Mat small;
    cv::resize(green, small, cv::Size(sw, sh), 0, 0, cv::INTER_AREA);
    cv::Mat out(sh, sw, CV_64FC1);
    for (int y = 0; y < sh; ++y) {
        const float *s = small.ptr<float>(y);
        double *d = out.ptr<double>(y);
        for (int x = 0; x < sw; ++x) d[x] = std::log(1.0 + 255.0 * std::max(0.0, double(s[x])));
    }
    return out;
}

void alignFrameToReference(const cv::Mat &refLog, const cv::Mat &hann, double scale, Frame &cur) {
    double curScale = 1.0;
    cv::Mat curLog = logLumaDownsampled(cur, 512, curScale);
    if (curLog.size() != refLog.size()) return;
    double response = 0.0;
    const cv::Point2d shift = cv::phaseCorrelate(curLog, refLog, hann, &response);
    if (!std::isfinite(shift.x) || !std::isfinite(shift.y) || response < 0.05) return;
    const double dx = shift.x / scale;
    const double dy = shift.y / scale;
    const double maxShift = 0.05 * double(std::max(cur.width, cur.height));
    if (std::hypot(dx, dy) < 0.5 || std::abs(dx) > maxShift || std::abs(dy) > maxShift) return;
    cv::Mat srcMat(cur.height, cur.width, CV_32FC3, cur.rgb.data());
    cv::Mat dstMat(cur.height, cur.width, CV_32FC3);
    double warpData[6] = {1.0, 0.0, dx, 0.0, 1.0, dy};
    cv::Mat warp(2, 3, CV_64F, warpData);
    cv::warpAffine(srcMat, dstMat, warp, srcMat.size(), cv::INTER_LINEAR, cv::BORDER_REPLICATE);
    std::memcpy(cur.rgb.data(), dstMat.data, cur.rgb.size() * sizeof(float));
}

// Self-contained float32 Linear DNG (TIFF LE + DNG 1.4 IFD) writer matching
// OmaRAW's linear DNG tag set (Photometric=34892, 3xfloat32 contig).
bool writeLinearDng(const QString &path,
                    int width,
                    int height,
                    int orientation,
                    const QString &make,
                    const QString &model,
                    const QString &originalFilename,
                    const std::array<double, 9> &xyzToCamera,
                    const std::array<double, 3> &asShotNeutral,
                    const std::vector<float> &rgb,
                    QString *error) {
    struct Tag {
        uint16_t code;
        uint16_t type; // 1=BYTE, 2=ASCII, 3=SHORT, 4=LONG, 5=RATIONAL, 10=SRATIONAL
        uint32_t count;
        QByteArray data;
    };
    auto appendU16 = [](QByteArray &b, uint16_t v) { char c[2] = {char(v & 0xff), char((v >> 8) & 0xff)}; b.append(c, 2); };
    auto appendU32 = [](QByteArray &b, uint32_t v) { char c[4] = {char(v & 0xff), char((v >> 8) & 0xff), char((v >> 16) & 0xff), char((v >> 24) & 0xff)}; b.append(c, 4); };
    auto appendI32 = [](QByteArray &b, int32_t v) { uint32_t u = uint32_t(v); char c[4] = {char(u & 0xff), char((u >> 8) & 0xff), char((u >> 16) & 0xff), char((u >> 24) & 0xff)}; b.append(c, 4); };

    auto u16Tag = [&](uint16_t code, std::initializer_list<uint16_t> vals) {
        QByteArray d; for (uint16_t v : vals) appendU16(d, v);
        return Tag{code, 3, uint32_t(vals.size()), d};
    };
    auto u32Tag = [&](uint16_t code, std::initializer_list<uint32_t> vals) {
        QByteArray d; for (uint32_t v : vals) appendU32(d, v);
        return Tag{code, 4, uint32_t(vals.size()), d};
    };
    auto byteTag = [&](uint16_t code, const QByteArray &bytes) {
        return Tag{code, 1, uint32_t(bytes.size()), bytes};
    };
    auto asciiTag = [&](uint16_t code, const QString &text) {
        QByteArray b = text.toLatin1();
        b.append('\0');
        return Tag{code, 2, uint32_t(b.size()), b};
    };
    auto ratTag = [&](uint16_t code, const std::vector<double> &vals, bool isSigned) {
        QByteArray d;
        for (double v : vals) {
            constexpr int32_t den = 1000000;
            const int32_t num = int32_t(std::llround(v * double(den)));
            if (isSigned) { appendI32(d, num); appendI32(d, den); }
            else { appendU32(d, uint32_t(std::max<int32_t>(0, num))); appendU32(d, uint32_t(den)); }
        }
        return Tag{code, uint16_t(isSigned ? 10 : 5), uint32_t(vals.size()), d};
    };

    const uint32_t rowsPerStrip = 64;
    const uint32_t stripCount = uint32_t((height + int(rowsPerStrip) - 1) / int(rowsPerStrip));
    const uint64_t rowBytes = uint64_t(width) * 3ULL * sizeof(float);
    const uint64_t totalPixelBytes = rowBytes * uint64_t(height);
    if (totalPixelBytes > 0xE0000000ULL) {
        if (error) *error = QObject::tr("Merged HDR image exceeds 32-bit DNG size limit.");
        return false;
    }

    QByteArray stripByteCountsData;
    for (uint32_t s = 0; s < stripCount; ++s) {
        const uint32_t r0 = s * rowsPerStrip;
        const uint32_t rows = std::min<uint32_t>(rowsPerStrip, uint32_t(height) - r0);
        appendU32(stripByteCountsData, uint32_t(uint64_t(rows) * rowBytes));
    }

    const QString uniqueModel = (make + " " + model).trimmed().isEmpty()
        ? QStringLiteral("OmaRAW HDR linear")
        : (make + " " + model).trimmed();
    QByteArray origName = originalFilename.toUtf8();
    origName.append('\0');

    std::vector<Tag> tags;
    tags.push_back(u32Tag(254, {0})); // NewSubfileType = full-res
    tags.push_back(u32Tag(256, {uint32_t(width)}));
    tags.push_back(u32Tag(257, {uint32_t(height)}));
    tags.push_back(u16Tag(258, {32, 32, 32})); // BitsPerSample
    tags.push_back(u16Tag(259, {1}));          // Compression = None
    tags.push_back(u16Tag(262, {34892}));      // PhotometricInterpretation = LinearRaw
    tags.push_back(asciiTag(271, make.isEmpty() ? QStringLiteral("OmaRAW") : make));
    tags.push_back(asciiTag(272, model.isEmpty() ? QStringLiteral("HDR Merge") : model));
    tags.push_back(Tag{273, 4, stripCount, QByteArray(int(stripCount * 4), '\0')}); // StripOffsets (patched below)
    tags.push_back(u16Tag(274, {uint16_t(std::clamp(orientation, 1, 8))}));
    tags.push_back(u16Tag(277, {3}));          // SamplesPerPixel
    tags.push_back(u32Tag(278, {rowsPerStrip}));
    tags.push_back(Tag{279, 4, stripCount, stripByteCountsData});
    tags.push_back(u16Tag(284, {1}));          // PlanarConfiguration = Chunky
    tags.push_back(asciiTag(305, QStringLiteral("OmaRAW HDR Merge (float32)")));
    tags.push_back(u16Tag(339, {3, 3, 3}));    // SampleFormat = IEEEFP
    tags.push_back(byteTag(50706, QByteArray("\x01\x04\x00\x00", 4))); // DNGVersion 1.4.0.0
    tags.push_back(byteTag(50707, QByteArray("\x01\x04\x00\x00", 4))); // DNGBackwardVersion
    tags.push_back(asciiTag(50708, uniqueModel));
    tags.push_back(ratTag(50714, {0.0}, false));       // BlackLevel
    tags.push_back(u32Tag(50717, {1}));                // WhiteLevel
    tags.push_back(ratTag(50718, {1.0, 1.0}, false));  // DefaultScale
    tags.push_back(u32Tag(50719, {0, 0}));             // DefaultCropOrigin
    tags.push_back(u32Tag(50720, {uint32_t(width), uint32_t(height)})); // DefaultCropSize
    tags.push_back(ratTag(50721, std::vector<double>(xyzToCamera.begin(), xyzToCamera.end()), true)); // ColorMatrix1
    tags.push_back(ratTag(50728, std::vector<double>(asShotNeutral.begin(), asShotNeutral.end()), false)); // AsShotNeutral
    tags.push_back(u16Tag(50778, {21}));               // CalibrationIlluminant1 = D65
    tags.push_back(byteTag(50827, origName));          // OriginalRawFileName

    std::sort(tags.begin(), tags.end(), [](const Tag &a, const Tag &b) { return a.code < b.code; });

    // Layout: [8-byte header] [IFD: 2 + N*12 + 4] [out-of-line tag values] [pixel data]
    const uint32_t ifdOffset = 8;
    const uint32_t ifdSize = 2 + uint32_t(tags.size()) * 12 + 4;
    uint32_t dataCursor = ifdOffset + ifdSize;
    std::vector<uint32_t> valueOffsets(tags.size(), 0);
    int stripOffsetsIdx = -1;
    for (size_t i = 0; i < tags.size(); ++i) {
        if (tags[i].code == 273) stripOffsetsIdx = int(i);
        if (tags[i].data.size() > 4) {
            if (dataCursor & 1u) ++dataCursor;
            valueOffsets[i] = dataCursor;
            dataCursor += uint32_t(tags[i].data.size());
        }
    }
    while (dataCursor & 3u) ++dataCursor;
    const uint32_t pixelStart = dataCursor;

    // Populate StripOffsets
    if (stripOffsetsIdx >= 0) {
        QByteArray offsets;
        uint32_t cur = pixelStart;
        for (uint32_t s = 0; s < stripCount; ++s) {
            appendU32(offsets, cur);
            const uint32_t r0 = s * rowsPerStrip;
            const uint32_t rows = std::min<uint32_t>(rowsPerStrip, uint32_t(height) - r0);
            cur += uint32_t(uint64_t(rows) * rowBytes);
        }
        tags[size_t(stripOffsetsIdx)].data = offsets;
    }

    QByteArray headerAndIfd;
    headerAndIfd.reserve(int(pixelStart));
    headerAndIfd.append("II", 2);
    appendU16(headerAndIfd, 42);
    appendU32(headerAndIfd, ifdOffset);
    appendU16(headerAndIfd, uint16_t(tags.size()));
    for (size_t i = 0; i < tags.size(); ++i) {
        const auto &t = tags[i];
        appendU16(headerAndIfd, t.code);
        appendU16(headerAndIfd, t.type);
        appendU32(headerAndIfd, t.count);
        if (t.data.size() <= 4) {
            headerAndIfd.append(t.data);
            for (int pad = t.data.size(); pad < 4; ++pad) headerAndIfd.append('\0');
        } else {
            appendU32(headerAndIfd, valueOffsets[i]);
        }
    }
    appendU32(headerAndIfd, 0); // next IFD offset = 0
    for (size_t i = 0; i < tags.size(); ++i) {
        if (tags[i].data.size() > 4) {
            while (uint32_t(headerAndIfd.size()) < valueOffsets[i]) headerAndIfd.append('\0');
            headerAndIfd.append(tags[i].data);
        }
    }
    while (uint32_t(headerAndIfd.size()) < pixelStart) headerAndIfd.append('\0');

    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        if (error) *error = QObject::tr("Cannot create HDR DNG at %1.").arg(path);
        return false;
    }
    if (file.write(headerAndIfd) != headerAndIfd.size()) {
        if (error) *error = QObject::tr("Could not write HDR DNG header.");
        return false;
    }
    const char *rawPixels = reinterpret_cast<const char *>(rgb.data());
    uint64_t written = 0;
    while (written < totalPixelBytes) {
        const qint64 chunk = qint64(std::min<uint64_t>(4ULL * 1024 * 1024, totalPixelBytes - written));
        if (file.write(rawPixels + written, chunk) != chunk) {
            if (error) *error = QObject::tr("Could not write HDR DNG pixel data. Check disk space.");
            return false;
        }
        written += uint64_t(chunk);
    }
    if (!file.commit()) {
        if (error) *error = QObject::tr("Could not commit HDR DNG to disk.");
        return false;
    }
    return true;
}

} // namespace

QString nextOutputPath(const QString &referencePath) {
    const QFileInfo info(referencePath);
    const QString stem = info.absolutePath() + QLatin1Char('/') + info.completeBaseName() + QStringLiteral("-hdr");
    for (int n = 0; n < 10000; ++n) {
        const QString candidate = stem + (n ? QStringLiteral("-%1").arg(n) : QString()) + QStringLiteral(".dng");
        bool used = QFileInfo::exists(candidate) || QFileInfo(candidate).isSymLink();
        for (const QString &sc : Metadata::sidecarNames(candidate))
            used = used || QFileInfo::exists(sc) || QFileInfo(sc).isSymLink();
        if (!used) return candidate;
    }
    return {};
}

Result merge(const QStringList &paths,
             const QString &destinationPath,
             const Options &options,
             const std::atomic_bool *cancel,
             const std::function<void(double, const QString &)> &progress) {
    Result res;
    const auto isCancelled = [&] { return cancel && cancel->load(); };
    const auto report = [&](double p, const QString &msg) { if (progress) progress(p, msg); };

    if (paths.size() < 2 || paths.size() > 9) {
        res.error = QObject::tr("HDR Merge requires between 2 and 9 bracketed photos.");
        return res;
    }
    if (destinationPath.isEmpty() || QFileInfo::exists(destinationPath) || QFileInfo(destinationPath).isSymLink()) {
        res.error = QObject::tr("Destination HDR DNG already exists or is invalid.");
        return res;
    }

    std::vector<Frame> frames;
    frames.reserve(size_t(paths.size()));
    for (int i = 0; i < paths.size(); ++i) {
        if (isCancelled()) { res.error = QObject::tr("HDR Merge cancelled."); return res; }
        const QString &p = paths[i];
        if (!QFileInfo(p).isFile()) {
            res.error = QObject::tr("Source photo is offline: %1").arg(QFileInfo(p).fileName());
            return res;
        }
        report(0.05 + 0.45 * (double(i) / double(paths.size())),
               QObject::tr("Decoding frame %1 of %2…").arg(i + 1).arg(paths.size()));
        Frame f;
        f.path = p;
        QString decodeErr;
        bool ok = false;
        if (Metadata::isRawExtension(QFileInfo(p).suffix().toLower()))
            ok = decodeRawFrame(p, f, &decodeErr);
        if (!ok) ok = decodeImageFrame(p, f, &decodeErr);
        if (!ok) {
            res.error = decodeErr.isEmpty() ? QObject::tr("Could not decode %1.").arg(QFileInfo(p).fileName()) : decodeErr;
            return res;
        }
        if (!frames.empty() && (f.width != frames.front().width || f.height != frames.front().height)) {
            res.error = QObject::tr("All bracketed frames must have the same dimensions.");
            return res;
        }
        frames.push_back(std::move(f));
    }

    if (isCancelled()) { res.error = QObject::tr("HDR Merge cancelled."); return res; }

    // Ensure every frame has a usable relative exposure gain.
    bool allHaveExifGain = true;
    double minG = 1e30, maxG = 0.0;
    for (const auto &f : frames) {
        if (f.exposureGain <= 0.0) { allHaveExifGain = false; break; }
        minG = std::min(minG, f.exposureGain);
        maxG = std::max(maxG, f.exposureGain);
    }
    if (!allHaveExifGain || (maxG / std::max(1e-12, minG) < 1.05)) {
        // Estimate relative exposure directly from midtone ratios.
        frames[0].exposureGain = 1.0;
        for (size_t i = 1; i < frames.size(); ++i)
            frames[i].exposureGain = estimateRelativeGain(frames[0], frames[i]);
    }

    // Sort darkest (lowest gain) to brightest (highest gain).
    std::sort(frames.begin(), frames.end(), [](const Frame &a, const Frame &b) {
        return a.exposureGain < b.exposureGain;
    });

    const size_t refIdx = frames.size() / 2;
    const double refGain = frames[refIdx].exposureGain;
    std::vector<float> relGains(frames.size());
    for (size_t i = 0; i < frames.size(); ++i)
        relGains[i] = float(frames[i].exposureGain / std::max(1e-12, refGain));

    if (options.align) {
        report(0.55, QObject::tr("Aligning bracketed frames…"));
        double refScale = 1.0;
        cv::Mat refLog = logLumaDownsampled(frames[refIdx], 512, refScale);
        cv::Mat hann;
        cv::createHanningWindow(hann, refLog.size(), CV_64F);
        for (size_t i = 0; i < frames.size(); ++i) {
            if (isCancelled()) { res.error = QObject::tr("HDR Merge cancelled."); return res; }
            if (i == refIdx) continue;
            alignFrameToReference(refLog, hann, refScale, frames[i]);
        }
    }

    report(0.70, QObject::tr("Merging high dynamic range…"));
    const int w = frames[refIdx].width, h = frames[refIdx].height;
    const size_t nPix = size_t(w) * size_t(h);
    std::vector<float> merged(nPix * 3, 0.0f);
    const size_t nFrames = frames.size();
    constexpr float kPi = 3.14159265358979323846f;

    for (size_t p = 0; p < nPix; ++p) {
        if ((p & 65535u) == 0 && isCancelled()) { res.error = QObject::tr("HDR Merge cancelled."); return res; }
        const size_t base = p * 3;
        for (int c = 0; c < 3; ++c) {
            double num = 0.0, den = 0.0;
            bool allClipped = true;
            bool allDark = true;
            for (size_t i = 0; i < nFrames; ++i) {
                const float v = frames[i].rgb[base + size_t(c)];
                if (v < 0.92f) allClipped = false;
                if (v > 0.02f) allDark = false;
                if (v >= 0.96f || v <= 0.004f) continue;
                const float t = std::clamp((v - 0.004f) / 0.956f, 0.0f, 1.0f);
                const float s = std::sin(kPi * t);
                // Prefer longer-exposed non-clipped frames for higher SNR in shadows.
                const double weight = double(s * s) * double(relGains[i]) + 1e-5;
                num += weight * (double(v) / double(relGains[i]));
                den += weight;
            }
            float val = 0.0f;
            if (den > 1e-9) {
                val = float(num / den);
            } else if (allClipped) {
                // Darkest frame (index 0) preserves highlight headroom.
                val = frames.front().rgb[base + size_t(c)] / relGains.front();
            } else if (allDark) {
                // Brightest frame (last) preserves cleanest deep shadows.
                val = frames.back().rgb[base + size_t(c)] / relGains.back();
            } else {
                val = frames[refIdx].rgb[base + size_t(c)];
            }
            merged[base + size_t(c)] = std::isfinite(val) ? std::max(0.0f, val) : 0.0f;
        }
    }

    report(0.88, QObject::tr("Writing 32-bit Linear DNG…"));
    const Frame &ref = frames[refIdx];
    QTemporaryFile tempDng(QFileInfo(destinationPath).absolutePath() + QStringLiteral("/.omaraw-hdr-XXXXXX.dng"));
    if (!tempDng.open()) {
        res.error = QObject::tr("Cannot create temporary HDR file in the destination folder.");
        return res;
    }
    const QString tempPath = tempDng.fileName();
    tempDng.close();

    QString writeErr;
    if (!writeLinearDng(tempPath, w, h, ref.orientation, ref.make, ref.model,
                        QFileInfo(ref.path).fileName(), ref.xyzToCamera, ref.asShotNeutral,
                        merged, &writeErr)) {
        res.error = writeErr;
        return res;
    }

    // Copy EXIF/XMP/IPTC metadata from middle exposure when available.
    QString metaErr;
    Metadata::copyDenoiseMetadata(ref.path, tempPath, &metaErr);

    if (QFileInfo::exists(destinationPath) || QFileInfo(destinationPath).isSymLink()) {
        res.error = QObject::tr("Destination HDR DNG appeared while merging.");
        return res;
    }
    if (!QFile::rename(tempPath, destinationPath)) {
        res.error = QObject::tr("Could not publish HDR DNG to %1.").arg(destinationPath);
        return res;
    }
    tempDng.setAutoRemove(false);

    res.ok = true;
    res.outputPath = destinationPath;
    res.referencePath = ref.path;
    res.width = w;
    res.height = h;
    res.framesUsed = int(nFrames);
    res.dynamicRangeStops = std::log2(std::max(1.0, double(relGains.back()) / std::max(1e-6, double(relGains.front()))));
    report(1.0, QObject::tr("HDR Merge complete."));
    return res;
}

} // namespace HdrMerge
