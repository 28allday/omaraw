#pragma once
#include <functional>
#include <limits>
#include "engineservice.h"
#include "colourrange.h"
#include "exposuremeter.h"
#include "presetstate.h"
#include "resourcebudget.h"
#include "aiservice.h"
#include "denoiseservice.h"
#include "imagematch.h"
#include "imagematchservice.h"
#include "xmppreset.h"
#include "labcolour.h"
#include "cameraprofiles.h"
#include "camerastyles.h"
#include "developtools.h"
#include "developscopes.h"
#include "falsecolour.h"
#include "toneregions.h"
#include <QScopeGuard>
#include <QSettings>
#include "maskpreview.h"
#include "backend.h"
#include "metadata.h"
#include "finishing.h"
#include "proof.h"
#include "colourpipeline.h"
#include "exportstate.h"
#include "offlinestore.h"
#include <QColorSpace>

#include <QElapsedTimer>
#include <algorithm>
#include <cmath>
#include <array>
#include <QDir>
#include <QFile>
#include <QHash>
#include <QFileInfo>
#include <QMetaObject>
#include <QUrl>
#include <QRegularExpression>
#include <QDebug>
#include <QTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QImageReader>
#include <QCryptographicHash>
#include <QSaveFile>
#include <QTemporaryDir>

#ifdef OMARAW_ENGINE
#include "engine/bridge.h"
#include "psdwriter.h"
#endif


// ── worker (lives on m_thread) ──────────────────────────────────────────
namespace {
// The local's adjustment stack beyond the anchor's own exposure and
// black: each row is a UI key and the module field it drives. A member
// instance is made by the bridge the first time its field is set, on
// the same mask as the anchor.
struct StackField { const char *key; const char *op; const char *field; };
const StackField *stackFields(int *count) {
    static const StackField fields[] = {
        { "contrast",   "colorbalancergb", "contrast" },
        { "highlights", "colorbalancergb", "highlights_Y" },
        { "shadows",    "colorbalancergb", "shadows_Y" },
        { "saturation", "colorbalancergb", "saturation_global" },
        { "vibrance",   "colorbalancergb", "vibrance" },
        { "hue",        "colorbalancergb", "hue_angle" },
        { "lightness",  "colorbalancergb", "brilliance_global" },
        { "warmth",     "colorbalancergb", "omaraw_warmth" },
        { "tint",       "colorbalancergb", "omaraw_tint" },
        { "clarity",    "bilat",           "detail" },
        { "sharpness",  "sharpen",         "amount" },
        { "moire",      "lowpass",         "radius" },
    };
    *count = int(sizeof fields / sizeof fields[0]);
    return fields;
}
const StackField *stackField(const QString &key) {
    int n = 0; const StackField *f = stackFields(&n);
    for (int i = 0; i < n; ++i) if (key == QLatin1String(f[i].key)) return &f[i];
    return nullptr;
}
}

#ifdef OMARAW_ENGINE
static QImage takeLinear(float *pixels, int w, int h) {
    QImage image(reinterpret_cast<uchar *>(pixels), w, h, w * 4 * int(sizeof(float)),
                 QImage::Format_RGBA32FPx4, [](void *p) { oma_engine_free(p); }, pixels);
    image.setColorSpace(QColorSpace::SRgbLinear);
    return image;
}

class PreviewRequest {
public:
    PreviewRequest(const std::atomic<int> *generation, int ticket) : m_generation(generation), m_ticket(ticket) {
        oma_engine_preview_begin([](void *request) { return int(static_cast<PreviewRequest *>(request)->cancelled()); }, this);
    }
    ~PreviewRequest() { oma_engine_preview_end(); }
    bool cancelled() const { return m_generation && m_generation->load() != m_ticket; }
    PreviewRequest(const PreviewRequest &) = delete;
    PreviewRequest &operator=(const PreviewRequest &) = delete;
private:
    const std::atomic<int> *m_generation;
    const int m_ticket;
};
#endif

// The parametric curve's region nodes and their reach live in toneregions.h.
static constexpr const double *kRegionX = ToneRegions::kX;
static constexpr double kRegionScale = ToneRegions::kScale;

// The tone-mapper rules for a batch of values (paste, preset, snapshot, sync),
// shared by the open photo and the Library's photos. A print stock that is
// (or ends up) on keeps every tone mapper parked: rows that do not carry the
// print itself (a pasted "Basic", one module's settings) cannot switch one on
// under it, and a print switched on here parks whichever was on. Without a
// print, a tone mapper switched on takes its rival off. The print's rows go
// first so the history reads "print on, tone mapper off", as a stock chosen
// from its dropdown does. `parked` gets the tone mappers this batch parked.
// Where a nudge starts on an adjustment that is off: the value that does
// nothing, not the one it lists. Exposure lists +0.7 and shadows and
// highlights ±50 while off, none of which is in the picture. Other
// adjustments start from their own default, which is what switching them
// on gives. offSibling: the other half of a pair that must start neutral
// too, or switching the module on brings its hidden default in with it.
static bool zeroEffect(const QString &op, const QString &field) {
    static const QSet<QString> fields{
        "shadhi.shadows", "shadhi.highlights", "hazeremoval.strength", "bilat.detail",
        "sharpen.amount", "grain.strength", "bloom.strength", "hotpixels.strength"
    };
    return fields.contains(op + QLatin1Char('.') + field);
}
static double controlReset(const QString &op, const QString &field, double def) {
    return zeroEffect(op, field) ? 0.0 : def;
}
static double offStart(const QString &op, const QString &field, double def) {
    if ((op == QLatin1String("exposure") && field == QLatin1String("exposure")) || op == QLatin1String("shadhi")) return 0;
    return controlReset(op, field, def);
}
static QString offSibling(const QString &op, const QString &field) {
    if (op != QLatin1String("shadhi")) return {};
    return field == QLatin1String("shadows") ? QStringLiteral("highlights") : field == QLatin1String("highlights") ? QStringLiteral("shadows") : QString();
}

