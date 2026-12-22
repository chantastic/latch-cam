#include "portal.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusReply>
#include <QDBusUnixFileDescriptor>
#include <QEventLoop>
#include <QRandomGenerator>
#include <QTimer>
#include <unistd.h>

namespace {
const QString kService = QStringLiteral("org.freedesktop.portal.Desktop");
const QString kPath = QStringLiteral("/org/freedesktop/portal/desktop");
const QString kScreenCast = QStringLiteral("org.freedesktop.portal.ScreenCast");
const QString kRequest = QStringLiteral("org.freedesktop.portal.Request");
const QString kSession = QStringLiteral("org.freedesktop.portal.Session");

QString newToken() { return QStringLiteral("latch%1").arg(QRandomGenerator::global()->generate()); }

// Where the portal will answer a request made with this token.
QString requestPath(const QString &token)
{
    QString sender = QDBusConnection::sessionBus().baseService().mid(1);
    sender.replace(QLatin1Char('.'), QLatin1Char('_'));
    return QStringLiteral("/org/freedesktop/portal/desktop/request/%1/%2").arg(sender, token);
}
}

ScreenShare::ScreenShare(QObject *parent) : QObject(parent) {}

ScreenShare::~ScreenShare() { close(); }

bool ScreenShare::available(QString *why)
{
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        if (why)
            *why = QStringLiteral("there is no desktop session to ask (no D-Bus session bus)");
        return false;
    }
    QDBusMessage get = QDBusMessage::createMethodCall(kService, kPath, QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"));
    get << kScreenCast << QStringLiteral("AvailableSourceTypes");
    const QDBusMessage reply = bus.call(get, QDBus::Block, 3000);
    if (reply.type() != QDBusMessage::ReplyMessage) {
        if (why)
            *why = QStringLiteral("this desktop has no screen-sharing portal (install xdg-desktop-portal and the one for your desktop, such as xdg-desktop-portal-hyprland)");
        return false;
    }
    return true;
}

void ScreenShare::onResponse(uint code, const QVariantMap &results)
{
    m_code = code;
    m_results = results;
    m_waiting = false;
    if (m_loop)
        m_loop->quit();
}

void ScreenShare::onSessionClosed()
{
    if (m_fd < 0)
        return;
    close();
    emit closed();
}

// Every portal call answers twice: at once with a request handle, and later, on that handle, with the result.
bool ScreenShare::call(const QString &method, const QList<QVariant> &args, const QString &token, int timeoutMs, QVariantMap *results, QString *error)
{
    QDBusConnection bus = QDBusConnection::sessionBus();
    const QString path = requestPath(token);
    // Listen before calling, so an answer that comes straight away isn't missed.
    bus.connect(kService, path, kRequest, QStringLiteral("Response"), this, SLOT(onResponse(uint, QVariantMap)));
    m_waiting = true;
    QDBusMessage msg = QDBusMessage::createMethodCall(kService, kPath, kScreenCast, method);
    msg.setArguments(args);
    const QDBusMessage reply = bus.call(msg, QDBus::Block, 10000);
    bool ok = reply.type() == QDBusMessage::ReplyMessage;
    if (!ok) {
        if (error)
            *error = QStringLiteral("the screen-sharing portal refused %1: %2").arg(method, reply.errorMessage());
    } else {
        if (m_waiting) {
            QEventLoop loop;
            m_loop = &loop;
            QTimer::singleShot(timeoutMs, &loop, &QEventLoop::quit);
            loop.exec();
            m_loop = nullptr;
        }
        if (m_waiting) {
            ok = false;
            if (error)
                *error = QStringLiteral("nothing was chosen in the screen-sharing window in time");
        } else if (m_code != 0) {
            ok = false;
            if (error)
                *error = m_code == 1 ? QStringLiteral("screen sharing was cancelled") : QStringLiteral("the desktop would not share the screen");
        } else if (results) {
            *results = m_results;
        }
    }
    m_waiting = false;
    bus.disconnect(kService, path, kRequest, QStringLiteral("Response"), this, SLOT(onResponse(uint, QVariantMap)));
    return ok;
}

