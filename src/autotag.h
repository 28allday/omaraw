#pragma once
#include <QImage>
#include <QList>
#include <QObject>
#include <QProcess>
#include <QTimer>
#include <QVariantMap>
#include <optional>

namespace AutoTags {
struct Detection {
    QString key;
    QString group;
    QString label;
    double score = 0;
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0; // normalized [0, 1]
};
QStringList keys();
QString label(const QString &key);
QString modelVersion();
QVariantList options();
QVariantList groups();
QStringList collectionKeys();
QStringList members(const QString &collection);
QList<Detection> detectBoxes(const QImage &image, double minScore = 0.22);
std::optional<Detection> bestSubject(const QImage &image, const QString &kind = QStringLiteral("subject"));
constexpr double threshold = 0.55;
// Private JSON-lines helper. Never opens a catalogue or starts the RAW engine.
int workerMain();
}

class AutoTagWorker : public QObject {
    Q_OBJECT
public:
    explicit AutoTagWorker(QObject *parent = nullptr);
    ~AutoTagWorker();
    bool busy() const { return m_active; }
    void scan(const QString &path);
    void stop();
signals:
    void completed(const QVariantMap &scores, const QString &error, bool fatal);
private:
    void receive();
    void fail(const QString &error);
    QProcess m_process;
    QTimer m_timeout, m_idle;
    QByteArray m_buffer, m_request;
    int m_serial = 0;
    bool m_active = false;
};
