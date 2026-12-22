#pragma once
// The MCP server: lets an AI agent set up a scene, record a take, and read and rate takes. It speaks JSON-RPC over
// standard input and output, one message a line, and runs its own recorder.
#include "controller.h"
#include "library.h"

#include <QJsonObject>
#include <QObject>
#include <QTimer>

class McpServer : public QObject {
    Q_OBJECT
public:
    explicit McpServer(Library *library, QObject *parent = nullptr);
    // Starts reading requests. `finished` is emitted when the agent closes the connection.
    void start();
    // One request in, one reply out (empty for notifications). Public so tests can drive it without a pipe.
    QJsonObject handle(const QJsonObject &request);
    static QJsonArray tools();

signals:
    void finished();

private:
    QJsonObject callTool(const QString &name, const QJsonObject &args, bool *isError, QJsonArray *extraContent);
    bool projectFor(const QJsonObject &args, Project *project, QString *error);
    bool takeFor(const QJsonObject &args, const Project &project, Take *take, QString *error);
    bool ensureOpen(const Project &project, QString *error);
    void readInput();
    Library *m_library;
    Controller m_controller;
    QTimer m_autoStop;
    QByteArray m_buffer;
    class QSocketNotifier *m_notifier = nullptr;
};
