#include "colourpipeline.h"
#include "texturebridge.h"
#include <oma/gpu/pipeline.h>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QThreadPool>
#include <cstring>

namespace {
std::atomic_bool textureCancelled{false};
std::atomic<qulonglong> gpuCalls{0}, cpuCalls{0}, warmups{0};
std::atomic_bool waking{false};

// A laptop's second graphics card powers down when idle and takes about a
// second to come back. Reading its state does not wake it.
bool graphicsAsleep() {
    static const QStringList states = [] {
        QStringList found;
        const QDir root("/sys/bus/pci/devices");
        for (const QString &name : root.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            QFile kind(root.filePath(name + "/class"));
            if (kind.open(QIODevice::ReadOnly) && kind.readAll().startsWith("0x03"))
                found << root.filePath(name + "/power/runtime_status");
        }
        return found;
    }();
    for (const QString &path : states) {
        QFile state(path);
        if (state.open(QIODevice::ReadOnly) && state.readAll().trimmed() == "suspended") return true;
    }
    return false;
}
// Meanwhile the caller's frames are done on the CPU: tryRunInto never waits
// for a context in use.
void wakeGraphics(std::shared_ptr<oma::gpu::Context> gpu) {
    if (waking.exchange(true)) return;
    QThreadPool::globalInstance()->start([gpu = std::move(gpu)] {
        try {
            oma::gpu::Image small(16, 16);
            oma::gpu::Pipeline pipeline; pipeline.texture(1, 1);
            gpu->run(small, pipeline, oma::gpu::Preference::Vulkan);
        } catch (const std::exception &) {}
        waking.store(false);
    });
}
}

int ColourPipeline::texture(const float *input, float *output, int w, int h,
                            float amount, float sourceScale, double cpuMs,
                            int (*cancelled)(void *), void *request) {
    if (!gpuEnabled() || qEnvironmentVariable("OMA_GPU") == "cpu") return 0;
    try {
        std::shared_ptr<oma::gpu::Context> primaryGpu, gpu;
        {
            QMutexLocker lock(&m_mutex);
            if (!m_gpu) return 0; // resources have been released for shutdown
            primaryGpu = m_gpu;
            gpu = m_textureGpu;
        }
        if (!gpu) {
            // Starting Vulkan can take a second, more with the card asleep.
            if (!waking.exchange(true)) QThreadPool::globalInstance()->start([this, primaryGpu] {
                try {
                    const auto caps = primaryGpu->capabilities();
                    oma::gpu::Options options;
                    options.maxError = .0001; options.meanError = .00001;
                    options.memoryBudgetBytes = caps.vramBytes >= (3ULL << 30)
                        ? std::min<uint64_t>(2ULL << 30, caps.vramBytes / 3)
                        : 640ULL * 1024 * 1024;
                    options.sharedDevice = primaryGpu->sharedDevice();
                    options.qualificationCachePath = qualificationCachePath("texture");
                    auto made = std::make_shared<oma::gpu::Context>(options);
                    QMutexLocker lock(&m_mutex);
                    if (m_gpu && !m_textureGpu) m_textureGpu = std::move(made);
                } catch (const std::exception &e) { qWarning() << "Texture GPU unavailable:" << e.what(); }
                waking.store(false);
            });
            return 0;
        }
        if (cpuMs < 0 && (waking.load() || graphicsAsleep())) { wakeGraphics(gpu); return 0; }
        const oma::gpu::ImageView source{w, h, input, size_t(w) * 16};
        oma::gpu::Pipeline pipeline; pipeline.texture(amount, sourceScale);
        if (cpuMs >= 0) {
            if (cancelled && cancelled(request)) return 0;
            ++cpuCalls;
            if (gpu->warmup(source, pipeline, {{w, h, output, size_t(w) * 16}, cpuMs})) ++warmups;
            return 0;
        }
        // A cancellation racing this reset is either retained by the flag or
        // observed in the engine's generation predicate immediately afterwards.
        textureCancelled.store(false);
        if (cancelled && cancelled(request)) return 1;
        auto result = gpu->tryRunInto(source, output, size_t(w) * 16, pipeline, &textureCancelled);
        if (result.cancelled || (cancelled && cancelled(request))) return 1;
        if (!result.usedVulkan) return 0;
        ++gpuCalls;
        return 1;
    } catch (const std::exception &e) {
        qWarning() << "Texture GPU fallback:" << e.what();
        return 0;
    }
}

QVariantMap ColourPipeline::textureBenchmark() const {
    std::shared_ptr<oma::gpu::Context> gpu;
    { QMutexLocker lock(&m_mutex); gpu = m_textureGpu; }
    const auto result = gpu ? gpu->lastBenchmark() : oma::gpu::Benchmark{};
    return {{"passed", result.passed}, {"preferVulkan", result.preferVulkan},
            {"cpuMs", result.cpuMs}, {"vulkanMs", result.vulkanMs},
            {"maxError", result.maxError}, {"meanError", result.meanError},
            {"reason", QString::fromStdString(result.reason)},
            {"gpuCalls", gpuCalls.load()}, {"cpuCalls", cpuCalls.load()}, {"warmups", warmups.load()}};
}

extern "C" int oma_texture_stage(const float *input, float *output, int w, int h,
                                 float amount, float sourceScale, double cpuMs,
                                 int (*cancelled)(void *), void *request) {
    return ColourPipeline::instance().texture(input, output, w, h, amount, sourceScale, cpuMs, cancelled, request);
}
extern "C" void oma_texture_cancel(void) { textureCancelled.store(true); }
