#pragma once

#include <QString>
#include <QStringList>
#include <atomic>
#include <functional>

namespace HdrMerge {

struct Options {
    bool align = true;
};

struct Result {
    bool ok = false;
    QString outputPath;
    QString referencePath;
    QString error;
    int width = 0;
    int height = 0;
    int framesUsed = 0;
    double dynamicRangeStops = 0.0;
};

// Choose an unused <base>-hdr[-N].dng path beside referencePath (checking sidecars too).
QString nextOutputPath(const QString &referencePath);

// Merge 2..9 exposure-bracketed RAW/DNG or RGB photos into a 32-bit float Linear DNG.
// Never modifies or overwrites existing files. Safe to call on a background thread.
Result merge(const QStringList &paths,
             const QString &destinationPath,
             const Options &options = {},
             const std::atomic_bool *cancel = nullptr,
             const std::function<void(double, const QString &)> &progress = nullptr);

} // namespace HdrMerge