bool ScreenShare::open(const QString &restoreToken, int timeoutMs, QString *error)
{
    close();
    if (!available(error))
        return false;
    QDBusConnection bus = QDBusConnection::sessionBus();

    QVariantMap results;
    QString token = newToken();
    if (!call(QStringLiteral("CreateSession"), {QVariantMap{{"handle_token", token}, {"session_handle_token", newToken()}}}, token, 10000, &results, error))
        return false;
    m_session = results.value(QStringLiteral("session_handle")).toString();
    if (m_session.isEmpty()) {
        if (error)
            *error = QStringLiteral("the screen-sharing portal gave no session");
        return false;
    }
    const QDBusObjectPath session(m_session);
    bus.connect(kService, m_session, kSession, QStringLiteral("Closed"), this, SLOT(onSessionClosed()));

    // Monitors and windows; the pointer drawn into the picture; and a token to come back without asking.
    QDBusInterface props(kService, kPath, QStringLiteral("org.freedesktop.DBus.Properties"), bus);
    uint types = 3, cursors = 2, version = 4;
    QDBusReply<QVariant> r = props.call(QStringLiteral("Get"), kScreenCast, QStringLiteral("AvailableSourceTypes"));
    if (r.isValid())
        types = r.value().toUInt() & 3u;
    r = props.call(QStringLiteral("Get"), kScreenCast, QStringLiteral("AvailableCursorModes"));
    if (r.isValid())
        cursors = r.value().toUInt();
    r = props.call(QStringLiteral("Get"), kScreenCast, QStringLiteral("version"));
    if (r.isValid())
        version = r.value().toUInt();

    token = newToken();
    QVariantMap select{{"handle_token", token}, {"types", types ? types : 1u}, {"multiple", false}};
    if (cursors & 2u)
        select.insert("cursor_mode", 2u);
    if (version >= 4) {
        select.insert("persist_mode", 2u);
        if (!restoreToken.isEmpty())
            select.insert("restore_token", restoreToken);
    }
    if (!call(QStringLiteral("SelectSources"), {QVariant::fromValue(session), select}, token, 10000, nullptr, error)) {
        close();
        return false;
    }

    token = newToken();
    if (!call(QStringLiteral("Start"), {QVariant::fromValue(session), QString(), QVariantMap{{"handle_token", token}}}, token, timeoutMs, &results, error)) {
        close();
        return false;
    }
    m_token = results.value(QStringLiteral("restore_token")).toString();

    // streams is a(ua{sv}): the node, and what it shows.
    const QDBusArgument streams = results.value(QStringLiteral("streams")).value<QDBusArgument>();
    bool have = false;
    streams.beginArray();
    while (!streams.atEnd()) {
        quint32 node = 0;
        QVariantMap info;
        streams.beginStructure();
        streams >> node >> info;
        streams.endStructure();
        if (!have) {
            have = true;
            m_node = node;
            m_sourceType = info.value(QStringLiteral("source_type"), 1u).toUInt();
            const QDBusArgument sizeArg = info.value(QStringLiteral("size")).value<QDBusArgument>();
            if (sizeArg.currentType() == QDBusArgument::StructureType) {
                int w = 0, h = 0;
                sizeArg.beginStructure();
                sizeArg >> w >> h;
                sizeArg.endStructure();
                m_size = QSize(w, h);
            }
        }
    }
    streams.endArray();
    if (!have) {
        if (error)
            *error = QStringLiteral("the desktop shared nothing");
        close();
        return false;
    }

    QDBusMessage openRemote = QDBusMessage::createMethodCall(kService, kPath, kScreenCast, QStringLiteral("OpenPipeWireRemote"));
    openRemote << QVariant::fromValue(session) << QVariantMap();
    const QDBusReply<QDBusUnixFileDescriptor> fd = bus.call(openRemote, QDBus::Block, 10000);
    if (!fd.isValid() || !fd.value().isValid()) {
        if (error)
            *error = QStringLiteral("can't reach the shared screen: %1").arg(fd.error().message());
        close();
        return false;
    }
    m_fd = ::dup(fd.value().fileDescriptor());
    return m_fd >= 0;
}

void ScreenShare::close()
{
    if (m_fd >= 0) {
        ::close(m_fd);
        m_fd = -1;
    }
    if (!m_session.isEmpty()) {
        QDBusConnection bus = QDBusConnection::sessionBus();
        bus.disconnect(kService, m_session, kSession, QStringLiteral("Closed"), this, SLOT(onSessionClosed()));
        bus.asyncCall(QDBusMessage::createMethodCall(kService, m_session, kSession, QStringLiteral("Close")));
        m_session.clear();
    }
    m_node = 0;
}
