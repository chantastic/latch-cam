#pragma once
// Screens and windows, through the desktop's screen-sharing portal (org.freedesktop.portal.ScreenCast).
//
// On Wayland an app can't record the screen by itself: it asks, the desktop shows its own "what do you want to share?"
// window, and hands back a PipeWire stream. The portal can also give a token that reopens the same choice next time
// without asking, which is what lets a project remember its screens.
#include <QObject>
#include <QSize>
#include <QString>
#include <QVariantMap>

class ScreenShare : public QObject {
    Q_OBJECT
public:
    explicit ScreenShare(QObject *parent = nullptr);
    ~ScreenShare() override;

    static bool available(QString *why = nullptr);

    // Opens a screen or window. With a token from an earlier call the desktop usually doesn't ask again. Blocks, with
    // the event loop running, until the person has chosen or `timeoutMs` has passed.
    bool open(const QString &restoreToken, int timeoutMs, QString *error);
    void close();
    bool isOpen() const { return m_fd >= 0; }

    int fd() const { return m_fd; }             // the PipeWire connection; owned by this object
    quint32 node() const { return m_node; }     // the stream's node on it
    QSize size() const { return m_size; }
    bool isWindow() const { return m_sourceType == 2; }
    QString restoreToken() const { return m_token; }

signals:
    // The desktop ended the share (the person stopped it, or the window closed).
    void closed();

private slots:
    void onResponse(uint code, const QVariantMap &results);
    void onSessionClosed();

private:
    bool call(const QString &method, const QList<QVariant> &args, const QString &token, int timeoutMs, QVariantMap *results, QString *error);
    QString m_session;
    QString m_token;
    int m_fd = -1;
    quint32 m_node = 0;
    QSize m_size;
    uint m_sourceType = 1;
    bool m_waiting = false;
    uint m_code = 0;
    QVariantMap m_results;
    class QEventLoop *m_loop = nullptr;
};