static QVariantList withToneMapperRules(const QVariantList &given, const std::function<bool(const QString &)> &isOn, QStringList *parked) {
    // A preset restores its predecessor on the worker first. Its final mapper
    // must be chosen against that restored state, never a stale UI snapshot.
    if (given.size()==1 && given.first().toMap().contains("preset")) return given;
    static const QStringList all{QStringLiteral("sigmoid"), QStringLiteral("filmicrgb"), QStringLiteral("basecurve")};
    const QString print = QStringLiteral("omarawprint");
    const bool printWasOn = isOn(print);
    QStringList toneMappers;
    QHash<QString, bool> explicitStates;
    QSet<QString> parametersSet;
    QVariantList values, rest;
    for (const QVariant &v : given) {
        const QVariantMap m = v.toMap();
        const QString op = m.value(QStringLiteral("op")).toString();
        if (m.contains(QStringLiteral("enabled"))) explicitStates[op] = m.value(QStringLiteral("enabled")).toBool();
        if (m.contains(QStringLiteral("value")) || m.contains(QStringLiteral("text"))) parametersSet.insert(op);
        if (op == print) {
            values << v;
        } else rest << v;
        if (all.contains(op)) {
            if (!toneMappers.contains(op)) toneMappers << op;
        }
    }
    values << rest;
    const auto off = [](const QString &op) { return QVariantMap{{QStringLiteral("op"), op}, {QStringLiteral("enabled"), false}}; };
    // setParams applies the last explicit state after all parameter writes.
    // A saved disabled tool stays off even if its value rows follow its eye.
    const auto endsOn = [&](const QString &op) {
        return explicitStates.value(op, parametersSet.contains(op) || isOn(op));
    };
    const bool printOn = endsOn(print);
    if (!printOn) {
        for (const QString &op : std::as_const(toneMappers)) {
            const QString rival = op == QLatin1String("sigmoid") ? QStringLiteral("filmicrgb")
                                : op == QLatin1String("filmicrgb") ? QStringLiteral("sigmoid") : QString();
            if (endsOn(op) && !rival.isEmpty() && !toneMappers.contains(rival) && isOn(rival)) values << off(rival);
        }
        return values;
    }
    // Every enabled print owns tone mapping, including complete saved looks.
    for (const QString &op : std::as_const(toneMappers)) values << off(op);
    if (!printWasOn)
        for (const QString &op : all)
            if (!toneMappers.contains(op) && isOn(op)) { values << off(op); if (parked) *parked << op; }
    return values;
}

// How a unitless control reads (the figure only; history, presets and
// the command line keep the engine's own values). "strength": 0 at the
// control's default, -100..+100 at its ends, as the source editor's sliders.
// "amount": 0 for none up to 100 for the most. Controls with a real
// unit (EV, K, degrees, px, %) and choices keep their own figures.
static QString figureDisplay(const QString &op, const QString &field) {
    static const QHash<QString, QString> display = [] {
        QHash<QString, QString> d;
        for (const char *f : {"exposure.black", "sigmoid.middle_grey_contrast", "sigmoid.contrast_skewness", "hazeremoval.strength",
                              "colorbalancergb.saturation_global", "colorbalancergb.vibrance", "colorbalancergb.contrast",
                              "colorbalancergb.brilliance_global", "monochrome.highlights", "bilat.detail",
                              "omarawprint.trim_r", "omarawprint.trim_g", "omarawprint.trim_b", "omarawprint.gain_r", "omarawprint.gain_g",
                              "omarawprint.gain_b", "vignette.brightness", "vignette.saturation", "ashift.lensshift_v", "ashift.lensshift_h",
                              "colorbalancergb.chroma_global"})
            d.insert(QString::fromLatin1(f), QStringLiteral("strength"));
        for (const char *f : {"hazeremoval.distance", "monochrome.size", "sharpen.amount",
                              "denoiseprofile.strength", "hotpixels.strength"})
            d.insert(QString::fromLatin1(f), QStringLiteral("amount"));
        return d;
    }();
    return display.value(op + QLatin1Char('.') + field);
}
// The figure for an engine value and back (AdjustmentRow.qml does the same).
static double toFigure(const QString &how, double v, double lo, double def, double hi) {
    if (how == QLatin1String("amount")) return hi > lo ? (v - lo) / (hi - lo) * 100 : 0;
    return v >= def ? (hi > def ? (v - def) / (hi - def) * 100 : 0) : (def > lo ? (v - def) / (def - lo) * 100 : 0);
}
static double fromFigure(const QString &how, double f, double lo, double def, double hi) {
    if (how == QLatin1String("amount")) return lo + qBound(0.0, f, 100.0) / 100 * (hi - lo);
    f = qBound(-100.0, f, 100.0);
    return f >= 0 ? def + f / 100 * (hi - def) : def + f / 100 * (def - lo);
}


inline bool engineIsWhiteBalance(const QString &op, const QString &field) {
    return op == QLatin1String("channelmixerrgb") && (field == QLatin1String("temperature") || field == QLatin1String("tint"));
}
