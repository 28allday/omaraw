#pragma once
#include <QObject>
#include <QImage>
#include <QMutex>
#include <QProcess>
#include <QPointF>
#include <QTemporaryDir>
#include <QTimer>
#include <QVariantMap>
#include <memory>

class EngineService;
// A separate RAW operation: no develop settings are baked into its DNG.
class DenoiseService : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool installed READ installed NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(bool canCancel READ canCancel NOTIFY changed)
    Q_PROPERTY(QString status READ status NOTIFY changed)
    Q_PROPERTY(double progress READ progress NOTIFY changed)
    Q_PROPERTY(double strength READ strength WRITE setStrength NOTIFY changed)
    Q_PROPERTY(QString backend READ backend WRITE setBackend NOTIFY changed)
    Q_PROPERTY(QString actualBackend READ actualBackend NOTIFY changed)
    Q_PROPERTY(QString detectedSensor READ detectedSensor NOTIFY changed)
    Q_PROPERTY(QString actualModel READ actualModel NOTIFY changed)
    Q_PROPERTY(int isoOverride READ isoOverride WRITE setIsoOverride NOTIFY changed)
    Q_PROPERTY(double previewX READ previewX WRITE setPreviewX NOTIFY changed)
    Q_PROPERTY(double previewY READ previewY WRITE setPreviewY NOTIFY changed)
    Q_PROPERTY(QString before READ before NOTIFY changed)
    Q_PROPERTY(QString after READ after NOTIFY changed)
    Q_PROPERTY(QVariantMap previewArea READ previewArea NOTIFY previewAreaChanged)
    Q_PROPERTY(bool batchBusy READ batchBusy NOTIFY batchChanged)
    Q_PROPERTY(int batchDone READ batchDone NOTIFY batchChanged)
    Q_PROPERTY(int batchTotal READ batchTotal NOTIFY batchChanged)
    Q_PROPERTY(double batchProgress READ batchProgress NOTIFY batchChanged)
    Q_PROPERTY(QString batchStatus READ batchStatus NOTIFY batchChanged)
public:
    explicit DenoiseService(EngineService *engine);
    ~DenoiseService() override;
    bool installed() const;
    bool busy() const { return m_busy; }
    bool canCancel() const { return m_busy && !m_finishingCopy; }
    QString status() const { return m_status; }
    double progress() const { return m_progress; }
    bool batchBusy() const { return m_batchBusy; }
    int batchDone() const { return m_batchDone; }
    int batchTotal() const { return m_batchTotal; }
    double batchProgress() const { return m_batchTotal > 0 ? (double(m_batchDone) + m_batchItemProgress) / double(m_batchTotal) : 0.0; }
    QString batchStatus() const { return m_batchStatus; }
    double strength() const { return m_strength; }
    void setStrength(double value);
    QString backend() const { return m_backend; }
    void setBackend(const QString &value);
    QString actualBackend() const { return m_actualBackend; }
    QString detectedSensor() const { return m_sensor; }
    QString actualModel() const { return m_model; }
    int isoOverride() const { return m_iso; }
    void setIsoOverride(int value);
    double previewX() const { return m_x; }
    double previewY() const { return m_y; }
    void setPreviewX(double value);
    void setPreviewY(double value);
    QString before() const;
    QString after() const;
    QImage previewCopy(bool after) const;
    QVariantMap previewArea() const { return m_previewArea; }
    Q_INVOKABLE void install();
    Q_INVOKABLE void preview();
    Q_INVOKABLE void previewAt(double x, double y);
    Q_INVOKABLE void apply();
    Q_INVOKABLE void saveCopy(const QString &fileOrUrl);
    Q_INVOKABLE void cancel();
    Q_INVOKABLE void reset();
    Q_INVOKABLE int enqueueBatch(const QStringList &paths, double strength = -1, const QString &backend = QString(), int isoOverride = -1);
    Q_INVOKABLE void cancelBatch();
signals:
    void changed();
    void batchChanged();
    void previewAreaChanged();
    void saved(const QString &path, const QString &source, int variant);
    void batchItemSaved(const QString &path, const QString &source);
    void batchFinished(int succeeded, int failed, int skipped);
    void operationFailed(const QString &message);
private:
    QString home() const;
    bool prepareScripts();
    void start(const QString &action, const QString &destination = {}, bool keepPreview = false);
    void launch();
    void stop();
    void readOutput();
    void finished(int code, QProcess::ExitStatus exit);
    void fail(const QString &message);
    void clearPreview();
    bool mutableSetting();
    void startNextBatchItem();
    void launchBatchProcess();
    void stopBatchProcess();
    void readBatchOutput();
    void batchProcessFinished(int code, QProcess::ExitStatus exit);
    struct BatchItem { QString source; double strength = .6; QString backend = "auto"; int isoOverride = 0; };
    QList<BatchItem> m_batchQueue;
    BatchItem m_batchCurrent;
    QProcess m_batchProcess;
    QTimer m_batchTimeout;
    std::shared_ptr<QTemporaryDir> m_batchTemp;
    QByteArray m_batchOutput, m_batchErrors;
    QVariantMap m_batchRequest, m_batchAnswer;
    QString m_batchDestination, m_batchStatus;
    int m_batchDone = 0, m_batchTotal = 0, m_batchSucceeded = 0, m_batchFailed = 0, m_batchSkipped = 0, m_batchSerial = 0;
    double m_batchItemProgress = 0;
    bool m_batchBusy = false, m_batchStopping = false, m_batchRetried = false;
    EngineService *m_engine;
    QProcess m_process;
    QTimer m_timeout;
    std::shared_ptr<QTemporaryDir> m_temp;
    QByteArray m_output, m_errors;
    QVariantMap m_request, m_answer;
    QVariantMap m_previewArea;
    QPointF m_pendingPosition;
    bool m_navigationPending = false;
    QVariantList m_previewValues, m_copyValues;
    QString m_status, m_destination, m_source, m_actualBackend;
    QString m_sensor, m_model, m_photoPath;
    QString m_backend = "auto";
    qint64 m_sourceSize = 0, m_sourceModified = 0;
    int m_image = -1, m_variant = 0, m_iso = 0, m_serial = 0, m_photoId = -1;
    double m_strength = .6, m_progress = 0, m_x = .5, m_y = .5;
    bool m_busy = false, m_installing = false, m_stopping = false, m_retried = false;
    bool m_repairRequired = false, m_finishingCopy = false;
    mutable QMutex m_mutex;
    QImage m_before, m_after;
};
