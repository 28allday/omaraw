// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QSemaphore>
#include <QThread>
#include <QThreadPool>

// Runs fn(first, count) over `rows` in bands. The caller works too and any
// band the pool has no thread for runs here, so nesting cannot deadlock.
template <typename Fn> void parallelRows(int rows, Fn &&fn) {
    const int bands = qBound(1, qMin(rows / 64, QThread::idealThreadCount() / 2), 16);
    if (bands < 2) { if (rows > 0) fn(0, rows); return; }
    QSemaphore done;
    int started = 0;
    const auto at = [&](int band) { return int(qint64(rows) * band / bands); };
    for (int band = 1; band < bands; ++band) {
        const int first = at(band), count = at(band + 1) - first;
        if (QThreadPool::globalInstance()->tryStart([&fn, &done, first, count] { fn(first, count); done.release(); })) ++started;
        else fn(first, count);
    }
    fn(0, at(1));
    done.acquire(started);
}
