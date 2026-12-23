#include "context_pressure.h"
#include "context_windows.h"
#include <QUuid>
#include <QtTest>
#include <QTemporaryDir>
#include <QLocale>
#include <QTemporaryFile>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QFile>
#include <QDir>
#include <QSysInfo>
#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QNetworkReply>
#include <QTcpSocket>
#include <QTimer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QStandardPaths>
#include <QEventLoop>

#include "config.h"
#include "chatmanager.h"
#include "chattitle.h"
#include "chatsearchcore.h"
#include "titlegen.h"
#include "taskmanager.h"
#include <QImage>
#include "tools.h"
#include "llmclient.h"
#include "image_capabilities.h"
#include "chatworker.h"
#include "sanitize.h"
#include "web/webserver.h"
#include "attachments.h"
#include "provider_messages.h"
#include "image_utils.h"
#include "cli/inputqueue.h"
#include <QTcpServer>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QThread>
#include <thread>
#include <atomic>
#include <signal.h>
#ifdef Q_OS_UNIX
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <memory>
#endif

// ── Test helpers ────────────────────────────────────────────────────

static QJsonObject userMsg(const QString& content) {
    return QJsonObject{{"role", "user"}, {"content", content}};
}

static QJsonObject assistantMsg(const QString& content) {
    return QJsonObject{{"role", "assistant"}, {"content", content}};
}

static QJsonObject assistantWithTools(const QStringList& ids) {
    QJsonArray tcs;
    for (const QString& id : ids) {
        tcs.append(QJsonObject{
            {"id", id},
            {"type", "function"},
            {"function", QJsonObject{
                {"name", "test_tool"},
                {"arguments", "{}"}
            }}
        });
    }
    return QJsonObject{
        {"role", "assistant"},
        {"content", ""},
        {"tool_calls", tcs}
    };
}

static QJsonObject toolMsg(const QString& toolCallId, const QString& content) {
    return QJsonObject{
        {"role", "tool"},
        {"tool_call_id", toolCallId},
        {"content", content}
    };
}

// ── Test class ──────────────────────────────────────────────────────

// ── HTTP response helper ─────────────────────────────────────────────

struct WebResp {
    int        status = 0;
    QByteArray body;
    QString    location;
    QString    contentType;
    QString    disposition;
};

static WebResp webRequest(const QString& method, quint16 port,
                           const QString& path,
                           const QByteArray& body = {},
                           const QString& ct = {})
{
    QNetworkAccessManager mgr;
    QNetworkRequest req(QUrl("http://127.0.0.1:" + QString::number(port) + path));
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     QNetworkRequest::ManualRedirectPolicy);
    if (!ct.isEmpty()) req.setHeader(QNetworkRequest::ContentTypeHeader, ct);

    QEventLoop loop;
    QTimer::singleShot(5000, &loop, &QEventLoop::quit);
    QNetworkReply* reply = (method == "POST") ? mgr.post(req, body) : mgr.get(req);
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    loop.exec();

    WebResp r;
    r.status      = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    r.body        = reply->readAll();
    // rawHeader works for relative Location values; parsed LocationHeader may be empty
    r.location    = QString::fromUtf8(reply->rawHeader("Location"));
    r.contentType = reply->header(QNetworkRequest::ContentTypeHeader).toString();
    r.disposition = QString::fromUtf8(reply->rawHeader("Content-Disposition"));
    reply->deleteLater();
    return r;
}

// ── CLI subprocess helper ────────────────────────────────────────────

static QString cliBin() {
    return QCoreApplication::applicationDirPath() + "/pengy-cli";
}

// ── Stub LLM server ──────────────────────────────────────────────────
// Replays queued /chat/completions responses and records request bodies.
// LlmClient::run()'s inner QEventLoop pumps this server's slots, so both
// can live on the test thread.

// A canned chat-completion response replayed as SSE chunk frames; empty when
// the body is not a completion (error shapes pass through as JSON).
static QByteArray sseFromCompletion(const QByteArray& json) {
    const QJsonObject root = QJsonDocument::fromJson(json).object();
    const QJsonArray choices = root["choices"].toArray();
    if (choices.isEmpty()) return QByteArray();
    const QJsonObject choice = choices.first().toObject();
    const QJsonObject msg = choice["message"].toObject();
    const QString finish = choice["finish_reason"].toString("stop");
    QByteArray out;
    auto frame = [&out](const QJsonObject& delta, const QJsonValue& fr) {
        QJsonObject chunk{
            {"id", "chatcmpl-stub"}, {"object", "chat.completion.chunk"},
            {"created", 0}, {"model", "stub"},
            {"choices", QJsonArray{QJsonObject{
                {"index", 0}, {"delta", delta}, {"finish_reason", fr}}}}};
        out += "data: " + QJsonDocument(chunk).toJson(QJsonDocument::Compact) + "\n\n";
    };
    const QString rc = msg["reasoning_content"].toString();
    if (!rc.isEmpty()) frame(QJsonObject{{"role", "assistant"}, {"reasoning_content", rc}}, QJsonValue());
    const QString content = msg["content"].toString();
    for (int i = 0; i < content.size(); i += 4) {
        QJsonObject delta{{"content", content.mid(i, 4)}};
        if (i == 0 && rc.isEmpty()) delta["role"] = "assistant";
        frame(delta, QJsonValue());
    }
    for (const QJsonValue& tv : msg["tool_calls"].toArray()) {
        const QJsonObject tc = tv.toObject();
        const QJsonObject fn = tc["function"].toObject();
        frame(QJsonObject{{"tool_calls", QJsonArray{QJsonObject{
            {"index", 0}, {"id", tc["id"]}, {"type", tc["type"].toString("function")},
            {"function", QJsonObject{{"name", fn["name"]}, {"arguments", fn["arguments"]}}}}}}}, QJsonValue());
    }
    frame(QJsonObject(), finish);
    if (root.contains("usage"))
        out += "data: " + QJsonDocument(QJsonObject{
            {"id", "chatcmpl-stub"}, {"object", "chat.completion.chunk"},
            {"created", 0}, {"model", "stub"}, {"choices", QJsonArray()},
            {"usage", root["usage"]}}).toJson(QJsonDocument::Compact) + "\n\n";
    out += "data: [DONE]\n\n";
    return out;
}

// ── Scripted SSE server (the streaming tests) ─────────────────────
//
// The same script shapes as the Python edition's tests/test_streaming.py and
// PengyR's tests/streaming.rs: chunked SSE frames with optional per-frame
// delays, a stream that closes without its terminating chunk (a mid-reply
// drop), a 400 for a request that asks for stream_options, and a plain JSON
// response for the batch path.

class StreamStubServer : public QObject {
public:
    struct Frame { int delayMs = 0; QByteArray data; };
    struct Plan {
        enum Kind { Sse, Json, RejectIfStreamOptions } kind = Sse;
        QList<Frame> frames;      // Sse: JSON chunk frames
        bool dropAfter = false;   // Sse: close without the terminating chunk
        int status = 200;         // Json
        QByteArray body;          // Json
    };
    QList<Plan> script;
    QList<QJsonObject> requests;

    StreamStubServer() {
        m_server.listen(QHostAddress::LocalHost, 0);
        connect(&m_server, &QTcpServer::newConnection, this, [this]() {
            while (m_server.hasPendingConnections()) {
                QTcpSocket* sock = m_server.nextPendingConnection();
                m_bufs[sock] = QByteArray();
                connect(sock, &QTcpSocket::readyRead, this, [this, sock]() { onData(sock); });
                connect(sock, &QTcpSocket::disconnected, sock, &QObject::deleteLater);
            }
        });
    }

    QString baseUrl() const {
        return "http://127.0.0.1:" + QString::number(m_server.serverPort());
    }

private:
    QTcpServer m_server;
    QHash<QTcpSocket*, QByteArray> m_bufs;

    static void respondJson(QTcpSocket* sock, int status, const QByteArray& body) {
        QByteArray resp = QString(
            "HTTP/1.1 %1 %2\r\nContent-Type: application/json\r\n"
            "Content-Length: %3\r\nConnection: close\r\n\r\n")
            .arg(status).arg(status == 200 ? "OK" : "Error").arg(body.size())
            .toUtf8() + body;
        sock->write(resp);
        sock->flush();
        sock->disconnectFromHost();
    }

    void serveSse(QTcpSocket* sock, const Plan& plan) {
        sock->write("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                    "Cache-Control: no-cache\r\nTransfer-Encoding: chunked\r\n"
                    "Connection: close\r\n\r\n");
        sock->flush();
        if (plan.frames.isEmpty() && plan.dropAfter) {
            sock->disconnectFromHost();   // 200 headers, then gone: no chunks
            return;
        }
        auto frames = std::make_shared<QList<Frame>>(plan.frames);
        auto idx = std::make_shared<int>(0);
        const bool drop = plan.dropAfter;
        auto* timer = new QTimer(sock);
        timer->setSingleShot(true);
        QObject::connect(timer, &QTimer::timeout, sock, [sock, frames, idx, timer, drop]() {
            if (*idx >= frames->size()) {
                if (drop) {
                    sock->disconnectFromHost();   // no terminating chunk
                    return;
                }
                const QByteArray done = "data: [DONE]\n\n";
                sock->write(QByteArray::number(done.size(), 16) + "\r\n" + done + "\r\n");
                sock->write("0\r\n\r\n");
                sock->flush();
                sock->disconnectFromHost();
                return;
            }
            const QByteArray data = "data: " + (*frames)[*idx].data + "\n\n";
            sock->write(QByteArray::number(data.size(), 16) + "\r\n" + data + "\r\n");
            sock->flush();
            ++*idx;
            const int delay = *idx < frames->size() ? frames->at(*idx).delayMs : 0;
            timer->start(qMax(0, delay));
        });
        timer->start(qMax(0, plan.frames.first().delayMs));
    }

    void onData(QTcpSocket* sock) {
        QByteArray& buf = m_bufs[sock];
        buf += sock->readAll();
        const int headerEnd = buf.indexOf("\r\n\r\n");
        if (headerEnd < 0) return;
        int contentLength = 0;
        for (const QByteArray& line : buf.left(headerEnd).split('\n')) {
            if (line.toLower().trimmed().startsWith("content-length:"))
                contentLength = line.mid(line.indexOf(':') + 1).trimmed().toInt();
        }
        if (buf.size() < headerEnd + 4 + contentLength) return;
        const QJsonObject request = QJsonDocument::fromJson(
            buf.mid(headerEnd + 4, contentLength)).object();
        m_bufs[sock].clear();
        requests.append(request);

        Plan plan;
        for (;;) {
            if (script.isEmpty()) {
                respondJson(sock, 200, R"({"error": {"message": "stub exhausted"}})");
                return;
            }
            plan = script.takeFirst();
            if (plan.kind != Plan::RejectIfStreamOptions) break;
            if (request.contains("stream_options")) {
                respondJson(sock, 400,
                    R"({"error": {"message": "unknown field: stream_options", "type": "invalid_request_error"}})");
                return;
            }
        }
        if (plan.kind == Plan::Json) {
            respondJson(sock, plan.status, plan.body);
            return;
        }
        serveSse(sock, plan);
    }
};

// SSE frame builders (same shapes as the Python and Rust tests).
static QByteArray sseFrame(const QJsonObject& delta,
                           const QJsonValue& finishReason = QJsonValue()) {
    QJsonObject chunk{
        {"id", "chatcmpl-1"}, {"object", "chat.completion.chunk"},
        {"created", 1700000000}, {"model", "fake-model"},
        {"choices", QJsonArray{QJsonObject{
            {"index", 0}, {"delta", delta}, {"finish_reason", finishReason}}}}};
    return QJsonDocument(chunk).toJson(QJsonDocument::Compact);
}

static QByteArray sseUsageFrame(int prompt = 5, int completion = 20) {
    QJsonObject chunk{
        {"id", "chatcmpl-1"}, {"object", "chat.completion.chunk"},
        {"created", 1700000000}, {"model", "fake-model"}, {"choices", QJsonArray()},
        {"usage", QJsonObject{{"prompt_tokens", prompt}, {"completion_tokens", completion},
                              {"total_tokens", prompt + completion}}}};
    return QJsonDocument(chunk).toJson(QJsonDocument::Compact);
}

static QList<StreamStubServer::Frame> sseTextFrames(
        const QString& text, int piece = 6,
        const QJsonValue& finishReason = QJsonValue(QStringLiteral("stop")),
        const QString& reasoning = QString()) {
    QList<StreamStubServer::Frame> out;
    if (!reasoning.isEmpty())
        out.append({0, sseFrame(QJsonObject{{"role", "assistant"}, {"reasoning_content", reasoning}})});
    bool first = true;
    for (int i = 0; i < text.size(); i += piece) {
        QJsonObject delta{{"content", text.mid(i, piece)}};
        if (first) { delta["role"] = "assistant"; first = false; }
        out.append({0, sseFrame(delta)});
    }
    out.append({0, sseFrame(QJsonObject(), finishReason)});
    out.append({0, sseUsageFrame()});
    return out;
}

// Text frames without the finish + usage tail: the partial stream a mid-reply
// drop throws away.
static QList<StreamStubServer::Frame> ssePartialFrames(const QString& text, int piece = 6) {
    auto frames = sseTextFrames(text, piece, QJsonValue());
    frames.removeLast();
    frames.removeLast();
    return frames;
}

static QList<StreamStubServer::Frame> sseToolCallFrames(
        const QString& name, const QStringList& fragments,
        const QString& preamble = QString()) {
    QList<StreamStubServer::Frame> out;
    if (!preamble.isEmpty()) out = ssePartialFrames(preamble, 6);
    out.append({0, sseFrame(QJsonObject{{"tool_calls", QJsonArray{QJsonObject{
        {"index", 0}, {"id", "call_1"}, {"type", "function"},
        {"function", QJsonObject{{"name", name}, {"arguments", ""}}}}}}})});
    for (const QString& f : fragments)
        out.append({0, sseFrame(QJsonObject{{"tool_calls", QJsonArray{QJsonObject{
            {"index", 0}, {"function", QJsonObject{{"arguments", f}}}}}}})});
    out.append({0, sseFrame(QJsonObject(), QJsonValue(QStringLiteral("tool_calls")))});
    out.append({0, sseUsageFrame()});
    return out;
}

static QList<QJsonObject> runStreamTurn(const QString& baseUrl, bool stream,
                                        int llmTimeout = 30,
                                        bool preserveReasoning = false,
                                        const QString& confirmation = QStringLiteral("none")) {
    LlmParams p;
    p.baseUrl = baseUrl;
    p.model = "fake-model";
    p.messages = QJsonArray{userMsg("hi")};
    p.toolConfirmation = confirmation;
    p.stream = stream;
    p.llmTimeout = llmTimeout;
    p.preserveReasoning = preserveReasoning;
    QList<QJsonObject> events;
    LlmClient().run(p,
        [&](const QJsonObject& ev) { events.append(ev); },
        []() { return std::make_pair(true, false); },
        []() { return false; },
        [](const QJsonArray&) { return QStringList(); });
    return events;
}

static QString joinedDelta(const QList<QJsonObject>& events,
                           const QString& type = QStringLiteral("delta")) {
    QString out;
    for (const QJsonObject& ev : events)
        if (ev["type"].toString() == type) out += ev["text"].toString();
    return out;
}

static int countType(const QList<QJsonObject>& events, const QString& type) {
    int n = 0;
    for (const QJsonObject& ev : events)
        if (ev["type"].toString() == type) ++n;
    return n;
}

class StubLlmServer : public QObject {
public:
    QList<QByteArray>  responses;   // JSON bodies served in order
    QList<int>         statuses;    // optional per-response HTTP status
    QList<QJsonObject> requests;    // recorded request payloads
    bool               trickle = false; // send bytes regularly without finishing
    bool               silent = false; // accept the request but never answer
    bool               stopAfterFirst = false; // close the endpoint after one reply

    StubLlmServer() {
        m_server.listen(QHostAddress::LocalHost, 0);
        connect(&m_server, &QTcpServer::newConnection, this, [this]() {
            while (m_server.hasPendingConnections()) {
                QTcpSocket* sock = m_server.nextPendingConnection();
                m_bufs[sock] = QByteArray();
                connect(sock, &QTcpSocket::readyRead, this, [this, sock]() { onData(sock); });
                connect(sock, &QTcpSocket::disconnected, sock, &QObject::deleteLater);
            }
        });
    }

    QString baseUrl() const {
        return "http://127.0.0.1:" + QString::number(m_server.serverPort());
    }

    /// Take the endpoint away: later connects are refused, as after a restart.
    void stop() { m_server.close(); }

private:
    QTcpServer m_server;
    QHash<QTcpSocket*, QByteArray> m_bufs;

    void onData(QTcpSocket* sock) {
        QByteArray& buf = m_bufs[sock];
        buf += sock->readAll();
        int headerEnd = buf.indexOf("\r\n\r\n");
        if (headerEnd < 0) return;
        int contentLength = 0;
        for (const QByteArray& line : buf.left(headerEnd).split('\n')) {
            if (line.toLower().trimmed().startsWith("content-length:"))
                contentLength = line.mid(line.indexOf(':') + 1).trimmed().toInt();
        }
        if (buf.size() < headerEnd + 4 + contentLength) return;

        requests.append(QJsonDocument::fromJson(
            buf.mid(headerEnd + 4, contentLength)).object());
        const bool wantsStream = requests.last().value("stream").toBool();
        m_bufs[sock].clear();
        if (silent) return; // hold the connection open so the client times out
        if (trickle) {
            sock->write("HTTP/1.1 200 OK\r\nContent-Length: 10000\r\n\r\n");
            auto* timer = new QTimer(sock);
            connect(timer, &QTimer::timeout, sock, [sock] { sock->write(" "); });
            timer->start(100);
            return;
        }

        QByteArray body = responses.isEmpty()
            ? QByteArray(R"({"error": {"message": "stub exhausted"}})")
            : responses.takeFirst();
        int status = statuses.isEmpty() ? 200 : statuses.takeFirst();
        // The clients stream by default: replay a canned completion as SSE.
        if (status == 200 && wantsStream) {
            const QByteArray sse = sseFromCompletion(body);
            if (!sse.isEmpty()) {
                QByteArray resp = QString(
                    "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                    "Connection: close\r\n\r\n").toUtf8() + sse;
                sock->write(resp);
                sock->flush();
                sock->disconnectFromHost();
                if (stopAfterFirst) m_server.close();
                return;
            }
        }
        QByteArray resp = QString(
            "HTTP/1.1 %1 %2\r\nContent-Type: application/json\r\n"
            "Content-Length: %3\r\nConnection: close\r\n\r\n")
            .arg(status).arg(status == 200 ? "OK" : "Error").arg(body.size())
            .toUtf8() + body;
        sock->write(resp);
        sock->flush();
        sock->disconnectFromHost();
        if (stopAfterFirst) m_server.close();  // the endpoint goes away
    }
};

static QByteArray llmCompletion(const QString& content,
                                const QJsonArray& toolCalls = {},
                                int promptToks = 10, int complToks = 5,
                                const QJsonObject& msgExtra = {}) {
    QJsonObject message{{"role", "assistant"}, {"content", content}};
    if (!toolCalls.isEmpty()) message["tool_calls"] = toolCalls;
    for (auto it = msgExtra.begin(); it != msgExtra.end(); ++it)
        message[it.key()] = it.value();
    QJsonObject payload{
        {"choices", QJsonArray{QJsonObject{
            {"index", 0}, {"message", message}, {"finish_reason", "stop"}}}},
        {"usage", QJsonObject{
            {"prompt_tokens", promptToks},
            {"completion_tokens", complToks},
            {"total_tokens", promptToks + complToks}}},
    };
    return QJsonDocument(payload).toJson(QJsonDocument::Compact);
}

static QJsonObject llmToolCall(const QString& id, const QString& name,
                               const QJsonObject& args) {
    return QJsonObject{
        {"id", id},
        {"type", "function"},
        {"function", QJsonObject{
            {"name", name},
            {"arguments", QString::fromUtf8(
                QJsonDocument(args).toJson(QJsonDocument::Compact))}}},
    };
}

// One ask_user_question argument object, shared by the question tests.
static QJsonObject questionArgs() {
    return QJsonObject{{"questions", QJsonArray{QJsonObject{
        {"header",   "Approach"},
        {"question", "Rebase or merge?"},
        {"options",  QJsonArray{
            QJsonObject{{"label", "Rebase"}, {"description", "linear history"}},
            QJsonObject{{"label", "Merge"},  {"description", "keeps both parents"}}}}}}}};
}

static QString runCli(const QStringList& commands, int timeoutMs = 5000,
                     QString* stderrOut = nullptr) {
    QProcess proc;
    proc.setProgram(cliBin());
    // -i is not decoration: this harness drives the REPL through a PIPE, and a
    // piped stdin with no argv prompt is a single-shot prompt now (SPEC.md,
    // "Invocation"). --interactive is the documented escape hatch for scripted
    // /command sessions, which is exactly this.
    proc.setArguments({"-i"});
    proc.setProcessEnvironment(QProcessEnvironment::systemEnvironment());
    proc.start();
    if (!proc.waitForStarted(2000)) return {};
    for (const QString& cmd : commands)
        proc.write((cmd + "\n").toUtf8());
    proc.closeWriteChannel(); // EOF on stdin → CLI's while(!in.atEnd()) loop exits
    if (!proc.waitForFinished(timeoutMs)) {
        proc.kill();
        proc.waitForFinished(1000);
    }
    if (stderrOut) *stderrOut = QString::fromUtf8(proc.readAllStandardError());
    return QString::fromUtf8(proc.readAllStandardOutput());
}

#ifdef Q_OS_UNIX
// Answers /chat/completions from its own threads, so the test thread can block
// on a CLI subprocess (QProcess::waitFor* does not pump an in-process
// StubLlmServer).  An empty *response* holds every request open.
class ThreadedStub {
public:
    explicit ThreadedStub(QByteArray response)
        : m_response(std::move(response)),
          m_stop(std::make_shared<std::atomic<bool>>(false)),
          m_received(std::make_shared<std::atomic<bool>>(false)) {
        m_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family      = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(m_fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
        ::listen(m_fd, 8);
        socklen_t len = sizeof addr;
        ::getsockname(m_fd, reinterpret_cast<sockaddr*>(&addr), &len);
        m_port = ntohs(addr.sin_port);
        m_accept = std::thread([fd = m_fd, response = m_response, stop = m_stop, received = m_received] {
            for (;;) {
                const int client = ::accept(fd, nullptr, nullptr);
                if (client < 0) return;
                std::thread([client, response, stop, received] {
                    serve(client, response, *stop, *received);
                }).detach();
            }
        });
    }
    ~ThreadedStub() {
        *m_stop = true;
        ::shutdown(m_fd, SHUT_RDWR);
        ::close(m_fd);
        m_accept.join();
    }
    QString baseUrl() const { return "http://127.0.0.1:" + QString::number(m_port) + "/v1"; }
    /// True once a request has arrived.
    bool received() const { return *m_received; }

private:
    static void serve(int client, const QByteArray& response, const std::atomic<bool>& stop,
                      std::atomic<bool>& received) {
        QByteArray buf;
        char chunk[4096];
        for (;;) {
            const ssize_t n = ::read(client, chunk, sizeof chunk);
            if (n <= 0) { ::close(client); return; }
            buf.append(chunk, n);
            const int end = buf.indexOf("\r\n\r\n");
            if (end < 0) continue;
            int length = 0;
            for (const QByteArray& line : buf.left(end).split('\n'))
                if (line.toLower().startsWith("content-length:"))
                    length = line.mid(15).trimmed().toInt();
            if (buf.size() >= end + 4 + length) break;
        }
        received = true;
        if (response.isEmpty()) {
            while (!stop) ::usleep(50000);
        } else {
            const QByteArray reply = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                "Content-Length: " + QByteArray::number(response.size()) +
                "\r\nConnection: close\r\n\r\n" + response;
            const ssize_t w = ::write(client, reply.constData(), reply.size());
            (void)w;
        }
        ::close(client);
    }

    QByteArray m_response;
    std::shared_ptr<std::atomic<bool>> m_stop;
    std::shared_ptr<std::atomic<bool>> m_received;
    int m_fd = -1;
    int m_port = 0;
    std::thread m_accept;
};

// True once *pid* no longer exists (a killed child is reaped by init).
static bool processGone(qint64 pid, int withinMs) {
    QElapsedTimer t;
    t.start();
    for (;;) {
        if (::kill(static_cast<pid_t>(pid), 0) != 0) return true;
        if (t.elapsed() >= withinMs) return false;
        QThread::msleep(20);
    }
}
#endif

// ── Test class ──────────────────────────────────────────────────────

// run_bash host= test fixtures (see the remote* tests in PengyTests).
#ifdef Q_OS_UNIX
struct RemoteStub {
    QTemporaryDir dir;
    QString argvLog, runtime, bin;
    QByteArray oldPath;
    RemoteStub() {
        bin = dir.path() + "/bin";
        argvLog = dir.path() + "/ssh-argv";
        runtime = dir.path() + "/runtime";
        QDir().mkpath(bin);
        QDir().mkpath(runtime);
        QFile::setPermissions(runtime, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        writeExec(bin + "/ssh", QString(
            "#!/bin/sh\n"
            "printf '%s\\n' \"$@\" > '%1'\n"
            "export XDG_RUNTIME_DIR='%2'\n"
            "while [ \"$1\" != \"--\" ]; do shift; done\n"
            "shift 2\n"
            // Background jobs get /dev/null stdin; pass the channel via fd 3.
            "exec 3<&0\n"
            "setsid \"$@\" <&3 3<&- &\n"
            "exec 3<&-\n"
            "wait \"$!\"\n").arg(argvLog, runtime));
        // Stub sudo: succeeds only via -A with a working askpass; a
        // password of "wrong" reproduces classic sudo's failed-auth output.
        writeExec(bin + "/sudo",
            "#!/bin/bash\n"
            "if [ \"$1\" != \"-A\" ]; then echo \"sudo: a terminal is required\" >&2; exit 1; fi\n"
            "shift\n"
            "pw=\"$(\"$SUDO_ASKPASS\")\"\n"
            "if [ \"$pw\" = wrong ]; then echo \"Sorry, try again.\" >&2; "
            "echo \"sudo: 3 incorrect password attempts\" >&2; exit 1; fi\n"
            "echo \"pw=$pw\"\n"
            "exec \"$@\"\n");
        oldPath = qgetenv("PATH");
        qputenv("PATH", bin.toUtf8() + ":" + oldPath);
    }
    ~RemoteStub() { qputenv("PATH", oldPath); }
    static void writeExec(const QString& path, const QString& body) {
        QFile f(path);
        if (f.open(QIODevice::WriteOnly)) f.write(body.toUtf8());
        f.close();
        QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    }
    int runtimeEntries() const {
        return QDir(runtime).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden).size();
    }
};

// Provider that records each prompt's host and answers from *passwords*
// (default "s3cret").
static void recordingProvider(Tools::ToolContext& ctx, QStringList* prompts,
                              const QHash<QString, QString>& passwords = {}) {
    ctx.setSudoProvider([prompts, passwords](const QString& host) {
        prompts->append(host);
        return passwords.value(host, "s3cret");
    });
}
#endif

// Windows adds run_powershell.
#ifdef Q_OS_WIN
static constexpr int kToolCount = 17;
#else
static constexpr int kToolCount = 16;
#endif

static QHash<QString, QJsonObject> fnsByName(const QJsonArray& defs) {
    QHash<QString, QJsonObject> out;
    for (const QJsonValue& v : defs) {
        QJsonObject fn = v.toObject()["function"].toObject();
        out.insert(fn["name"].toString(), fn);
    }
    return out;
}

class PengyTests : public QObject {
    Q_OBJECT

private:
    QTemporaryDir m_xdgDir; // test-isolated config directory

private slots:
    // ── Test lifecycle ───────────────────────────────────────────────

    void initTestCase() {
        QVERIFY(m_xdgDir.isValid());
        // Override XDG config home so tests don't read/write ~/.config/pengy.
        // PENGY_CONFIG_DIR outranks it, so an ambient value would point the
        // whole suite back at the real config -- drop it first.
        qunsetenv("PENGY_CONFIG_DIR");
        qputenv("XDG_CONFIG_HOME", m_xdgDir.path().toUtf8());
        QDir(m_xdgDir.path()).mkpath("pengy");

        // The resolution order itself, before anything depends on it.
        setConfigDir("");
        qputenv("PENGY_CONFIG_DIR", QByteArray("/tmp/pengy-env-probe"));
        QCOMPARE(pengyConfigDirPath(), QString("/tmp/pengy-env-probe"));
        qputenv("PENGY_CONFIG_DIR", QByteArray("~/pengy-tilde-probe"));
        QCOMPARE(pengyConfigDirPath(), QDir::homePath() + "/pengy-tilde-probe");
        qunsetenv("PENGY_CONFIG_DIR");
        QCOMPARE(pengyConfigDirPath(), m_xdgDir.path() + "/pengy");
    }

    // The CLI's queue of messages typed while a turn runs: FIFO for sending, LIFO
    // for recall, and a held flag that parks it after Ctrl-C. The thread and the
    // prompt wiring live in cli/main.cpp; this is the state machine they share.
    void cliInputQueueSemantics() {
        InputQueue q;
        QVERIFY(q.isEmpty());
        QVERIFY(!q.isHeld());
        QVERIFY(q.takeOldest().isNull());
        QVERIFY(q.takeNewest().isNull());

        q.enqueue("first");
        q.enqueue("second");
        q.enqueue("third");
        QCOMPARE(q.len(), 3);
        QCOMPARE(q.takeOldest(), QString("first"));   // a finished turn sends this
        QCOMPARE(q.takeNewest(), QString("third"));   // Up recalls this
        QCOMPARE(q.takeOldest(), QString("second"));
        QVERIFY(q.isEmpty());

        // A stray Enter queues nothing.
        q.enqueue("");
        q.enqueue("   \n ");
        QVERIFY(q.isEmpty());

        // Parked by Ctrl-C; typing again un-parks.
        q.enqueue("parked");
        q.setHeld(true);
        QVERIFY(q.isHeld());
        q.enqueue("fresh");
        QVERIFY(!q.isHeld());
        q.setHeld(true);
        q.clear();
        QVERIFY(q.isEmpty());
        QVERIFY(!q.isHeld());

        // Previews: first line only, elided, marked.
        q.enqueue("read the logs\nand then summarise");
        q.enqueue(QString(200, 'x'));
        const QStringList p = q.previews(20);
        QCOMPARE(p.at(0), QString("read the logs"));
        QCOMPARE(p.at(1).size(), 20);
        QVERIFY(p.at(1).endsWith(QChar(0x2026)));
        QCOMPARE(q.previews(0).at(1).size(), 200);
    }

    void cleanupTestCase() {        qunsetenv("XDG_CONFIG_HOME");
    }

    void init() {
        // Fresh config/chat state before each test. Chats live one per file in
        // pengy/chats/, so the whole directory goes; chats.json is the legacy
        // store, which is still read and so must be cleared too.
        QDir(m_xdgDir.path() + "/pengy/chats").removeRecursively();
        QFile(m_xdgDir.path() + "/pengy/chats.json").remove();
        QFile(m_xdgDir.path() + "/pengy/settings.json").remove();
        QFile(m_xdgDir.path() + "/pengy/models_cache.json").remove();
    }

    // ── CLI display sanitisation ──────────────────────────────────

    void sanitizeDisplayStripsAnsiAndControl() {
        // CSI color codes are removed.
        QCOMPARE(sanitizeDisplay(QStringLiteral("\x1b[31mred\x1b[0m")), QStringLiteral("red"));
        // C0 control (other than \n, \t) and DEL are dropped. Build with QChar
        // to avoid C++ hex-escape greediness (e.g. "\x00b" would be 0x0b).
        {
            QString in;
            in += QLatin1Char('a'); in += QChar(0x00); in += QLatin1Char('b');
            in += QChar(0x07); in += QLatin1Char('c'); in += QChar(0x1f); in += QLatin1Char('d');
            QCOMPARE(sanitizeDisplay(in), QStringLiteral("abcd"));
        }
        // \n and \t survive.
        QCOMPARE(sanitizeDisplay(QStringLiteral("line1\nline2\tend")), QStringLiteral("line1\nline2\tend"));
        // A bracketed path (the original rich-MarkupError trigger) is untouched.
        QCOMPARE(sanitizeDisplay(QStringLiteral("FAIL: [tests/test.cpp(9)]")), QStringLiteral("FAIL: [tests/test.cpp(9)]"));
        // OSC title sequence is dropped (ESC ] ... BEL).
        {
            QString in;
            in += QLatin1Char('a'); in += QChar(0x1b); in += QLatin1Char(']');
            in += QStringLiteral("0;evil"); in += QChar(0x07); in += QLatin1Char('b');
            QCOMPARE(sanitizeDisplay(in), QStringLiteral("ab"));
        }
        // Consecutive escapes are all removed.
        QCOMPARE(sanitizeDisplay(QStringLiteral("\x1b[1m\x1b[35mhi\x1b[0m")), QStringLiteral("hi"));
        // Emoji (a UTF-16 surrogate pair) must pass through untouched.
        QCOMPARE(sanitizeDisplay(QStringLiteral("🔧 Tool 🐧")), QStringLiteral("🔧 Tool 🐧"));
        QCOMPARE(sanitizeDisplay(QStringLiteral("line\n☀️ done")), QStringLiteral("line\n☀️ done"));
    }

    // ── Config ──────────────────────────────────────────────────────

    void configDefaultValues() {
        Config c;
        // Local-first on purpose: Ollama's port, no key, and no model (a local
        // server ships none of its own).
        QCOMPARE(c.baseUrl, "http://127.0.0.1:11434/v1");
        QVERIFY(!c.baseUrl.contains("openai"));
        QCOMPARE(c.apiKey, "");
        QCOMPARE(c.model, "");
        QCOMPARE(c.toolConfirmation, "none");
        QCOMPARE(c.uiScale, 100);
        QCOMPARE(c.toolTimeout, 300);
        QCOMPARE(c.llmTimeout, 300);
        QCOMPARE(c.contextKeepTurns, 0);
        QVERIFY(c.apiKey.isEmpty());
    }

    void configJsonRoundTrip() {
        Config c;
        c.baseUrl = "http://localhost:8080/v1";
        c.apiKey = "sk-test";
        c.model = "llama3";
        c.toolConfirmation = "safe";
        c.contextKeepTurns = 5;
        c.uiScale = 150;
        c.userAgent = "TestAgent/1.0";
        c.toolTimeout = 120;

        QJsonObject json = c.toJson();
        Config c2 = Config::fromJson(json);

        QCOMPARE(c2.baseUrl, c.baseUrl);
        QCOMPARE(c2.apiKey, c.apiKey);
        QCOMPARE(c2.model, c.model);
        QCOMPARE(c2.toolConfirmation, c.toolConfirmation);
        QCOMPARE(c2.contextKeepTurns, c.contextKeepTurns);
        QCOMPARE(c2.uiScale, c.uiScale);
        QCOMPARE(c2.userAgent, c.userAgent);
        QCOMPARE(c2.toolTimeout, c.toolTimeout);
    }

    void configTimestampsInProviderViewRoundTrips() {
        Config c;
        // Default on: the shipped behaviour when the feature is cache-neutral
        // (design doc §5 measurement).
        QCOMPARE(c.timestampsInProviderView, QString("tools"));
        c.timestampsInProviderView = "off";
        const QJsonObject o = c.toJson();
        QCOMPARE(o["timestamps_in_provider_view"].toString(), QString("off"));
        const Config c2 = Config::fromJson(o);
        QCOMPARE(c2.timestampsInProviderView, QString("off"));
        // Missing key -> default (older config files).
        QJsonObject minimal{{"model", "m"}};
        QCOMPARE(Config::fromJson(minimal).timestampsInProviderView, QString("tools"));
        // A typed key must never leak into extraSettings.
        QVERIFY(!c2.extraSettings.contains("timestamps_in_provider_view"));
    }

    void configPreservesOtherEditionSettings() {
        QJsonObject o{{"context_window", 262144},
            {"context_windows", QJsonObject{{"fast", 1048576}, {"constrained", 131072}}},
            {"compact_at_percent", 75}, {"empty_reply_thinking_off", "reasoning_effort"},
            {"future_setting", QJsonObject{{"keep", true}}}};
        Config c = Config::fromJson(o);
        c.model = "local";
        const auto saved = c.toJson();
        for (auto it = o.begin(); it != o.end(); ++it) QCOMPARE(saved[it.key()], it.value());
        QCOMPARE(saved["model"].toString(), QString("local"));
    }

    void configFromJsonPartial() {
        QJsonObject json{{"api_key", "sk-test"}, {"model", "custom-model"}};
        Config c = Config::fromJson(json);
        QCOMPARE(c.apiKey, "sk-test");
        QCOMPARE(c.model, "custom-model");
        QCOMPARE(c.baseUrl, "http://127.0.0.1:11434/v1");
        QCOMPARE(c.toolConfirmation, "none");
        QCOMPARE(c.uiScale, 100);
        QCOMPARE(c.toolTimeout, 300);
        QCOMPARE(c.llmTimeout, 300);
    }

    void configFromJsonEmpty() {
        Config c = Config::fromJson(QJsonObject());
        Config d;
        QCOMPARE(c.baseUrl, d.baseUrl);
        QCOMPARE(c.model, d.model);
        QCOMPARE(c.toolConfirmation, d.toolConfirmation);
        QCOMPARE(c.uiScale, d.uiScale);
    }

    void configToJsonHasAllFields() {
        Config c;
        QJsonObject json = c.toJson();
        QVERIFY(json.contains("base_url"));
        QVERIFY(json.contains("api_key"));
        QVERIFY(json.contains("model"));
        QVERIFY(json.contains("system_message"));
        QVERIFY(json.contains("tool_confirmation"));
        QVERIFY(json.contains("context_keep_turns"));
        QVERIFY(json.contains("ui_scale"));
        QVERIFY(json.contains("user_agent"));
        QVERIFY(json.contains("tool_timeout"));
    }

    void configRenderReplacesAllPlaceholders() {
        QString tmpl = "Date: {date}, User: {username}, Host: {hostname}, OS: {osinfo}";
        QString result = configRenderSystemMessage(tmpl);
        QVERIFY(!result.contains("{date}"));
        QVERIFY(!result.contains("{username}"));
        QVERIFY(!result.contains("{hostname}"));
        QVERIFY(!result.contains("{osinfo}"));
    }

    void configRenderNoPlaceholders() {
        QCOMPARE(configRenderSystemMessage("Hello, world!"), "Hello, world!");
    }

    void configRenderEmpty() {
        QCOMPARE(configRenderSystemMessage(""), "");
    }

    void configRenderContainsOsInfo() {
        QString result = configRenderSystemMessage("{osinfo}");
        QVERIFY(result.contains(QSysInfo::currentCpuArchitecture()));
    }

    void configFileSaveAndLoad() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QString path = dir.path() + "/settings.json";
        Config c;
        c.baseUrl = "http://test:1234/v1";
        c.apiKey = "sk-round-trip";
        c.model = "test-model";
        QByteArray json = QJsonDocument(c.toJson()).toJson(QJsonDocument::Indented);
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(json);
        f.close();

        QFile f2(path);
        QVERIFY(f2.open(QIODevice::ReadOnly));
        Config c2 = Config::fromJson(QJsonDocument::fromJson(f2.readAll()).object());
        QCOMPARE(c2.baseUrl, "http://test:1234/v1");
        QCOMPARE(c2.apiKey, "sk-round-trip");
        QCOMPARE(c2.model, "test-model");
    }

    // ── Persistent model-list cache ───────────────────────────────

    void modelCacheRoundTrip() {
        QCOMPARE(modelCacheForBaseUrl("https://api.openai.com/v1"), QStringList());

        QVERIFY(modelCacheSave("https://api.openai.com/v1",
                               {"gpt-4o-mini", "gpt-4o"}));

        QStringList got = modelCacheForBaseUrl("https://api.openai.com/v1");
        QCOMPARE(got, (QStringList{"gpt-4o", "gpt-4o-mini"}));
        // trailing slash / case are normalised away
        QCOMPARE(modelCacheForBaseUrl("HTTPS://api.openai.com/v1/"), got);
        // a different endpoint is never offered
        QCOMPARE(modelCacheForBaseUrl("http://localhost:8080/v1"), QStringList());
    }

    void modelCacheCorruptFileQuarantined() {
        QString cachePath = pengyConfigDirPath() + "/models_cache.json";
        { QFile f(cachePath); f.open(QIODevice::WriteOnly); f.write("{not json"); }

        QCOMPARE(modelCacheForBaseUrl("https://api.openai.com/v1"), QStringList());
        QVERIFY(!QFile::exists(cachePath));
        bool foundBackup = false;
        QDir dir(pengyConfigDirPath());
        for (const QString& name : dir.entryList(QDir::Files))
            if (name.startsWith("models_cache.json.corrupt-"))
                foundBackup = true;
        QVERIFY(foundBackup);
    }

    // ── ChatManager: cleanDanglingToolCalls ─────────────────────────

    void cleanNoToolCallsUnchanged() {
        QJsonArray msgs{userMsg("hi"), assistantMsg("hello")};
        QJsonArray cleaned = cleanDanglingToolCalls(msgs);
        QCOMPARE(cleaned.size(), 2);
    }

    void cleanCompleteToolCallUnchanged() {
        QJsonArray msgs{
            userMsg("do something"),
            assistantWithTools({"tc-1"}),
            toolMsg("tc-1", "result"),
            assistantMsg("done")
        };
        QJsonArray cleaned = cleanDanglingToolCalls(msgs);
        QCOMPARE(cleaned.size(), 4);
        QCOMPARE(cleaned[2].toObject()["role"].toString(), "tool");
        QCOMPARE(cleaned[2].toObject()["content"].toString(), "result");
    }

    void cleanDanglingSynthesizesCancelled() {
        QJsonArray msgs{
            userMsg("do something"),
            assistantWithTools({"tc-1"}),
            userMsg("next question")
        };
        QJsonArray cleaned = cleanDanglingToolCalls(msgs);
        QCOMPARE(cleaned.size(), 4);
        QCOMPARE(cleaned[2].toObject()["role"].toString(), "tool");
        QCOMPARE(cleaned[2].toObject()["tool_call_id"].toString(), "tc-1");
        QVERIFY(cleaned[2].toObject()["content"].toString().contains("cancelled"));
    }

    void cleanOrphanToolMessageDropped() {
        QJsonArray msgs{
            userMsg("hi"),
            toolMsg("orphan-id", "stale result"),
            assistantMsg("hello")
        };
        QJsonArray cleaned = cleanDanglingToolCalls(msgs);
        QCOMPARE(cleaned.size(), 2);
        QCOMPARE(cleaned[0].toObject()["role"].toString(), "user");
        QCOMPARE(cleaned[1].toObject()["role"].toString(), "assistant");
    }

    void cleanMultipleToolCallsPartialResults() {
        QJsonArray msgs{
            userMsg("do two things"),
            assistantWithTools({"tc-1", "tc-2"}),
            toolMsg("tc-1", "result 1")
        };
        QJsonArray cleaned = cleanDanglingToolCalls(msgs);
        QCOMPARE(cleaned.size(), 4);
        QCOMPARE(cleaned[2].toObject()["tool_call_id"].toString(), "tc-1");
        QCOMPARE(cleaned[3].toObject()["role"].toString(), "tool");
        QCOMPARE(cleaned[3].toObject()["tool_call_id"].toString(), "tc-2");
        QVERIFY(cleaned[3].toObject()["content"].toString().contains("cancelled"));
    }

    void cleanMultipleToolCallsAllSatisfied() {
        QJsonArray msgs{
            assistantWithTools({"tc-1", "tc-2", "tc-3"}),
            toolMsg("tc-1", "r1"),
            toolMsg("tc-2", "r2"),
            toolMsg("tc-3", "r3")
        };
        QJsonArray cleaned = cleanDanglingToolCalls(msgs);
        QCOMPARE(cleaned.size(), 4);
    }

    void cleanEmptyMessages() {
        QJsonArray cleaned = cleanDanglingToolCalls(QJsonArray());
        QVERIFY(cleaned.isEmpty());
    }

    // ── ChatManager: elideOldToolResults ────────────────────────────

    void elideKeepZeroReturnsAll() {
        QJsonArray msgs{
            userMsg("q1"),
            assistantWithTools({"tc-1"}),
            toolMsg("tc-1", "long result data"),
            assistantMsg("done")
        };
        QJsonArray elided = elideOldToolResults(msgs, 0);
        QCOMPARE(elided.size(), msgs.size());
        QCOMPARE(elided[2].toObject()["content"].toString(), "long result data");
    }

    void elideKeepsRecentTurnIntact() {
        QJsonArray msgs{
            userMsg("old question"),
            assistantWithTools({"tc-old"}),
            toolMsg("tc-old", "old tool output"),
            assistantMsg("old answer"),
            userMsg("new question"),
            assistantWithTools({"tc-new"}),
            toolMsg("tc-new", "new tool output"),
            assistantMsg("new answer")
        };
        QJsonArray elided = elideOldToolResults(msgs, 1);
        QVERIFY(elided[2].toObject()["content"].toString().contains("elided"));
        QCOMPARE(elided[6].toObject()["content"].toString(), "new tool output");
    }

    void elideNoUserMessagesReturnsAll() {
        QJsonArray msgs{assistantMsg("system init")};
        QJsonArray elided = elideOldToolResults(msgs, 1);
        QCOMPARE(elided.size(), 1);
    }

    void elideKeepAllTurns() {
        QJsonArray msgs{
            userMsg("q1"), toolMsg("tc-1", "result 1"),
            userMsg("q2"), toolMsg("tc-2", "result 2")
        };
        QJsonArray elided = elideOldToolResults(msgs, 10);
        QCOMPARE(elided[1].toObject()["content"].toString(), "result 1");
        QCOMPARE(elided[3].toObject()["content"].toString(), "result 2");
    }

    void elideNonToolNeverModified() {
        QJsonArray msgs{
            userMsg("old"), assistantMsg("old answer"),
            userMsg("new"), assistantMsg("new answer")
        };
        QJsonArray elided = elideOldToolResults(msgs, 1);
        QCOMPARE(elided[1].toObject()["content"].toString(), "old answer");
    }

    // ── ChatManager: messagesRedactLast ─────────────────────────────

    void redactEmptyIsNoop() {
        QVERIFY(messagesRedactLast(QJsonArray()).isEmpty());
    }

    void redactPopsPlainFinalResponse() {
        QJsonArray msgs{userMsg("hello"), assistantMsg("hi there")};
        QJsonArray redacted = messagesRedactLast(msgs);
        QCOMPARE(redacted.size(), 1);
        QCOMPARE(redacted[0].toObject()["role"].toString(), "user");
    }

    void redactSingleToolCallRemovesWholeRound() {
        // Popping the last (and only) tool result of a round strikes it
        // from its assistant's tool_calls array; since nothing is left of
        // that assistant message, it's dropped too rather than left as a
        // dangling stub that redaction could never get past.
        QJsonArray msgs{
            userMsg("hello"),
            assistantWithTools({"tc-1"}),
            toolMsg("tc-1", "file contents")
        };
        QJsonArray redacted = messagesRedactLast(msgs);
        QCOMPARE(redacted.size(), 1);
        QCOMPARE(redacted[0].toObject()["role"].toString(), "user");
    }

    void redactOneOfTwoToolCallsKeepsSibling() {
        QJsonArray msgs{
            userMsg("hello"),
            assistantWithTools({"tc-1", "tc-2"}),
            toolMsg("tc-1", "result1"),
            toolMsg("tc-2", "result2")
        };
        QJsonArray redacted = messagesRedactLast(msgs);
        QCOMPARE(redacted.size(), 3);
        QJsonArray remainingCalls = redacted[1].toObject()["tool_calls"].toArray();
        QCOMPARE(remainingCalls.size(), 1);
        QCOMPARE(remainingCalls[0].toObject()["id"].toString(), "tc-1");
        QCOMPARE(redacted[2].toObject()["tool_call_id"].toString(), "tc-1");
        QCOMPARE(redacted[2].toObject()["content"].toString(), "result1");
    }

    void redactRepeatedCallsWalkBackToEmpty() {
        QJsonArray msgs{
            userMsg("hello"),
            assistantWithTools({"tc-1"}),
            toolMsg("tc-1", "file contents")
        };
        QJsonArray step1 = messagesRedactLast(msgs);
        QCOMPARE(step1.size(), 1);
        QJsonArray step2 = messagesRedactLast(step1);
        QVERIFY(step2.isEmpty());
        // Calling again on an already-empty array must not crash.
        QJsonArray step3 = messagesRedactLast(step2);
        QVERIFY(step3.isEmpty());
    }

    void redactDoesNotMutateInput() {
        QJsonArray original{userMsg("a"), assistantMsg("b")};
        QJsonArray originalCopy = original;
        messagesRedactLast(original);
        QCOMPARE(original.size(), 2);
        QCOMPARE(original, originalCopy);
    }

    // ── ChatManager: chatAddUsage ────────────────────────────────────

    void addUsageCreatesAndAccumulates() {
        QJsonObject chat = chatCreate("Test");
        QVERIFY(!chat.contains("usage") || chat["usage"].toObject().isEmpty());

        QJsonObject usage1{{"prompt_tokens", 10}, {"completion_tokens", 5}, {"total_tokens", 15}};
        chat = chatAddUsage(chat, usage1);
        QCOMPARE(chat["usage"].toObject()["total_tokens"].toInt(), 15);

        QJsonObject usage2{{"prompt_tokens", 20}, {"completion_tokens", 8}, {"total_tokens", 28}};
        chat = chatAddUsage(chat, usage2);
        QJsonObject totals = chat["usage"].toObject();
        QCOMPARE(totals["prompt_tokens"].toInt(), 30);
        QCOMPARE(totals["completion_tokens"].toInt(), 13);
        QCOMPARE(totals["total_tokens"].toInt(), 43);

        chatDelete(chat["id"].toString());
    }

    // ── ChatManager: delete trims legacy + no resurrection ──────────

    void chatDeleteTrimsLegacyAndPreventsResurrection() {
        QString legacy = m_xdgDir.path() + "/pengy/chats.json";
        QJsonArray seed;
        seed.append(QJsonObject{{"id","old-1"},{"title","OLD"},
                                {"messages",QJsonArray()},{"created_at","2020-01-01T00:00:00"}});
        seed.append(QJsonObject{{"id","old-2"},{"title","KEEP"},
                                {"messages",QJsonArray()},{"created_at","2020-01-02T00:00:00"}});
        QFile f(legacy);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(QJsonDocument(seed).toJson(QJsonDocument::Indented));
        f.close();

        // Import makes both visible.
        chatsLoadIndex();
        QVERIFY(!chatGet("old-1").isEmpty());
        QVERIFY(!chatGet("old-2").isEmpty());

        // Delete old-1: it must also be trimmed out of the legacy seed.
        QVERIFY(chatDelete("old-1"));
        QFile lf(legacy);
        QVERIFY(lf.open(QIODevice::ReadOnly));
        QJsonArray after = QJsonDocument::fromJson(lf.readAll()).array();
        lf.close();
        bool stillInLegacy = false;
        for (const QJsonValue& v : after)
            if (v.toObject()["id"].toString() == "old-1") stillInLegacy = true;
        QVERIFY(!stillInLegacy);

        // Simulate index loss: rebuilding must re-run the legacy import, but
        // old-1 was trimmed out, so it stays gone.
        QFile::remove(m_xdgDir.path() + "/pengy/chats/index.json");
        QJsonArray idx = chatsLoadIndex();
        bool hasOld = false, hasKeep = false;
        for (const QJsonValue& v : idx) {
            QString title = v.toObject()["title"].toString();
            if (title == "OLD") hasOld = true;
            if (title == "KEEP") hasKeep = true;
        }
        QVERIFY(!hasOld);
        QVERIFY(hasKeep);
        QVERIFY(chatGet("old-1").isEmpty());
    }

    // ── Tools: classification ───────────────────────────────────────

    void readonlyToolsCorrect() {
        QVERIFY(Tools::isReadOnly("read_file"));
        QVERIFY(Tools::isReadOnly("read_image"));
        QVERIFY(Tools::isReadOnly("read_multiple_files"));
        QVERIFY(Tools::isReadOnly("directory_tree"));
        QVERIFY(Tools::isReadOnly("search_content"));
        QVERIFY(Tools::isReadOnly("web_search"));
        QVERIFY(Tools::isReadOnly("fetch_url"));
    }

    void applyChangesIsRegisteredAndWriteOnly() {
        bool found = false;
        for (const auto& v : Tools::toolDefinitions()) {
            if (v.toObject()["function"].toObject()["name"].toString() == "apply_changes") found = true;
        }
        QVERIFY(found);
        QVERIFY(!Tools::isReadOnly("apply_changes"));
    }

    void writeToolsNotReadonly() {
        QVERIFY(!Tools::isReadOnly("write_file"));
        QVERIFY(!Tools::isReadOnly("replace_in_file"));
        QVERIFY(!Tools::isReadOnly("run_bash"));
        QVERIFY(!Tools::isReadOnly("run_python"));
        QVERIFY(!Tools::isReadOnly("download_file"));
    }

    void unknownToolNotReadonly() {
        QVERIFY(!Tools::isReadOnly("nonexistent_tool"));
        QVERIFY(!Tools::isReadOnly(""));
    }

    // ── Tools: Windows surface (run_powershell) ─────────────────────

    void posixToolSurfaceUnchanged() {
        const QJsonArray& base = Tools::baseToolDefinitions();
        QCOMPARE(Tools::platformTools(base, false, QString(), false), base);
        auto fns = fnsByName(base);
        QVERIFY(!fns.contains("run_powershell"));
        QCOMPARE(fns["run_bash"]["parameters"].toObject()["required"].toArray(), QJsonArray{"command"});
    }

    void windowsToolSurface() {
        const QJsonArray& base = Tools::baseToolDefinitions();
        const QJsonArray before = base;
        QJsonArray win = Tools::platformTools(base, true, "PowerShell 7", false);
        QStringList names;
        for (const QJsonValue& v : win) names << v.toObject()["function"].toObject()["name"].toString();
        QCOMPARE(names.count("run_powershell"), 1);
        QCOMPARE(names.count("run_bash"), 1);
        QCOMPARE(names.indexOf("run_powershell") + 1, names.indexOf("run_bash"));
        QCOMPARE(win.size(), base.size() + 1);
        auto fns = fnsByName(win);
        QCOMPARE(fns["run_bash"]["parameters"].toObject()["required"].toArray(), (QJsonArray{"command", "host"}));
        QVERIFY(fns["run_bash"]["description"].toString().contains("remote"));
        // No other schema may send the model to run_bash for local work.
        for (auto it = fns.cbegin(); it != fns.cend(); ++it) {
            if (it.key() == "run_bash" || it.key() == "run_powershell") continue;
            QVERIFY2(!it.value()["description"].toString().contains("run_bash"), qPrintable(it.key()));
        }
        QCOMPARE(base, before);  // the shared base list is not mutated
    }

    void powershellWording() {
        auto desc = [](const QString& label, bool admin) {
            return fnsByName(Tools::platformTools(Tools::baseToolDefinitions(), true, label, admin))
                ["run_powershell"]["description"].toString();
        };
        QString admin = desc("PowerShell 7", true);
        QString user = desc("Windows PowerShell 5.1", false);
        QVERIFY(admin.contains("running as Administrator") && !admin.contains("NOT running"));
        QVERIFY(user.contains("NOT running as Administrator"));
        QVERIFY(user.contains("Start-Process -Verb RunAs"));
        QVERIFY(user.contains("5.1") && user.contains("&&"));
        QVERIFY(!admin.contains("&&"));
    }

    void powershellLabels() {
        QCOMPARE(Tools::powershellLabel("C:\\Program Files\\PowerShell\\7\\pwsh.exe"), QString("PowerShell 7"));
        QCOMPARE(Tools::powershellLabel("/usr/bin/pwsh"), QString("PowerShell 7"));
        QCOMPARE(Tools::powershellLabel("C:\\Windows\\System32\\WindowsPowerShell\\v1.0\\powershell.exe"),
                 QString("Windows PowerShell 5.1"));
    }

    void localRunBashRejectedOnWindows() {
        QString e = Tools::windowsLocalRunBashError(true, QString());
        QVERIFY(e.startsWith("Error") && e.contains("run_powershell"));
        QVERIFY(Tools::windowsLocalRunBashError(true, "web1").isEmpty());
        QVERIFY(Tools::windowsLocalRunBashError(false, QString()).isEmpty());
    }

    void runPowershellMissingExecutable() {
        QString r = Tools::runPowershellWith(QString(), QJsonObject{{"command", "Get-Date"}});
        QVERIFY2(r.contains("PowerShell was not found"), qPrintable(r));
    }

    void powershellPreludeQuoting() {
        // One argv element on Windows: embedded double quotes are the fragile part.
        QString prelude = Tools::powershellPrelude("C:\\Users\\o'brien\\x.ps1");
        QVERIFY(!prelude.contains('"'));
        QVERIFY(prelude.contains("'C:\\Users\\o''brien\\x.ps1'"));
    }

    void ansiSequencesAreStripped() {
        // pwsh colours error records even into a pipe, and OutputRendering=PlainText
        // only suppresses it from 7.5: 7.4.6 sends ESC[31;1mWrite-Error: ... (measured
        // 2026-11-11). The capture path strips it whatever version is installed.
        QCOMPARE(Tools::stripAnsi(QString("\x1b[31;1mWrite-Error: \x1b[31;1mbad\x1b[0m")),
                 QString("Write-Error: bad"));
        QCOMPARE(Tools::stripAnsi(QString("x\x1b]8;;http://example.com\x07link\x1b]8;;\x07y")),
                 QString("xlinky"));
        QCOMPARE(Tools::stripAnsi(QString("a\x1b[Kb")), QString("ab"));
        QCOMPARE(Tools::stripAnsi(QString("trail\x1b")), QString("trail"));
        QCOMPARE(Tools::stripAnsi(QString("plain\ttab\nnext")), QString("plain\ttab\nnext"));
    }

    // Live: drive the real prelude through pwsh when it is installed.
    void runPowershellLive() {
        const QString pwsh = QStandardPaths::findExecutable("pwsh");
        if (pwsh.isEmpty()) QSKIP("pwsh not installed");
        auto run = [&](const QString& cmd, const QString& cwd = QString()) {
            QJsonObject args{{"command", cmd}};
            if (!cwd.isEmpty()) args["cwd"] = cwd;
            return Tools::runPowershellWith(pwsh, args);
        };

        QTemporaryDir tmp;
        QString d = tmp.path() + QString::fromUtf8("/dir with späce");
        QVERIFY(QDir().mkpath(d));
        QString out = run(QString::fromUtf8("\"héllo ✓\"\nif ($true) {\n  (Get-Location).Path\n}"), d);
        QVERIFY2(out.contains(QString::fromUtf8("héllo ✓")) && out.contains(d), qPrintable(out));
        QVERIFY2(!out.contains("[Exit code"), qPrintable(out));

        out = run("Write-Error 'bad'");
        QVERIFY2(!out.contains("\x1b[") && out.contains("bad"), qPrintable(out));
        // Raw console writes bypass OutputRendering on every version, so this is
        // the version-independent proof that the capture path strips ANSI.
        out = run(QString("$e = [char]27; [Console]::Out.Write(\"$e[31mred$e[0m done`n\")"));
        QVERIFY2(!out.contains(QChar(0x1b)) && out.contains("red done"), qPrintable(out));
        out = run("throw \"boom\"");
        QVERIFY2(out.contains("boom") && out.contains("[Exit code: 1]"), qPrintable(out));
        out = run("if ($true) {");
        QVERIFY2(out.contains("Missing closing") && out.contains("[Exit code: 1]"), qPrintable(out));
        QVERIFY(run("exit 7").contains("[Exit code: 7]"));

        auto scripts = []() {
            return QDir(QDir::tempPath()).entryList({"pengy-*.ps1"}, QDir::Files);
        };
        const QStringList before = scripts();
        Tools::setTimeout(2);
        out = run("Start-Sleep -Seconds 30");
        Tools::setTimeout(300);
        QVERIFY2(out.contains("timed out"), qPrintable(out));
        for (const QString& f : scripts()) QVERIFY2(before.contains(f), qPrintable(f));
    }

    // ── Tools: definitions ──────────────────────────────────────────

    void toolDefinitionsHasSixteen() {
        QCOMPARE(Tools::toolDefinitions().size(), kToolCount);
    }

    void toolDefinitionsAllFunctionType() {
        for (const QJsonValue& v : Tools::toolDefinitions()) {
            QCOMPARE(v.toObject()["type"].toString(), "function");
        }
    }

    void toolDefinitionsUniqueNames() {
        QSet<QString> names;
        for (const QJsonValue& v : Tools::toolDefinitions()) {
            names.insert(v.toObject()["function"].toObject()["name"].toString());
        }
        QCOMPARE(names.size(), kToolCount);
    }

    void toolDefinitionsAllHaveRequired() {
        for (const QJsonValue& v : Tools::toolDefinitions()) {
            QJsonObject fn = v.toObject()["function"].toObject();
            QVERIFY(!fn["name"].toString().isEmpty());
            QVERIFY(!fn["description"].toString().isEmpty());
            QJsonObject params = fn["parameters"].toObject();
            QCOMPARE(params["type"].toString(), "object");
            QVERIFY(!params["required"].toArray().isEmpty());
        }
    }

    void toolDefinitionsSerializesToJson() {
        QJsonArray defs = Tools::toolDefinitions();
        QByteArray json = QJsonDocument(defs).toJson();
        QJsonDocument parsed = QJsonDocument::fromJson(json);
        QVERIFY(parsed.isArray());
        QCOMPARE(parsed.array().size(), 16);
    }

    // ── Tools: read_file ────────────────────────────────────────────

    void readFileExisting() {
        QTemporaryDir dir;
        QString path = dir.path() + "/test.txt";
        QFile f(path);
        f.open(QIODevice::WriteOnly);
        f.write("hello world");
        f.close();

        QString result = Tools::execute("read_file", QJsonObject{{"path", path}});
        QCOMPARE(result, "hello world");
    }

    void readFileNotFound() {
        QString result = Tools::execute("read_file",
            QJsonObject{{"path", "/tmp/pengy_nonexistent_file_12345.txt"}});
        QVERIFY(result.contains("not found") || result.contains("Not found"));
    }

    // offset/limit page through a file; the header states where you are so the
    // model can request the next page.  Mirrors Python's
    // test_read_file_offset_and_limit and Rust's read_file_offset_and_limit.
    void readFileOffsetAndLimit() {
        QTemporaryDir dir;
        QString path = dir.path() + "/many.txt";
        QStringList body;
        for (int i = 1; i <= 20; ++i) body << QString("line %1").arg(i);
        { QFile f(path); f.open(QIODevice::WriteOnly);
          f.write(body.join("\n").toUtf8()); }

        auto call = [&](const QJsonObject& extra) {
            QJsonObject a{{"path", path}};
            for (auto it = extra.begin(); it != extra.end(); ++it) a[it.key()] = it.value();
            return Tools::execute("read_file", a);
        };

        QStringList ranged = call({{"offset", 5}, {"limit", 3}}).split('\n');
        QCOMPARE(ranged[0], QString("[Lines 5-7 of 20 in %1]").arg(path));
        QCOMPARE(ranged.mid(1), QStringList({"line 5", "line 6", "line 7"}));

        // limit alone starts at line 1; offset alone runs to the end.
        QCOMPARE(call({{"limit", 2}}).split('\n').mid(1),
                 QStringList({"line 1", "line 2"}));
        QCOMPARE(call({{"offset", 19}}).split('\n').mid(1),
                 QStringList({"line 19", "line 20"}));

        // A limit past the end clamps instead of erroring.
        QCOMPARE(call({{"offset", 19}, {"limit", 100}}).split('\n')[0],
                 QString("[Lines 19-20 of 20 in %1]").arg(path));

        // No offset/limit keeps the plain whole-file behaviour (no header).
        QVERIFY(call({}).startsWith("line 1"));
    }

    // Files truncate from the head, not the middle: the head holds imports and
    // declarations, and unlike a log the rest can be paged to.  Mirrors Python's
    // test_read_file_truncates_from_head_with_continuation.
    void readFileTruncatesFromHeadWithContinuation() {
        QTemporaryDir dir;
        QString path = dir.path() + "/big.txt";
        QStringList body;
        for (int i = 1; i <= 5000; ++i) body << QString("line %1").arg(i);
        { QFile f(path); f.open(QIODevice::WriteOnly); f.write(body.join("\n").toUtf8()); }

        Tools::setToolOutputMaxChars(2000);
        QString result = Tools::execute("read_file", QJsonObject{{"path", path}});
        Tools::setToolOutputMaxChars(250000);

        QStringList lines = result.split('\n');
        QString header = lines.takeFirst();

        // No middle gap — content runs contiguously from line 1.
        QVERIFY2(!result.contains("snipped"), qPrintable(header));
        QCOMPARE(lines.first(), QString("line 1"));
        QVERIFY2(header.contains("of 5000 in"), qPrintable(header));
        QVERIFY2(header.contains("output limit reached"), qPrintable(header));

        // The stated continuation offset is the next unseen line.
        int lastShown = lines.last().split(' ').at(1).toInt();
        int offset = header.section("offset=", 1).section(' ', 0, 0).toInt();
        QCOMPARE(offset, lastShown + 1);
    }

    // run_bash output keeps head+tail: the command echo is at the start and the
    // error that matters is usually at the end.
    void commandOutputStaysTailBiased() {
        QStringList body;
        for (int i = 1; i <= 5000; ++i) body << QString("line %1").arg(i);
        QString text = body.join("\n");

        Tools::setToolOutputMaxChars(2000);
        QString out = Tools::snipMiddleForTest(text);
        Tools::setToolOutputMaxChars(250000);

        QVERIFY(out.startsWith("line 1"));
        QVERIFY(out.trimmed().endsWith("line 5000"));
        QVERIFY(out.contains("snipped"));
    }

    // Text with embedded NULs (e.g. a UTF-16 file decoded as UTF-8) is
    // blocked outright rather than truncated into context.
    void binaryGuardBlocksNullBytes() {
        QString unit = QString("a") + QChar(u'\0') + "b" + QChar(u'\0') + "c" + QChar(u'\0');
        QString text = unit.repeated(100);
        QString out = Tools::snipMiddleForTest(text);
        QVERIFY(out.startsWith("[Binary output blocked:"));
        QVERIFY(out.contains("non-printable"));
    }

    // Output that is mostly control/non-printable characters, even without
    // NULs, is still classified as binary.
    void binaryGuardBlocksHighControlCharRatio() {
        QString text;
        for (int i = 0; i < 500; ++i) text += QChar((i % 31) + 1);
        QString out = Tools::snipMiddleForTest(text);
        QVERIFY(out.startsWith("[Binary output blocked:"));
    }

    // Ordinary command output must not trip the binary guard.
    void binaryGuardLeavesNormalTextAlone() {
        QString text = QString("def foo():\n\treturn 'hello world!' # comment\n").repeated(50);
        QString out = Tools::snipMiddleForTest(text);
        QCOMPARE(out, text);
    }

    // UTF-16 text decodes as *valid* UTF-8 (ASCII interleaved with NULs), so
    // the strict decode alone misses it — read_file needs the guard too.
    void readFileBlocksBinaryThatDecodesAsUtf8() {
        QTemporaryDir dir;
        QString path = dir.path() + "/utf16.txt";
        QString hello = "hello";
        QByteArray utf16le(reinterpret_cast<const char*>(hello.utf16()), hello.size() * 2);
        { QFile f(path); f.open(QIODevice::WriteOnly); f.write(utf16le); }
        QString result = Tools::execute("read_file", QJsonObject{{"path", path}});
        QVERIFY2(result.contains("binary", Qt::CaseInsensitive), qPrintable(result));
        QVERIFY(!result.contains("hello"));
    }

    void readMultipleFilesBlocksBinaryThatDecodesAsUtf8() {
        QTemporaryDir dir;
        QString bin = dir.path() + "/utf16.txt";
        QString hello = "hello";
        QByteArray utf16le(reinterpret_cast<const char*>(hello.utf16()), hello.size() * 2);
        { QFile f(bin); f.open(QIODevice::WriteOnly); f.write(utf16le); }
        QString good = dir.path() + "/good.txt";
        { QFile f(good); f.open(QIODevice::WriteOnly); f.write("plain text"); }
        QString result = Tools::execute("read_multiple_files",
            QJsonObject{{"paths", QJsonArray{bin, good}}});
        QVERIFY2(result.contains("binary", Qt::CaseInsensitive), qPrintable(result));
        QVERIFY(result.contains("plain text"));
    }

    void runBashBlocksBinaryOutput() {
        QString out = Tools::execute("run_bash",
            QJsonObject{{"command", "head -c 4000 /dev/urandom"}});
        QVERIFY2(out.startsWith("[Binary output blocked:"), qPrintable(out.left(80)));
    }

    // Character-index cuts left a broken half-line at each seam, which on source
    // code is a fragment the model may try to "fix".
    void truncationNeverSplitsALine() {
        QStringList body;
        for (int i = 1; i <= 5000; ++i) body << QString("line %1").arg(i);
        QString text = body.join("\n");

        Tools::setToolOutputMaxChars(2000);
        QString out = Tools::snipMiddleForTest(text);
        Tools::setToolOutputMaxChars(250000);

        QString head = out.section("[... snipped", 0, 0);
        QString tail = out.section("]", 1);
        QRegularExpression whole("^line \\d+$");
        for (const QString& frag : (head.trimmed().split('\n') + tail.trimmed().split('\n')))
            QVERIFY2(whole.match(frag).hasMatch(), qPrintable("broken seam: " + frag));
    }

    void readFileOffsetPastEndErrors() {
        QTemporaryDir dir;
        QString path = dir.path() + "/short.txt";
        { QFile f(path); f.open(QIODevice::WriteOnly); f.write("a\nb\nc"); }
        QString result = Tools::execute("read_file",
            QJsonObject{{"path", path}, {"offset", 99}});
        QVERIFY(result.contains("Error"));
        QVERIFY(result.contains("3 lines"));
    }

    // Lines are counted like `wc -l`: a trailing newline is not a line.  It used
    // to report N+1 for every file ending in a newline, so the header lied and
    // offset=N+1 returned a phantom empty line instead of "past the end".
    // Whole-file reads must stay byte-identical either way.  Mirrors Python's
    // test_read_file_counts_lines_like_wc and Rust's read_file_counts_lines_like_wc.
    void readFileCountsLinesLikeWc() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/t.txt";
        auto write = [&](const QByteArray& bytes) {
            QFile f(path);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(bytes);
        };
        auto read = [&](const QJsonObject& extra) {
            QJsonObject args{{"path", path}};
            for (auto it = extra.begin(); it != extra.end(); ++it) args[it.key()] = it.value();
            return Tools::execute("read_file", args);
        };

        write("a\nb\n");
        QCOMPARE(read(QJsonObject()), QString("a\nb\n"));
        QVERIFY(read(QJsonObject{{"offset", 1}}).startsWith(QString("[Lines 1-2 of 2 in %1]").arg(path)));
        QVERIFY(read(QJsonObject{{"offset", 3}}).contains("2 lines"));

        // No trailing newline: same count, and a page at the end still clamps.
        write("a\nb");
        QVERIFY(read(QJsonObject{{"offset", 1}}).startsWith(QString("[Lines 1-2 of 2 in %1]").arg(path)));
        QCOMPARE(read(QJsonObject{{"offset", 2}, {"limit", 9}}).section('\n', 1), QString("b"));

        // A blank line at the end IS a line; an empty file is empty.
        write("a\n\n");
        QVERIFY(read(QJsonObject{{"offset", 1}}).startsWith(QString("[Lines 1-2 of 2 in %1]").arg(path)));
        write("");
        QCOMPARE(read(QJsonObject()), QString());
    }

    // ── Tools: write_file ───────────────────────────────────────────

    void writeFileCreatesAndWrites() {
        QTemporaryDir dir;
        QString path = dir.path() + "/output.txt";
        QString result = Tools::execute("write_file",
            QJsonObject{{"path", path}, {"content", "content"}});
        QVERIFY(result.contains("Successfully"));

        QFile f(path);
        f.open(QIODevice::ReadOnly);
        QCOMPARE(QString::fromUtf8(f.readAll()), "content");
    }

    void writeFileCreatesParentDirs() {
        QTemporaryDir dir;
        QString path = dir.path() + "/a/b/c/file.txt";
        QString result = Tools::execute("write_file",
            QJsonObject{{"path", path}, {"content", "nested"}});
        QVERIFY(result.contains("Successfully"));

        QFile f(path);
        f.open(QIODevice::ReadOnly);
        QCOMPARE(QString::fromUtf8(f.readAll()), "nested");
    }

    // ── Tools: replace_in_file ──────────────────────────────────────

    void replaceInFileSingleMatch() {
        QTemporaryDir dir;
        QString path = dir.path() + "/replace.txt";
        QFile f(path);
        f.open(QIODevice::WriteOnly);
        f.write("hello world foo bar");
        f.close();

        QString result = Tools::execute("replace_in_file",
            QJsonObject{{"path", path}, {"old_str", "world"}, {"new_str", "universe"}});
        QVERIFY(result.contains("Successfully"));

        QFile f2(path);
        f2.open(QIODevice::ReadOnly);
        QCOMPARE(QString::fromUtf8(f2.readAll()), "hello universe foo bar");
    }

    void replaceInFileNoMatch() {
        QTemporaryDir dir;
        QString path = dir.path() + "/replace.txt";
        QFile f(path);
        f.open(QIODevice::WriteOnly);
        f.write("hello world");
        f.close();

        QString result = Tools::execute("replace_in_file",
            QJsonObject{{"path", path}, {"old_str", "nonexistent"}, {"new_str", "x"}});
        QVERIFY(result.contains("not found"));
    }

    void replaceInFileMultipleMatches() {
        QTemporaryDir dir;
        QString path = dir.path() + "/replace.txt";
        QFile f(path);
        f.open(QIODevice::WriteOnly);
        f.write("aaa bbb aaa");
        f.close();

        QString result = Tools::execute("replace_in_file",
            QJsonObject{{"path", path}, {"old_str", "aaa"}, {"new_str", "x"}});
        QVERIFY(result.contains("matches 2 locations"));
    }

    void replaceInFileEmptyOldStr() {
        QString result = Tools::execute("replace_in_file",
            QJsonObject{{"path", "/tmp/x"}, {"old_str", ""}, {"new_str", "y"}});
        QVERIFY(result.contains("old_str is empty"));
    }

    void replaceInFileNotFound() {
        QString result = Tools::execute("replace_in_file",
            QJsonObject{{"path", "/tmp/pengy_nonexistent_12345.txt"},
                        {"old_str", "x"}, {"new_str", "y"}});
        QVERIFY(result.contains("not found") || result.contains("Not found"));
    }

    // ── Tools: apply_changes ────────────────────────────────────────

    void applyChangesReplacesMultipleFiles() {
        QTemporaryDir dir;
        QString a = dir.path() + "/a.txt", b = dir.path() + "/b.txt";
        { QFile f(a); f.open(QIODevice::WriteOnly); f.write("alpha\\nbeta\\n"); }
        { QFile f(b); f.open(QIODevice::WriteOnly); f.write("one\\ntwo\\n"); }
        QString result = Tools::execute("apply_changes", QJsonObject{
            {"changes", QJsonArray{
                QJsonObject{{"path",a},{"operations",QJsonArray{QJsonObject{{"kind","replace"},{"old","beta"},{"new","BETA"}}}}},
                QJsonObject{{"path",b},{"operations",QJsonArray{QJsonObject{{"kind","delete"},{"old","two"}}}}}
            }},
            {"postconditions", QJsonArray{QJsonObject{{"path",a},{"contains","BETA"}}}}
        });
        QVERIFY(result.contains("Applied changes"));
        QFile fa(a); QVERIFY(fa.open(QIODevice::ReadOnly)); QVERIFY(QString::fromUtf8(fa.readAll()).contains("BETA"));
        QFile fb(b); QVERIFY(fb.open(QIODevice::ReadOnly)); QVERIFY(!QString::fromUtf8(fb.readAll()).contains("two"));
    }

    void applyChangesDryRunAndAtomicFailure() {
        QTemporaryDir dir; QString a=dir.path()+"/a.txt", b=dir.path()+"/b.txt";
        { QFile f(a); f.open(QIODevice::WriteOnly); f.write("duplicate\\nduplicate\\n"); }
        { QFile f(b); f.open(QIODevice::WriteOnly); f.write("unchanged"); }
        QString result=Tools::execute("apply_changes", QJsonObject{{"changes",QJsonArray{
            QJsonObject{{"path",a},{"operations",QJsonArray{QJsonObject{{"kind","replace"},{"old","duplicate"},{"new","x"}}}}},
            QJsonObject{{"path",b},{"operations",QJsonArray{QJsonObject{{"kind","replace"},{"old","unchanged"},{"new","changed"}}}}}
        }}});
        QVERIFY(result.contains("no changes applied"));
        QFile fb(b); QVERIFY(fb.open(QIODevice::ReadOnly)); QCOMPARE(fb.readAll(), QByteArray("unchanged"));
        result=Tools::execute("apply_changes", QJsonObject{{"changes",QJsonArray{QJsonObject{{"path",b},{"operations",QJsonArray{QJsonObject{{"kind","replace"},{"old","unchanged"},{"new","changed"}}}}}}},{"dry_run",true}});
        QVERIFY(result.contains("Dry run")); QFile fb2(b); QVERIFY(fb2.open(QIODevice::ReadOnly)); QCOMPARE(fb2.readAll(), QByteArray("unchanged"));
    }

    // insert_after is a character splice (defect report 2026-11-12): text with
    // no leading newline joins the anchor's line, and that is valid text in
    // .env, YAML, CSV, a Makefile or a commented-out setting, so the damage was
    // silent.  The splice is unchanged on purpose; the result now says so, on a
    // dry run and a real write alike.  Mirrors the Python and Rust tests.
    void applyChangesInsertAfterAnnouncesJoinedLine() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/t.txt";
        auto write = [&](const QByteArray& bytes) {
            QFile f(path);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(bytes);
        };
        auto insert = [&](const QString& anchor, const QString& text, int matches = 1) {
            return Tools::execute("apply_changes", QJsonObject{{"dry_run", true}, {"changes", QJsonArray{
                QJsonObject{{"path", path}, {"operations", QJsonArray{QJsonObject{
                    {"kind", "insert_after"}, {"anchor", anchor}, {"text", text},
                    {"expected_matches", matches}}}}}}}});
        };
        auto noteLines = [](const QString& r) {
            QStringList out;
            for (const QString& l : r.split('\n'))
                if (l.startsWith("note:")) out << l;
            return out;
        };

        write("alpha\nbeta\ngamma\n");
        // The reported case: text has no leading newline.
        const QString first = insert("beta", "INSERTED-1\nINSERTED-2");
        QStringList n = noteLines(first);
        QCOMPARE(n.size(), 1);
        // Exact text, so the three editions cannot drift apart on wording.
        QCOMPARE(n[0], QString("note: insert_after joined text to the end of line 2 in %1: "
                               "the anchor does not end a line and text does not start with a newline. "
                               "Start text with a newline to insert whole lines.").arg(path));
        // The note sits between the header and the diff, so a preview shows it.
        QVERIFY2(first.startsWith("Dry run: no changes applied.\nFiles: 1\nnote: "), qPrintable(first));
        QVERIFY(first.contains("\n\n--- "));

        // The same hazard from the other side: the anchor ends the line and the
        // text does not end with a newline, so it runs into the following line.
        n = noteLines(insert("beta\n", "X"));
        QCOMPARE(n.size(), 1);
        QVERIFY2(n[0].contains("joined text to the start of line 3"), qPrintable(n[0]));

        // A mid-token anchor joins too, and the note does not pretend otherwise.
        n = noteLines(insert("et", "-MID-"));
        QCOMPARE(n.size(), 1);
        QVERIFY2(n[0].contains("end of line 2"), qPrintable(n[0]));

        // Repeated anchors report how many locations joined.
        write("dup\ndup\ntail\n");
        n = noteLines(insert("dup", "X", 2));
        QCOMPARE(n.size(), 1);
        QVERIFY2(n[0].contains("(+1 more)"), qPrintable(n[0]));

        // Every documented whole-line form is silent.
        write("alpha\nbeta\ngamma\n");
        const QList<QPair<QString, QString>> plain{
            {"beta", "\nINSERTED"}, {"beta\n", "INSERTED\n"}, {"beta", "\nINSERTED\n"},
            {"gamma\n", "X"}, {"beta", ""}};
        for (const auto& pair : plain)
            QVERIFY2(noteLines(insert(pair.first, pair.second)).isEmpty(), qPrintable(pair.first));

        // A real write keeps the exact splice and carries the note the dry run
        // showed, so the preview and the write agree.
        const QString r = Tools::execute("apply_changes", QJsonObject{{"changes", QJsonArray{
            QJsonObject{{"path", path}, {"operations", QJsonArray{QJsonObject{
                {"kind", "insert_after"}, {"anchor", "beta"}, {"text", "X"}}}}}}}});
        QVERIFY(r.contains("note: insert_after joined text to the end of line 2"));
        QFile f(path);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArray("alpha\nbetaX\ngamma\n"));
    }

    // The sudo span parser must agree with the Python edition case for case
    // (spec.md, "sudo support"). Positive cases are safe to assert: the guard
    // rejects before running, so "Elevation required" proves the invocation was
    // SEEN. Negative cases are harmless commands that really do run, and none of
    // them may ask for elevation.
    void sudoGuardUnderstandsHeredocsAndHereStrings() {
        QTemporaryDir dir;
        const QString out = dir.path() + "/doc.txt";
        const QString word = QString("su") + "do";   // assembled, so this file's own
                                                    // text cannot trip the guard
        const QStringList dataCases{
            QString("cat > %1 <<'EOF'\n%2 is documentation\nEOF").arg(out, word),
            QString("cat > %1 <<'EOF'\nsee (%2 rule\nEOF").arg(out, word),
            QString("cat > %1 <<\"E O F\"\n%2 x\nE O F").arg(out, word),
            QString("echo \"%1 apt update\"").arg(word),
            QString("echo %1").arg(word),
        };
        for (const QString& command : dataCases) {
            const QString r = Tools::execute("run_bash", QJsonObject{{"command", command}});
            QVERIFY2(!r.contains("Elevation required"), qPrintable(command + " -> " + r));
        }

        // A real invocation is still seen after a body, a here-string and the
        // tab-stripping form — those used to swallow the rest of the command.
        const QStringList seenCases{
            QString("%1 -n true").arg(word),
            QString("cat > %2 <<'EOF'\ntext\nEOF\n%1 -n true").arg(word, out),
            QString("cat <<< hi\n%1 -n true").arg(word),
            QString("cat <<-EOF\n\tbody\n\tEOF\n%1 -n true").arg(word),
            QString("env -i %1 -n true").arg(word),
            QString("command %1 -n true").arg(word),
        };
        for (const QString& command : seenCases) {
            const QString r = Tools::execute("run_bash", QJsonObject{{"command", command}});
            QVERIFY2(r.contains("Elevation required"), qPrintable(command + " -> " + r));
        }
    }

    // ── Tools: hardening (mirror tests/test_tool_hardening.py and
    //    hardening_tests in tools.rs) ─────────────────────────────────

    static QJsonObject replaceChange(const QString& path, const QString& oldText, const QString& newText) {
        return QJsonObject{{"path", path}, {"operations", QJsonArray{
            QJsonObject{{"kind", "replace"}, {"old", oldText}, {"new", newText}}}}};
    }
    static QByteArray slurp(const QString& path) {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("<missing>");
    }
    static void spit(const QString& path, const QByteArray& data) {
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(data);
    }
    static QStringList entries(const QString& dir) {
        return QDir(dir).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot, QDir::Name);
    }

    void hardeningArgumentNormalization() {
        QTemporaryDir dir;
        const QString f = dir.path() + "/f.txt";
        spit(f, "l1\nl2\nl3\nl4\n");
        QString r = Tools::execute("read_file", QJsonObject{{"path", f}, {"offset", "2"}, {"limit", 2.0}});
        QVERIFY2(r.contains("[Lines 2-3 of"), qPrintable(r));
        r = Tools::execute("write_file", QJsonObject{{"path", f}, {"content", "x"}, {"append", true}});
        QVERIFY2(r.contains("append: unknown key (valid keys: content, path)"), qPrintable(r));
        QCOMPARE(slurp(f), QByteArray("l1\nl2\nl3\nl4\n"));
        r = Tools::execute("replace_in_file", QJsonObject{{"path", f}, {"old_str", "l1"}});
        QVERIFY2(r.contains("new_str: missing required key"), qPrintable(r));
        QCOMPARE(slurp(f), QByteArray("l1\nl2\nl3\nl4\n"));
        r = Tools::execute("read_file", QJsonObject{{"path", f}, {"offset", "three"}});
        QVERIFY2(r.contains("offset: expected an integer, got string \"three\""), qPrintable(r));
        r = Tools::execute("read_file", Tools::parseRawArguments("{oops"));
        QVERIFY2(r.contains("were not valid JSON"), qPrintable(r));
        QCOMPARE(Tools::parseRawArguments("\"{\\\"a\\\": 1}\""), (QJsonObject{{"a", 1}}));
        QCOMPARE(Tools::parseRawArguments(""), QJsonObject());
    }

    void hardeningDryRunNeverWrites() {
        QTemporaryDir dir;
        const QString f = dir.path() + "/t.txt";
        spit(f, "alpha\nbeta\n");
        QJsonObject change = replaceChange(f, "beta", "BETA");
        change["dry_run"] = true;
        QString r = Tools::execute("apply_changes", QJsonObject{{"changes", QJsonArray{change}}});
        QVERIFY2(r.contains("changes[0].dry_run: not allowed here — dry_run is a top-level argument"), qPrintable(r));
        QCOMPARE(slurp(f), QByteArray("alpha\nbeta\n"));
        r = Tools::execute("apply_changes", QJsonObject{
            {"changes", QJsonArray{replaceChange(f, "beta", "BETA")}}, {"dry_run", "true"}});
        QVERIFY2(r.startsWith("Dry run: no changes applied."), qPrintable(r));
        QVERIFY2(r.contains("@@ -1,2 +1,2 @@\n alpha\n-beta\n+BETA"), qPrintable(r));
        QCOMPARE(slurp(f), QByteArray("alpha\nbeta\n"));
    }

    void hardeningUnifiedDiffMatchesDifflib() {
        QTemporaryDir dir;
        const QString f = dir.path() + "/d.txt";
        QByteArray old;
        for (int i = 1; i <= 20; ++i) old += "line" + QByteArray::number(i) + "\n";
        spit(f, old);
        QString r = Tools::execute("apply_changes", QJsonObject{{"dry_run", true}, {"changes", QJsonArray{
            QJsonObject{{"path", f}, {"operations", QJsonArray{
                QJsonObject{{"kind", "replace"}, {"old", "line3\n"}, {"new", "LINE3\n"}},
                QJsonObject{{"kind", "delete"}, {"old", "line18\n"}}}}}}}});
        QVERIFY2(r.contains("@@ -1,6 +1,6 @@\n line1\n line2\n-line3\n+LINE3\n line4\n line5\n line6\n"
                            "@@ -15,6 +15,5 @@\n line15\n line16\n line17\n-line18\n line19\n line20"),
                 qPrintable(r));
    }

    // Two edits ~2000 lines apart: the region between them is too big for the
    // LCS table, which used to report it as one replace -- a 4000-line "diff"
    // for a 2-line edit.  It now splits on unique lines, in any size of file.
    void hardeningDistantEditsStaySeparateHunks() {
        const QList<QList<int>> cases{{4024, 359, 2401}, {3000, 359, 2459}, {10000, 359, 2401}};
        for (const auto& c : cases) {
            const int n = c[0], x = c[1], y = c[2];
            QStringList lines;
            for (int i = 1; i <= n; ++i) lines << QString("filler = %1\n").arg(i);
            lines[x] = "name = \"bytes\"\n";
            lines[x + 1] = "version = \"1.12.0\"\n";
            lines[y] = "name = \"rayon\"\n";
            lines[y + 1] = "version = \"1.12.0\"\n";
            QTemporaryDir dir;
            const QString f = dir.path() + "/Cargo.lock";
            spit(f, lines.join("").toUtf8());
            QString r = Tools::execute("apply_changes", QJsonObject{{"dry_run", true}, {"changes", QJsonArray{
                QJsonObject{{"path", f}, {"operations", QJsonArray{
                    QJsonObject{{"kind", "replace"}, {"old", "version = \"1.12.0\""}, {"new", "version = \"1.12.1\""},
                                {"expected_matches", 2}}}}}}}});
            QStringList hunks;
            for (const QString& l : r.split('\n'))
                if (l.startsWith("@@")) hunks << l;
            QCOMPARE(hunks, QStringList({QString("@@ -%1,7 +%1,7 @@").arg(x - 1),
                                         QString("@@ -%1,7 +%1,7 @@").arg(y - 1)}));
            QVERIFY2(r.count('\n') < 30, qPrintable(r.left(500)));
        }
    }

    void hardeningFailedDoesNotContainShowsTheLine() {
        QTemporaryDir dir;
        const QString f = dir.path() + "/t.py";
        spit(f, "import httpx\nimport pytest\n\ndef helper():\n"
                "    \"\"\"No longer builds an httpx.Request.\"\"\"\n    # httpx.Request was the old way\n");
        QString r = Tools::execute("apply_changes", QJsonObject{
            {"changes", QJsonArray{QJsonObject{{"path", f}, {"operations", QJsonArray{
                QJsonObject{{"kind", "replace"}, {"old", "import httpx\nimport pytest"}, {"new", "import pytest"}}}}}}},
            {"postconditions", QJsonArray{QJsonObject{{"path", f}, {"does_not_contain", "httpx.Request"}}}}});
        QVERIFY2(r.contains("still contains forbidden text at line 4: "
                            "\"\"\"No longer builds an httpx.Request.\"\"\" (+1 more)"), qPrintable(r));
        // A long line is cut to a 160-character window around the match.
        const QString longLine = QString(300, 'a') + "NEEDLE" + QString(300, 'b');
        spit(f, ("first\n  " + longLine + "\n").toUtf8());
        r = Tools::execute("apply_changes", QJsonObject{
            {"changes", QJsonArray{QJsonObject{{"path", f}, {"operations", QJsonArray{
                QJsonObject{{"kind", "replace"}, {"old", "first"}, {"new", "1st"}}}}}}},
            {"postconditions", QJsonArray{QJsonObject{{"path", f}, {"does_not_contain", "NEEDLE"}}}}});
        QVERIFY2(r.contains("at line 2: ..." + QString(60, 'a') + "NEEDLE" + QString(94, 'b') + "..."),
                 qPrintable(r));
        // An empty forbidden text still fails, and terminates.
        r = Tools::execute("apply_changes", QJsonObject{
            {"changes", QJsonArray{QJsonObject{{"path", f}, {"operations", QJsonArray{
                QJsonObject{{"kind", "replace"}, {"old", "first"}, {"new", "1st"}}}}}}},
            {"postconditions", QJsonArray{QJsonObject{{"path", f}, {"does_not_contain", ""}}}}});
        QVERIFY2(r.contains("still contains forbidden text at line 1: 1st"), qPrintable(r));
    }

    // A timeout keeps what the command printed before it was killed: the last
    // lines of a hung watcher are what explain the hang.
    void hardeningTimeoutsReturnPartialOutput() {
        Tools::setTimeout(1);
        const QString bash = Tools::execute("run_bash", QJsonObject{{"command", "echo started; echo oops >&2; sleep 5"}});
        const QString python = Tools::execute("run_python", QJsonObject{
            {"code", "import time; print(\"working\", flush=True); time.sleep(5)"}});
        const QString silent = Tools::execute("run_bash", QJsonObject{{"command", "sleep 5"}});
        Tools::setTimeout(300);
        QCOMPARE(bash, QString("Error: Command timed out after 1 seconds. Output before it was killed:\nstarted\n\noops\n"));
        QCOMPARE(python, QString("Error: Python execution timed out after 1 seconds. Output before it was killed:\nworking\n"));
        QCOMPARE(silent, QString("Error: Command timed out after 1 seconds"));
    }

    void hardeningSamePathTwiceIsRejected() {
        QTemporaryDir dir;
        const QString f = dir.path() + "/t.txt";
        spit(f, "a\nb\n");
        QVERIFY(QFile::link(f, dir.path() + "/link.txt"));
        for (const QString& other : {dir.path() + "/./t.txt", dir.path() + "/link.txt"}) {
            QString r = Tools::execute("apply_changes", QJsonObject{{"changes", QJsonArray{
                replaceChange(f, "a", "A"), replaceChange(other, "b", "B")}}});
            QVERIFY2(r.contains("duplicate path"), qPrintable(r));
            QCOMPARE(slurp(f), QByteArray("a\nb\n"));
        }
    }

#ifdef Q_OS_UNIX
    void hardeningFailedStageWritesNothing() {
        QTemporaryDir dir;
        const QString a = dir.path() + "/a.txt", locked = dir.path() + "/locked", b = locked + "/b.txt";
        spit(a, "ORIGINAL\n");
        QDir().mkpath(locked);
        spit(b, "ORIGINAL\n");
        QFile::setPermissions(b, QFile::ReadOwner);
        QFile::setPermissions(locked, QFile::ReadOwner | QFile::ExeOwner);
        QString r = Tools::execute("apply_changes", QJsonObject{{"changes", QJsonArray{
            replaceChange(a, "ORIGINAL", "NEW"), replaceChange(b, "ORIGINAL", "NEW")}}});
        QFile::setPermissions(locked, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        QVERIFY2(r.startsWith("Error: write failed; no changes applied"), qPrintable(r));
        QCOMPARE(slurp(a), QByteArray("ORIGINAL\n"));
        QCOMPARE(entries(dir.path()), (QStringList{"a.txt", "locked"}));
    }

    void hardeningEditsKeepPermissionsSymlinksAndCrlf() {
        QTemporaryDir dir;
        for (const QString& tool : {QString("write_file"), QString("replace_in_file"), QString("apply_changes")}) {
            const QString f = dir.path() + "/" + tool + ".sh", link = dir.path() + "/" + tool + ".link";
            spit(f, "echo hi\n");
            QFile::setPermissions(f, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner | QFile::ReadGroup | QFile::ExeGroup);
            const auto before = QFile::permissions(f);
            QVERIFY(QFile::link(f, link));
            QJsonObject args;
            if (tool == "write_file") args = {{"path", link}, {"content", "echo NEW\n"}};
            else if (tool == "replace_in_file") args = {{"path", link}, {"old_str", "hi"}, {"new_str", "NEW"}};
            else args = {{"changes", QJsonArray{replaceChange(link, "hi", "NEW")}}};
            QString r = Tools::execute(tool, args);
            QVERIFY2(!r.startsWith("Error"), qPrintable(tool + ": " + r));
            QVERIFY2(QFileInfo(link).isSymLink(), qPrintable(tool));
            QVERIFY2(slurp(f).contains("NEW"), qPrintable(tool));
            QCOMPARE(QFile::permissions(f), before);
        }
        for (const QString& tool : {QString("replace_in_file"), QString("apply_changes")}) {
            const QString f = dir.path() + "/" + tool + ".txt";
            spit(f, "one\r\ntwo\r\nthree\r\n");
            QJsonObject args = tool == "apply_changes"
                ? QJsonObject{{"changes", QJsonArray{replaceChange(f, "one\ntwo", "ONE\nTWO")}}}
                : QJsonObject{{"path", f}, {"old_str", "one\ntwo"}, {"new_str", "ONE\nTWO"}};
            QString r = Tools::execute(tool, args);
            QVERIFY2(!r.startsWith("Error"), qPrintable(tool + ": " + r));
            QCOMPARE(slurp(f), QByteArray("ONE\r\nTWO\r\nthree\r\n"));
        }
    }
#endif

#ifdef Q_OS_UNIX
    void hardeningReadOnlyFileIsNotReplaced() {
        for (const QString& tool : {QString("write_file"), QString("replace_in_file"), QString("apply_changes")}) {
            QTemporaryDir dir;
            const QString f = dir.path() + "/locked.txt";
            spit(f, "ORIGINAL\n");
            QFile::setPermissions(f, QFile::ReadOwner | QFile::ReadGroup | QFile::ReadOther);
            QJsonObject args;
            if (tool == "write_file") args = {{"path", f}, {"content", "NEW"}};
            else if (tool == "replace_in_file") args = {{"path", f}, {"old_str", "ORIGINAL"}, {"new_str", "NEW"}};
            else args = {{"changes", QJsonArray{replaceChange(f, "ORIGINAL", "NEW")}}};
            const QString r = Tools::execute(tool, args);
            QVERIFY2(r.contains("Permission denied"), qPrintable(tool + ": " + r));
            QCOMPARE(slurp(f), QByteArray("ORIGINAL\n"));
            QCOMPARE(entries(dir.path()), QStringList{"locked.txt"});
        }
    }
#endif

    static void serveStatus(QTcpServer& server, const QByteArray& status, const QByteArray& body) {
        QObject::connect(&server, &QTcpServer::newConnection, [&server, status, body]() {
            QTcpSocket* sock = server.nextPendingConnection();
            QObject::connect(sock, &QTcpSocket::disconnected, sock, &QObject::deleteLater);
            QObject::connect(sock, &QTcpSocket::readyRead, [sock, status, body]() {
                sock->readAll();
                sock->write("HTTP/1.1 " + status + "\r\nContent-Length: " + QByteArray::number(body.size())
                            + "\r\nConnection: close\r\n\r\n");
                sock->write(body);
                sock->disconnectFromHost();
            });
        });
    }

    void hardeningFailedDownloadKeepsExistingFile() {
        for (int big = 0; big < 2; ++big) {
            QTemporaryDir dir;
            spit(dir.path() + "/keep.bin", "PRECIOUS");
            QTcpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost, 0));
            if (big) serveStatus(server, "200 OK", QByteArray(2 * 1024 * 1024, 'x'));
            else serveStatus(server, "404 Not Found", QByteArray());
            QJsonObject args{{"url", QString("http://127.0.0.1:%1/file").arg(server.serverPort())},
                             {"dir", dir.path()}, {"filename", "keep.bin"}};
            if (big) args["max_size_mb"] = 1;
            QString r = Tools::execute("download_file", args);
            QVERIFY2(r.startsWith("Error"), qPrintable(r));
            QCOMPARE(slurp(dir.path() + "/keep.bin"), QByteArray("PRECIOUS"));
            QCOMPARE(entries(dir.path()), QStringList{"keep.bin"});
        }
    }

    void hardeningSearchCoversAllTextFiles() {
        QTemporaryDir dir;
        const QString root = dir.path();
        const QStringList names{"Program.cs", "app.vue", "main.tf", "deploy", "server.log", "data.csv"};
        for (const QString& n : names) spit(root + "/" + n, "needle\n");
        spit(root + "/blob.dat", QByteArray("needle\0\1", 8));
        QString r = Tools::execute("search_content", QJsonObject{{"pattern", "needle"}, {"path", root}});
        for (const QString& n : names) QVERIFY2(r.contains(n), qPrintable(n + ": " + r));
        QVERIFY2(!r.contains("blob.dat"), qPrintable(r));
        r = Tools::execute("search_content", QJsonObject{{"pattern", "absent"}, {"path", root}});
        QVERIFY2(r.contains("(searched 6 files; skipped 1 binary)"), qPrintable(r));
        r = Tools::execute("search_content", QJsonObject{{"pattern", "needle"}, {"path", root}, {"file_glob", "*.rs"}});
        QVERIFY2(r.contains("No file matched file_glob '*.rs'"), qPrintable(r));
        QDir().mkpath(root + "/src");
        spit(root + "/src/a.py", "needle\n");
        spit(root + "/b.py", "needle\n");
        r = Tools::execute("search_content", QJsonObject{{"pattern", "needle"}, {"path", root}, {"file_glob", "src/*.py"}});
        QVERIFY2(r.contains("src/a.py") && !r.contains("b.py:"), qPrintable(r));
        for (const QString& n : {QString(".config"), QString("build"), QString("target")}) {
            QDir().mkpath(root + "/" + n);
            spit(root + "/" + n + "/f.txt", "needle\n");
            r = Tools::execute("search_content", QJsonObject{{"pattern", "needle"}, {"path", root + "/" + n}});
            QVERIFY2(r.contains("Found 1 match"), qPrintable(n + ": " + r));
        }
    }

    void hardeningSearchHiddenDirsButNotNoise() {
        QTemporaryDir dir;
        for (const QString& rel : {QString(".github/workflows/ci.yml"), QString(".env"), QString("app/auth.py"),
                                   QString(".git/config"), QString("node_modules/x/index.js"), QString(".venv/lib/site.py")}) {
            QDir().mkpath(QFileInfo(dir.path() + "/" + rel).absolutePath());
            spit(dir.path() + "/" + rel, "needle\n");
        }
        const QString r = Tools::execute("search_content", QJsonObject{{"pattern", "needle"}, {"path", dir.path()}});
        for (const QString& rel : {QString(".github/workflows/ci.yml"), QString(".env"), QString("app/auth.py")})
            QVERIFY2(r.contains(rel), qPrintable(rel + ": " + r));
        for (const QString& rel : {QString(".git/"), QString("node_modules"), QString(".venv")})
            QVERIFY2(!r.contains(rel), qPrintable(rel + ": " + r));
    }

    void hardeningReplaceAllAndIgnoreCase() {
        QTemporaryDir dir;
        const QString f = dir.path() + "/h.py";
        spit(f, "client_v1.a()\nclient_v1.b()\n");
        QString r = Tools::execute("replace_in_file", QJsonObject{{"path", f}, {"old_str", "client_v1"}, {"new_str", "client_v2"}});
        QVERIFY2(r.contains("set replace_all=true"), qPrintable(r));
        r = Tools::execute("replace_in_file", QJsonObject{{"path", f}, {"old_str", "client_v1"}, {"new_str", "client_v2"}, {"replace_all", true}});
        QCOMPARE(r, QString("✅ Replaced 2 occurrence(s) in %1.").arg(f));
        QCOMPARE(slurp(f), QByteArray("client_v2.a()\nclient_v2.b()\n"));
        spit(dir.path() + "/a.txt", "Needle\n");
        r = Tools::execute("search_content", QJsonObject{{"pattern", "needle"}, {"path", dir.path()}, {"file_glob", "*.txt"}});
        QVERIFY2(r.contains("No matches"), qPrintable(r));
        r = Tools::execute("search_content", QJsonObject{{"pattern", "needle"}, {"path", dir.path()}, {"file_glob", "*.txt"}, {"ignore_case", true}});
        QVERIFY2(r.contains("Found 1 match"), qPrintable(r));
    }

    void hardeningGlobSemantics() {
        QTemporaryDir dir;
        const QString root = dir.path();
        QDir().mkpath(root + "/.hidden");
        QDir().mkpath(root + "/src/sub");
        spit(root + "/.hidden/x.txt", "x");
        spit(root + "/y.txt", "y");
        spit(root + "/src/sub/a.py", "a");
        spit(root + "/b.py", "b");
        QString r = Tools::execute("glob", QJsonObject{{"pattern", "**/*.txt"}, {"path", root}});
        QVERIFY2(r.contains("y.txt") && !r.contains(".hidden"), qPrintable(r));
        r = Tools::execute("glob", QJsonObject{{"pattern", ".hidden/*.txt"}, {"path", root}});
        QVERIFY2(r.contains("x.txt"), qPrintable(r));
        r = Tools::execute("glob", QJsonObject{{"pattern", "src/**/*.py"}, {"path", root}});
        QVERIFY2(r.contains("src/sub/a.py") && !r.contains("b.py"), qPrintable(r));
        r = Tools::execute("glob", QJsonObject{{"pattern", "*.{py,txt}"}, {"path", root}});
        QVERIFY2(r.contains("b.py") && r.contains("y.txt"), qPrintable(r));
    }

    // ── Tools: directory_tree ───────────────────────────────────────

    void directoryTreeBasic() {
        QTemporaryDir dir;
        QFile(dir.path() + "/file.txt").open(QIODevice::WriteOnly);
        QDir(dir.path()).mkdir("subdir");
        QFile(dir.path() + "/subdir/nested.txt").open(QIODevice::WriteOnly);

        QString result = Tools::execute("directory_tree",
            QJsonObject{{"path", dir.path()}});
        QVERIFY(result.contains("subdir/"));
        QVERIFY(result.contains("file.txt"));
        QVERIFY(result.contains("nested.txt"));
    }

    void directoryTreeNotFound() {
        QString result = Tools::execute("directory_tree",
            QJsonObject{{"path", "/tmp/pengy_nonexistent_dir_12345"}});
        QVERIFY(result.contains("not found") || result.contains("Not found"));
    }

    void directoryTreeHidesHiddenByDefault() {
        QTemporaryDir dir;
        { QFile f(dir.path() + "/.hidden"); f.open(QIODevice::WriteOnly); f.write("secret"); }
        { QFile f(dir.path() + "/visible.txt"); f.open(QIODevice::WriteOnly); f.write("public"); }

        QString result = Tools::execute("directory_tree",
            QJsonObject{{"path", dir.path()}});
        QVERIFY(!result.contains(".hidden"));
        QVERIFY(result.contains("visible.txt"));
    }

    void directoryTreeShowsHiddenWhenRequested() {
        QTemporaryDir dir;
        { QFile f(dir.path() + "/.hidden"); f.open(QIODevice::WriteOnly); f.write("secret"); }

        QString result = Tools::execute("directory_tree",
            QJsonObject{{"path", dir.path()}, {"show_hidden", true}});
        QVERIFY(result.contains(".hidden"));
    }

    // ── Tools: read_multiple_files ──────────────────────────────────

    void readMultipleFilesBasic() {
        QTemporaryDir dir;
        QString p1 = dir.path() + "/a.txt";
        QString p2 = dir.path() + "/b.txt";
        { QFile f(p1); f.open(QIODevice::WriteOnly); f.write("content a"); }
        { QFile f(p2); f.open(QIODevice::WriteOnly); f.write("content b"); }

        QString result = Tools::execute("read_multiple_files",
            QJsonObject{{"paths", QJsonArray{p1, p2}}});
        QVERIFY(result.contains("content a"));
        QVERIFY(result.contains("content b"));
    }

    void readMultipleFilesEmpty() {
        QString result = Tools::execute("read_multiple_files",
            QJsonObject{{"paths", QJsonArray()}});
        QVERIFY(result.contains("no paths"));
    }

    void readMultipleFilesTooMany() {
        QJsonArray paths;
        for (int i = 0; i < 25; ++i)
            paths.append(QString("/tmp/file_%1.txt").arg(i));
        QString result = Tools::execute("read_multiple_files",
            QJsonObject{{"paths", paths}});
        QVERIFY(result.contains("too many"));
    }

    // ── Tools: search_content ───────────────────────────────────────

    void searchContentFindsMatches() {
        QTemporaryDir dir;
        QString path = dir.path() + "/test.rs";
        { QFile f(path); f.open(QIODevice::WriteOnly); f.write("fn main() {\n    println!(\"hello\");\n}\n"); }

        QString result = Tools::execute("search_content",
            QJsonObject{{"pattern", "println"}, {"path", path}});
        QVERIFY(result.contains("println"));
    }

    void searchContentNoMatches() {
        QTemporaryDir dir;
        QString path = dir.path() + "/test.rs";
        { QFile f(path); f.open(QIODevice::WriteOnly); f.write("fn main() {}"); }

        QString result = Tools::execute("search_content",
            QJsonObject{{"pattern", "nonexistent_pattern"}, {"path", path}});
        QVERIFY(result.contains("No matches"));
    }

    void searchContentPathNotFound() {
        QString result = Tools::execute("search_content",
            QJsonObject{{"pattern", "test"},
                        {"path", "/tmp/pengy_nonexistent_12345"}});
        QVERIFY(result.contains("not found") || result.contains("Not found"));
    }

    void searchContentLiteralByDefault() {
        QTemporaryDir dir;
        QString path = dir.path() + "/search.rs";
        { QFile f(path); f.open(QIODevice::WriteOnly); f.write("value = 'a.b'\nvalue2 = 'axb'\n"); }

        // Default: literal match — "a.b" must not match "axb".
        QString literal = Tools::execute("search_content",
            QJsonObject{{"pattern", "a.b"}, {"path", path}});
        QVERIFY(literal.contains("a.b"));
        QVERIFY(!literal.contains("axb"));

        // regex=true: '.' is a wildcard, so it should match "axb" too.
        QString regex = Tools::execute("search_content",
            QJsonObject{{"pattern", "a.b"}, {"path", path}, {"regex", true}});
        QVERIFY(regex.contains("axb"));
    }

    // `max_results` counts match BLOCKS, and a capped search says so.  Adjacent
    // matches group into one block however long it runs.  A single-file search
    // used to drop the limit flag on the floor: five blocks came back with
    // nothing to say the rest of the log existed.  Mirrors Python's
    // test_search_content_reports_being_capped and the Rust edition's test.
    void searchContentReportsBeingCapped() {
        QTemporaryDir dir;
        const QString separated = dir.path() + "/sep.txt";
        {
            QStringList lines;
            for (int i = 0; i < 300; ++i) lines << QString(i % 2 == 0 ? "hit%1" : "miss%1").arg(i);
            QFile f(separated); f.open(QIODevice::WriteOnly); f.write(lines.join('\n').toUtf8());
        }
        const QString capped = Tools::execute("search_content",
            QJsonObject{{"pattern", "hit"}, {"path", separated}, {"max_results", 5}});
        QCOMPARE(capped.count(QString::fromUtf8("\xF0\x9F\x93\x84")), 5);
        QVERIFY2(capped.contains("results truncated at 5 match blocks"), qPrintable(capped));

        // One contiguous run is a single block, so the cap never fires.
        const QString adjoining = dir.path() + "/run.txt";
        {
            QStringList hits;
            for (int i = 0; i < 300; ++i) hits << QString("hit%1").arg(i);
            QFile f(adjoining); f.open(QIODevice::WriteOnly); f.write(hits.join('\n').toUtf8());
        }
        const QString one = Tools::execute("search_content",
            QJsonObject{{"pattern", "hit"}, {"path", adjoining}, {"max_results", 5}});
        QCOMPARE(one.count(QString::fromUtf8("\xF0\x9F\x93\x84")), 1);
        QVERIFY(!one.contains("truncated"));

        // A directory search reports the cap in its summary line.
        const QString dirOut = Tools::execute("search_content",
            QJsonObject{{"pattern", "hit"}, {"path", dir.path()}, {"max_results", 5}});
        QVERIFY2(dirOut.contains("match block(s)"), qPrintable(dirOut));
        QVERIFY(dirOut.contains("results truncated"));
    }

    // ── Tools: unknown tool ─────────────────────────────────────────

    void executeUnknownTool() {
        QString result = Tools::execute("nonexistent_tool", QJsonObject());
        QVERIFY(result.contains("Unknown tool"));
    }

    // ── Tools: dispatch via execute ─────────────────────────────────

    void executeDispatchesReadFile() {
        QTemporaryDir dir;
        QString path = dir.path() + "/dispatch_test.txt";
        { QFile f(path); f.open(QIODevice::WriteOnly); f.write("dispatch content"); }

        QString result = Tools::execute("read_file", QJsonObject{{"path", path}});
        QCOMPARE(result, "dispatch content");
    }

    // ── Tools: glob ─────────────────────────────────────────────────

    void globFindsPyFiles() {
        QTemporaryDir dir;
        { QFile f(dir.path() + "/a.py"); f.open(QIODevice::WriteOnly); f.write("x"); }
        { QFile f(dir.path() + "/b.rs"); f.open(QIODevice::WriteOnly); f.write("y"); }
        QDir(dir.path()).mkdir("sub");
        { QFile f(dir.path() + "/sub/c.py"); f.open(QIODevice::WriteOnly); f.write("z"); }

        QString result = Tools::execute("glob",
            QJsonObject{{"pattern", "**/*.py"}, {"path", dir.path()}});
        QVERIFY(result.contains("a.py"));
        QVERIFY(result.contains("sub/c.py"));
        QVERIFY(!result.contains("b.rs"));
    }

    void globNoMatches() {
        QTemporaryDir dir;
        QString result = Tools::execute("glob",
            QJsonObject{{"pattern", "*.xyz"}, {"path", dir.path()}});
        QVERIFY(result.contains("No files matching"));
    }

    void globSkipsHiddenByDefault() {
        QTemporaryDir dir;
        { QFile f(dir.path() + "/.hidden.py"); f.open(QIODevice::WriteOnly); f.write("x"); }
        { QFile f(dir.path() + "/visible.py"); f.open(QIODevice::WriteOnly); f.write("y"); }

        QString result = Tools::execute("glob",
            QJsonObject{{"pattern", "*.py"}, {"path", dir.path()}});
        QVERIFY(result.contains("visible.py"));
        QVERIFY(!result.contains(".hidden.py"));
    }

    // ".env" is in the skip set as a virtualenv *directory* name; matching it
    // against files made the common .env *file* unfindable.
    void globFindsDotenvFile() {
        QTemporaryDir dir;
        { QFile f(dir.path() + "/.env"); f.open(QIODevice::WriteOnly); f.write("SECRET=1"); }

        QString result = Tools::execute("glob",
            QJsonObject{{"pattern", ".env"}, {"path", dir.path()}});
        QVERIFY2(result.contains(".env"), qPrintable(result));
        QVERIFY(!result.contains("No files matching"));
    }

    // The virtualenv case the skip entry exists for must keep working.
    void globStillSkipsDotenvDirectoryContents() {
        QTemporaryDir dir;
        QDir(dir.path()).mkdir(".env");
        { QFile f(dir.path() + "/.env/pyvenv.py"); f.open(QIODevice::WriteOnly); f.write("x"); }
        { QFile f(dir.path() + "/real.py"); f.open(QIODevice::WriteOnly); f.write("y"); }

        QString result = Tools::execute("glob",
            QJsonObject{{"pattern", "**/*.py"}, {"path", dir.path()}});
        QVERIFY2(result.contains("real.py"), qPrintable(result));
        QVERIFY2(!result.contains("pyvenv.py"), qPrintable(result));
    }

    // A pattern whose final component starts with "." wants hidden entries,
    // even when the pattern as a whole starts with "*".
    void globFindsHiddenWhenPatternAsks() {
        QTemporaryDir dir;
        QDir(dir.path()).mkdir("sub");
        { QFile f(dir.path() + "/sub/.config"); f.open(QIODevice::WriteOnly); f.write("x"); }

        QString result = Tools::execute("glob",
            QJsonObject{{"pattern", "**/.config"}, {"path", dir.path()}});
        QVERIFY2(result.contains(".config"), qPrintable(result));
    }

    void globSkipsBuildDirContents() {
        QTemporaryDir dir;
        QDir(dir.path()).mkdir("build");
        { QFile f(dir.path() + "/build/out.py"); f.open(QIODevice::WriteOnly); f.write("x"); }
        { QFile f(dir.path() + "/app.py"); f.open(QIODevice::WriteOnly); f.write("y"); }

        QVERIFY(!Tools::execute("glob",
            QJsonObject{{"pattern", "**/*.py"}, {"path", dir.path()}}).contains("out.py"));
        QVERIFY(!Tools::execute("glob",
            QJsonObject{{"pattern", "*"}, {"path", dir.path()}}).contains("build"));
    }

    // The model picks the download name and may be acting on a fetched page's
    // instructions, so a path component must never leave ~/Downloads.
    void downloadFilenameCannotEscapeDownloads() {
        QCOMPARE(Tools::safeDownloadNameForTest("../../.bashrc"), QString(".bashrc"));
        QCOMPARE(Tools::safeDownloadNameForTest("/etc/passwd"), QString("passwd"));
        QCOMPARE(Tools::safeDownloadNameForTest("a/b/c.txt"), QString("c.txt"));
        QCOMPARE(Tools::safeDownloadNameForTest("..\\..\\evil.exe"), QString("evil.exe"));
        QCOMPARE(Tools::safeDownloadNameForTest(".."), QString("download"));
        QCOMPARE(Tools::safeDownloadNameForTest("."), QString("download"));
        QCOMPARE(Tools::safeDownloadNameForTest(""), QString("download"));
        QCOMPARE(Tools::safeDownloadNameForTest("subdir/"), QString("download"));
        QCOMPARE(Tools::safeDownloadNameForTest("report.pdf"), QString("report.pdf"));
    }

    void globSkipsNodeModules() {
        QTemporaryDir dir;
        QDir(dir.path()).mkdir("node_modules");
        { QFile f(dir.path() + "/node_modules/foo.js"); f.open(QIODevice::WriteOnly); f.write("x"); }
        { QFile f(dir.path() + "/src.js"); f.open(QIODevice::WriteOnly); f.write("y"); }

        QString result = Tools::execute("glob",
            QJsonObject{{"pattern", "**/*.js"}, {"path", dir.path()}});
        QVERIFY(result.contains("src.js"));
        QVERIFY(!result.contains("node_modules"));
    }

    void globDirectoriesShowSlash() {
        QTemporaryDir dir;
        QDir(dir.path()).mkdir("mydir");

        QString result = Tools::execute("glob",
            QJsonObject{{"pattern", "*"}, {"path", dir.path()}});
        QVERIFY(result.contains("mydir/"));
    }

    void globDirPrefixInPattern() {
        QTemporaryDir dir;
        { QFile f(dir.path() + "/a.py"); f.open(QIODevice::WriteOnly); f.write("x"); }
        { QFile f(dir.path() + "/b.rs"); f.open(QIODevice::WriteOnly); f.write("y"); }

        QString pattern = dir.path() + QString("/*.py");
        QString result = Tools::execute("glob", QJsonObject{{"pattern", pattern}});
        QVERIFY(result.contains("a.py"));
        QVERIFY(!result.contains("b.rs"));
    }

    void globExactFileInPattern() {
        QTemporaryDir dir;
        { QFile f(dir.path() + "/target.rs"); f.open(QIODevice::WriteOnly); f.write("content"); }

        QString pattern = dir.path() + QString("/target.rs");
        QString result = Tools::execute("glob", QJsonObject{{"pattern", pattern}});
        QVERIFY(result.contains("target.rs"));
    }

    void globDirPrefixWithRecursive() {
        QTemporaryDir dir;
        { QFile f(dir.path() + "/a.py"); f.open(QIODevice::WriteOnly); f.write("x"); }
        QDir(dir.path()).mkdir("sub");
        { QFile f(dir.path() + "/sub/b.py"); f.open(QIODevice::WriteOnly); f.write("y"); }

        QString pattern = dir.path() + QString("/**/*.py");
        QString result = Tools::execute("glob", QJsonObject{{"pattern", pattern}});
        QVERIFY(result.contains("a.py"));
        QVERIFY(result.contains("sub/b.py"));
    }

    // ── Tools: todowrite ────────────────────────────────────────────

    void todowriteEchoesBackValidTodos() {
        QJsonArray todos;
        todos.append(QJsonObject{{"content", "Find auth code"}, {"status", "in_progress"}});
        todos.append(QJsonObject{{"content", "Add JWT"}, {"status", "pending"}});
        todos.append(QJsonObject{{"content", "Write tests"}, {"status", "pending"}});

        QString result = Tools::execute("todowrite", QJsonObject{{"todos", todos}});
        QVERIFY(result.contains("[→] Find auth code"));
        QVERIFY(result.contains("[ ] Add JWT"));
        QVERIFY(result.contains("[ ] Write tests"));
    }

    void todowriteRejectsMultipleInProgress() {
        QJsonArray todos;
        todos.append(QJsonObject{{"content", "Task A"}, {"status", "in_progress"}});
        todos.append(QJsonObject{{"content", "Task B"}, {"status", "in_progress"}});

        QString result = Tools::execute("todowrite", QJsonObject{{"todos", todos}});
        QVERIFY(result.contains("Error"));
        QVERIFY(result.contains("in_progress"));
    }

    void todowriteRejectsInvalidStatus() {
        QJsonArray todos;
        todos.append(QJsonObject{{"content", "Task A"}, {"status", "done"}});

        QString result = Tools::execute("todowrite", QJsonObject{{"todos", todos}});
        QVERIFY(result.contains("todos[0].status: must be one of pending, in_progress, completed"));
    }

    void todowriteRejectsEmptyContent() {
        QJsonArray todos;
        todos.append(QJsonObject{{"content", ""}, {"status", "pending"}});

        QString result = Tools::execute("todowrite", QJsonObject{{"todos", todos}});
        QVERIFY(result.contains("content is empty"));
    }

    void todowriteRejectsEmptyList() {
        QString result = Tools::execute("todowrite",
            QJsonObject{{"todos", QJsonArray()}});
        QVERIFY(result.contains("empty"));
    }

    void todowriteAllPendingIsValid() {
        QJsonArray todos;
        todos.append(QJsonObject{{"content", "Task A"}, {"status", "pending"}});
        todos.append(QJsonObject{{"content", "Task B"}, {"status", "pending"}});

        QString result = Tools::execute("todowrite", QJsonObject{{"todos", todos}});
        QVERIFY(!result.contains("Error"));
    }

    void todowriteAllowsAllCompleted() {
        QJsonArray todos;
        todos.append(QJsonObject{{"content", "Task A"}, {"status", "completed"}});
        todos.append(QJsonObject{{"content", "Task B"}, {"status", "completed"}});

        QString result = Tools::execute("todowrite", QJsonObject{{"todos", todos}});
        QVERIFY(result.contains("[✓]"));
    }

    // ── Tools: ask_user_question ────────────────────────────────────

    void askUserQuestionDefinitionExists() {
        bool found = false;
        for (const QJsonValue& v : Tools::toolDefinitions()) {
            if (v.toObject()["function"].toObject()["name"].toString() == "ask_user_question")
                found = true;
        }
        QVERIFY(found);
    }

    void askUserQuestionExecuteReturnsHarnessMessage() {
        QString result = Tools::execute("ask_user_question", QJsonObject());
        QVERIFY(result.contains("harness"));
    }

    void askUserQuestionIsNotReadonly() {
        QVERIFY(!Tools::isReadOnly("ask_user_question"));
    }

    // ── Tools: schema content validation ──────────────────────────

    static QJsonObject findTool(const QString& name) {
        for (const QJsonValue& v : Tools::toolDefinitions()) {
            QJsonObject fn = v.toObject()["function"].toObject();
            if (fn["name"].toString() == name)
                return fn;
        }
        return {};
    }

    void todowriteSchemaItemsAreObjectsNotStrings() {
        QJsonObject fn = findTool("todowrite");
        QVERIFY(!fn.isEmpty());
        QJsonObject params = fn["parameters"].toObject();
        QJsonObject todos = params["properties"].toObject()["todos"].toObject();
        QCOMPARE(todos["type"].toString(), QString("array"));
        QJsonObject items = todos["items"].toObject();
        QCOMPARE(items["type"].toString(), QString("object"));
        QJsonArray req = items["required"].toArray();
        QVERIFY(req.contains("content"));
        QVERIFY(req.contains("status"));
        QJsonObject props = items["properties"].toObject();
        QCOMPARE(props["content"].toObject()["type"].toString(), QString("string"));
        QCOMPARE(props["status"].toObject()["type"].toString(), QString("string"));
        QJsonArray statusEnum = props["status"].toObject()["enum"].toArray();
        QVERIFY(statusEnum.contains("pending"));
        QVERIFY(statusEnum.contains("in_progress"));
        QVERIFY(statusEnum.contains("completed"));
    }

    void applyChangesSchemaHasFullOperationProperties() {
        QJsonObject fn = findTool("apply_changes");
        QVERIFY(!fn.isEmpty());
        QJsonObject params = fn["parameters"].toObject();
        QJsonObject props = params["properties"].toObject();

        // changes array
        QJsonObject changes = props["changes"].toObject();
        QCOMPARE(changes["type"].toString(), QString("array"));
        QJsonObject changeItems = changes["items"].toObject();
        QCOMPARE(changeItems["type"].toString(), QString("object"));
        QJsonArray changeReq = changeItems["required"].toArray();
        QVERIFY(changeReq.contains("path"));
        QVERIFY(changeReq.contains("operations"));

        // operations within each change
        QJsonObject operations =
            changeItems["properties"].toObject()["operations"].toObject();
        QCOMPARE(operations["type"].toString(), QString("array"));
        QJsonObject opItems = operations["items"].toObject();
        QCOMPARE(opItems["type"].toString(), QString("object"));
        QJsonArray opReq = opItems["required"].toArray();
        QVERIFY(opReq.contains("kind"));
        QJsonObject opProps = opItems["properties"].toObject();
        QJsonArray kindEnum = opProps["kind"].toObject()["enum"].toArray();
        QVERIFY(kindEnum.contains("replace"));
        QVERIFY(kindEnum.contains("insert_after"));
        QVERIFY(kindEnum.contains("delete"));
        QCOMPARE(opProps["old"].toObject()["type"].toString(), QString("string"));
        QCOMPARE(opProps["new"].toObject()["type"].toString(), QString("string"));
        QCOMPARE(opProps["anchor"].toObject()["type"].toString(), QString("string"));
        QCOMPARE(opProps["text"].toObject()["type"].toString(), QString("string"));
        QCOMPARE(opProps["expected_matches"].toObject()["type"].toString(), QString("integer"));

        // dry_run
        QJsonObject dryRun = props["dry_run"].toObject();
        QCOMPARE(dryRun["type"].toString(), QString("boolean"));
        QVERIFY(!dryRun["description"].toString().isEmpty());

        // postconditions
        QJsonObject post = props["postconditions"].toObject();
        QCOMPARE(post["type"].toString(), QString("array"));
        QJsonObject postItems = post["items"].toObject();
        QCOMPARE(postItems["type"].toString(), QString("object"));
        QJsonObject postProps = postItems["properties"].toObject();
        QVERIFY(postProps.contains("contains"));
        QVERIFY(postProps.contains("does_not_contain"));
        QCOMPARE(postProps["contains"].toObject()["type"].toString(), QString("string"));
        QCOMPARE(postProps["does_not_contain"].toObject()["type"].toString(), QString("string"));
    }

    // ── Tools: per-run ToolContext isolation ────────────────────────

    void toolContextSudoProviderPerContext() {
        Tools::ToolContext a, b;
        a.setSudoProvider([](const QString&) { return QString("pw-a"); });
        b.setSudoProvider([](const QString&) { return QString("pw-b"); });
        QCOMPARE(a.sudoProvider()(QString()), QString("pw-a"));
        QCOMPARE(b.sudoProvider()(QString()), QString("pw-b"));
    }

    void toolContextCachedPasswordNotShared() {
        Tools::ToolContext a, b;
        a.setCachedSudoPassword("secret");
        QVERIFY(b.cachedSudoPassword().isEmpty());
        a.clearSudo();
        QVERIFY(a.cachedSudoPassword().isEmpty());
    }

    void toolContextRunBashRefusesSudoWithoutProvider() {
        // A context with no provider must refuse sudo regardless of the default.
        Tools::ToolContext ctx;
        QString r = Tools::execute("run_bash",
                                   QJsonObject{{"command", "sudo true"}, {"elevated", true}},
                                   nullptr, &ctx);
        QVERIFY(r.contains("no password provider"));
    }

    void runBashSudoRequiresExplicitElevation() {
        Tools::ToolContext ctx; bool prompted = false;
        ctx.setSudoProvider([&prompted](const QString&) { prompted = true; return QString("secret"); });
        QString r = Tools::execute("run_bash", QJsonObject{{"command", "sudo true"}}, nullptr, &ctx);
        QVERIFY(r.contains("Elevation required"));
        QVERIFY(!prompted);
    }

    void runBashSudoMentionsDoNotPrompt() {
        for (const QString& command : {QString("echo sudo"), QString("echo 'sudo apt update'"), QString("# sudo\\necho ok")}) {
            Tools::ToolContext ctx; bool prompted = false;
            ctx.setSudoProvider([&prompted](const QString&) { prompted = true; return QString("secret"); });
            QString r = Tools::execute("run_bash", QJsonObject{{"command", command}}, nullptr, &ctx);
            QVERIFY(!r.contains("Elevation required"));
            QVERIFY(!prompted);
        }
    }

    void runBashRejectsElevatedWithoutSudo() {
        // Regression: elevated=true on a command with no `sudo` used to be a
        // silent no-op (ran unprivileged, no prompt, no error). It must fail
        // loudly, and must NOT run the command.
        Tools::ToolContext ctx;
        QString r = Tools::execute("run_bash",
            QJsonObject{{"command", "echo should-not-run"}, {"elevated", true}},
            nullptr, &ctx);
        QVERIFY(r.contains("elevated=true"));
        QVERIFY(r.contains("does not invoke sudo"));
        QVERIFY(!r.contains("should-not-run"));
    }

    void runBashRejectsElevatedWithOnlyQuotedSudo() {
        // A quoted/comment mention of sudo is data, not an invocation: it must
        // not satisfy elevated=true.
        Tools::ToolContext ctx;
        QString r = Tools::execute("run_bash",
            QJsonObject{{"command", "echo 'sudo apt update'"}, {"elevated", true}},
            nullptr, &ctx);
        QVERIFY(r.contains("does not invoke sudo"));
        QVERIFY(!r.contains("apt update"));
    }

    void runBashPlainCommandWithoutElevatedStillRuns() {
        // Regression guard: ordinary (non-elevated) commands are unaffected.
        QString r = Tools::execute("run_bash", QJsonObject{{"command", "echo hello-plain"}});
        QVERIFY(r.contains("hello-plain"));
    }

    void runBashCwd() {
        QTemporaryDir dir;
        QString result = Tools::execute("run_bash",
            QJsonObject{{"command", "touch marker.txt && ls"}, {"cwd", dir.path()}});
        QVERIFY(result.contains("marker.txt"));
        QVERIFY(QFileInfo(dir.path() + "/marker.txt").exists());
    }

    void runBashInvalidCwd() {
        QString result = Tools::execute("run_bash",
            QJsonObject{{"command", "pwd"}, {"cwd", "/nonexistent_dir_xyz"}});
        QVERIFY(result.contains("cwd not found"));
    }

    void runPythonCwd() {
        QTemporaryDir dir;
        Tools::execute("run_python",
            QJsonObject{{"code", "open('marker.txt','w').write('x')"}, {"cwd", dir.path()}});
        QVERIFY(QFileInfo(dir.path() + "/marker.txt").exists());
    }

    void runPythonDescriptionWarnsWhenPythonIsMissing() {
        // The tool used to be advertised identically on every machine, so a
        // model asked for "a script" reached for Python on a box without it and
        // the turn died on a guaranteed failure. The description now carries the
        // warning -- and only when there is nothing to run.
        auto descOf = [](const QJsonArray& tools) {
            for (const QJsonValue& v : tools) {
                QJsonObject fn = v.toObject()["function"].toObject();
                if (fn["name"].toString() == "run_python") return fn["description"].toString();
            }
            return QString();
        };
        const QJsonArray noPython =
            Tools::platformTools(Tools::baseToolDefinitions(), true, "PowerShell 7", false, false);
        const QJsonArray withPython =
            Tools::platformTools(Tools::baseToolDefinitions(), true, "PowerShell 7", false, true);

        QVERIFY2(descOf(noPython).contains("Python 3 is not installed"), qPrintable(descOf(noPython)));
        QVERIFY2(descOf(noPython).contains("restart"), qPrintable(descOf(noPython)));
        QVERIFY2(!descOf(withPython).contains("not installed"), qPrintable(descOf(withPython)));
        // the warning must not cost bytes on a machine that has Python
        QCOMPARE(descOf(withPython).size() + 1 <= descOf(noPython).size(), true);
    }

    void runPythonNotStoreStub() {
        // Regression: the resolver used to return the bare name "python3",
        // which on Windows resolves to the Microsoft Store app-execution-alias
        // stub -- it prints "Python was not found; run without arguments to
        // install from the Microsoft Store" and exits 9009, even when a real
        // Python is installed further down PATH. Measured on Windows 11 25H2.
        QString out = Tools::execute("run_python", QJsonObject{{"code", "print(6*7)"}});
        if (out.contains("Python 3 was not found")) QSKIP("no Python 3 on this machine");
        if (out.contains("Could not start"))        QSKIP("interpreter could not be started");
        QVERIFY2(!out.contains("Microsoft Store"), qPrintable(out));
        QVERIFY2(out.contains("42"), qPrintable(out));
    }

    void readMultipleFilesSchemaHasStringItems() {
        for (const QJsonValue& v : Tools::toolDefinitions()) {
            QJsonObject fn = v.toObject()["function"].toObject();
            if (fn["name"].toString() == "read_multiple_files") {
                QJsonObject paths = fn["parameters"].toObject()["properties"].toObject()["paths"].toObject();
                QCOMPARE(paths["type"].toString(), QString("array"));
                QCOMPARE(paths["items"].toObject()["type"].toString(), QString("string"));
                return;
            }
        }
        QFAIL("read_multiple_files not found");
    }

    void readMultipleFilesLimitsFollowOutputLimit() {
        QTemporaryDir dir;
        QString path = dir.path() + "/big.txt";
        QStringList lines;
        for (int i = 1; i <= 2000; ++i) lines << QString("line %1").arg(i);
        { QFile f(path); f.open(QIODevice::WriteOnly); f.write(lines.join("\n").toUtf8()); }

        Tools::setToolOutputMaxChars(1000);
        QString result = Tools::execute("read_multiple_files",
            QJsonObject{{"paths", QJsonArray{path}}});
        Tools::setToolOutputMaxChars(250000);

        QVERIFY(result.contains("showed lines 1-"));
        QVERIFY(result.contains("read_file with offset="));
    }

    static void servePlain(QTcpServer& server, const QByteArray& body) {
        QObject::connect(&server, &QTcpServer::newConnection, [&server, body]() {
            QTcpSocket* sock = server.nextPendingConnection();
            QObject::connect(sock, &QTcpSocket::disconnected, sock, &QObject::deleteLater);
            QObject::connect(sock, &QTcpSocket::readyRead, [sock, body]() {
                sock->readAll();
                QByteArray head = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: "
                                  + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n";
                sock->write(head);
                sock->write(body);
                sock->disconnectFromHost();
            });
        });
    }

    void fetchUrlTruncatesToOutputLimit() {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        servePlain(server, QByteArray(5000, 'x'));

        QString url = QString("http://127.0.0.1:%1/").arg(server.serverPort());
        Tools::setToolOutputMaxChars(1000);
        QString result = Tools::execute("fetch_url", QJsonObject{{"url", url}});
        Tools::setToolOutputMaxChars(250000);

        QVERIFY(result.contains("truncated at 1000"));
        QVERIFY(result.size() < 5000);
    }

    void fetchUrlBlocksBinaryBody() {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        QByteArray body;
        for (int i = 0; i < 200; ++i) body += QByteArray("a\0b\0c\0", 6);
        servePlain(server, body);

        QString url = QString("http://127.0.0.1:%1/").arg(server.serverPort());
        QString result = Tools::execute("fetch_url", QJsonObject{{"url", url}});
        QVERIFY2(result.contains("binary", Qt::CaseInsensitive), qPrintable(result));
    }

    void fetchUrlMaxCharsOverride() {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        servePlain(server, QByteArray(5000, 'x'));

        QString url = QString("http://127.0.0.1:%1/").arg(server.serverPort());
        Tools::setToolOutputMaxChars(1000);
        QString result = Tools::execute("fetch_url",
            QJsonObject{{"url", url}, {"max_chars", 0}});
        Tools::setToolOutputMaxChars(250000);

        QVERIFY(!result.contains("truncated"));
        QVERIFY(result.size() >= 5000);
    }

    void downloadFileDirAndFilename() {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        servePlain(server, QByteArray("hello download"));

        QTemporaryDir dir;
        QString url = QString("http://127.0.0.1:%1/").arg(server.serverPort());
        QString result = Tools::execute("download_file",
            QJsonObject{{"url", url}, {"filename", "report.txt"}, {"dir", dir.path()}});
        QVERIFY(result.contains("Downloaded to"));
        QFile f(dir.path() + "/report.txt");
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(QString::fromUtf8(f.readAll()), QString("hello download"));
    }

    void downloadFileMaxSizeExceeded() {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        servePlain(server, QByteArray(1024 * 1024 + 100, 'x'));

        QTemporaryDir dir;
        QString url = QString("http://127.0.0.1:%1/").arg(server.serverPort());
        QString result = Tools::execute("download_file",
            QJsonObject{{"url", url}, {"filename", "big.bin"}, {"dir", dir.path()}, {"max_size_mb", 1}});
        QVERIFY(result.contains("exceeds maximum size"));
        QVERIFY(!QFileInfo(dir.path() + "/big.bin").exists());
    }

    void downloadFileMaxSizeUnlimited() {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        servePlain(server, QByteArray(1024 * 1024 + 100, 'x'));

        QTemporaryDir dir;
        QString url = QString("http://127.0.0.1:%1/").arg(server.serverPort());
        QString result = Tools::execute("download_file",
            QJsonObject{{"url", url}, {"filename", "big.bin"}, {"dir", dir.path()}, {"max_size_mb", 0}});
        QVERIFY(result.contains("Downloaded to"));
        QFileInfo fi(dir.path() + "/big.bin");
        QVERIFY(fi.exists() && fi.size() > 1024 * 1024);
    }

    // ── Tools: sudo askpass ─────────────────────────────────────────

    void sudoRewriteForAskpass() {
        QCOMPARE(Tools::rewriteSudoForAskpass("sudo apt update"),
                 QString("sudo -A apt update"));
        // stdin no longer carries the password, so -S must be replaced.
        QCOMPARE(Tools::rewriteSudoForAskpass("sudo -S apt update"),
                 QString("sudo -A apt update"));
        QCOMPARE(Tools::rewriteSudoForAskpass("sudo -A apt update"),
                 QString("sudo -A apt update"));
        // Every occurrence, not just the first — askpass works per invocation.
        QCOMPARE(Tools::rewriteSudoForAskpass("sudo apt update && sudo apt upgrade"),
                 QString("sudo -A apt update && sudo -A apt upgrade"));
        QCOMPARE(Tools::rewriteSudoForAskpass("echo hi | sudo tee /etc/f"),
                 QString("echo hi | sudo -A tee /etc/f"));
        // Word boundaries: these are not sudo.
        QCOMPARE(Tools::rewriteSudoForAskpass("echo sudoku"), QString("echo sudoku"));
        QCOMPARE(Tools::rewriteSudoForAskpass("ls /dev/pseudo-tty"),
                 QString("ls /dev/pseudo-tty"));
        QCOMPARE(Tools::rewriteSudoForAskpass("echo sudo"), QString("echo sudo"));
        QCOMPARE(Tools::rewriteSudoForAskpass("echo 'sudo apt update'"),
                 QString("echo 'sudo apt update'"));
    }

    void sudoAuthenticatesViaAskpass() {
#ifdef Q_OS_UNIX
        // Stub sudo that only succeeds when given -A plus a working askpass.
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QString sudoPath = dir.path() + "/sudo";
        QFile f(sudoPath);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("#!/bin/bash\n"
                "if [ \"$1\" != \"-A\" ]; then echo \"sudo: no tty present\" >&2; exit 1; fi\n"
                "shift\n"
                "pw=\"$(\"$SUDO_ASKPASS\")\"\n"
                "if [ -n \"${PENGY_SUDO_PASSWORD:-}\" ]; then echo \"LEAK:${PENGY_SUDO_PASSWORD}\"; fi\n"
                "if grep -q s3cret \"$SUDO_ASKPASS\" 2>/dev/null; then echo \"SCRIPTLEAK\"; fi\n"
                "echo \"pw=$pw\"\n"
                "exec \"$@\"\n");
        f.close();
        QFile::setPermissions(sudoPath, QFile::ReadOwner | QFile::WriteOwner |
                                        QFile::ExeOwner | QFile::ReadOther | QFile::ExeOther);

        QByteArray oldPath = qgetenv("PATH");
        qputenv("PATH", dir.path().toUtf8() + ":" + oldPath);

        Tools::ToolContext ctx;
        ctx.setSudoProvider([](const QString&) { return QString("s3cret"); });

        // Shapes the old stdin-piped `sudo -S` broke on.
        const QStringList commands = {
            "sudo echo hi",
            "echo a; cat > /dev/null; sudo echo hi",
            "sudo echo one; sudo echo two",
            "sudo echo hi < /dev/null",
            "sudo -S echo hi",
            "echo hi | sudo tee /dev/null",
        };
        for (const QString& c : commands) {
            QString r = Tools::execute("run_bash", QJsonObject{{"command", c}, {"elevated", true}},
                                       nullptr, &ctx);
            QVERIFY2(r.contains("pw=s3cret"),
                     qPrintable(QString("%1 -> %2").arg(c, r)));
            QVERIFY2(!r.contains("no tty present"),
                     qPrintable(QString("%1 -> %2").arg(c, r)));
            QVERIFY2(!r.contains("LEAK:"),
                     qPrintable(QString("password leaked into env: %1 -> %2").arg(c, r)));
            QVERIFY2(!r.contains("SCRIPTLEAK"),
                     qPrintable(QString("password leaked into askpass script: %1 -> %2").arg(c, r)));
        }

        qputenv("PATH", oldPath);
#endif
    }

    // ── Tools: run_bash host= (remote execution + remote sudo) ─────
    //
    // A stub `ssh` on PATH stands in for the real client: it records its argv
    // and runs the `sh -s` wrapper locally in a separate session.  That mirrors
    // the real process topology — killing the local "ssh" (Stop/timeout) does
    // not signal the "remote" shell directly; only the closed stdin channel
    // reaches it — so the wrapper's cleanup and kill paths are exercised
    // honestly.  Mirrors Python's TestRemoteRunBash — keep in sync.


    void remoteHostValidationRejectsInjection() {
#ifdef Q_OS_UNIX
        RemoteStub stub;
        Tools::ToolContext ctx; QStringList prompts;
        recordingProvider(ctx, &prompts);
        for (const QString& host : {QString("-oProxyCommand=touch /tmp/x"), QString("a b"), QString("a;b"),
                                    QString("`id`"), QString("$(id)"), QString("a/b"), QString("'q'")}) {
            QString r = Tools::execute("run_bash", QJsonObject{{"command", "sudo true"}, {"elevated", true}, {"host", host}},
                                       nullptr, &ctx);
            QVERIFY2(r.startsWith("Error: invalid host"), qPrintable(host + " -> " + r));
        }
        QVERIFY(prompts.isEmpty());
        QVERIFY(!QFile::exists(stub.argvLog));
#endif
    }

    void remoteHostValidationAcceptsSshDestinations() {
        for (const QString& host : {QString("web1"), QString("pat@web1.lan"), QString("web-1.example.com"),
                                    QString("::1"), QString("fe80::1%eth0")})
            QVERIFY2(Tools::validateHost(host).isEmpty(), qPrintable(host));
    }

    void remoteSshArgv() {
#ifdef Q_OS_UNIX
        RemoteStub stub;
        Tools::execute("run_bash", QJsonObject{{"command", "true"}, {"host", "web1"}});
        QFile f(stub.argvLog);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QStringList argv = QString::fromUtf8(f.readAll()).split('\n', Qt::SkipEmptyParts);
        QVERIFY(argv.size() >= 4);
        QCOMPARE(argv.mid(argv.size() - 4), QStringList({"--", "web1", "sh", "-s"}));
        QVERIFY(argv.contains("-T") && argv.contains("BatchMode=yes"));
#endif
    }

    void remoteUnelevatedCommand() {
#ifdef Q_OS_UNIX
        RemoteStub stub;
        QString r = Tools::execute("run_bash", QJsonObject{
            {"command", "pwd; echo \"askpass=${SUDO_ASKPASS:-none}\"; cat; echo stdin-closed; exit 7"},
            {"cwd", stub.dir.path()}, {"host", "web1"}});
        QVERIFY2(r.contains(stub.dir.path()), qPrintable(r));
        QVERIFY2(r.contains("askpass=none"), qPrintable(r));
        QVERIFY2(r.contains("stdin-closed"), qPrintable(r));
        QVERIFY2(r.contains("[Exit code: 7]"), qPrintable(r));
        QCOMPARE(stub.runtimeEntries(), 0);
#endif
    }

    void remoteCwdFailure() {
#ifdef Q_OS_UNIX
        RemoteStub stub;
        QString r = Tools::execute("run_bash", QJsonObject{
            {"command", "pwd"}, {"cwd", "/nonexistent_dir_xyz"}, {"host", "web1"}});
        QVERIFY2(r.contains("[Exit code: 126]"), qPrintable(r));
#endif
    }

    void remoteElevationRulesApply() {
#ifdef Q_OS_UNIX
        RemoteStub stub;
        Tools::ToolContext ctx; QStringList prompts;
        recordingProvider(ctx, &prompts);
        QVERIFY(Tools::execute("run_bash", QJsonObject{{"command", "sudo true"}, {"host", "web1"}},
                               nullptr, &ctx).contains("Elevation required"));
        QVERIFY(Tools::execute("run_bash", QJsonObject{{"command", "echo 'sudo true'"}, {"elevated", true}, {"host", "web1"}},
                               nullptr, &ctx).contains("does not invoke sudo"));
        QVERIFY(Tools::execute("run_bash", QJsonObject{{"command", "ssh web1 sudo true"}, {"elevated", true}},
                               nullptr, &ctx).contains("does not invoke sudo"));
        QVERIFY(prompts.isEmpty());
#endif
    }

    void remoteSudoDeliversPasswordWithoutLeaking() {
#ifdef Q_OS_UNIX
        RemoteStub stub;
        const QString password = "p'a$s w\"d\\x";
        Tools::ToolContext ctx; QStringList prompts;
        recordingProvider(ctx, &prompts, {{"web1", password}});
        for (const QString& c : {QString("sudo echo hi"), QString("echo a; cat > /dev/null; sudo echo hi"),
                                 QString("sudo echo one; sudo echo two"), QString("echo x | sudo cat"),
                                 QString("sudo -S echo hi")}) {
            QString r = Tools::execute("run_bash", QJsonObject{{"command", c}, {"elevated", true}, {"host", "web1"}},
                                       nullptr, &ctx);
            QVERIFY2(r.contains("pw=" + password), qPrintable(c + " -> " + r));
            QVERIFY2(!r.contains("terminal is required"), qPrintable(c + " -> " + r));
        }
        QString r = Tools::execute("run_bash", QJsonObject{{"command", "sudo env"}, {"elevated", true}, {"host", "web1"}},
                                   nullptr, &ctx);
        QCOMPARE(r.count(password), 1);  // only the stub's pw= line, never env
        QCOMPARE(prompts, QStringList({"web1"}));  // cached for the rest of the run
        QCOMPARE(stub.runtimeEntries(), 0);
        QFile f(stub.argvLog);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QVERIFY(!QString::fromUtf8(f.readAll()).contains(password));
#endif
    }

    void remotePasswordsCachedPerHost() {
#ifdef Q_OS_UNIX
        RemoteStub stub;
        Tools::ToolContext ctx; QStringList prompts;
        recordingProvider(ctx, &prompts, {{"web1", "pw-web1"}, {"db2", "pw-db2"}});
        auto run = [&ctx](const QString& host) {
            return Tools::execute("run_bash", QJsonObject{{"command", "sudo true"}, {"elevated", true}, {"host", host}},
                                  nullptr, &ctx);
        };
        QString r1 = run("web1"), r2 = run("db2"), r3 = run("web1");
        QVERIFY(r1.contains("pw=pw-web1") && r2.contains("pw=pw-db2") && r3.contains("pw=pw-web1"));
        QCOMPARE(prompts, QStringList({"web1", "db2"}));
        ctx.clearSudo();
        QVERIFY(!ctx.hasCachedSudoPassword("web1") && !ctx.hasCachedSudoPassword("db2"));
#endif
    }

    void remoteLocalPromptKeyedSeparately() {
#ifdef Q_OS_UNIX
        RemoteStub stub;
        Tools::ToolContext ctx; QStringList prompts;
        recordingProvider(ctx, &prompts, {{"", "local-pw"}, {"web1", "remote-pw"}});
        QVERIFY(Tools::execute("run_bash", QJsonObject{{"command", "sudo true"}, {"elevated", true}},
                               nullptr, &ctx).contains("pw=local-pw"));
        QVERIFY(Tools::execute("run_bash", QJsonObject{{"command", "sudo true"}, {"elevated", true}, {"host", "web1"}},
                               nullptr, &ctx).contains("pw=remote-pw"));
        QCOMPARE(prompts, QStringList({"", "web1"}));
#endif
    }

    void remoteAuthFailureEvictsOnlyThatHost_data() {
        QTest::addColumn<QString>("host");
        QTest::newRow("local") << QString();
        QTest::newRow("remote") << QString("web1");
    }

    void remoteAuthFailureEvictsOnlyThatHost() {
#ifdef Q_OS_UNIX
        QFETCH(QString, host);
        RemoteStub stub;
        Tools::ToolContext ctx; QStringList prompts;
        recordingProvider(ctx, &prompts, {{host, "wrong"}});
        ctx.setCachedSudoPassword("fine", "other");
        QJsonObject args{{"command", "sudo true"}, {"elevated", true}};
        if (!host.isEmpty()) args["host"] = host;
        QString r = Tools::execute("run_bash", args, nullptr, &ctx);
        QVERIFY2(r.contains("sudo authentication failed"), qPrintable(r));
        QVERIFY(!ctx.hasCachedSudoPassword(host));
        QCOMPARE(ctx.cachedSudoPassword("other"), QString("fine"));
        Tools::execute("run_bash", args, nullptr, &ctx);
        QCOMPARE(prompts, QStringList({host, host}));  // re-prompted, not replayed
#endif
    }

    void remoteStopKillsCommandAndCleansUp() {
#ifdef Q_OS_UNIX
        RemoteStub stub;
        Tools::ToolContext ctx; QStringList prompts;
        recordingProvider(ctx, &prompts);
        const QString marker = stub.dir.path() + "/remote-pid";
        std::atomic<bool> done{false};
        QElapsedTimer timer; timer.start();
        std::thread t([&] {
            Tools::execute("run_bash", QJsonObject{
                {"command", QString("sudo sh -c 'echo $$ > %1; exec sleep 30'").arg(marker)},
                {"elevated", true}, {"host", "web1"}}, nullptr, &ctx);
            done = true;
        });
        auto markerPid = [&marker]() -> qint64 {
            QFile f(marker);
            if (!f.open(QIODevice::ReadOnly)) return 0;
            return QString::fromUtf8(f.readAll()).trimmed().toLongLong();
        };
        for (int i = 0; i < 100 && markerPid() == 0; ++i) QThread::msleep(50);
        bool askpassExisted = stub.runtimeEntries() > 0;
        ctx.killAll();
        for (int i = 0; i < 200 && !done; ++i) QThread::msleep(50);
        bool returned = done.load();
        if (returned) t.join(); else t.detach();
        QVERIFY2(askpassExisted, "askpass dir should exist mid-run");
        QVERIFY2(returned, "run_bash did not return after Stop");
        QVERIFY(timer.elapsed() < 10000);
        qint64 pid = markerPid();
        QVERIFY(pid > 0);
        bool alive = true;
        for (int i = 0; i < 100; ++i) {
            if (::kill(pid, 0) != 0) { alive = false; break; }
            QThread::msleep(50);
        }
        if (alive) {
            ::kill(pid, SIGKILL);
            QFAIL("remote command survived Stop");
        }
        for (int i = 0; i < 100 && stub.runtimeEntries() > 0; ++i) QThread::msleep(50);
        QVERIFY2(stub.runtimeEntries() == 0, "askpass dir leaked after Stop");
#endif
    }

    void remoteMissingSshClient() {
#ifdef Q_OS_UNIX
        QTemporaryDir empty;
        QByteArray oldPath = qgetenv("PATH");
        qputenv("PATH", empty.path().toUtf8());
        QString r = Tools::execute("run_bash", QJsonObject{{"command", "true"}, {"host", "web1"}});
        qputenv("PATH", oldPath);
        QVERIFY2(r.startsWith("Error") && r.contains("ssh"), qPrintable(r));
#endif
    }

    void remoteSshConnectionFailureHint() {
#ifdef Q_OS_UNIX
        RemoteStub stub;
        RemoteStub::writeExec(stub.bin + "/ssh",
            "#!/bin/sh\necho 'user@web1: Permission denied (publickey).' >&2\nexit 255\n");
        QString r = Tools::execute("run_bash", QJsonObject{{"command", "true"}, {"host", "web1"}});
        QVERIFY2(r.contains("ssh to web1 failed"), qPrintable(r));
#endif
    }

    void remoteLargeCommandDoesNotDeadlock() {
#ifdef Q_OS_UNIX
        RemoteStub stub;
        QString payload(100000, 'x');
        QString r = Tools::execute("run_bash", QJsonObject{
            {"command", "printf %s " + payload + " | wc -c"}, {"host", "web1"}});
        QVERIFY2(r.contains("100000"), qPrintable(r.left(500)));
#endif
    }

    void remoteWrapperParsesUnderSh() {
#ifdef Q_OS_UNIX
        QString script = Tools::buildRemoteScript("echo 'hi'\nsudo -A true", true, "a'b\"c$d\\e\nf", "/tmp");
        QProcess sh;
        sh.start("sh", {"-n"});
        QVERIFY(sh.waitForStarted());
        sh.write(script.toUtf8());
        sh.closeWriteChannel();
        QVERIFY(sh.waitForFinished());
        QCOMPARE(sh.exitCode(), 0);
#endif
    }

    void remotePlaceholderTextInValuesIsNotSubstituted() {
        QString script = Tools::buildRemoteScript("echo __CWD__", true, "__COMMAND__ x", "/a b");
        QVERIFY2(script.contains("\npw='__COMMAND__ x'\n"), qPrintable(script));
        QVERIFY2(script.contains("\ncmd='echo __CWD__'\n"), qPrintable(script));
        QVERIFY2(script.contains("\ncwd='/a b'\n"), qPrintable(script));
    }

    void remoteShellQuoteMatchesShlex() {
        QCOMPARE(Tools::shellQuote(""), QString("''"));
        QCOMPARE(Tools::shellQuote("/tmp/a-b_c.d"), QString("/tmp/a-b_c.d"));
        QCOMPARE(Tools::shellQuote("a b"), QString("'a b'"));
        QCOMPARE(Tools::shellQuote("it's"), QString("'it'\"'\"'s'"));
    }

    void remoteWrapperMatchesOtherEditions() {
        // The wrapper must stay byte-identical across the Python, Rust and C++
        // editions; this is the SHA-256 of Python's `_REMOTE_WRAPPER`.
        QCOMPARE(QCryptographicHash::hash(Tools::remoteWrapper().toUtf8(), QCryptographicHash::Sha256).toHex(),
                 QByteArray("75d7e71ce303efd968769a96b9eb433eb9841ba446a363b718b33d54b6ac0fca"));
    }

    void remoteRealSshHost() {
        const QString host = qEnvironmentVariable("PENGY_TEST_SSH_HOST");
        if (host.isEmpty()) QSKIP("set PENGY_TEST_SSH_HOST to a key-auth ssh host");
        QString r = Tools::execute("run_bash", QJsonObject{
            {"command", "echo remote-ok; echo \"${SUDO_ASKPASS:-none}\"; yes | head -1"}, {"host", host}});
        QVERIFY2(r.contains("remote-ok") && r.contains("none"), qPrintable(r));
    }

    void toolContextKillAllOnlyAffectsOwn() {
#ifdef Q_OS_UNIX
        Tools::ToolContext a, b;
        QProcess proc;
        proc.setProgram("sleep");
        proc.setArguments({"30"});
        proc.setChildProcessModifier([] { setsid(); });
        proc.start();
        QVERIFY(proc.waitForStarted(3000));
        qint64 pid = proc.processId();
        b.registerProcess(pid);

        a.killAll();                       // must NOT kill b's process
        QCOMPARE(proc.state(), QProcess::Running);

        b.killAll();                       // now it should die
        QVERIFY(proc.waitForFinished(5000));
#endif
    }

    // ── Web server: startup ──────────────────────────────────────────
    // ── Attachments: cross-edition fixture safety ───────────────────

    void attachmentIdsAndDerivativesRejectUnsafeValues() {
        QVERIFY(!attachmentIdIsValid("../../bad"));
        QVERIFY(attachmentDerivativePath("sha256:AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", "thumbnail-256-v1.jpg").isEmpty());
        QVERIFY(attachmentDerivativePath("sha256:" + QString(64, 'a'), "other.bin").isEmpty());
    }

    void attachmentUnknownFieldsRoundTrip() {
        QJsonObject ref{{"v",1},{"id","sha256:" + QString(64, 'a')},{"kind","future-widget"},{"name","future.bin"},{"media_type","application/x-future"},{"byte_size",12.0},{"created_at","2026-09-03T14:25:00Z"},{"future",QJsonObject{{"preserve",true}}}};
        QJsonObject roundTrip = QJsonDocument::fromJson(QJsonDocument(ref).toJson(QJsonDocument::Compact)).object();
        QCOMPARE(roundTrip, ref);
    }

    void attachmentInvalidAndCorruptInputsFail() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QString invalid = dir.path() + "/bad.png";
        { QFile f(invalid); QVERIFY(f.open(QIODevice::WriteOnly)); f.write("not an image"); }
        QVERIFY(attachmentImportImage(invalid, "bad.png").isEmpty());
        QVERIFY(attachmentImageDataUrl(QJsonObject{{"kind","image"},{"id","sha256:" + QString(64, 'b')}}, 4096, 4.5, 85).isEmpty());
    }

    void attachmentExtensionlessPngGeneratesDerivatives() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString source = dir.path() + "/source.png";
        QImage image(32, 24, QImage::Format_RGB888);
        image.fill(QColor(20, 30, 40));
        QVERIFY(image.save(source, "PNG"));

        const QJsonObject ref = attachmentImportImage(source, "source.png", 4096, 4.5, 85);
        QVERIFY(!ref.isEmpty());
        const QString id = ref["id"].toString();
        QVERIFY(QFileInfo::exists(attachmentObjectPath(id)));
        QVERIFY(QFileInfo::exists(attachmentDerivativePath(id, "image-display-v1.jpg")));
        QVERIFY(QFileInfo::exists(attachmentDerivativePath(id, "thumbnail-256-v1.jpg")));

        // Reprocessing the extensionless SHA-256 object must retain detected
        // PNG semantics rather than falling back to suffix-based JPEG input.
        const ImageResult result = imagePreprocess(attachmentObjectPath(id), 4096, 4.5, 85);
        QVERIFY(result.ok);
        QCOMPARE(result.mime, QString("image/jpeg"));
    }


    void webServerBindsPort() {
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        QVERIFY(server.port() > 0);
    }

    // ── Web server: routing ──────────────────────────────────────────

    void webGetRootRedirects() {
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("GET", server.port(), "/");
        QCOMPARE(r.status, 302);
        QVERIFY2(r.location.contains("/chat/"),
                 qPrintable("Location was: " + r.location));
    }

    void webGetChatPage() {
        QJsonObject chat = chatCreate("Web Test Chat");
        QString chatId   = chat["id"].toString();

        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("GET", server.port(), "/chat/" + chatId);
        QCOMPARE(r.status, 200);
        QVERIFY(r.contentType.startsWith("text/html"));
        QVERIFY(r.body.contains("bootstrap"));
        QVERIFY(r.body.contains(chatId.toUtf8()));
    }

    void webSearchRouteAndSidebar() {
        auto make = [](const QString& title, int second, const char* role, const char* text) {
            QJsonObject chat = chatCreate(title);
            chat["created_at"] = QString("2026-01-01T00:00:%1").arg(second, 2, 10, QChar('0'));
            chat["messages"] = QJsonArray{QJsonObject{{"role", role}, {"content", text}}};
            chatSave(chat);
            return chat["id"].toString();
        };
        const QString titled = make("Nginx notes", 1, "user", "proxy_pass");
        const QString other = make("Other", 2, "assistant", "reverse proxy via nginx");

        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("GET", server.port(), "/search?q=nginx%20proxy");
        QCOMPARE(r.status, 200);
        const QJsonObject data = QJsonDocument::fromJson(r.body).object();
        const QJsonArray results = data["results"].toArray();
        QCOMPARE(results.size(), 2);
        QCOMPARE(results[0].toObject()["id"].toString(), other);  // newest first: no title holds both words
        QCOMPARE(results[1].toObject()["id"].toString(), titled);
        QCOMPARE(results[0].toObject()["hits"].toArray()[0].toObject()["index"].toInt(), 0);
        QCOMPARE(data["truncated"].toBool(), false);

        // Every page with the sidebar gets the search box and its script;
        // the chat page also gets the hit-revealing script.
        for (const QString& page : {"/chat/" + other, QString("/settings"), QString("/about")}) {
            const QByteArray html = webRequest("GET", server.port(), page).body;
            QVERIFY2(html.contains("id=\"chatSearch\"") && html.contains("id=\"chatList\""), qPrintable(page));
            QVERIFY2(html.contains("function runSearch()"), qPrintable(page));
            QVERIFY2(!html.contains("{{"), qPrintable(page));
        }
        QVERIFY(webRequest("GET", server.port(), "/chat/" + other).body.contains("function revealSearchHits()"));
    }

    void cliSearchNumbersMessagesAndLoadPrintsOne() {
        QJsonObject c = chatCreate("t");
        auto m = [](const char* role, const char* text) { return QJsonObject{{"role", role}, {"content", text}}; };
        c["messages"] = QJsonArray{m("user", "hello"), m("assistant", "hi"), m("user", "how do I set up nginx"),
                                   m("assistant", "Install **nginx** and edit the config.")};
        chatSave(c);
        const QString out = runCli({"/search NGINX", "/load 1 #4", "/load 1 9", "/search zzz", "/search", "/quit"});
        QVERIFY2(out.contains("#3    You:") && out.contains("#4    AI:"), qPrintable(out));
        QVERIFY2(out.contains("1 chat found. /load <n> to open one"), qPrintable(out));
        QVERIFY2(out.contains("── #4 Assistant"), qPrintable(out));
        QVERIFY2(out.contains("Install **nginx** and edit the config."), qPrintable(out));
        QVERIFY2(out.contains("/show 1 to read on from here"), qPrintable(out));
        QVERIFY2(out.contains("No message #9; this chat has 4."), qPrintable(out));
        QVERIFY2(out.contains("No chats match.") && out.contains("Usage: /search <words>"), qPrintable(out));
    }

    void webGetSettingsPage() {
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("GET", server.port(), "/settings");
        QCOMPARE(r.status, 200);
        QVERIFY(r.contentType.startsWith("text/html"));
        QVERIFY(r.body.contains("base_url"));
        QVERIFY(r.body.contains("api_key"));
        QVERIFY(r.body.contains("tool_confirmation"));
    }

    void webThemeRendersPersistsAndUsesTokens() {
        Config cfg = configLoad();
        cfg.themeMode = "dark";
        configSave(cfg);
        const QString chatId = chatCreate("Theme")["id"].toString();
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        auto htmlTag = [](const QByteArray& page) {
            const int start = page.indexOf("<html");
            return QString::fromUtf8(page.mid(start, page.indexOf('>', start) - start));
        };
        for (const QString& path : {"/chat/" + chatId, QString("/settings"), QString("/about")}) {
            const QByteArray page = webRequest("GET", server.port(), path).body;
            QVERIFY2(htmlTag(page).contains("data-bs-theme=\"dark\" data-theme-mode=\"dark\""), qPrintable(path));
            // The resolver runs before the stylesheet, so a dark page never flashes light.
            QVERIFY2(page.indexOf("prefers-color-scheme") < page.indexOf("bootstrap.min.css"), qPrintable(path));
            QVERIFY2(page.indexOf("{{") < 0, qPrintable(path));
            // Colours belong in the token block (the tool-card accent is a
            // deliberate theme-agnostic highlight).
            const QByteArray rest = page.mid(page.indexOf("</style>", page.indexOf("[data-bs-theme=\"dark\"]")));
            static const QRegularExpression hex("#[0-9a-fA-F]{6}\\b");
            for (auto it = hex.globalMatch(QString::fromUtf8(rest)); it.hasNext();) {
                const QString h = it.next().captured().toLower();
                QVERIFY2(h == "#f9e2af", qPrintable(path + ": stray colour " + h));
            }
        }
        const QByteArray settings = webRequest("GET", server.port(), "/settings").body;
        QVERIFY(settings.contains("<option value=\"dark\" selected>Dark</option>"));

        // "system" renders light as the no-JS fallback; the script resolves it.
        webRequest("POST", server.port(), "/settings", "theme_mode=system", "application/x-www-form-urlencoded");
        QCOMPARE(configLoad().themeMode, QString("system"));
        QVERIFY(htmlTag(webRequest("GET", server.port(), "/about").body)
                    .contains("data-bs-theme=\"light\" data-theme-mode=\"system\""));
        // Anything else is ignored, not saved; leaving the field out keeps it.
        webRequest("POST", server.port(), "/settings", "theme_mode=solarized", "application/x-www-form-urlencoded");
        QCOMPARE(configLoad().themeMode, QString("system"));
        webRequest("POST", server.port(), "/settings", "theme_mode=light", "application/x-www-form-urlencoded");
        webRequest("POST", server.port(), "/settings", "model=x", "application/x-www-form-urlencoded");
        QCOMPARE(configLoad().themeMode, QString("light"));
    }

    void webPostSettingsSavesAndRedirects() {
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        QByteArray form =
            "base_url=http%3A%2F%2Flocalhost%3A8080%2Fv1"
            "&api_key=sk-webtest"
            "&model=web-test-model"
            "&system_message=hi"
            "&tool_confirmation=safe"
            "&tool_timeout=45"
            "&context_keep_turns=3";
        WebResp r = webRequest("POST", server.port(), "/settings", form,
                               "application/x-www-form-urlencoded");
        QCOMPARE(r.status, 302);
        QVERIFY(r.location.contains("/settings"));

        Config cfg = configLoad();
        QCOMPARE(cfg.model, "web-test-model");
        QCOMPARE(cfg.toolConfirmation, "safe");
        QCOMPARE(cfg.toolTimeout, 45);
        QCOMPARE(cfg.contextKeepTurns, 3);
    }

    void webPostNewChatCreatesChat() {
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("POST", server.port(), "/chat/new");
        QCOMPARE(r.status, 302);
        QVERIFY(r.location.contains("/chat/"));

        QJsonArray chats = chatsLoad();
        QCOMPARE(chats.size(), 1);
        QCOMPARE(chats.first().toObject()["title"].toString(), "New Chat");
    }

    void webSendEmptyContentReturns400() {
        QJsonObject chat = chatCreate("Send Test");
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("POST", server.port(),
                               "/chat/" + chat["id"].toString() + "/send",
                               R"({"content":""})", "application/json");
        QCOMPARE(r.status, 400);
    }

    void webUnknownRouteReturns404() {
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("GET", server.port(), "/no/such/path");
        QCOMPARE(r.status, 404);
    }

    void webDeleteChatRemovesIt() {
        QJsonObject chat = chatCreate("Delete Me");
        QString chatId   = chat["id"].toString();
        QCOMPARE(chatsLoad().size(), 1);

        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("POST", server.port(), "/chat/" + chatId + "/delete");
        QCOMPARE(r.status, 302);
        QCOMPARE(chatsLoad().size(), 0);
    }

    void webStreamReturnsSSEHeaders() {
        QJsonObject chat = chatCreate("Stream Test");

        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        QNetworkAccessManager mgr;
        QNetworkRequest req(QUrl("http://127.0.0.1:" + QString::number(server.port()) +
                                 "/chat/" + chat["id"].toString() + "/stream"));
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::ManualRedirectPolicy);
        QNetworkReply* reply = mgr.get(req);

        // metaDataChanged fires when response headers arrive, before the body closes.
        // Perfect for SSE: we get the 200 + content-type without waiting for EOF.
        QEventLoop loop;
        QTimer::singleShot(4000, &loop, &QEventLoop::quit);
        QObject::connect(reply, &QNetworkReply::metaDataChanged, &loop, &QEventLoop::quit);
        loop.exec();

        int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        QString ct = reply->header(QNetworkRequest::ContentTypeHeader).toString();
        reply->abort();
        reply->deleteLater();

        QCOMPARE(status, 200);
        QVERIFY2(ct.startsWith("text/event-stream"), qPrintable(ct));
    }

    void webSseReplayResumesAfterCursorWithoutDuplicateToolRequest() {
        WebServer server("127.0.0.1", 0);
        const QString chatId = "sse-replay";
        server.testPushSse(chatId, QJsonObject{{"type", "tool_request"}, {"tool_call_id", "tool-1"}});
        server.testPushSse(chatId, QJsonObject{{"type", "tool_result"}, {"tool_call_id", "tool-1"}});
        server.testPushSse(chatId, QJsonObject{{"type", "final_response"}, {"content", "done"}});

        const QByteArray replay = server.testReplay(chatId, 0);
        QVERIFY(!replay.contains("tool_request"));
        QVERIFY(replay.contains("id: 1\n"));
        QVERIFY(replay.contains("tool_result"));
        QVERIFY(replay.contains("id: 2\n"));
        QVERIFY(replay.contains("final_response"));
    }

    void webSseDisconnectReconnectDeliversMissedFinalExactlyOnce() {
        WebServer server("127.0.0.1", 0);
        const QString chatId = "sse-disconnect";
        server.testPushSse(chatId, QJsonObject{{"type", "tool_request"}, {"tool_call_id", "tool-1"}});
        // The first stream disconnects after event 0. The producer keeps
        // logging events while no socket is attached.
        server.testPushSse(chatId, QJsonObject{{"type", "tool_result"}, {"tool_call_id", "tool-1"}});
        server.testPushSse(chatId, QJsonObject{{"type", "final_response"}, {"content", "done"}});

        const QByteArray replay = server.testReplay(chatId, 0);
        QCOMPARE(replay.count("tool_result"), 1);
        QCOMPARE(replay.count("final_response"), 1);
        QVERIFY(!replay.contains("tool_request"));
    }

    void webSseCompletedLogReplaysTerminalThenCleansUp() {
        WebServer server("127.0.0.1", 0);
        const QString chatId = "sse-cleanup";
        server.testPushSse(chatId, QJsonObject{{"type", "tool_request"}});
        server.testPushSse(chatId, QJsonObject{{"type", "final_response"}, {"content", "done"}});
        server.testMarkCompleted(chatId);
        const QByteArray freshReplay = server.testReplay(chatId, -1);
        QVERIFY(!freshReplay.contains("tool_request"));
        QVERIFY(freshReplay.contains("final_response"));

        server.testCleanupCompleted(chatId);
        QVERIFY(server.testReplay(chatId, -1).isEmpty());
    }

    void webSseEventsBeforeFirstSubscriberAreRetained() {
        // The worker can finish before the browser constructs EventSource.
        // Event storage must be append-only rather than dependent on a live
        // socket/subscriber notification.
        WebServer server("127.0.0.1", 0);
        const QString chatId = "sse-fast-complete";
        server.testPushSse(chatId, QJsonObject{{"type", "final_response"}, {"content", "fast done"}});
        server.testMarkCompleted(chatId);
        const QByteArray replay = server.testReplay(chatId, -1);
        QVERIFY(replay.contains("final_response"));
        QVERIFY(replay.contains("fast done"));
    }

    // The navbar token badge must advance after every model round, so mid-turn
    // events are enriched with the chat total *including* the in-flight turn --
    // and that preview must never write the persisted total (chatAddUsage owns
    // it, and would double-count if the preview mutated it).
    void midTurnCumulativeUsageAddsTurnToPersistedTotal() {
        const QJsonObject base{{"prompt_tokens", 1000}, {"completion_tokens", 500}, {"total_tokens", 1500}};
        const QJsonObject turn{{"prompt_tokens", 10}, {"completion_tokens", 5}, {"total_tokens", 15}};
        const QJsonObject live = midTurnCumulativeUsage(base, turn);
        QCOMPARE(live["prompt_tokens"].toInt(), 1010);
        QCOMPARE(live["completion_tokens"].toInt(), 505);
        QCOMPARE(live["total_tokens"].toInt(), 1515);
        // base is untouched: the preview is a value, not a mutation.
        QCOMPARE(base["total_tokens"].toInt(), 1500);

        // A chat with no history previews just the turn.
        QCOMPARE(midTurnCumulativeUsage(QJsonObject{}, turn)["total_tokens"].toInt(), 15);
    }

    void webChatTemplateUsesCursorSafeReconnectAndStandardScrollBehavior() {
        QJsonObject chat = chatCreate("Template SSE test");
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("GET", server.port(), "/chat/" + chat["id"].toString());
        QCOMPARE(r.status, 200);
        QVERIFY(r.body.contains("sessionStorage.getItem('pengy_sse_cursor_'"));
        QVERIFY(r.body.contains("?after=' + encodeURIComponent(sseCursor)"));
        QVERIFY(r.body.contains("readyState === EventSource.CLOSED"));
        QVERIFY(r.body.contains("behavior: 'auto'"));
        QVERIFY(!r.body.contains("readyState !== EventSource.OPEN"));
        QVERIFY(!r.body.contains("behavior: 'instant'"));
    }

    void webChatTemplateDefinesWakeLockHelpersBeforeProcessingUsesThem() {
        QJsonObject chat = chatCreate("Template wake lock test");
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("GET", server.port(), "/chat/" + chat["id"].toString());
        QCOMPARE(r.status, 200);
        const QByteArray page = r.body;
        const int acquire = page.indexOf("async function acquireWakeLock()");
        const int release = page.indexOf("function releaseWakeLock()");
        const int processing = page.indexOf("function setProcessing(on)");
        QVERIFY(acquire >= 0);
        QVERIFY(release >= 0);
        QVERIFY(processing >= 0);
        QVERIFY(acquire < processing);
        QVERIFY(release < processing);
    }

    void webChatTemplateToolSummaryPresent() {
        QJsonObject chat = chatCreate("Template tool summary");
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("GET", server.port(), "/chat/" + chat["id"].toString());
        QCOMPARE(r.status, 200);
        QVERIFY(r.body.contains("function toolSummary(name, args)"));
        QVERIFY(r.body.contains("tool-summary"));
    }

    // ── Web server: export / rename / command / models / attachments ─
    // Parity tests for the routes shared with the Python and Rust webs.

    void webExportReturnsMarkdown() {
        QJsonObject chat = chatCreate("Export Test");
        QJsonArray msgs;
        msgs.append(userMsg("hello"));
        QJsonObject asst = assistantWithTools({"tc1"});
        asst["content"] = "using a tool";
        msgs.append(asst);
        msgs.append(toolMsg("tc1", "tool output data"));
        msgs.append(assistantMsg("all done"));
        chat["messages"] = msgs;
        chatSave(chat);

        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("GET", server.port(),
                               "/chat/" + chat["id"].toString() + "/export");
        QCOMPARE(r.status, 200);
        QVERIFY(r.contentType.contains("markdown"));
        QVERIFY(r.disposition.contains("attachment"));
        QVERIFY(r.disposition.contains("Export Test.md"));
        QString body = QString::fromUtf8(r.body);
        QVERIFY(body.contains("# Export Test"));
        QVERIFY(body.contains("🧑 You"));
        QVERIFY(body.contains("hello"));
        QVERIFY(body.contains("test_tool"));
        QVERIFY(body.contains("tool output data"));
        QVERIFY(body.contains("all done"));
    }

    void webExportUnknownChat404() {
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("GET", server.port(), "/chat/nope/export");
        QCOMPARE(r.status, 404);
    }

    void webRenameUpdatesTitle() {
        QJsonObject chat = chatCreate("Old Title");
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("POST", server.port(),
                               "/chat/" + chat["id"].toString() + "/rename",
                               R"({"title": "Fresh Title"})", "application/json");
        QCOMPARE(r.status, 200);
        QCOMPARE(chatGet(chat["id"].toString())["title"].toString(),
                 QString("Fresh Title"));
    }

    void webRenameEmptyTitle400() {
        QJsonObject chat = chatCreate("Old Title");
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("POST", server.port(),
                               "/chat/" + chat["id"].toString() + "/rename",
                               R"({"title": "  "})", "application/json");
        QCOMPARE(r.status, 400);
    }

    void webRedactRemovesLastMessage() {
        QJsonObject chat = chatCreate("Redact Test");
        chat["messages"] = QJsonArray{userMsg("hi"), assistantMsg("hello")};
        chatSave(chat);

        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("POST", server.port(),
                               "/chat/" + chat["id"].toString() + "/redact");
        QCOMPARE(r.status, 200);
        QJsonObject data = QJsonDocument::fromJson(r.body).object();
        QCOMPARE(data["removed"].toInt(), 1);
        QCOMPARE(data["message_count"].toInt(), 1);

        QJsonArray msgs = chatGet(chat["id"].toString())["messages"].toArray();
        QCOMPARE(msgs.size(), 1);
        QCOMPARE(msgs[0].toObject()["role"].toString(), "user");
    }

    void webRedactCountRemovesN() {
        QJsonObject chat = chatCreate("Redact Count Test");
        chat["messages"] = QJsonArray{userMsg("hi"), assistantMsg("one"),
                                       userMsg("again"), assistantMsg("two")};
        chatSave(chat);

        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("POST", server.port(),
                               "/chat/" + chat["id"].toString() + "/redact",
                               R"({"count": 3})", "application/json");
        QJsonObject data = QJsonDocument::fromJson(r.body).object();
        QCOMPARE(data["removed"].toInt(), 3);
        QCOMPARE(chatGet(chat["id"].toString())["messages"].toArray().size(), 1);
    }

    void webRedactMoreThanAvailableEmptiesWithoutErroring() {
        QJsonObject chat = chatCreate("Redact Overshoot Test");
        chat["messages"] = QJsonArray{userMsg("hi"), assistantMsg("hello")};
        chatSave(chat);

        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("POST", server.port(),
                               "/chat/" + chat["id"].toString() + "/redact",
                               R"({"count": 50})", "application/json");
        QCOMPARE(r.status, 200);
        QJsonObject data = QJsonDocument::fromJson(r.body).object();
        QCOMPARE(data["removed"].toInt(), 2);
        QVERIFY(chatGet(chat["id"].toString())["messages"].toArray().isEmpty());
    }

    void webRedactUnknownChat404() {
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("POST", server.port(), "/chat/nope/redact");
        QCOMPARE(r.status, 404);
    }

    void webRedactInvalidCount400() {
        QJsonObject chat = chatCreate("Redact Invalid Test");
        chat["messages"] = QJsonArray{userMsg("hi")};
        chatSave(chat);

        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("POST", server.port(),
                               "/chat/" + chat["id"].toString() + "/redact",
                               R"({"count": 0})", "application/json");
        QCOMPARE(r.status, 400);
    }

    void webTasksListsAndRenders() {
        QJsonObject task = taskCreate("Greet", "Say hello to %name% in %language%");

        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());

        WebResp listResp = webRequest("GET", server.port(), "/tasks");
        QCOMPARE(listResp.status, 200);
        QJsonArray tasks = QJsonDocument::fromJson(listResp.body).object()["tasks"].toArray();
        QVERIFY(!tasks.isEmpty());
        QJsonObject found;
        for (const QJsonValue& v : tasks)
            if (v.toObject()["id"].toString() == task["id"].toString()) found = v.toObject();
        QCOMPARE(found["title"].toString(), QString("Greet"));
        QJsonArray placeholders = found["placeholders"].toArray();
        QCOMPARE(placeholders.size(), 2);

        WebResp renderResp = webRequest("POST", server.port(), "/tasks/render",
            QJsonDocument(QJsonObject{
                {"id", task["id"]},
                {"values", QJsonObject{{"name","Ada"},{"language","French"}}}
            }).toJson(QJsonDocument::Compact), "application/json");
        QCOMPARE(renderResp.status, 200);
        QCOMPARE(QJsonDocument::fromJson(renderResp.body).object()["prompt"].toString(),
                 QString("Say hello to Ada in French"));

        taskDelete(task["id"].toString());
    }

    void webTasksRenderUnknownTask404() {
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("POST", server.port(), "/tasks/render",
            R"({"id": "nope", "values": {}})", "application/json");
        QCOMPARE(r.status, 404);
    }

    void webCommandYoloPersists() {
        QJsonObject chat = chatCreate("Cmd Test");
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("POST", server.port(),
                               "/chat/" + chat["id"].toString() + "/command",
                               R"({"command": "/yolo safe"})", "application/json");
        QCOMPARE(r.status, 200);
        QJsonObject data = QJsonDocument::fromJson(r.body).object();
        QCOMPARE(data["type"].toString(), QString("config"));
        QVERIFY(data["message"].toString().contains("Safe"));
        QCOMPARE(configLoad().toolConfirmation, QString("safe"));
    }

    void webCommandModelPersists() {
        QJsonObject chat = chatCreate("Cmd Test");
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("POST", server.port(),
                               "/chat/" + chat["id"].toString() + "/command",
                               R"({"command": "/model test-model-9"})",
                               "application/json");
        QJsonObject data = QJsonDocument::fromJson(r.body).object();
        QCOMPARE(data["type"].toString(), QString("config"));
        QCOMPARE(configLoad().model, QString("test-model-9"));
    }

    void webCommandNewRedirects() {
        QJsonObject chat = chatCreate("Cmd Test");
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("POST", server.port(),
                               "/chat/" + chat["id"].toString() + "/command",
                               R"({"command": "/new"})", "application/json");
        QJsonObject data = QJsonDocument::fromJson(r.body).object();
        QCOMPARE(data["type"].toString(), QString("redirect"));
        QVERIFY(data["url"].toString().contains("/chat/"));
    }

    void webCommandRenamePersists() {
        QJsonObject chat = chatCreate("Cmd Test");
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("POST", server.port(),
                               "/chat/" + chat["id"].toString() + "/command",
                               R"({"command": "/rename Renamed Via Cmd"})",
                               "application/json");
        QJsonObject data = QJsonDocument::fromJson(r.body).object();
        QCOMPARE(data["type"].toString(), QString("rename"));
        QCOMPARE(chatGet(chat["id"].toString())["title"].toString(),
                 QString("Renamed Via Cmd"));
    }

    // ── Chat titles (Edit Chat / Bulk Rename) ──────────────────────────

    // ── Chat search (rules pinned in Python Pengy's spec.md "Chat Search") ──

    void searchParseQueryMatchesPython() {
        const QList<QPair<QString, QStringList>> cases = {
            {"NGINX proxy", {"nginx", "proxy"}},
            {"  \"Reverse   Proxy\"  nginx ", {"reverse proxy", "nginx"}},
            {"a a A", {"a"}},
            {"\"\"", {}},
            {"", {}},
            {"\"open quote", {"\"open", "quote"}},
            {"run \"make all\" in C:\\src", {"run", "make all", "in", "c:\\src"}},
        };
        for (const auto& c : cases) QCOMPARE(ChatSearch::parseQuery(c.first), c.second);
    }

    void searchMatchRules() {
        using ChatSearch::matchChat;
        auto msg = [](const char* role, const QJsonValue& content) {
            return QJsonObject{{"role", role}, {"content", content}};
        };
        QJsonObject chat{{"title", "t"}, {"messages", QJsonArray{
            msg("user", "set up nginx"), msg("assistant", "use a proxy_pass")}}};
        auto hits = matchChat(chat, {"nginx", "proxy"});
        QVERIFY(hits);
        QCOMPARE(hits->at(0).toObject()["index"].toInt(), 0);
        QCOMPARE(hits->at(1).toObject()["index"].toInt(), 1);
        QVERIFY(!matchChat(chat, {"nginx", "apache"}));
        QVERIFY(matchChat(QJsonObject{{"title", "Nginx notes"}, {"messages", QJsonArray{
            msg("user", "proxy_pass")}}}, {"nginx", "proxy"}));

        // Tool traffic is not searched; list content is.
        QJsonObject tools{{"title", "t"}, {"messages", QJsonArray{
            msg("user", "read my config"),
            QJsonObject{{"role", "assistant"}, {"content", QJsonValue()}, {"tool_calls", QJsonArray{
                QJsonObject{{"id", "1"}, {"function", QJsonObject{{"name", "read_file"},
                    {"arguments", "{\"path\": \"nginx.conf\"}"}}}}}}},
            QJsonObject{{"role", "tool"}, {"tool_call_id", "1"}, {"content", "server { nginx }"}},
            msg("user", QJsonArray{QJsonObject{{"type", "text"}, {"text", "what is in this image"}},
                                   QJsonObject{{"type", "image_url"}}})}}};
        QVERIFY(!matchChat(tools, {"nginx"}));
        QCOMPARE(matchChat(tools, {"image"})->at(0).toObject()["index"].toInt(), 3);

        QJsonArray many;
        for (int i = 0; i < 4; ++i) many << msg("user", "nginx");
        many << msg("assistant", "nginx proxy here");
        auto top = matchChat(QJsonObject{{"title", "t"}, {"messages", many}}, {"nginx", "proxy"});
        QCOMPARE(top->size(), ChatSearch::kMaxHits);
        QCOMPARE(top->last().toObject()["index"].toInt(), 4);
    }

    void searchSnippets() {
        using ChatSearch::makeSnippet;
        const QString text = QString(200, 'x') + " the NGINX config " + QString(200, 'y');
        auto s = makeSnippet(text, {"nginx"});
        QVERIFY(s.text.startsWith(QStringLiteral("…")) && s.text.endsWith(QStringLiteral("…")));
        const QJsonArray span = s.spans.at(0).toArray();
        QCOMPARE(s.text.mid(span[0].toInt(), span[1].toInt() - span[0].toInt()), QString("NGINX"));

        s = makeSnippet("**Use** `nginx`\n\n```bash\nreload\n```", {"nginx"});
        QCOMPARE(s.text, QString("Use nginx reload"));
        QCOMPARE(s.spans, (QJsonArray{QJsonArray{4, 9}}));
        // Spans are code points, as in Python: the emoji counts once, not twice.
        s = makeSnippet(QString::fromUtf8("🐧 café nginx"), ChatSearch::parseQuery(QString::fromUtf8("nginx café")));
        QCOMPARE(s.spans, (QJsonArray{QJsonArray{2, 6}, QJsonArray{7, 12}}));
    }

    void searchScansChatFiles() {
        auto make = [](const QString& title, int second, const QJsonArray& messages) {
            QJsonObject chat = chatCreate(title);
            chat["created_at"] = QString("2026-01-01T00:00:%1").arg(second, 2, 10, QChar('0'));
            chat["messages"] = messages;
            chatSave(chat);
            return chat["id"].toString();
        };
        auto m = [](const char* role, const char* text) { return QJsonObject{{"role", role}, {"content", text}}; };
        auto run = [](const QString& q, int limit = 0) {
            QList<QJsonObject> events;
            ChatSearch::run(q, limit, [&](const QJsonObject& e) { events << e; return true; });
            return events;
        };
        auto ids = [](const QList<QJsonObject>& events) {
            QStringList out;
            for (const auto& e : events) if (e["type"] == "result") out << e["id"].toString();
            return out;
        };
        const QString old = make("Old", 1, {m("user", "nginx setup")});
        const QString titled = make("Nginx notes", 2, {m("user", "hello")});
        const QString fresh = make("New", 3, {m("assistant", "more NGINX")});
        make("New Chat", 4, {});

        auto events = run("nginx");
        QCOMPARE(ids(events), (QStringList{titled, fresh, old}));
        QVERIFY(events[0]["title_match"].toBool() && events[0]["hits"].toArray().isEmpty());
        QCOMPARE(events.last(), (QJsonObject{{"type", "done"}, {"results", 3},
                                             {"truncated", false}, {"cancelled", false}}));
        int progress = 0;
        for (const auto& e : events) if (e["type"] == "progress") ++progress;
        QCOMPARE(progress, 2);  // the empty chat is never read

        // A file as the Python edition writes it: non-ASCII as \u escapes.
        const QString python = make("t", 5, {m("user", "placeholder")});
        const QString path = pengyConfigDirPath() + "/chats/" + python + ".json";
        QFile f(path);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QByteArray raw = f.readAll().replace("placeholder", "Un CAF\\u00c9 cr\\u00e8me");
        f.close();
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(raw);
        f.close();
        QCOMPARE(ids(run(QString::fromUtf8("café"))), QStringList{python});

        auto limited = run("nginx", 2);
        QCOMPARE(ids(limited).size(), 2);
        QVERIFY(limited.last()["truncated"].toBool());

        // Returning false from the callback cancels before the next file.
        QList<QJsonObject> seen;
        ChatSearch::run("zzz", 0, [&](const QJsonObject& e) { seen << e; return e["type"] != "progress"; });
        QCOMPARE(seen.size(), 2);
        QCOMPARE(seen[1]["type"].toString(), QString("done"));
        QVERIFY(seen[1]["cancelled"].toBool());
    }

    void titleCleanupMatchesPython() {
        const QList<QPair<QString, QString>> cases = {
            {"NFS Mount at Boot", "NFS Mount at Boot"},
            {"\"NFS Mount at Boot.\"", "NFS Mount at Boot"},
            {"Title: NFS Mount at Boot", "NFS Mount at Boot"},
            {"**NFS Mount at Boot**", "NFS Mount at Boot"},
            {"\n\n  NFS Mount\nsecond line", "NFS Mount"},
            {"<think>hmm, about NFS</think>\nNFS Mount", "NFS Mount"},
            {"<think>never finished", ""},
            {"NFS\x1b[31m Mount", "NFS[31m Mount"},
            {"", ""},
        };
        for (const auto& c : cases) QCOMPARE(cleanTitle(c.first), c.second);
        const QString capped = cleanTitle(QString("word ").repeated(100));
        QVERIFY(capped.size() <= kTitleMaxChars);
        QVERIFY(capped.endsWith("..."));
    }

    void titleSourceSkipsToolTrafficAndTruncates() {
        QJsonObject chat{{"messages", QJsonArray{
            QJsonObject{{"role", "user"}, {"content", QJsonArray{
                QJsonObject{{"type", "text"}, {"text", "look"}},
                QJsonObject{{"type", "image_url"}, {"image_url", QJsonObject()}}}}},
            QJsonObject{{"role", "assistant"}, {"content", QJsonValue()}},
            QJsonObject{{"role", "tool"}, {"content", "SECRET TOOL OUTPUT"}},
            assistantMsg("done"),
        }}};
        QCOMPARE(titleSourceText(chat), QString("User: look\n\nAssistant: done"));
        QJsonObject big{{"messages", QJsonArray{userMsg(QString(50000, 'x'))}}};
        QCOMPARE(titleSourceText(big).size(), kTitleSourceMaxChars);
    }

    void titleGenerateSendsConversationAndCleansReply() {
        StubLlmServer stub;
        stub.responses << llmCompletion("\"NFS Mount at Boot.\"");
        Config cfg = configLoad();
        cfg.baseUrl = stub.baseUrl();
        cfg.model = "m";
        cfg.emptyReplyThinkingOffModels = QJsonObject{{"m", "enable_thinking"}};
        QJsonObject chat{{"messages", QJsonArray{userMsg("mount nfs")}}};
        const TitleResult r = generateTitle(cfg, chat);
        QVERIFY2(r.ok(), qPrintable(r.error));
        QCOMPARE(r.title, QString("NFS Mount at Boot"));
        QCOMPARE(stub.requests.size(), 1);
        const QJsonObject req = stub.requests.first();
        QCOMPARE(req["model"].toString(), QString("m"));
        QCOMPARE(req["messages"].toArray().at(1).toObject()["content"].toString(),
                 QString("User: mount nfs"));
        QVERIFY(!req.contains("tools"));
        QCOMPARE(req["chat_template_kwargs"].toObject()["enable_thinking"].toBool(true), false);

        // Nothing to name the chat from: unusable, and no request is made.
        const TitleResult empty = generateTitle(cfg, QJsonObject{{"messages", QJsonArray()}});
        QVERIFY(empty.unusable);
        QCOMPARE(stub.requests.size(), 1);
    }

    void titleBulkStepFollowsTitleSource() {
        StubLlmServer stub;
        for (int i = 0; i < 4; ++i) stub.responses << llmCompletion("NFS Mount at Boot");
        Config cfg = configLoad();
        cfg.baseUrl = stub.baseUrl();
        cfg.model = "m";
        configSave(cfg);

        auto make = [](const QString& title, const QString& source, bool msgs) {
            QJsonObject c = chatCreate(title);
            if (msgs) c["messages"] = QJsonArray{userMsg("mount nfs at boot")};
            if (!source.isEmpty()) c["title_source"] = source;
            chatSave(c);
            return c["id"].toString();
        };
        const QString autoId = make("Auto", {}, true);
        const QString mine = make("Mine", kTitleSourceUser, true);
        const QString modeled = make("Modeled", kTitleSourceModel, true);
        const QString empty = make("New Chat", {}, false);

        QStringList pending = ChatTitle::bulkTargets(false);
        QVERIFY(pending.contains(autoId));
        QVERIFY(!pending.contains(mine) && !pending.contains(modeled) && !pending.contains(empty));
        QStringList redo = ChatTitle::bulkTargets(true);
        QVERIFY(redo.contains(autoId) && redo.contains(modeled) && !redo.contains(mine));

        QCOMPARE(ChatTitle::bulkStep(autoId, false)["status"].toString(), QString("renamed"));
        QJsonObject saved = chatGet(autoId);
        QCOMPARE(saved["title"].toString(), QString("NFS Mount at Boot"));
        QCOMPARE(saved["title_source"].toString(), kTitleSourceModel);
        QVERIFY(!ChatTitle::bulkTargets(false).contains(autoId));  // resumable
        QCOMPARE(ChatTitle::bulkStep(autoId, true)["status"].toString(), QString("unchanged"));
        QCOMPARE(ChatTitle::bulkStep(mine, true)["status"].toString(), QString("kept"));
        QCOMPARE(chatGet(mine)["title"].toString(), QString("Mine"));
        QCOMPARE(ChatTitle::bulkStep(modeled, false)["status"].toString(), QString("kept"));
        QCOMPARE(ChatTitle::bulkStep(empty, false)["status"].toString(), QString("skipped"));
        QCOMPARE(ChatTitle::bulkStep("no-such-chat", false)["status"].toString(), QString("skipped"));

        stub.stop();
        const QJsonObject failed = ChatTitle::bulkStep(modeled, true);
        QCOMPARE(failed["status"].toString(), QString("failed"));
        QCOMPARE(chatGet(modeled)["title"].toString(), QString("Modeled"));
    }

    void titleSetTitleKeepsNewerMessages() {
        QJsonObject chat = chatCreate("Old");
        chat["messages"] = QJsonArray{userMsg("hi")};
        chatSave(chat);
        chat["messages"] = QJsonArray{userMsg("hi"), assistantMsg("added elsewhere")};
        chatSave(chat);
        QVERIFY(chatSetTitle(chat["id"].toString(), "New", kTitleSourceUser));
        const QJsonObject saved = chatGet(chat["id"].toString());
        QCOMPARE(saved["title"].toString(), QString("New"));
        QCOMPARE(saved["title_source"].toString(), kTitleSourceUser);
        QCOMPARE(saved["messages"].toArray().size(), 2);
        QVERIFY(!chatSetTitle("no-such-chat", "x"));
        // The index carries the marker, so Bulk Rename can plan without opening files.
        bool found = false;
        for (const QJsonValue& v : chatsLoadIndex()) {
            const QJsonObject e = v.toObject();
            if (e["id"].toString() == chat["id"].toString()) {
                found = true;
                QCOMPARE(e["title_source"].toString(), kTitleSourceUser);
            }
        }
        QVERIFY(found);
    }

    void webGenerateTitleSuggestsWithoutSaving() {
        StubLlmServer stub;
        stub.responses << llmCompletion("NFS Mount at Boot");
        Config cfg = configLoad();
        cfg.baseUrl = stub.baseUrl();
        cfg.model = "m";
        configSave(cfg);
        QJsonObject chat = chatCreate("Old Title");
        chat["messages"] = QJsonArray{userMsg("mount nfs")};
        chatSave(chat);
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("POST", server.port(), "/chat/" + chat["id"].toString() + "/title/generate");
        QCOMPARE(r.status, 200);
        QCOMPARE(QJsonDocument::fromJson(r.body).object()["title"].toString(), QString("NFS Mount at Boot"));
        QCOMPARE(chatGet(chat["id"].toString())["title"].toString(), QString("Old Title"));

        QJsonObject empty = chatCreate("Empty");
        r = webRequest("POST", server.port(), "/chat/" + empty["id"].toString() + "/title/generate");
        QCOMPARE(r.status, 400);
        r = webRequest("POST", server.port(), "/chat/nope/title/generate");
        QCOMPARE(r.status, 404);
    }

    void webRenameRecordsTitleSource() {
        QJsonObject chat = chatCreate("Old Title");
        const QString id = chat["id"].toString();
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        webRequest("POST", server.port(), "/chat/" + id + "/rename",
                   "{\"title\": \"Typed\"}", "application/json");
        QCOMPARE(chatGet(id)["title_source"].toString(), kTitleSourceUser);
        webRequest("POST", server.port(), "/chat/" + id + "/rename",
                   "{\"title\": \"Gen\", \"source\": \"model\"}", "application/json");
        QCOMPARE(chatGet(id)["title_source"].toString(), kTitleSourceModel);
        webRequest("POST", server.port(), "/chat/" + id + "/rename",
                   "{\"title\": \"X\", \"source\": \"bogus\"}", "application/json");
        QCOMPARE(chatGet(id)["title_source"].toString(), kTitleSourceUser);
    }

    void webTitleCommandRenamesAndMarks() {
        StubLlmServer stub;
        stub.responses << llmCompletion("NFS Mount at Boot");
        Config cfg = configLoad();
        cfg.baseUrl = stub.baseUrl();
        cfg.model = "m";
        configSave(cfg);
        QJsonObject chat = chatCreate("Old Title");
        chat["messages"] = QJsonArray{userMsg("mount nfs")};
        chatSave(chat);
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("POST", server.port(), "/chat/" + chat["id"].toString() + "/command",
                               "{\"command\": \"/title\"}", "application/json");
        QJsonObject data = QJsonDocument::fromJson(r.body).object();
        QCOMPARE(data["type"].toString(), QString("rename"));
        const QJsonObject saved = chatGet(chat["id"].toString());
        QCOMPARE(saved["title"].toString(), QString("NFS Mount at Boot"));
        QCOMPARE(saved["title_source"].toString(), kTitleSourceModel);
    }

    void webCommandHelpAndUnknown() {
        QJsonObject chat = chatCreate("Cmd Test");
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());

        WebResp help = webRequest("POST", server.port(),
                                  "/chat/" + chat["id"].toString() + "/command",
                                  R"({"command": "/help"})", "application/json");
        QJsonObject helpData = QJsonDocument::fromJson(help.body).object();
        QCOMPARE(helpData["type"].toString(), QString("message"));
        QVERIFY(helpData["message"].toString().contains("/yolo"));

        WebResp unk = webRequest("POST", server.port(),
                                 "/chat/" + chat["id"].toString() + "/command",
                                 R"({"command": "/wat"})", "application/json");
        QJsonObject unkData = QJsonDocument::fromJson(unk.body).object();
        QVERIFY(unkData["message"].toString().contains("Unknown command"));

        WebResp plain = webRequest("POST", server.port(),
                                   "/chat/" + chat["id"].toString() + "/command",
                                   R"({"command": "just text"})", "application/json");
        QCOMPARE(plain.status, 400);
    }

    void webModelsFetchesSortedIds() {
        StubLlmServer stub;
        stub.responses << QByteArray(
            R"({"data": [{"id": "zeta-model"}, {"id": "alpha-model"}]})");
        Config cfg = configLoad();
        cfg.baseUrl = stub.baseUrl();
        configSave(cfg);

        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("GET", server.port(), "/models");
        QCOMPARE(r.status, 200);
        QJsonArray models = QJsonDocument::fromJson(r.body).object()["models"].toArray();
        QCOMPARE(models.size(), 2);
        QCOMPARE(models[0].toString(), QString("alpha-model"));
        QCOMPARE(models[1].toString(), QString("zeta-model"));
    }

    void webModelsUnreachable502() {
        Config cfg = configLoad();
        cfg.baseUrl = "http://127.0.0.1:9";  // discard port — refused fast
        configSave(cfg);

        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());
        WebResp r = webRequest("GET", server.port(), "/models");
        QCOMPARE(r.status, 502);
    }

    void webSendInjectsAttachments() {
        StubLlmServer llm;
        llm.responses << llmCompletion("attachment received");
        Config cfg = configLoad();
        cfg.baseUrl = llm.baseUrl();
        cfg.apiKey = "test";
        // A model must be set: the shipped default has none (a local server
        // ships no model of its own), so a turn would otherwise be answered by
        // Pengy's own guard before it ever reached this stub.
        cfg.model    = "stub-model";
        configSave(cfg);

        QJsonObject chat = chatCreate("Attach Test");
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());

        QByteArray fileB64 = QByteArray("attachment body").toBase64();
        QByteArray payload = QJsonDocument(QJsonObject{
            {"content", "what is in this file?"},
            {"files", QJsonArray{QJsonObject{
                {"name", "note.txt"},
                {"data", QString::fromUtf8(fileB64)}}}},
        }).toJson(QJsonDocument::Compact);

        WebResp r = webRequest("POST", server.port(),
                               "/chat/" + chat["id"].toString() + "/send",
                               payload, "application/json");
        QCOMPARE(r.status, 200);

        // The user message is saved before the run starts and the turn is
        // extended as it goes, so wait for the assistant reply specifically.
        QTRY_VERIFY_WITH_TIMEOUT(
            chatGet(chat["id"].toString())["messages"].toArray().size() >= 2, 5000);

        QJsonArray msgs = chatGet(chat["id"].toString())["messages"].toArray();
        QString userContent = msgs[0].toObject()["content"].toString();
        QVERIFY(userContent.contains("[File: note.txt]"));
        QVERIFY(userContent.contains("attachment body"));
        QVERIFY(userContent.endsWith("what is in this file?"));
        QCOMPARE(msgs.last().toObject()["content"].toString(),
                 QString("attachment received"));
    }

    void webSendFilesOnlyAccepted() {
        StubLlmServer llm;
        llm.responses << llmCompletion("got it");
        Config cfg = configLoad();
        cfg.baseUrl = llm.baseUrl();
        // A model must be set: the shipped default has none (a local server ships
        // no model of its own), so the turn would be answered by Pengy's guard
        // before it ever reached this stub.
        cfg.model   = "stub-model";
        configSave(cfg);

        QJsonObject chat = chatCreate("Files Only");
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());

        QByteArray payload = QJsonDocument(QJsonObject{
            {"content", ""},
            {"files", QJsonArray{QJsonObject{
                {"name", "a.txt"},
                {"data", QString::fromUtf8(QByteArray("just the file").toBase64())}}}},
        }).toJson(QJsonDocument::Compact);

        WebResp r = webRequest("POST", server.port(),
                               "/chat/" + chat["id"].toString() + "/send",
                               payload, "application/json");
        QCOMPARE(r.status, 200);
        // Wait for the assistant reply, not just the up-front user message:
        // tearing the server down mid-run would leave a worker thread behind.
        QTRY_VERIFY_WITH_TIMEOUT(
            chatGet(chat["id"].toString())["messages"].toArray().size() >= 2, 5000);
    }

    // A turn must reach disk as it happens, not only when it finishes: a
    // crash, a cancel, or an error mid-tool-loop used to drop every tool call.
    void webPersistsTurnMidRun() {
        QTemporaryDir dir;
        QString file = dir.path() + "/note.txt";
        { QFile f(file); f.open(QIODevice::WriteOnly); f.write("file body here"); }

        StubLlmServer llm;
        llm.responses
            << llmCompletion("", QJsonArray{llmToolCall("tc1", "read_file",
                                 QJsonObject{{"path", file}})}, 100, 20)
            << llmCompletion("done", {}, 200, 30);

        Config cfg = configLoad();
        cfg.baseUrl = llm.baseUrl();
        cfg.apiKey = "test";
        // A model must be set: the shipped default has none (a local server
        // ships no model of its own), so a turn would otherwise be answered by
        // Pengy's own guard before it ever reached this stub.
        cfg.model    = "stub-model";
        cfg.toolConfirmation = "none";   // the run stalls awaiting confirmation
        configSave(cfg);

        QJsonObject chat = chatCreate("Mid-run");
        const QString id = chat["id"].toString();
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());

        QByteArray payload = QJsonDocument(QJsonObject{
            {"content", "read it"}}).toJson(QJsonDocument::Compact);
        WebResp r = webRequest("POST", server.port(), "/chat/" + id + "/send",
                               payload, "application/json");
        QCOMPARE(r.status, 200);

        // The user message is on disk before the model has answered anything.
        QJsonArray msgs = chatGet(id)["messages"].toArray();
        QCOMPARE(msgs.size(), 1);
        QCOMPARE(msgs[0].toObject()["role"].toString(), QString("user"));

        // The run is now parked on tool confirmation -- the assistant's
        // tool_calls message must already have reached disk.
        QTRY_VERIFY_WITH_TIMEOUT(chatGet(id)["messages"].toArray().size() >= 2, 5000);
        msgs = chatGet(id)["messages"].toArray();
        QCOMPARE(msgs[1].toObject()["role"].toString(), QString("assistant"));
        QVERIFY(!msgs[1].toObject()["tool_calls"].toArray().isEmpty());

        // Stopping mid-tool leaves repaired history, not a dangling tool_call.
        webRequest("POST", server.port(), "/chat/" + id + "/stop", "",
                   "application/json");
        QTRY_VERIFY_WITH_TIMEOUT(chatGet(id)["messages"].toArray().size() >= 3, 5000);
        msgs = chatGet(id)["messages"].toArray();
        QCOMPARE(msgs.last().toObject()["role"].toString(), QString("tool"));
        QCOMPARE(msgs.last().toObject()["tool_call_id"].toString(), QString("tc1"));
    }

    // Cumulative usage must accumulate across turns in chat["usage"], not
    // just report the last turn's numbers.
    void webCumulativeUsageAccumulates() {
        StubLlmServer llm;
        llm.responses
            << llmCompletion("hi there", {}, 10, 5)
            << llmCompletion("again", {}, 20, 8);

        Config cfg = configLoad();
        cfg.baseUrl = llm.baseUrl();
        cfg.apiKey = "test";
        // A model must be set: the shipped default has none (a local server
        // ships no model of its own), so a turn would otherwise be answered by
        // Pengy's own guard before it ever reached this stub.
        cfg.model    = "stub-model";
        cfg.toolConfirmation = "all";
        configSave(cfg);

        QJsonObject chat = chatCreate("Usage Test");
        const QString id = chat["id"].toString();
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());

        webRequest("POST", server.port(), "/chat/" + id + "/send",
                   QJsonDocument(QJsonObject{{"content", "hi"}}).toJson(QJsonDocument::Compact),
                   "application/json");
        QTRY_VERIFY_WITH_TIMEOUT(
            chatGet(id)["usage"].toObject()["total_tokens"].toInt() == 15, 5000);

        webRequest("POST", server.port(), "/chat/" + id + "/send",
                   QJsonDocument(QJsonObject{{"content", "again"}}).toJson(QJsonDocument::Compact),
                   "application/json");
        QTRY_VERIFY_WITH_TIMEOUT(
            chatGet(id)["usage"].toObject()["total_tokens"].toInt() == 43, 5000);

        QJsonObject totals = chatGet(id)["usage"].toObject();
        QCOMPARE(totals["prompt_tokens"].toInt(), 30);
        QCOMPARE(totals["completion_tokens"].toInt(), 13);
    }

    // ask_user_question over the web frontend: the browser must get the
    // question, and POST /answer must resume the run with what it picked.
    // The web worker used to omit LlmClient::run's onQuestion argument, so the
    // first question called a null std::function and terminated the process.
    void webAnswersQuestion() {
        StubLlmServer llm;
        llm.responses
            << llmCompletion("", QJsonArray{llmToolCall("tcq", "ask_user_question",
                                 questionArgs())}, 100, 20)
            << llmCompletion("done", {}, 200, 30);

        Config cfg = configLoad();
        cfg.baseUrl = llm.baseUrl();
        cfg.apiKey = "test";
        // A model must be set: the shipped default has none (a local server
        // ships no model of its own), so a turn would otherwise be answered by
        // Pengy's own guard before it ever reached this stub.
        cfg.model    = "stub-model";
        cfg.toolConfirmation = "all";   // YOLO must not skip the question
        configSave(cfg);

        QJsonObject chat = chatCreate("Question");
        const QString id = chat["id"].toString();
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());

        WebResp r = webRequest("POST", server.port(), "/chat/" + id + "/send",
                               QJsonDocument(QJsonObject{{"content", "which way?"}})
                                   .toJson(QJsonDocument::Compact),
                               "application/json");
        QCOMPARE(r.status, 200);

        // The run parks on the question with its tool_calls message persisted.
        QTRY_VERIFY_WITH_TIMEOUT(chatGet(id)["messages"].toArray().size() >= 2, 5000);

        r = webRequest("POST", server.port(), "/chat/" + id + "/answer",
                       QJsonDocument(QJsonObject{
                           {"answered", true},
                           {"tool_call_id", "tcq"},
                           {"answers", QJsonArray{"Rebase"}}})
                           .toJson(QJsonDocument::Compact),
                       "application/json");
        QCOMPARE(r.status, 200);

        // Answering resumes the run: tool message, then the final answer.
        QTRY_VERIFY_WITH_TIMEOUT(chatGet(id)["messages"].toArray().size() >= 4, 5000);
        const QJsonArray msgs = chatGet(id)["messages"].toArray();
        QCOMPARE(msgs[2].toObject()["role"].toString(), QString("tool"));
        QCOMPARE(msgs[2].toObject()["tool_call_id"].toString(), QString("tcq"));
        QVERIFY(msgs[2].toObject()["content"].toString().contains("Rebase"));
        QCOMPARE(msgs[3].toObject()["content"].toString(), QString("done"));
    }

    // "Answered" with nothing selected is a cancel, not a blank answer.
    void webEmptyAnswerCancelsQuestion() {
        StubLlmServer llm;
        llm.responses
            << llmCompletion("", QJsonArray{llmToolCall("tcq", "ask_user_question",
                                 questionArgs())}, 100, 20)
            << llmCompletion("fine", {}, 200, 30);

        Config cfg = configLoad();
        cfg.baseUrl = llm.baseUrl();
        cfg.apiKey = "test";
        // A model must be set: the shipped default has none (a local server
        // ships no model of its own), so a turn would otherwise be answered by
        // Pengy's own guard before it ever reached this stub.
        cfg.model    = "stub-model";
        cfg.toolConfirmation = "all";
        configSave(cfg);

        QJsonObject chat = chatCreate("Question cancel");
        const QString id = chat["id"].toString();
        WebServer server("127.0.0.1", 0);
        QVERIFY(server.start());

        webRequest("POST", server.port(), "/chat/" + id + "/send",
                   QJsonDocument(QJsonObject{{"content", "which way?"}})
                       .toJson(QJsonDocument::Compact),
                   "application/json");
        QTRY_VERIFY_WITH_TIMEOUT(chatGet(id)["messages"].toArray().size() >= 2, 5000);

        webRequest("POST", server.port(), "/chat/" + id + "/answer",
                   QJsonDocument(QJsonObject{
                       {"answered", true},
                       {"tool_call_id", "tcq"},
                       {"answers", QJsonArray{""}}})
                       .toJson(QJsonDocument::Compact),
                   "application/json");

        QTRY_VERIFY_WITH_TIMEOUT(chatGet(id)["messages"].toArray().size() >= 4, 5000);
        const QJsonArray msgs = chatGet(id)["messages"].toArray();
        QCOMPARE(msgs[2].toObject()["content"].toString(),
                 QString("User cancelled the question."));
    }

    // ── LlmClient conversation-loop tests (stub server) ──────────────
    // Mirrors Pengy's tests/test_llm_loop.py and PengyR's loop_tests —
    // keep scenarios in sync across the three editions.

    // ask_user_question is harness-level: it pauses for the user even in YOLO
    // mode, and the chosen label (with its description) becomes the tool result.
    void llmAskUserQuestionRoutesToCallback() {
        StubLlmServer stub;
        stub.responses
            << llmCompletion("", QJsonArray{llmToolCall("tcq", "ask_user_question",
                                 questionArgs())})
            << llmCompletion("ok");

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.apiKey = "test-key";
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("which way?")};
        p.toolConfirmation = "all";

        QList<QJsonObject> events;
        int asked = 0, confirms = 0, questionsSeen = 0;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            [&]() { confirms++; return std::make_pair(true, false); },
            []() { return false; },
            [&](const QJsonArray& questions) -> QStringList {
                asked++;
                questionsSeen = questions.size();
                return QStringList{"Rebase"};
            });

        QCOMPARE(asked, 1);
        QCOMPARE(questionsSeen, 1);
        // Questions go to onQuestion, never through tool confirmation.
        QCOMPARE(confirms, 0);
        QStringList types;
        for (const QJsonObject& ev : events) types << ev["type"].toString();
        QVERIFY(types.contains("question_request"));
        QVERIFY(types.contains("question_result"));

        for (const QJsonObject& ev : events) {
            if (ev["type"].toString() == "question_result") {
                QVERIFY(ev["content"].toString().contains("**Approach**: Rebase"));
                QVERIFY(ev["content"].toString().contains("linear history"));
            }
        }
    }

    // Design doc §6 end to end: a turn stamps the tool message at creation,
    // the event carries that same ts, and the next request renders the stamp
    // from it — persisted stamp == what the model saw (one clock read).
    void llmTurnRecordsTsAndProviderSeesStamps() {
        StubLlmServer stub;
        stub.responses
            << llmCompletion("", QJsonArray{llmToolCall("tcq", "ask_user_question",
                                 questionArgs())})
            << llmCompletion("ok");

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.apiKey = "test-key";
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("which way?")};
        p.toolConfirmation = "all";
        p.timestampsInProviderView = "tools";

        QList<QJsonObject> events;
        QString resultTs, resultContent;
        LlmClient().run(p,
            [&](const QJsonObject& ev) {
                events.append(ev);
                if (ev["type"].toString() == "question_result") {
                    resultTs = ev["ts"].toString();
                    resultContent = ev["content"].toString();
                }
            },
            [&]() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) -> QStringList { return QStringList{"Rebase"}; });

        // The event carried the creation-time ts in the stored format.
        QCOMPARE(resultTs.size(), 19);
        QCOMPARE(resultTs.mid(4, 1), QString("-"));
        QVERIFY(!resultContent.isEmpty());

        // The next request rendered the stamp from that same ts, and the
        // metadata key never travelled.
        const QJsonArray msgs = stub.requests[1]["messages"].toArray();
        QJsonObject stamped;
        for (const QJsonValue& v : msgs)
            if (v.toObject()["role"].toString() == "tool") stamped = v.toObject();
        QVERIFY(!stamped.isEmpty());
        QVERIFY(!stamped.contains("ts"));
        QCOMPARE(stamped["content"].toString(),
                 QStringLiteral("[%1] %2").arg(resultTs.replace('T', " "), resultContent));
    }

    // A headless frontend (no one to ask) replies noUserAvailable(): the model
    // is told to decide and state its assumption, not that the user cancelled.
    void llmAskUserQuestionNoUser() {
        StubLlmServer stub;
        stub.responses
            << llmCompletion("", QJsonArray{llmToolCall("tcq", "ask_user_question",
                                 questionArgs())})
            << llmCompletion("ok");
        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.apiKey = "test-key";
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("which way?")};
        p.toolConfirmation = "all";
        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return LlmClient::noUserAvailable(); });
        QString content;
        for (const QJsonObject& ev : events)
            if (ev["type"].toString() == "tool_result" && ev["declined"].toBool())
                content = ev["content"].toString();
        QCOMPARE(content, QString::fromUtf8(LlmClient::kNoUserAnswer));
    }

    // ask_user_question bypasses execute(), so it is schema-checked separately:
    // a malformed call goes back to the model, never to the user.
    void llmAskUserQuestionMalformed() {
        const QStringList cases = {
            // questions as a string holding broken JSON (seen from a local model)
            QString::fromUtf8(QJsonDocument(QJsonObject{{"questions",
                "[{\"header\": \"H\", \"question\": \"Q?\", \"options\": [{\"label\": \"A\"]}]"}})
                .toJson(QJsonDocument::Compact)),
            "{\"questions\": []}",
            "{not json!",
        };
        for (const QString& raw : cases) {
            StubLlmServer stub;
            stub.responses
                << llmCompletion("", QJsonArray{QJsonObject{
                       {"id", "tcq"}, {"type", "function"},
                       {"function", QJsonObject{{"name", "ask_user_question"}, {"arguments", raw}}}}})
                << llmCompletion("ok");
            LlmParams p;
            p.baseUrl = stub.baseUrl();
            p.apiKey = "test-key";
            p.model = "stub-model";
            p.messages = QJsonArray{userMsg("which way?")};
            p.toolConfirmation = "all";
            QList<QJsonObject> events;
            bool asked = false;
            LlmClient().run(p,
                [&](const QJsonObject& ev) { events.append(ev); },
                []() { return std::make_pair(true, false); },
                []() { return false; },
                [&](const QJsonArray&) { asked = true; return QStringList{"A"}; });
            QVERIFY2(!asked, qPrintable(raw));
            QString content;
            for (const QJsonObject& ev : events)
                if (ev["type"].toString() == "tool_result") content = ev["content"].toString();
            QVERIFY2(content.startsWith("Error: "), qPrintable(content));
            QVERIFY2(content.contains("ask_user_question"), qPrintable(content));
        }
    }

    // No answer (dialog cancelled) still has to leave a tool message behind, or
    // the assistant tool_calls message dangles and the next request 400s.
    void llmAskUserQuestionCancelled() {
        StubLlmServer stub;
        stub.responses
            << llmCompletion("", QJsonArray{llmToolCall("tcq", "ask_user_question",
                                 questionArgs())})
            << llmCompletion("ok");

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.apiKey = "test-key";
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("which way?")};
        p.toolConfirmation = "all";

        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        bool sawDecline = false;
        for (const QJsonObject& ev : events) {
            if (ev["type"].toString() == "tool_result" && ev["declined"].toBool())
                sawDecline = ev["content"].toString() == "User cancelled the question.";
        }
        QVERIFY(sawDecline);

        // The follow-up request carries the cancelled result for tcq.
        QVERIFY(stub.requests.size() >= 2);
        bool sawToolMsg = false;
        for (const QJsonValue& v : stub.requests[1]["messages"].toArray()) {
            const QJsonObject m = v.toObject();
            if (m["role"].toString() == "tool" && m["tool_call_id"].toString() == "tcq")
                sawToolMsg = true;
        }
        QVERIFY(sawToolMsg);
    }

    void responseRateUsesOnlyFinalOutput() {
        QJsonObject body{{"usage", QJsonObject{{"prompt_tokens", 1000},
            {"completion_tokens", 30}, {"total_tokens", 1030}}}};
        QCOMPARE(responseTokensPerSecond(body, 2.0).value(), 15.0);
        QVERIFY(!responseTokensPerSecond(body, 0.0));
        QVERIFY(!responseTokensPerSecond(body, -1.0));
        QVERIFY(!responseTokensPerSecond(QJsonObject{}, 2.0));
        body["usage"] = QJsonObject{{"completion_tokens", 0}};
        QCOMPARE(responseTokensPerSecond(body, 2.0).value(), 0.0);
    }

    void effortAndRateSurviveUsageAndStorage() {
        QJsonObject chat = chatCreate("Effort test");
        for (const QString& effort : {QString(""), QString("high"), QString("max")}) {
            chat["reasoning_effort"] = effort;
            chat["last_response_tokens_per_second"] = 42.5;
            chat = chatAddUsage(chat, QJsonObject{{"prompt_tokens", 10}, {"completion_tokens", 5}, {"total_tokens", 15}});
            chatSave(chat);
            const auto restored = chatGet(chat["id"].toString());
            QCOMPARE(restored["reasoning_effort"].toString(), effort);
            QCOMPARE(restored["last_response_tokens_per_second"].toDouble(), 42.5);
        }
        chatDelete(chat["id"].toString());
    }

    void llmMissingUsageHasNoRate() {
        StubLlmServer stub;
        auto body = QJsonDocument::fromJson(llmCompletion("ok")).object();
        body.remove("usage");
        stub.responses << QJsonDocument(body).toJson(QJsonDocument::Compact);
        LlmParams p;
        p.baseUrl = stub.baseUrl(); p.model = "stub-model";
        p.messages = QJsonArray{userMsg("hi")};
        QList<QJsonObject> events;
        LlmClient().run(p, [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); }, []() { return false; },
            [](const QJsonArray&) { return QStringList(); });
        QCOMPARE(events.size(), 1);
        QVERIFY(!events[0].contains("tokens_per_second"));
    }

    // Intermediate rounds must carry the running turn usage so the UI can tick
    // the token count before the turn ends, not only at final_response.
    void llmToolRequestCarriesRunningUsage() {
        StubLlmServer stub;
        QTemporaryDir dir;
        const QString file = dir.path() + "/a.txt";
        { QFile f(file); f.open(QIODevice::WriteOnly); f.write("x"); }

        stub.responses
            << llmCompletion("", QJsonArray{llmToolCall("tc1", "read_file",
                                 QJsonObject{{"path", file}})}, 100, 20)
            << llmCompletion("", QJsonArray{llmToolCall("tc2", "read_file",
                                 QJsonObject{{"path", file}})}, 50, 10)
            << llmCompletion("done", {}, 200, 30);

        LlmParams p;
        p.baseUrl = stub.baseUrl(); p.model = "stub-model";
        p.messages = QJsonArray{userMsg("go")};
        p.toolConfirmation = "all";
        QList<QJsonObject> events;
        LlmClient().run(p, [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); }, []() { return false; }, nullptr);

        QList<QJsonObject> reqs;
        for (const auto& e : events)
            if (e["type"].toString() == "tool_request") reqs << e;
        QCOMPARE(reqs.size(), 2);
        // Round 1 reports just that round; round 2 the accumulated total.
        QCOMPARE(reqs[0]["usage"].toObject()["prompt_tokens"].toInt(), 100);
        QCOMPARE(reqs[0]["usage"].toObject()["completion_tokens"].toInt(), 20);
        QCOMPARE(reqs[1]["usage"].toObject()["prompt_tokens"].toInt(), 150);
        QCOMPARE(reqs[1]["usage"].toObject()["completion_tokens"].toInt(), 30);
        // final_response still reports the whole turn (350/60 = 410).
        QCOMPARE(events[events.size() - 1]["type"].toString(), QString("final_response"));
        QCOMPARE(events[events.size() - 1]["usage"].toObject()["total_tokens"].toInt(), 410);
    }

    void recoverySharedFinalAttemptReservationFixtures() {
        QFile file(QString(PENGY_SOURCE_DIR) + "/tests/fixtures/context_recovery_reserve.json");
        QVERIFY(file.open(QIODevice::ReadOnly));
        for (const auto &value : QJsonDocument::fromJson(file.readAll()).array()) {
            auto fixture = value.toObject();
            const auto messages = fixture["messages"].toArray();
            const auto original = messages;
            ContextRecovery::Options options; options.keepTurns = fixture["keep_turns"].toInt();
            ContextRecovery::Recovery recovery(messages, "test", "m", options);
            recovery.attempts = fixture["initial_attempts"].toInt();
            recovery.summaryCalls = fixture["summary_calls"].toInt();
            QJsonArray strategies;
            for (int i = recovery.attempts; i < 4; ++i) {
                ContextRecovery::Plan plan;
                if (!recovery.plan(messages, plan)) break;
                const auto before = recovery.apply(messages);
                if (!plan.chunks.isEmpty() && fixture["failure"] == "failure") {
                    QCOMPARE(recovery.apply(messages), before); break;
                }
                QStringList summaries;
                for (const auto &chunk : plan.chunks) summaries << (fixture["failure"] == "nonreducing" ? chunk : fixture["summary"].toString());
                QString error;
                auto event = recovery.commit(plan, summaries, messages, error);
                if (event.isEmpty()) { QCOMPARE(recovery.apply(messages), before); break; }
                strategies.append(event["strategy"]);
            }
            QCOMPARE(strategies, fixture["strategies"].toArray());
            QCOMPARE(recovery.attempts, fixture["expected_attempts"].toInt());
            QCOMPARE(recovery.apply(messages), fixture["expected"].toArray());
            QCOMPARE(messages, original);
            if (fixture["failure"] == "") { ContextRecovery::Plan plan; QVERIFY(!recovery.plan(messages, plan)); }
        }
    }

    void activeTurnElisionRecoversWithoutANewUserMessage() {
        // Measured 2026-11-11: a job died with "retried after 4 context
        // reduction(s)"; a manual "try again" recovered instantly because the new
        // user message moved the active-turn boundary. The last-resort stage does
        // that without the user.
        QJsonArray messages{
            QJsonObject{{"role", "system"}, {"content", "You are Pengy."}},
            QJsonObject{{"role", "user"}, {"content", "build the whole thing, all of it"}}};
        for (int n = 0; n < 8; ++n) {
            messages.append(QJsonObject{
                {"role", "assistant"}, {"content", ""}, {"reasoning", QString(8000, 'r')},
                {"tool_calls", QJsonArray{QJsonObject{
                    {"id", QString("c%1").arg(n)}, {"type", "function"},
                    {"function", QJsonObject{{"name", "run_bash"},
                        {"arguments", "{\"command\":\"" + QString(8000, 'x') + "\"}"}}}}}}});
            messages.append(QJsonObject{{"role", "tool"},
                                        {"tool_call_id", QString("c%1").arg(n)},
                                        {"content", QString(20000, 'y')}});
        }
        const auto original = messages;
        ContextRecovery::Recovery recovery(messages, "test", "m", {});
        QStringList strategies;
        for (int i = 0; i < 6; ++i) {
            ContextRecovery::Plan plan;
            if (!recovery.plan(messages, plan)) break;
            QString error;
            auto event = recovery.commit(plan, {}, messages, error);
            if (event.isEmpty()) break;
            strategies << event["strategy"].toString();
        }
        QCOMPARE(strategies.last(), QString("active_turn"));
        QCOMPARE(messages, original);
        const auto view = recovery.apply(messages);
        const int keep = messages.size() - ContextRecovery::DeepTailMessages;
        for (int i = 0; i < view.size(); ++i) {
            const auto m = view[i].toObject();
            if (m["role"] != "assistant") continue;
            QCOMPARE(m.contains("reasoning"), i >= keep);
        }
        ContextRecovery::Plan again;
        QVERIFY(!recovery.plan(messages, again));
    }

    void recoveryFourthAttemptReachesSummaryForContextAndEmptyLength() {
        QFile file(QString(PENGY_SOURCE_DIR) + "/tests/fixtures/context_recovery_reserve.json");
        QVERIFY(file.open(QIODevice::ReadOnly));
        const auto fixture = QJsonDocument::fromJson(file.readAll()).array()[0].toObject();
        for (bool emptyLength : {false, true}) {
            StubLlmServer stub;
            for (int i = 0; i < 4; ++i) {
                if (emptyLength) {
                    auto blank = QJsonDocument::fromJson(llmCompletion("")).object();
                    auto choice = blank["choices"].toArray()[0].toObject(); choice["finish_reason"] = "length";
                    blank["choices"] = QJsonArray{choice}; stub.responses << QJsonDocument(blank).toJson(); stub.statuses << 200;
                } else {
                    stub.responses << R"({"error":{"code":"context_length_exceeded","message":"context length exceeded"}})"; stub.statuses << 400;
                }
            }
            stub.responses << llmCompletion(fixture["summary"].toString()) << llmCompletion("HARBOR_17 /tmp/harbor-17 audit pending");
            stub.statuses << 200 << 200;
            LlmParams p; p.baseUrl = stub.baseUrl(); p.model = "m"; p.messages = fixture["messages"].toArray(); p.toolConfirmation = "all";
            const auto original = p.messages;
            QList<QJsonObject> events;
            LlmClient().run(p, [&](const QJsonObject &e) { events.append(e); }, []() { return std::make_pair(true, false); }, []() { return false; }, nullptr);
            QCOMPARE(events.size(), 6);
            // Attempts 1-3 replay the reserved provider-only plan with no new
            // requests; the fourth (reserved) attempt pays for the history
            // summary, and that one summary call announces itself first.
            QCOMPARE(events[3]["type"].toString(), QString("request_started"));
            QCOMPARE(events[3]["stage"].toString(), QString("summary"));
            QCOMPARE(events[3]["attempt"].toInt(), 1);
            QCOMPARE(events[4]["attempt"].toInt(), 4);
            QCOMPARE(events[4]["strategy"].toString(), QString("history_summary"));
            QCOMPARE(events[5]["type"].toString(), QString("final_response"));
            QCOMPARE(stub.requests.size(), 6);
            QVERIFY(!stub.requests[4].contains("tools"));
            auto outgoing = stub.requests[5]["messages"].toArray();
            QVERIFY(outgoing[1].toObject()["content"].toString().contains("HARBOR_17"));
            QVERIFY(outgoing.last().toObject()["content"].toString().startsWith('B'));
            QCOMPARE(outgoing[outgoing.size()-2].toObject()["tool_calls"].toArray()[0].toObject()["id"].toString(), QString("newest"));
            QCOMPARE(p.messages, original);
        }
    }

    void recoverySharedPythonFixtures() {
        QFile file(QString(PENGY_SOURCE_DIR) + "/tests/fixtures/context_recovery.json");
        QVERIFY(file.open(QIODevice::ReadOnly));
        for (const auto& value : QJsonDocument::fromJson(file.readAll()).array()) {
            auto fixture=value.toObject();auto messages=fixture["messages"].toArray();const auto original=messages;
            QJsonArray fingerprints;for(const auto& m:messages)fingerprints.append(ContextRecovery::fingerprint(m.toObject()));
            QCOMPARE(fingerprints,fixture["fingerprints"].toArray());
            ContextRecovery::Recovery recovery(messages,"test","m",{});
            ContextRecovery::Plan plan;
            if(recovery.plan(messages,plan)) {
                QCOMPARE(plan.strategy,fixture["strategy"].toString());
                QStringList summaries;for(const auto& chunk:plan.chunks){Q_UNUSED(chunk);summaries<<fixture["summary"].toString();}
                QString error;QVERIFY(!recovery.commit(plan,summaries,messages,error).isEmpty());QVERIFY(error.isEmpty());
            }else QVERIFY(fixture["strategy"].isNull());
            QCOMPARE(recovery.apply(messages),fixture["expected"].toArray());
            QCOMPARE(messages,original);
        }
    }

    void recoveryDurableCheckpointInvalidatesEdits() {
        QFile fixtureFile(QString(PENGY_SOURCE_DIR) + "/tests/fixtures/context_recovery.json");
        QVERIFY(fixtureFile.open(QIODevice::ReadOnly));
        const auto fixture = QJsonDocument::fromJson(fixtureFile.readAll()).array()[2].toObject();
        const auto messages = fixture["messages"].toArray();
        ContextRecovery::Options options; options.chatId = "durable-recovery-test";
        ContextRecovery::Recovery recovery(messages,"test","m",options);
        ContextRecovery::Plan plan; QVERIFY(recovery.plan(messages,plan));
        QString error; QVERIFY(!recovery.commit(plan,QStringList{fixture["summary"].toString()},messages,error).isEmpty());
        ContextRecovery::Recovery resumed(messages,"test","m",options);
        QCOMPARE(resumed.apply(messages),recovery.apply(messages));
        auto edited=messages;auto user=edited[1].toObject();user["content"]="changed requirement";edited[1]=user;
        QCOMPARE(ContextRecovery::Recovery(edited,"test","m",options).apply(edited),edited);
        QCOMPARE(ContextRecovery::Recovery(messages,"other","m",options).apply(messages),messages);
        QCOMPARE(ContextRecovery::Recovery(messages,"test","other",options).apply(messages),messages);
    }

    void recoverySummaryFailureNeverCommits() {
        QJsonArray messages{userMsg("Old requirement: /tmp/project; audit pending. " + QString("history ").repeated(1000)),assistantMsg("done")};
        for(int i=0;i<4;++i){messages.append(userMsg("recent"));messages.append(assistantMsg("ok"));}
        messages.append(userMsg("current"));
        ContextRecovery::Recovery recovery(messages,"test","m",{});
        ContextRecovery::Plan plan;QVERIFY(recovery.plan(messages,plan));QVERIFY(!plan.chunks.isEmpty());
        QString error;QVERIFY(recovery.commit(plan,QStringList{""},messages,error).isEmpty());QVERIFY(!error.isEmpty());
        QCOMPARE(recovery.apply(messages),messages);
        recovery.attempts=4;QVERIFY(!recovery.plan(messages,plan));
    }

    // The provider payload is the budget: tool-call arguments, not just text.
    void recoveryElidesToolCallArgumentsWithoutSummary() {
        const QString body = QString("x").repeated(20000);
        QJsonArray messages;
        for (int n = 0; n < 4; ++n) {
            messages.append(userMsg(QString("step %1").arg(n)));
            QJsonObject args{{"path", QString("/tmp/f%1.md").arg(n)}, {"content", body}};
            QJsonObject function{{"name", "write_file"},
                                 {"arguments", QString::fromUtf8(QJsonDocument(args).toJson(QJsonDocument::Compact))}};
            QJsonObject call{{"id", QString("c%1").arg(n)}, {"type", "function"}, {"function", function}};
            messages.append(QJsonObject{{"role", "assistant"}, {"content", ""}, {"tool_calls", QJsonArray{call}}});
            messages.append(QJsonObject{{"role", "tool"}, {"tool_call_id", QString("c%1").arg(n)}, {"content", "ok"}});
        }
        messages.append(userMsg("finish"));
        const auto original = messages;
        ContextRecovery::Recovery recovery(messages, "test", "m", {});
        const int before = QJsonDocument(recovery.apply(messages)).toJson(QJsonDocument::Compact).size();
        ContextRecovery::Plan plan;
        QVERIFY(recovery.plan(messages, plan));
        QCOMPARE(plan.strategy, QString("tool_call_arguments"));
        QVERIFY(plan.chunks.isEmpty());
        QString error;
        QVERIFY(!recovery.commit(plan, {}, messages, error).isEmpty());
        QVERIFY(error.isEmpty());
        const int after = QJsonDocument(recovery.apply(messages)).toJson(QJsonDocument::Compact).size();
        QVERIFY2(after * 5 < before, qPrintable(QString("payload %1 vs %2").arg(after).arg(before)));
        QCOMPARE(messages, original);
    }

    void recoveryEmptyLengthSummarizesHistoryWithoutSavingBlank() {
        StubLlmServer stub;
        QJsonArray messages{userMsg("Old requirement: codename HARBOR_17, /tmp/harbor-17; audit pending. " + QString("history ").repeated(1000)),assistantMsg("done")};
        for(int i=0;i<4;++i){messages.append(userMsg("recent"));messages.append(assistantMsg("ok"));}
        messages.append(userMsg("current"));
        auto blank=QJsonDocument::fromJson(llmCompletion("")).object();auto choice=blank["choices"].toArray()[0].toObject();choice["finish_reason"]="length";blank["choices"]=QJsonArray{choice};
        stub.responses<<QJsonDocument(blank).toJson()<<llmCompletion("Codename HARBOR_17; path /tmp/harbor-17; audit pending.")<<llmCompletion("recovered");
        LlmParams p;p.baseUrl=stub.baseUrl();p.model="m";p.messages=messages;
        QList<QJsonObject> events;
        LlmClient().run(p,[&](const QJsonObject& e){events.append(e);},[](){return std::make_pair(true,false);},[](){return false;},nullptr);
        QCOMPARE(events.size(),3);
        // The summary call announces itself before the plan is committed.
        QCOMPARE(events[0]["type"].toString(),QString("request_started"));QCOMPARE(events[0]["stage"].toString(),QString("summary"));
        QCOMPARE(events[1]["strategy"].toString(),QString("history_summary"));QCOMPARE(events[2]["type"].toString(),QString("final_response"));
        QCOMPARE(stub.requests.size(),3);QVERIFY(!stub.requests[1].contains("tools"));
        QCOMPARE(stub.requests[1]["messages"].toArray()[0].toObject()["content"].toString(),ContextRecovery::SummaryPrompt);
        QCOMPARE(p.messages,messages);
    }

    // A checkpoint cut off at the allowance is still usable history; only an
    // empty or tool-calling summary reply is a failure.
    void recoveryAcceptsTruncatedSummaryAtTheCap() {
        StubLlmServer stub;
        QJsonArray messages{userMsg("Old requirement: codename HARBOR_17, /tmp/harbor-17; audit pending. " + QString("history ").repeated(1000)),assistantMsg("done")};
        for(int i=0;i<4;++i){messages.append(userMsg("recent"));messages.append(assistantMsg("ok"));}
        messages.append(userMsg("current"));
        auto blank=QJsonDocument::fromJson(llmCompletion("")).object();auto bc=blank["choices"].toArray()[0].toObject();bc["finish_reason"]="length";blank["choices"]=QJsonArray{bc};
        auto checkpoint=QJsonDocument::fromJson(llmCompletion(QString("Checkpoint: codename HARBOR_17; path /tmp/harbor-17; audit pending. ").repeated(8))).object();
        auto cc=checkpoint["choices"].toArray()[0].toObject();cc["finish_reason"]="length";checkpoint["choices"]=QJsonArray{cc};
        stub.responses<<QJsonDocument(blank).toJson()<<QJsonDocument(checkpoint).toJson()<<llmCompletion("recovered");
        LlmParams p;p.baseUrl=stub.baseUrl();p.model="m";p.messages=messages;
        QList<QJsonObject> events;
        LlmClient().run(p,[&](const QJsonObject& e){events.append(e);},[](){return std::make_pair(true,false);},[](){return false;},nullptr);
        QCOMPARE(events.size(),3);
        QCOMPARE(events[1]["strategy"].toString(),QString("history_summary"));
        QCOMPARE(events[2]["type"].toString(),QString("final_response"));
        QCOMPARE(stub.requests.size(),3);
        // The summary allowance must leave room for a 500-word checkpoint behind
        // the thinking; 2048 left only 512 answer tokens on an answer-room engine.
        QVERIFY2(stub.requests[1]["max_tokens"].toInt() >= 4096,
                 qPrintable(QString("summary max_tokens %1").arg(stub.requests[1]["max_tokens"].toInt())));
        QCOMPARE(p.messages,messages);
    }

    // The derived output allowance is recomputed for the view actually sent: after
    // a reduction the prompt is smaller, so a stale allowance would clip the
    // answer exactly when room just became available.
    void derivedAllowanceIsRecomputedAfterReduction() {
        StubLlmServer stub;
        stub.responses << R"({"error":{"code":"context_length_exceeded"}})";
        stub.statuses << 400;
        stub.responses << llmCompletion("answer");
        LlmParams p;p.baseUrl=stub.baseUrl();p.model="m";p.messages=toolHeavyHistory();
        p.recovery.contextWindow=65536;p.recovery.chatId=QUuid::createUuid().toString();
        seedPressure(p,40000);
        QList<QJsonObject> events;
        LlmClient().run(p,[&](const QJsonObject& e){events.append(e);},[](){return std::make_pair(true,false);},[](){return false;},nullptr);
        QCOMPARE(stub.requests.size(),2);
        QCOMPARE(events.last()["content"].toString(),QString("answer"));
        const int first=stub.requests[0]["max_tokens"].toInt(),second=stub.requests[1]["max_tokens"].toInt();
        QVERIFY2(first>0,qPrintable(QString("no allowance was derived: %1").arg(first)));
        QVERIFY2(second>first,qPrintable(QString("stale allowance after a reduction: %1 -> %2").arg(first).arg(second)));
    }

    // An OpenAI reasoning model answers 400 to max_tokens. Dropping the derived
    // allowance must keep the turn, and the route is remembered so no later
    // request pays for it.
    void routeThatRejectsTheAllowanceParameterStillAnswers() {
        StubLlmServer stub;
        stub.responses << R"({"error":{"code":"unsupported_parameter","type":"invalid_request_error","message":"Unsupported parameter: 'max_tokens' is not supported with this model. Use 'max_completion_tokens' instead."}})";
        stub.statuses << 400;
        stub.responses << llmCompletion("ok") << llmCompletion("again");
        LlmParams p;p.baseUrl=stub.baseUrl();p.model="m";p.messages=QJsonArray{userMsg("hello")};
        p.recovery.contextWindow=65536;p.recovery.chatId=QUuid::createUuid().toString();
        seedPressure(p,40000);
        QList<QJsonObject> events;
        LlmClient().run(p,[&](const QJsonObject& e){events.append(e);},[](){return std::make_pair(true,false);},[](){return false;},nullptr);
        QCOMPARE(events.last()["content"].toString(),QString("ok"));
        QCOMPARE(stub.requests.size(),2);
        QVERIFY2(stub.requests[0]["max_tokens"].toInt()>0,qPrintable(QString::fromUtf8(QJsonDocument(stub.requests[0]).toJson())));
        QVERIFY2(!stub.requests[1].contains("max_tokens"),qPrintable(QString::fromUtf8(QJsonDocument(stub.requests[1]).toJson())));
        events.clear();
        LlmClient().run(p,[&](const QJsonObject& e){events.append(e);},[](){return std::make_pair(true,false);},[](){return false;},nullptr);
        QCOMPARE(events.last()["content"].toString(),QString("again"));
        QCOMPARE(stub.requests.size(),3);
        QVERIFY2(!stub.requests[2].contains("max_tokens"),"the route's rejection was not remembered");
    }

    // Big tool-call arguments, small results, more than one completed user turn:
    // the shape where eliding arguments is the only free reduction.
    static QJsonArray toolHeavyHistory() {
        const QString body=QString("x").repeated(20000);
        QJsonArray messages{userMsg("build it")};
        for(int n=0;n<4;++n){
            QJsonObject args{{"path",QString("/tmp/f%1.md").arg(n)},{"content",body}};
            QJsonObject function{{"name","write_file"},{"arguments",QString::fromUtf8(QJsonDocument(args).toJson(QJsonDocument::Compact))}};
            QJsonObject call{{"id",QString("c%1").arg(n)},{"type","function"},{"function",function}};
            messages.append(QJsonObject{{"role","assistant"},{"content",""},{"tool_calls",QJsonArray{call}}});
            messages.append(QJsonObject{{"role","tool"},{"tool_call_id",QString("c%1").arg(n)},{"content","ok"}});
            messages.append(userMsg(QString("continue %1").arg(n)));
        }
        messages.append(assistantMsg("working"));messages.append(userMsg("finish"));
        return messages;
    }

    static QJsonArray recoverableHistory() {
        QJsonArray messages{userMsg("Old requirement: HARBOR_17. " + QString("history ").repeated(1000)), assistantMsg("done")};
        for (int i = 0; i < 4; ++i) { messages.append(userMsg("recent")); messages.append(assistantMsg("ok")); }
        messages.append(userMsg("current"));
        return messages;
    }

    static QByteArray lengthStop(const QString& content, const QJsonArray& toolCalls, int completionTokens) {
        QJsonObject reply = QJsonDocument::fromJson(llmCompletion(content, toolCalls, 250000, completionTokens)).object();
        QJsonObject choice = reply["choices"].toArray()[0].toObject();
        choice["finish_reason"] = "length";
        reply["choices"] = QJsonArray{choice};
        return QJsonDocument(reply).toJson();
    }

    void proactiveSharedArithmeticAndHysteresis() {
        QFile f(QString(PENGY_SOURCE_DIR)+"/tests/fixtures/context_pressure.json");QVERIFY(f.open(QIODevice::ReadOnly));
        auto fixture=QJsonDocument::fromJson(f.readAll()).object();
        for(auto v:fixture["cases"].toArray()){
            auto c=v.toObject();ContextPressure::Pressure p;p.window=262144;
            auto a=c["sample"].toArray();if(!a.isEmpty())p.record(quint64(a[0].toDouble()),quint64(a[1].toDouble()));
            auto result=p.estimate(quint64(c["next_chars"].toDouble()));
            if(c["expected"].isNull())QVERIFY(!result);else {QVERIFY(result);QCOMPARE(*result,quint64(c["expected"].toDouble()));}
        }
        ContextPressure::Pressure p;p.window=262144;auto [at,hard]=ContextPressure::budgets(p.window,75,0);
        QCOMPARE(at,quint64(196608));QVERIFY(!p.shouldCompact(at-1,at,hard));QVERIFY(p.shouldCompact(at,at,hard));
        p.compacted(at-1,at);QVERIFY(!p.shouldCompact(at,at,hard));QVERIFY(!p.shouldCompact(at+13107,at,hard));QVERIFY(p.shouldCompact(at+13108,at,hard));QVERIFY(p.shouldCompact(hard,at,hard));
        p.compacted(at,at);QVERIFY(p.shouldCompact(at,at,hard));
        auto reserve=ContextPressure::budgets(262144,75,100000);QCOMPARE(reserve.first,quint64(162144));
        auto m=QJsonArray{QJsonObject{{"role","user"},{"content",QString::fromUtf8("🐧\n")}}};
        QCOMPARE(*ContextPressure::inputChars(m,QJsonValue(QJsonValue::Null)),quint64(17));
        QVERIFY(!ContextPressure::inputChars(QJsonArray{QJsonObject{{"image_url",QJsonObject{{"url","data:base64"}}}}},QJsonArray{}));
    }

    static void seedPressure(const LlmParams& p,quint64 tokens){
        ContextRecovery::Recovery r(p.messages,p.baseUrl,p.model,p.recovery);
        QString base=p.baseUrl;while(base.endsWith('/'))base.chop(1);
        auto key=QString::fromUtf8(QJsonDocument(QJsonArray{base,p.model,p.recovery.chatId}).toJson(QJsonDocument::Compact));
        auto pressure=ContextPressure::Pressure::load(key,p.messages,ContextPressure::identity(r.state()),p.recovery.contextWindow);
        pressure.record(ContextPressure::inputChars(p.messages,Tools::toolDefinitions()),tokens);
        pressure.save(key,p.messages,ContextPressure::identity(r.state()));
    }

    void proactiveThresholdUnknownAndFast() {
        for(int scenario=0;scenario<4;++scenario){
            StubLlmServer stub;
            bool reduce=scenario==0;
            if(reduce)stub.responses<<llmCompletion("checkpoint");
            stub.responses<<llmCompletion("answer");
            LlmParams p;p.baseUrl=stub.baseUrl();p.model="m";p.messages=recoverableHistory();
            p.recovery.contextWindow=scenario==2?0:(scenario==3?1048576:262144);
            p.recovery.chatId=QUuid::createUuid().toString();
            seedPressure(p,scenario==1?196607:196608);
            auto original=p.messages;QList<QJsonObject> events;
            LlmClient().run(p,[&](const QJsonObject& e){events<<e;},[](){return std::make_pair(true,false);},[](){return false;},nullptr);
            int compact=0;for(auto e:events)if(e["type"]=="context_compacted"){++compact;QCOMPARE(e["reason"].toString(),QString("proactive"));QCOMPARE(e["attempt"].toInt(),1);}
            QCOMPARE(compact,reduce?1:0);QCOMPARE(events.last()["content"].toString(),QString("answer"));
            QCOMPARE(p.messages,original);QCOMPARE(stub.requests.size(),reduce?2:1);
            if(reduce)QCOMPARE(stub.requests.last()["messages"].toArray().last(),p.messages.last());
        }
    }

    void proactiveColdStartToolRoundPreservesFullResult() {
        Tools::setToolOutputMaxChars(250000);
        QTemporaryDir dir;QString path=dir.path()+"/logs.txt";QString text=QString("log id=1234567890\n").repeated(10000);
        QFile f(path);QVERIFY(f.open(QIODevice::WriteOnly));f.write(text.toUtf8());f.close();
        StubLlmServer stub;stub.responses<<llmCompletion("",QJsonArray{llmToolCall("one","read_file",{{"path",path}})},180000,5)<<llmCompletion("answer");
        LlmParams p;p.baseUrl=stub.baseUrl();p.model="m";p.messages=QJsonArray{userMsg("read")};p.toolConfirmation="all";p.recovery.contextWindow=262144;
        QList<QJsonObject> events;LlmClient().run(p,[&](const QJsonObject& e){events<<e;},[](){return std::make_pair(true,false);},[](){return false;},nullptr);
        QStringList types;for(auto e:events)types<<e["type"].toString();
        QCOMPARE(types,(QStringList{"assistant_tool_calls","tool_request","tool_result","context_compacted","final_response"}));
        QCOMPARE(events[2]["content"].toString(),text);QCOMPARE(events[3]["reason"].toString(),QString("proactive"));
        QVERIFY(stub.requests[1]["messages"].toArray().last().toObject()["content"].toString().size()<4000);
    }

    void proactiveCalibrationSurvivesUserTurns() {
        for(quint64 window:{quint64(262144),quint64(1048576)}){
            StubLlmServer stub;stub.responses<<llmCompletion("first",{},200000,5);
            if(window==262144)stub.responses<<llmCompletion("checkpoint");stub.responses<<llmCompletion("second");
            LlmParams p;p.baseUrl=stub.baseUrl();p.model="m";p.messages=recoverableHistory();p.recovery.contextWindow=window;p.recovery.chatId=QUuid::createUuid().toString();
            QList<QJsonObject> first;LlmClient().run(p,[&](const QJsonObject& e){first<<e;},[](){return std::make_pair(true,false);},[](){return false;},nullptr);
            QCOMPARE(first.size(),1);p.messages.append(first.last()["message"]);p.messages.append(userMsg("continue"));
            QList<QJsonObject> second;LlmClient().run(p,[&](const QJsonObject& e){second<<e;},[](){return std::make_pair(true,false);},[](){return false;},nullptr);
            int compact=0;for(auto e:second)if(e["type"]=="context_compacted")++compact;
            QCOMPARE(compact,window==262144?1:0);QCOMPARE(second.last()["content"].toString(),QString("second"));
        }
    }

    void proactiveNoPlanAndImpossibleReserve() {
        StubLlmServer stub;stub.responses<<llmCompletion("answer");
        LlmParams p;p.baseUrl=stub.baseUrl();p.model="m";p.messages=QJsonArray{userMsg("protected")};p.recovery.contextWindow=262144;p.recovery.chatId=QUuid::createUuid().toString();seedPressure(p,200000);
        QList<QJsonObject> events;LlmClient().run(p,[&](const QJsonObject& e){events<<e;},[](){return std::make_pair(true,false);},[](){return false;},nullptr);
        QCOMPARE(events.size(),1);QCOMPARE(events.last()["content"].toString(),QString("answer"));
        p.recovery.outputLimit=262144;events.clear();LlmClient().run(p,[&](const QJsonObject& e){events<<e;},[](){return std::make_pair(true,false);},[](){return false;},nullptr);
        QCOMPARE(events.last()["type"].toString(),QString("error"));QVERIFY(events.last()["message"].toString().contains("must be smaller"));QCOMPARE(stub.requests.size(),1);
    }

    void proactiveFailedSummaryStillSendsOriginal() {
        StubLlmServer stub;stub.responses<<llmCompletion("")<<llmCompletion("answer");
        LlmParams p;p.baseUrl=stub.baseUrl();p.model="m";p.messages=recoverableHistory();p.recovery.contextWindow=262144;p.recovery.chatId=QUuid::createUuid().toString();seedPressure(p,200000);
        QList<QJsonObject> events;LlmClient().run(p,[&](const QJsonObject& e){events<<e;},[](){return std::make_pair(true,false);},[](){return false;},nullptr);
        QCOMPARE(events.size(),2);QCOMPARE(events.first()["type"].toString(),QString("request_started"));QCOMPARE(events.last()["content"].toString(),QString("answer"));
        QCOMPARE(stub.requests.last()["messages"].toArray(),p.messages);
    }

    void proactiveLongLengthOneAttemptWithoutTruncatedTools() {
        for(bool success:{true,false}){
            StubLlmServer stub;stub.responses<<lengthStop("partial",QJsonArray{llmToolCall("unsafe","write_file",{{"path","must-not-exist"},{"content","no"}})},393216)<<llmCompletion("checkpoint")<<(success?llmCompletion("answer"):lengthStop("partial again",{},393216));
            LlmParams p;p.baseUrl=stub.baseUrl();p.model="m";p.messages=recoverableHistory();p.toolConfirmation="all";
            QList<QJsonObject> events;LlmClient().run(p,[&](const QJsonObject& e){events<<e;},[](){return std::make_pair(true,false);},[](){return false;},nullptr);
            QCOMPARE(events.size(),3);QCOMPARE(events[1]["type"].toString(),QString("context_compacted"));
            QCOMPARE(events.last()["type"].toString(),QString(success?"final_response":"error"));QCOMPARE(stub.requests.size(),3);
        }
    }

    void proactiveReasoningOnlyRetryAndSummaryControls() {
        for(QString mechanism:{QString(""),QString("reasoning_effort"),QString("enable_thinking")}){
            for(bool success:{true,false}){
                StubLlmServer stub;auto empty=QJsonDocument::fromJson(llmCompletion("",{},100,200)).object();auto choice=empty["choices"].toArray()[0].toObject();auto msg=choice["message"].toObject();msg["reasoning_content"]="thoughts";choice["message"]=msg;empty["choices"]=QJsonArray{choice};
                stub.responses<<QJsonDocument(empty).toJson();if(!mechanism.isEmpty())stub.responses<<(success?llmCompletion("ok",{},100,2):QJsonDocument(empty).toJson());
                LlmParams p;p.baseUrl=stub.baseUrl();p.model="m";p.messages=QJsonArray{userMsg("answer")};p.reasoningEffort="high";p.recovery.thinkingOff=mechanism;
                QList<QJsonObject> events;LlmClient().run(p,[&](const QJsonObject& e){events<<e;},[](){return std::make_pair(true,false);},[](){return false;},nullptr);
                QCOMPARE(stub.requests.size(),mechanism.isEmpty()?1:2);
                if(!mechanism.isEmpty()){
                    QCOMPARE(stub.requests[0]["messages"],stub.requests[1]["messages"]);
                    if(mechanism=="reasoning_effort")QCOMPARE(stub.requests[1]["reasoning_effort"].toString(),QString("none"));
                    else{QVERIFY(!stub.requests[1].contains("reasoning_effort"));QCOMPARE(stub.requests[1]["chat_template_kwargs"].toObject()["enable_thinking"].toBool(),false);}
                    if(success)QCOMPARE(events.last()["usage"].toObject()["completion_tokens"].toInt(),202);
                }
                QCOMPARE(events.last()["type"].toString(),QString(!mechanism.isEmpty()&&success?"final_response":"error"));
            }
            StubLlmServer stub;stub.responses<<llmCompletion("first",{},200000,5)<<llmCompletion("checkpoint")<<llmCompletion("answer");
            LlmParams p;p.baseUrl=stub.baseUrl();p.model="m";p.messages=recoverableHistory();p.recovery.contextWindow=262144;p.recovery.chatId=QUuid::createUuid().toString();p.recovery.thinkingOff=mechanism;
            QList<QJsonObject> first;LlmClient().run(p,[&](const QJsonObject& e){first<<e;},[](){return std::make_pair(true,false);},[](){return false;},nullptr);
            p.messages.append(first.last()["message"]);p.messages.append(userMsg("continue"));
            LlmClient().run(p,[](const QJsonObject&){},[](){return std::make_pair(true,false);},[](){return false;},nullptr);
            if(mechanism=="reasoning_effort")QCOMPARE(stub.requests[1]["reasoning_effort"].toString(),QString("none"));
            else if(mechanism=="enable_thinking")QCOMPARE(stub.requests[1]["chat_template_kwargs"].toObject()["enable_thinking"].toBool(),false);
            else QVERIFY(!stub.requests[1].contains("reasoning_effort"));
        }
    }


    void proactiveBudgetLeavesTwoReactiveAttempts() {
        QFile f(QString(PENGY_SOURCE_DIR)+"/tests/fixtures/context_recovery_reserve.json");QVERIFY(f.open(QIODevice::ReadOnly));
        auto c=QJsonDocument::fromJson(f.readAll()).array()[0].toObject();
        StubLlmServer stub;auto call=llmToolCall("one","read_file",{{"path","/file/that/does/not/exist"}});
        stub.responses<<llmCompletion("",QJsonArray{call},260000,5);
        call["id"]="two";stub.responses<<llmCompletion("",QJsonArray{call},260000,5)
            <<QByteArray(R"({"error":{"code":"context_length_exceeded","message":"context length exceeded"}})")
            <<QByteArray(R"({"error":{"code":"context_length_exceeded","message":"context length exceeded"}})")
            <<llmCompletion("checkpoint")<<llmCompletion("answer");
        stub.statuses<<200<<200<<400<<400<<200<<200;
        LlmParams p;p.baseUrl=stub.baseUrl();p.model="m";p.messages=c["messages"].toArray();p.toolConfirmation="all";p.recovery.contextWindow=262144;p.recovery.chatId=QUuid::createUuid().toString();seedPressure(p,260000);
        QList<QJsonObject> events;LlmClient().run(p,[&](const QJsonObject& e){events<<e;},[](){return std::make_pair(true,false);},[](){return false;},nullptr);
        int compact=0,proactive=0,tools=0;
        for(auto e:events){if(e["type"]=="context_compacted"){++compact;QCOMPARE(e["attempt"].toInt(),compact);if(e["reason"]=="proactive")++proactive;}if(e["type"]=="tool_request")++tools;}
        QCOMPARE(compact,4);QCOMPARE(proactive,2);QCOMPARE(tools,2);QCOMPARE(stub.requests.size(),6);QCOMPARE(events.last()["content"].toString(),QString("answer"));
    }

    void proactiveMissingUsageDoesNotCalibrate() {
        StubLlmServer stub;auto reply=QJsonDocument::fromJson(llmCompletion("first")).object();reply.remove("usage");
        stub.responses<<QJsonDocument(reply).toJson()<<llmCompletion("second");
        LlmParams p;p.baseUrl=stub.baseUrl();p.model="m";p.messages=recoverableHistory();p.recovery.contextWindow=262144;p.recovery.chatId=QUuid::createUuid().toString();
        QList<QJsonObject> events;LlmClient().run(p,[&](const QJsonObject& e){events<<e;},[](){return std::make_pair(true,false);},[](){return false;},nullptr);
        p.messages.append(events.last()["message"]);p.messages.append(userMsg("continue"));events.clear();
        LlmClient().run(p,[&](const QJsonObject& e){events<<e;},[](){return std::make_pair(true,false);},[](){return false;},nullptr);
        QCOMPARE(events.size(),1);QCOMPARE(events.last()["content"].toString(),QString("second"));
    }

    void proactiveDiscoveryCacheAndNoSidecar() {
        StubLlmServer stub;stub.responses<<QByteArray(R"({"data":[{"id":"local","meta":{"n_ctx":262144}}]})");
        ContextRecovery::Options opts;auto base=stub.baseUrl();
        QVERIFY(!ContextWindows::resolve(base,"local","",opts,[](){return false;}));QCOMPARE(stub.requests.size(),0);
        opts.windowAuto=true;
        auto window=ContextWindows::resolve(base,"local","",opts,[](){return false;});QVERIFY(window);QCOMPARE(window->tokens,quint64(262144));QCOMPARE(stub.requests.size(),1);
        window=ContextWindows::resolve(base,"local","",opts,[](){return false;});QVERIFY(window);QCOMPARE(stub.requests.size(),1);
    }



    void compactionWebSettingsAndCliPersistPerModel() {
        Config c;c.model="local";c.contextWindows["fast"]=1048576;configSave(c);
        WebServer server("127.0.0.1",0);QVERIFY(server.start());
        auto page=webRequest("GET",server.port(),"/settings");QVERIFY(page.body.contains("compaction_mode"));QVERIFY(page.body.contains("Auto-discover"));
        QByteArray form="model=local&compaction_model=local&compaction_mode=explicit&compaction_window=262144&compact_at_percent=80";
        auto reply=webRequest("POST",server.port(),"/settings",form,"application/x-www-form-urlencoded");QVERIFY(reply.status==302||reply.status==303);
        auto saved=configLoad();QCOMPARE(saved.contextWindows["fast"].toInt(),1048576);QCOMPARE(saved.contextWindows["local"].toInt(),262144);QCOMPARE(saved.compactAtPercent,80);
        auto before=saved.toJson();reply=webRequest("POST",server.port(),"/settings",form+"1","application/x-www-form-urlencoded");QCOMPARE(reply.status,400);QCOMPARE(configLoad().toJson(),before);
        auto output=runCli({"/auto-compact off","/auto-compact auto","/quit"});
        QVERIFY(output.contains("Proactive compaction"));saved=configLoad();QCOMPARE(saved.contextWindowModes["local"].toString(),QString("auto"));QCOMPARE(saved.contextWindows["fast"].toInt(),1048576);QVERIFY(saved.autoContextRecovery);
    }

    void compactionModeControlsPreserveOtherModelsAndReactiveRecovery() {
        Config c;c.model="local";c.contextWindows["fast"]=1048576;QString error;
        QVERIFY(setCompactionPolicy(c,"local","explicit",262144,80,error));
        QVERIFY(setCompactionPolicy(c,"local","off",0,80,error));
        QCOMPARE(c.contextWindows["local"].toInt(),262144);QCOMPARE(c.contextWindows["fast"].toInt(),1048576);QVERIFY(c.autoContextRecovery);
        auto o=ContextRecovery::Options::configured(c,"chat");
        QVERIFY(!ContextWindows::resolve("http://localhost:1/v1","local","",o,[](){return false;}));
        QCOMPARE(ContextWindows::resolve("http://localhost:1/v1","fast","",o,[](){return false;})->tokens,quint64(1048576));
        QVERIFY(setCompactionPolicy(c,"local","auto",0,80,error));QCOMPARE(compactionPolicy(c,"local").first,QString("auto"));
        auto before=c.toJson();QVERIFY(!setCompactionPolicy(c,"local","explicit",0,80,error));QVERIFY(!setCompactionPolicy(c,"local","off",0,101,error));QCOMPARE(c.toJson(),before);
    }

    void proactiveWindowFormatsAndExplicitPrecedence() {
        auto body=QJsonObject{{"data",QJsonArray{QJsonObject{{"id","fast"},{"context_window",1048576}},QJsonObject{{"id","local"},{"meta",QJsonObject{{"n_ctx",262144}}}},QJsonObject{{"id","limited"},{"max_input_tokens",131072}}}}};
        QCOMPARE(ContextWindows::modelWindow(body,"fast")->tokens,quint64(1048576));QVERIFY(ContextWindows::modelWindow(body,"limited")->inputOnly);
        QCOMPARE(ContextWindows::errorWindow("prompt (405835 tokens) leaves no room to answer in the context (262144)")->tokens,quint64(262144));QVERIFY(!ContextWindows::errorWindow("maximum output tokens 393216"));
        ContextRecovery::Options o;o.contextWindow=262144;o.windowAuto=true;
        QCOMPARE(ContextWindows::resolve("http://host/v1","m","",o,[](){return false;})->tokens,quint64(262144));
        o.contextWindows["m"]=0;QVERIFY(!ContextWindows::resolve("http://host/v1","m","",o,[](){return false;}));
    }

    void recoveryShortPartialLengthRecoversAndDiscardsLeadIn() {
        const QString leadIn = QString::fromUtf8("The mutations never applied — redoing it properly:");
        StubLlmServer stub;
        stub.responses << lengthStop(leadIn, {}, 14) << llmCompletion("HARBOR_17") << llmCompletion("recovered");
        LlmParams p; p.baseUrl = stub.baseUrl(); p.model = "m"; p.messages = recoverableHistory();
        const QJsonArray original = p.messages;
        QList<QJsonObject> events;
        LlmClient().run(p, [&](const QJsonObject& e) { events.append(e); },
            []() { return std::make_pair(true, false); }, []() { return false; }, nullptr);
        QCOMPARE(events.size(), 3);
        // The summary call announces itself before the plan is committed.
        QCOMPARE(events[0]["type"].toString(), QString("request_started"));
        QCOMPARE(events[0]["stage"].toString(), QString("summary"));
        QCOMPARE(events[1]["type"].toString(), QString("context_compacted"));
        QCOMPARE(events[2]["content"].toString(), QString("recovered"));
        QCOMPARE(stub.requests.size(), 3);
        for (int i = 1; i < stub.requests.size(); ++i)
            QVERIFY(!QJsonDocument(stub.requests[i]).toJson().contains(leadIn.toUtf8()));
        QCOMPARE(p.messages, original);
    }

    void recoveryShortTruncatedToolCallRecoversWithoutExecuting() {
        QTemporaryDir dir;
        const QString target = dir.path() + "/must-not-exist";
        QJsonObject call = llmToolCall("tc1", "write_file", {{"path", target}, {"content", "unsafe"}});
        QJsonObject fn = call["function"].toObject(); fn["arguments"] = "{\"path\":"; call["function"] = fn;
        StubLlmServer stub;
        stub.responses << lengthStop("Writing:", QJsonArray{call}, 40) << llmCompletion("HARBOR_17") << llmCompletion("recovered");
        LlmParams p; p.baseUrl = stub.baseUrl(); p.model = "m"; p.messages = recoverableHistory();
        p.toolConfirmation = "all";
        QList<QJsonObject> events;
        LlmClient().run(p, [&](const QJsonObject& e) { events.append(e); },
            []() { return std::make_pair(true, false); }, []() { return false; }, nullptr);
        QCOMPARE(events.size(), 3);
        // The summary call announces itself before the plan is committed.
        QCOMPARE(events[0]["type"].toString(), QString("request_started"));
        QCOMPARE(events[0]["stage"].toString(), QString("summary"));
        QCOMPARE(events[1]["type"].toString(), QString("context_compacted"));
        QCOMPARE(events[2]["content"].toString(), QString("recovered"));
        QVERIFY(!QFile::exists(target));
    }

    void recoveryCappedOrUnreportedPartialLengthStillFailsSafely() {
        struct Case { int completion; int limit; bool reported; };
        for (const Case& c : {Case{4096, 4096, true}, Case{256, 256, true}, Case{0, 4096, false}}) {
            QJsonObject reply = QJsonDocument::fromJson(lengthStop("A long partial answer", {}, c.completion)).object();
            if (!c.reported) reply.remove("usage");
            StubLlmServer stub;
            stub.responses << QJsonDocument(reply).toJson();
            LlmParams p; p.baseUrl = stub.baseUrl(); p.model = "m"; p.messages = recoverableHistory();
            p.recovery.outputLimit = c.limit;
            QList<QJsonObject> events;
            LlmClient().run(p, [&](const QJsonObject& e) { events.append(e); },
                []() { return std::make_pair(true, false); }, []() { return false; }, nullptr);
            QCOMPARE(events.size(), 1);
            QCOMPARE(events[0]["kind"].toString(), QString("truncated"));
            const QString detail = events[0]["message"].toString();
            QVERIFY(detail.contains("answer is incomplete"));
            QVERIFY(detail.contains("did not retry automatically"));
            if (c.reported) {
                QVERIFY2(detail.contains(QString("(prompt 250,000 tokens, completion %1 tokens)")
                    .arg(QLocale(QLocale::English, QLocale::UnitedStates).toString(c.completion))), qPrintable(detail));
            } else {
                QVERIFY(!detail.contains("prompt "));
            }
            QCOMPARE(stub.requests.size(), 1);
        }
    }

    void llmLengthCompletionsFailWithoutRetryOrAssistantHistory() {
        for (const QJsonValue& content : {QJsonValue(QJsonValue::Null), QJsonValue(""),
                                         QJsonValue(" \n\t"), QJsonValue(QString::fromUtf8("## Partial plan… 🐧"))}) {
            StubLlmServer stub;
            QJsonObject reply = QJsonDocument::fromJson(llmCompletion("")).object();
            QJsonObject choice = reply["choices"].toArray()[0].toObject();
            QJsonObject msg = choice["message"].toObject();
            msg["content"] = content;
            choice["message"] = msg;
            choice["finish_reason"] = "length";
            reply["choices"] = QJsonArray{choice};
            stub.responses << QJsonDocument(reply).toJson();
            LlmParams p;
            p.baseUrl = stub.baseUrl(); p.model = "stub-model";
            p.messages = QJsonArray{userMsg("think hard")};
            const QJsonArray original = p.messages;
            QList<QJsonObject> events;
            LlmClient().run(p, [&](const QJsonObject& e) { events.append(e); },
                []() { return std::make_pair(true, false); }, []() { return false; }, nullptr);
            QCOMPARE(events.size(), 1);
            QCOMPARE(events[0]["type"].toString(), QString("error"));
            QCOMPARE(events[0]["kind"].toString(), QString("truncated"));
            const QString detail = events[0]["message"].toString();
            QVERIFY(detail.contains("finish_reason=length"));
            QVERIFY(detail.contains("output-token cap or insufficient remaining context"));
            QVERIFY(detail.contains("did not retry automatically"));
            if (content.toString().trimmed().isEmpty()) {
                QVERIFY(detail.contains("before an answer was produced"));
            } else {
                QVERIFY(detail.contains("answer is incomplete"));
                QVERIFY(detail.contains(content.toString()));
                QVERIFY(detail.contains("not saved as an answer"));
            }
            QCOMPARE(stub.requests.size(), 1);
            QCOMPARE(p.messages, original);
        }
    }

    void llmLengthToolCallsNeverExecuteEvenWhenArgumentsParse() {
        for (bool malformed : {false, true}) {
            QTemporaryDir dir;
            const QString target = dir.path() + "/must-not-exist";
            QJsonObject call = llmToolCall("tc1", "write_file", {{"path", target}, {"content", "unsafe"}});
            if (malformed) {
                QJsonObject fn = call["function"].toObject();
                fn["arguments"] = "{\"path\":";
                call["function"] = fn;
            }
            QJsonObject reply = QJsonDocument::fromJson(llmCompletion("About to write", QJsonArray{call})).object();
            QJsonObject choice = reply["choices"].toArray()[0].toObject();
            choice["finish_reason"] = "length";
            reply["choices"] = QJsonArray{choice};
            StubLlmServer stub;
            stub.responses << QJsonDocument(reply).toJson();
            LlmParams p;
            p.baseUrl = stub.baseUrl(); p.model = "stub-model"; p.toolConfirmation = "all";
            p.messages = QJsonArray{userMsg("write")};
            const QJsonArray original = p.messages;
            QList<QJsonObject> events;
            int confirms = 0;
            LlmClient().run(p, [&](const QJsonObject& e) { events.append(e); },
                [&]() { ++confirms; return std::make_pair(true, false); }, []() { return false; }, nullptr);
            QCOMPARE(events.size(), 1);
            QCOMPARE(events[0]["type"].toString(), QString("error"));
            QCOMPARE(events[0]["kind"].toString(), QString("truncated"));
            QVERIFY(events[0]["message"].toString().contains("no tools from this response were executed"));
            QVERIFY(!QFile::exists(target));
            QCOMPARE(confirms, 0);
            QCOMPARE(stub.requests.size(), 1);
            QCOMPARE(p.messages, original);
        }
    }

    void llmLengthAfterCompletedToolDoesNotRerunIt() {
        QTemporaryDir dir;
        const QString target = dir.path() + "/done.txt";
        StubLlmServer stub;
        stub.responses << llmCompletion("", QJsonArray{llmToolCall("tc1", "write_file", {{"path", target}, {"content", "done"}})});
        QJsonObject last = QJsonDocument::fromJson(llmCompletion("")).object();
        QJsonObject choice = last["choices"].toArray()[0].toObject();
        choice["finish_reason"] = "length";
        last["choices"] = QJsonArray{choice};
        stub.responses << QJsonDocument(last).toJson();
        LlmParams p;
        p.baseUrl = stub.baseUrl(); p.model = "stub-model"; p.toolConfirmation = "all";
        p.messages = QJsonArray{userMsg("write")};
        QList<QJsonObject> events;
        LlmClient().run(p, [&](const QJsonObject& e) { events.append(e); },
            []() { return std::make_pair(true, false); }, []() { return false; }, nullptr);
        QCOMPARE(events.size(), 4);
        QCOMPARE(events[0]["type"].toString(), QString("assistant_tool_calls"));
        QCOMPARE(events[1]["type"].toString(), QString("tool_request"));
        QCOMPARE(events[2]["type"].toString(), QString("tool_result"));
        QCOMPARE(events[3]["type"].toString(), QString("error"));
        QCOMPARE(events[3]["kind"].toString(), QString("truncated"));
        QFile file(target); QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), QByteArray("done"));
        QCOMPARE(stub.requests.size(), 2);
    }

    void llmEmptyToolOnlyResponsesWithMissingOrToolFinishReasonStillRun() {
        for (bool missing : {false, true}) {
            QTemporaryDir dir;
            const QString target = dir.path() + "/safe.txt";
            QJsonObject first = QJsonDocument::fromJson(llmCompletion("", QJsonArray{
                llmToolCall("tc1", "write_file", {{"path", target}, {"content", "done"}})})).object();
            QJsonObject choice = first["choices"].toArray()[0].toObject();
            if (missing) choice.remove("finish_reason"); else choice["finish_reason"] = "tool_calls";
            first["choices"] = QJsonArray{choice};
            StubLlmServer stub;
            stub.responses << QJsonDocument(first).toJson() << llmCompletion("written");
            LlmParams p;
            p.baseUrl = stub.baseUrl(); p.model = "stub-model"; p.toolConfirmation = "all";
            p.messages = QJsonArray{userMsg("write")};
            QList<QJsonObject> events;
            LlmClient().run(p, [&](const QJsonObject& e) { events.append(e); },
                []() { return std::make_pair(true, false); }, []() { return false; }, nullptr);
            QCOMPARE(events.size(), 4);
            QCOMPARE(events.last()["type"].toString(), QString("final_response"));
            QCOMPARE(events.last()["content"].toString(), QString("written"));
            QFile file(target); QVERIFY(file.open(QIODevice::ReadOnly));
            QCOMPARE(file.readAll(), QByteArray("done"));
            QCOMPARE(stub.requests.size(), 2);
        }
    }

    void llmFinalResponseNoTools() {
        StubLlmServer stub;
        stub.responses << llmCompletion("hello there");

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.apiKey = "test-key";
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("hi")};
        p.toolConfirmation = "none";

        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        QCOMPARE(events.size(), 1);
        QCOMPARE(events[0]["type"].toString(), QString("final_response"));
        QCOMPARE(events[0]["content"].toString(), QString("hello there"));
        QVERIFY(events[0]["tokens_per_second"].isDouble());
        QVERIFY(events[0]["tokens_per_second"].toDouble() > 0);
        QCOMPARE(events[0]["usage"].toObject()["total_tokens"].toInt(), 15);

        QCOMPARE(stub.requests.size(), 1);
        QCOMPARE(stub.requests[0]["model"].toString(), QString("stub-model"));
        QCOMPARE(stub.requests[0]["tools"].toArray().size(), 16);
        QVERIFY(!stub.requests[0].contains("reasoning_effort"));
    }

    void llmReasoningEffortSent() {
        StubLlmServer stub;
        stub.responses << llmCompletion("ok");

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("hi")};
        p.toolConfirmation = "none";
        p.reasoningEffort = "high";

        LlmClient().run(p, [](const QJsonObject&) {},
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        QCOMPARE(stub.requests[0]["reasoning_effort"].toString(), QString("high"));
    }

    void llmAllModeExecutesToolAndFeedsResult() {
        QTemporaryDir dir;
        QString file = dir.path() + "/note.txt";
        { QFile f(file); f.open(QIODevice::WriteOnly); f.write("file body here"); }

        StubLlmServer stub;
        stub.responses
            << llmCompletion("", QJsonArray{llmToolCall("tc1", "read_file",
                                 QJsonObject{{"path", file}})}, 100, 20)
            << llmCompletion("done", {}, 200, 30);

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("read it")};
        p.toolConfirmation = "all";

        QList<QJsonObject> events;
        int confirms = 0;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            [&]() { confirms++; return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        QCOMPARE(confirms, 0);
        QStringList types;
        for (const auto& ev : events) types << ev["type"].toString();
        QCOMPARE(types, QStringList({"assistant_tool_calls", "tool_request",
                                     "tool_result", "final_response"}));
        QVERIFY(events[2]["content"].toString().contains("file body here"));
        QCOMPARE(events[2]["declined"].toBool(), false);

        // Usage accumulated across both round-trips
        QJsonObject usage = events[3]["usage"].toObject();
        QCOMPARE(usage["prompt_tokens"].toInt(), 300);
        QCOMPARE(usage["completion_tokens"].toInt(), 50);

        // Second request carries assistant tool_calls + tool result
        QJsonArray msgs = stub.requests[1]["messages"].toArray();
        QJsonObject last = msgs.last().toObject();
        QCOMPARE(last["role"].toString(), QString("tool"));
        QCOMPARE(last["tool_call_id"].toString(), QString("tc1"));
        QJsonObject secondLast = msgs[msgs.size() - 2].toObject();
        QCOMPARE(secondLast["role"].toString(), QString("assistant"));
        QVERIFY(!secondLast["tool_calls"].toArray().isEmpty());
    }

    // read_image can't return a picture through a role:"tool" message, so the
    // loop attaches it as a follow-up user message.  Mirrors Python's
    // TestReadImageAttachment and Rust's read_image_attaches_* — keep in sync.
    void llmReadImageAttachesPictureAsUserMessage() {
        QTemporaryDir dir;
        QString file = dir.path() + "/shot.png";
        QImage img(48, 32, QImage::Format_RGB32);
        img.fill(QColor(10, 120, 200));
        QVERIFY(img.save(file));

        StubLlmServer stub;
        stub.responses
            << llmCompletion("", QJsonArray{llmToolCall("tc1", "read_image",
                                 QJsonObject{{"path", file}})}, 10, 5)
            << llmCompletion("a blue rectangle", {}, 10, 5);

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("what is in it?")};
        p.toolConfirmation = "all";

        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            [&]() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        QVERIFY(events[2]["content"].toString().contains("Loaded shot.png"));
        QVERIFY(events[2]["content"].toString().contains(QString::fromUtf8("48×32")));

        QJsonArray msgs = stub.requests[1]["messages"].toArray();

        // The tool message stays a plain string, directly behind its assistant.
        int toolIdx = -1;
        for (int i = 0; i < msgs.size(); ++i)
            if (msgs[i].toObject()["role"].toString() == "tool") { toolIdx = i; break; }
        QVERIFY(toolIdx > 0);
        QVERIFY(msgs[toolIdx].toObject()["content"].isString());
        QCOMPARE(msgs[toolIdx - 1].toObject()["role"].toString(), QString("assistant"));

        // The picture rides in a trailing user message instead.
        QJsonObject last = msgs.last().toObject();
        QCOMPARE(last["role"].toString(), QString("user"));
        QJsonArray parts = last["content"].toArray();
        int images = 0;
        QString url;
        for (const QJsonValue& v : parts) {
            if (v.toObject()["type"].toString() == "image_url") {
                images++;
                url = v.toObject()["image_url"].toObject()["url"].toString();
            }
        }
        QCOMPARE(images, 1);
        QVERIFY(url.startsWith("data:image/"));
        QVERIFY(url.contains(";base64,"));
    }

    void llmReadImageErrorAttachesNothing() {
        QTemporaryDir dir;
        StubLlmServer stub;
        stub.responses
            << llmCompletion("", QJsonArray{llmToolCall("tc1", "read_image",
                                 QJsonObject{{"path", dir.path() + "/nope.png"}})}, 10, 5)
            << llmCompletion("ok", {}, 10, 5);

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("look")};
        p.toolConfirmation = "all";

        LlmClient().run(p, [](const QJsonObject&) {},
            [&]() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        for (const QJsonValue& v : stub.requests[1]["messages"].toArray()) {
            if (v.toObject()["role"].toString() == "user")
                QVERIFY(v.toObject()["content"].isString());
        }
    }

    void llmImageRecovery_data() {
        QTest::addColumn<QByteArray>("errorBody");
        QTest::addColumn<bool>("proxyError");
        QTest::newRow("structured-adapter") << QByteArray(R"({"error":{"source":"openai-proxy","code":"unsupported_content_type","content_type":"image_url","message":"Cannot translate pictures"}})") << true;
        QTest::newRow("legacy-text-only") << QByteArray(R"({"error":"Only text content parts are supported by this upstream format"})") << true;
        QTest::newRow("upstream-image-unsupported") << QByteArray(R"({"error":{"message":"This model does not support image inputs"}})") << false;
        // GLM router wording for a route with no vision at all (measured 2026-11-10)
        QTest::newRow("glm-route-no-vision") << QByteArray(R"({"error":{"message":"Invalid image or video input","type":"invalid_request_error","code":400}})") << false;
    }

    void llmImageRecovery() {
        QFETCH(QByteArray, errorBody);
        QFETCH(bool, proxyError);
        QTemporaryDir dir;
        QString file = dir.path() + "/shot.png";
        QImage image(48, 32, QImage::Format_RGB32);
        image.fill(Qt::blue);
        QVERIFY(image.save(file));
        const QJsonObject envelope{{"format", "openai-proxy/reasoning-v1"},
            {"proxy_model", "stub-model"}, {"provider", "openai_responses"},
            {"model", "upstream"}, {"blocks", QJsonArray{QJsonObject{{"type", "reasoning"}, {"encrypted_content", "opaque"}}}}};
        StubLlmServer stub;
        stub.statuses << 200 << 400 << 200;
        stub.responses << llmCompletion("", QJsonArray{llmToolCall("tc1", "read_image", {{"path", file}})},
                                         10, 5, {{"reasoning_details", envelope}})
                       << errorBody << llmCompletion("Image not inspected");
        LlmParams p;
        p.baseUrl = stub.baseUrl(); p.model = "stub-model";
        p.messages = QJsonArray{userMsg("look")}; p.toolConfirmation = "all";
        const QJsonArray original = p.messages;
        QList<QJsonObject> events;
        Tools::ToolContext context;
        p.toolContext = &context;
        LlmClient().run(p, [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); }, []() { return false; },
            [](const QJsonArray&) { return QStringList(); });
        QCOMPARE(p.messages, original);
        QCOMPARE(stub.requests.size(), 3);
        QCOMPARE(events.size(), 4);
        QCOMPARE(events[2]["type"].toString(), QString("tool_result"));
        QCOMPARE(events.last()["type"].toString(), QString("final_response"));
        const QJsonArray before = stub.requests[1]["messages"].toArray();
        const QJsonArray after = stub.requests[2]["messages"].toArray();
        QCOMPARE(before.last().toObject()["content"].toArray()[1].toObject()["type"].toString(), QString("image_url"));
        QVERIFY(after[3].toObject()["content"].isString());
        QCOMPARE(after[1].toObject()["reasoning_details"].toObject(), envelope);
        QCOMPARE(after[2].toObject()["tool_call_id"].toString(), QString("tc1"));
        const QString notice = after.last().toObject()["content"].toString();
        QVERIFY(notice.contains("Do not claim to have inspected"));
        QCOMPARE(notice.contains("proxy adapter"), proxyError);
    }

    void llmImageBadRequestNotRetried_data() {
        QTest::addColumn<QByteArray>("errorBody");
        QTest::newRow("invalid-url") << QByteArray(R"({"error":{"message":"Invalid image URL"}})");
        QTest::newRow("invalid-format") << QByteArray(R"({"error":{"message":"Unsupported image format"}})");
        QTest::newRow("sampling") << QByteArray(R"({"error":{"message":"Unsupported parameter: temperature"}})");
        QTest::newRow("structured-invalid") << QByteArray(R"({"error":{"source":"openai-proxy","code":"invalid_chat_request","content_type":"image_url","message":"This model does not support image inputs"}})");
        QTest::newRow("structured-audio") << QByteArray(R"({"error":{"source":"openai-proxy","code":"unsupported_content_type","content_type":"input_audio","message":"This model does not support image inputs"}})");
        QTest::newRow("structured-detail") << QByteArray(R"({"error":{"source":"openai-proxy","code":"unsupported_image_detail","message":"Unsupported image detail"}})");
        QTest::newRow("structured-role") << QByteArray(R"({"error":{"source":"openai-proxy","code":"unsupported_content_role","content_type":"image_url","message":"Image input is only supported in user messages"}})");
    }

    void llmImageBadRequestNotRetried() {
        QFETCH(QByteArray, errorBody);
        StubLlmServer stub;
        stub.statuses << 400; stub.responses << errorBody;
        LlmParams p;
        p.baseUrl = stub.baseUrl(); p.model = "stub-model";
        const QJsonArray parts{
            QJsonObject{{"type", "text"}, {"text", "look"}},
            QJsonObject{{"type", "image_url"}, {"image_url", QJsonObject{{"url", "data:image/png;base64,aW1hZ2U="}}}}
        };
        p.messages = QJsonArray{QJsonObject{{"role", "user"}, {"content", parts}}};
        const QJsonArray original = p.messages;
        QList<QJsonObject> events;
        LlmClient().run(p, [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); }, []() { return false; },
            [](const QJsonArray&) { return QStringList(); });
        QCOMPARE(stub.requests.size(), 1);
        QCOMPARE(events.size(), 1);
        QCOMPARE(events.last()["type"].toString(), QString("error"));
        QCOMPARE(p.messages, original);
    }

    void llmAttachmentRecoveryBoundedAndHistoryPreserved() {
        QTemporaryDir dir;
        const QString file = dir.path() + "/attached.png";
        QImage image(32, 32, QImage::Format_RGB32); image.fill(Qt::red);
        QVERIFY(image.save(file));
        const QJsonObject ref = attachmentImportImage(file, "attached.png");
        QVERIFY(!ref.isEmpty());
        const QJsonArray persisted{QJsonObject{{"role", "user"}, {"content", "attachment"}, {"attachments", QJsonArray{ref}}}};
        const QJsonArray original = persisted;
        const QByteArray error = R"({"error":{"source":"openai-proxy","code":"unsupported_content_type","content_type":"image_url","message":"Cannot translate pictures"}})";
        StubLlmServer stub;
        stub.statuses << 400 << 400; stub.responses << error << error;
        LlmParams p;
        p.baseUrl = stub.baseUrl(); p.model = "stub-model";
        p.messages = messagesForProvider(persisted, 4, 4096, 4.5, 85);
        const QJsonArray outgoing = p.messages;
        QList<QJsonObject> events;
        LlmClient().run(p, [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); }, []() { return false; },
            [](const QJsonArray&) { return QStringList(); });
        QCOMPARE(stub.requests.size(), 2);
        QVERIFY(stub.requests[1]["messages"].toArray()[0].toObject()["content"].toString().startsWith("attachment\n\n"));
        QCOMPARE(p.messages, outgoing); QCOMPARE(persisted, original);
        QCOMPARE(events.last()["type"].toString(), QString("error"));
        QVERIFY(events.last()["message"].toString().contains("Cannot translate pictures"));
    }

    void providerMessagesStripSharedTranscriptTimestamps() {
        const QJsonArray history{
            QJsonObject{{"role", "user"}, {"content", "hello"}, {"ts", "2026-12-01T09:30:00"}},
            QJsonObject{{"role", "assistant"}, {"content", "hi"}, {"ts", "2026-12-01T09:30:04"}},
        };
        const QJsonArray expected{
            QJsonObject{{"role", "user"}, {"content", "hello"}},
            QJsonObject{{"role", "assistant"}, {"content", "hi"}},
        };
        QCOMPARE(messagesForProvider(history, 0, 4096, 4.5, 85), expected);
        QCOMPARE(history[0].toObject()["ts"].toString(), QString("2026-12-01T09:30:00"));
        QCOMPARE(history[1].toObject()["ts"].toString(), QString("2026-12-01T09:30:04"));
    }

    void providerMessagesRenderTimestampsWhenOn() {
        // Design doc §3: the stored `ts` becomes a `[YYYY-MM-DD HH:MM:SS] `
        // prefix on tool messages ("tools") and on user messages too
        // ("tools+user"); "off" is the historical silent strip (the test
        // above). Assistant/system are never stamped, whatever the flag says.
        const QJsonArray history{
            QJsonObject{{"role", "user"}, {"content", "hello"}, {"ts", "2026-12-01T09:30:00"}},
            QJsonObject{{"role", "assistant"}, {"content", "let me look"}, {"ts", "2026-12-01T09:30:00"}},
            QJsonObject{{"role", "tool"}, {"tool_call_id", "tc1"}, {"content", "file body"}, {"ts", "2026-12-01T09:30:00"}},
        };
        const QJsonArray tools = messagesForProvider(history, 0, 4096, 4.5, 85, "tools");
        QCOMPARE(tools[2].toObject()["content"].toString(), QString("[2026-12-01 09:30:00] file body"));
        QCOMPARE(tools[0].toObject()["content"].toString(), QString("hello"));
        QCOMPARE(tools[1].toObject()["content"].toString(), QString("let me look"));
        for (const QJsonValue& v : tools)
            QVERIFY(!v.toObject().contains("ts"));

        const QJsonArray both = messagesForProvider(history, 0, 4096, 4.5, 85, "tools+user");
        QCOMPARE(both[0].toObject()["content"].toString(), QString("[2026-12-01 09:30:00] hello"));
        QCOMPARE(both[2].toObject()["content"].toString(), QString("[2026-12-01 09:30:00] file body"));
        QCOMPARE(both[1].toObject()["content"].toString(), QString("let me look"));
    }

    void providerMessagesTimestampGuardrails() {
        // No double-stamp; missing ts unchanged (older chats upgrade silently);
        // non-string content untouched; the persisted history is never modified.
        const QJsonArray history{
            QJsonObject{{"role", "tool"}, {"tool_call_id", "tc1"},
                        {"content", "[2026-12-01 09:30:00] already"}, {"ts", "2026-12-01T09:30:00"}},
            QJsonObject{{"role", "tool"}, {"tool_call_id", "tc2"}, {"content", "no ts here"}},
            QJsonObject{{"role", "user"},
                        {"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", "look"}}}},
                        {"ts", "2026-12-01T09:30:00"}},
        };
        const QJsonArray original = history;
        const QJsonArray view = messagesForProvider(history, 0, 4096, 4.5, 85, "tools+user");
        QCOMPARE(view[0].toObject()["content"].toString(), QString("[2026-12-01 09:30:00] already"));
        QCOMPARE(view[1].toObject()["content"].toString(), QString("no ts here"));
        QVERIFY(view[2].toObject()["content"].isArray());
        QCOMPARE(history, original);
    }

    void renderMessageTimestampsIsByteStable() {
        // The cache invariant (design doc §2 I2 / §6): the render is a pure
        // function of stored data, so two builds are identical JSON and the
        // stamped prefix stays cached. A stamp derived from "now" would fail.
        const QJsonArray history{
            QJsonObject{{"role", "tool"}, {"tool_call_id", "tc1"},
                        {"content", "file body"}, {"ts", "2026-12-01T09:30:00"}},
        };
        const QJsonArray a = renderMessageTimestamps(history, "tools");
        const QJsonArray b = renderMessageTimestamps(history, "tools");
        QCOMPARE(QJsonDocument(a).toJson(QJsonDocument::Compact),
                 QJsonDocument(b).toJson(QJsonDocument::Compact));
        QCOMPARE(a[0].toObject()["content"].toString(), QString("[2026-12-01 09:30:00] file body"));
        // "off" strips the key without rendering — and with it, the ts key.
        const QJsonArray stripped = renderMessageTimestamps(history, "off");
        QCOMPARE(stripped[0].toObject()["content"].toString(), QString("file body"));
        QVERIFY(!stripped[0].toObject().contains("ts"));
    }

    void unparseableToolCallArgumentsAreRepairedForTheProvider() {
        // A length-capped generation: the stored arguments object simply stops.
        const QString broken = QStringLiteral(
            R"X({"changes": [{"operations": [{"kind": "replace", "old": "a", "new": "b"}]})X");
        const QString intact = QStringLiteral(R"X({"path": "/tmp/f"})X");
        QJsonArray history{
            QJsonObject{{"role", "user"}, {"content", "add --art"}},
            QJsonObject{{"role", "assistant"}, {"content", ""}, {"tool_calls", QJsonArray{
                QJsonObject{{"id", "call_broken"}, {"type", "function"},
                            {"function", QJsonObject{{"name", "apply_changes"}, {"arguments", broken}}}},
                QJsonObject{{"id", "call_ok"}, {"type", "function"},
                            {"function", QJsonObject{{"name", "read_file"}, {"arguments", intact}}}},
            }}},
            QJsonObject{{"role", "tool"}, {"tool_call_id", "call_broken"},
                        {"content", "Error: the arguments for apply_changes were not valid JSON"}},
        };
        const QJsonArray original = history;
        const QJsonArray view = messagesForProvider(history, 0, 4096, 4.5, 85);
        const QJsonArray calls = view[1].toObject()["tool_calls"].toArray();
        QCOMPARE(calls.size(), 2);
        // Pairing survives: the id/type/name the tool result answers to are kept.
        QCOMPARE(calls[0].toObject()["id"].toString(), QString("call_broken"));
        QCOMPARE(calls[0].toObject()["type"].toString(), QString("function"));
        QCOMPARE(calls[0].toObject()["function"].toObject()["name"].toString(),
                 QString("apply_changes"));
        QJsonParseError parseError{};
        const QJsonObject handle = QJsonDocument::fromJson(
            calls[0].toObject()["function"].toObject()["arguments"].toString().toUtf8(),
            &parseError).object();
        QCOMPARE(parseError.error, QJsonParseError::NoError);
        QVERIFY(handle["_repaired"].toBool());
        QCOMPARE(handle["chars"].toInt(), broken.size());
        QCOMPARE(handle["sha256"].toString().size(), 16);
        // Negative control: a valid call is untouched.
        QCOMPARE(calls[1].toObject()["function"].toObject()["arguments"].toString(), intact);
        // The persisted transcript is the user's data; only the view changes.
        QCOMPARE(history, original);
        // Idempotent.
        QCOMPARE(repairUnparseableArguments(view), view);
    }

    void llmRejectedRouteIsRememberedAcrossRunsAndModelSwitches() {
        StubLlmServer stub;
        stub.statuses << 400 << 200 << 200 << 200 << 200 << 200;
        stub.responses << QByteArray(R"({"error":{"message":"This model does not support image inputs"}})");
        for (int i = 0; i < 5; ++i) stub.responses << llmCompletion("done");
        LlmParams p; p.baseUrl = stub.baseUrl(); p.model = "text";
        p.messages = QJsonArray{QJsonObject{{"role","user"},{"content",QJsonArray{
            QJsonObject{{"type","text"},{"text","look"}},
            QJsonObject{{"type","image_url"},{"image_url",QJsonObject{{"url","data:image/png;base64,aW1hZ2U="}}}}
        }}}};
        const auto original = p.messages;
        auto run = [&] {
            QList<QJsonObject> events;
            LlmClient().run(p, [&](const QJsonObject& ev) { events.append(ev); },
                [] { return std::make_pair(true,false); }, [] { return false; }, nullptr);
            QCOMPARE(events.last()["type"].toString(), QString("final_response"));
        };
        run(); // reject once, recover
        p.baseUrl += "/"; run(); // new client/run, same canonical route
        p.baseUrl = stub.baseUrl(); p.model = "vision"; run();
        p.model = "text"; p.baseUrl += "/other"; run();
        p.baseUrl = stub.baseUrl();
        QVERIFY(ImageCapabilities::imagesRejected(p.baseUrl, "text"));
        QVERIFY(!ImageCapabilities::imagesRejected(p.baseUrl, "Text"));
        QVERIFY(QFile::remove(ImageCapabilities::pathFor(p.baseUrl, "text")));
        QVERIFY(!ImageCapabilities::imagesRejected(p.baseUrl, "text"));
        run(); // explicit reset permits sending images again
        QCOMPARE(stub.requests.size(), 6);
        auto hasImage = [](const QJsonObject& request) {
            for (const auto& msg : request["messages"].toArray())
                for (const auto& part : msg.toObject()["content"].toArray())
                    if (part.toObject()["type"].toString() == "image_url") return true;
            return false;
        };
        QVERIFY(hasImage(stub.requests[0]));
        QVERIFY(!hasImage(stub.requests[1])); QVERIFY(!hasImage(stub.requests[2]));
        QVERIFY(stub.requests[2]["messages"].toArray()[0].toObject()["content"].toString().contains("previously rejected"));
        for (int i = 3; i < 6; ++i) QVERIFY(hasImage(stub.requests[i]));
        QCOMPARE(p.messages, original);
    }

    void llmCachedRejectionOmitsNewReadImageResult() {
        QTemporaryDir dir;
        const QString file = dir.path() + "/new.png";
        QImage image(32,32,QImage::Format_RGB32); image.fill(Qt::blue); QVERIFY(image.save(file));
        StubLlmServer stub;
        ImageCapabilities::rememberImageRejection(stub.baseUrl(),"text");
        stub.responses << llmCompletion("",QJsonArray{llmToolCall("tc1","read_image",{{"path",file}})})
            << llmCompletion("metadata only");
        LlmParams p; p.baseUrl = stub.baseUrl(); p.model = "text";
        p.messages = QJsonArray{userMsg("look")}; p.toolConfirmation = "all";
        Tools::ToolContext ctx; p.toolContext = &ctx;
        LlmClient().run(p, [](const QJsonObject&) {}, [] { return std::make_pair(true,false); }, [] { return false; }, nullptr);
        QCOMPARE(stub.requests.size(),2);
        for (const auto& request : stub.requests)
            for (const auto& msg : request["messages"].toArray())
                for (const auto& part : msg.toObject()["content"].toArray())
                    QVERIFY(part.toObject()["type"].toString() != "image_url");
        QVERIFY(stub.requests.last()["messages"].toArray().last().toObject()["content"].toString().contains("new.png"));
    }

    void llmMalformedImageDoesNotRememberRouteRejection() {
        StubLlmServer stub; stub.statuses << 400 << 200;
        stub.responses << QByteArray(R"({"error":{"message":"Invalid image URL"}})") << llmCompletion("done");
        LlmParams p; p.baseUrl = stub.baseUrl(); p.model = "m";
        p.messages = QJsonArray{QJsonObject{{"role","user"},{"content",QJsonArray{
            QJsonObject{{"type","image_url"},{"image_url",QJsonObject{{"url","data:image/png;base64,aW1hZ2U="}}}}
        }}}};
        for (int i = 0; i < 2; ++i) {
            LlmClient().run(p, [](const QJsonObject&) {}, [] { return std::make_pair(true,false); }, [] { return false; }, nullptr);
            QVERIFY(!ImageCapabilities::imagesRejected(p.baseUrl,p.model));
        }
        QCOMPARE(stub.requests.size(), 2);
        QCOMPARE(stub.requests[1]["messages"].toArray()[0].toObject()["content"].toArray()[0].toObject()["type"].toString(),QString("image_url"));
    }

    void llmRejectedImagesStayOmittedInLaterToolRounds() {
        QTemporaryDir dir;
        const QString file = dir.path() + "/note.txt";
        { QFile f(file); QVERIFY(f.open(QIODevice::WriteOnly)); f.write("metadata"); }
        StubLlmServer stub;
        stub.statuses << 400 << 200 << 200;
        stub.responses << R"({"error":{"source":"openai-proxy","code":"unsupported_content_type","content_type":"image_url","message":"Cannot translate pictures"}})"
                       << llmCompletion("", QJsonArray{llmToolCall("tc1", "read_file", {{"path", file}})})
                       << llmCompletion("done");
        LlmParams p;
        p.baseUrl = stub.baseUrl(); p.model = "stub-model"; p.toolConfirmation = "all";
        const QJsonArray parts{
            QJsonObject{{"type", "text"}, {"text", "look"}},
            QJsonObject{{"type", "image_url"}, {"image_url", QJsonObject{{"url", "data:image/png;base64,aW1hZ2U="}}}}
        };
        p.messages = QJsonArray{QJsonObject{{"role", "user"}, {"content", parts}}};
        const QJsonArray original = p.messages;
        QList<QJsonObject> events;
        LlmClient().run(p, [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); }, []() { return false; },
            [](const QJsonArray&) { return QStringList(); });
        QCOMPARE(stub.requests.size(), 3); QCOMPARE(p.messages, original);
        for (int i = 1; i < 3; ++i) {
            const QJsonArray messages = stub.requests[i]["messages"].toArray();
            QVERIFY(messages[0].toObject()["content"].toString().startsWith("look\n\n"));
            QVERIFY(messages[0].toObject()["content"].toString().contains("not evidence"));
            int notices = 0;
            for (const auto& msg : messages)
                if (msg.toObject()["content"].toString().contains("not evidence")) ++notices;
            QCOMPARE(notices, 1);
        }
        QCOMPARE(events.last()["type"].toString(), QString("final_response"));
    }

    void llmSafeModePausesForWriteTool() {
        QTemporaryDir dir;
        QString target = dir.path() + "/out.txt";

        StubLlmServer stub;
        stub.responses
            << llmCompletion("", QJsonArray{llmToolCall("tc1", "write_file",
                                 QJsonObject{{"path", target}, {"content", "written!"}})})
            << llmCompletion("done");

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("write")};
        p.toolConfirmation = "safe";

        int confirms = 0;
        LlmClient().run(p, [](const QJsonObject&) {},
            [&]() { confirms++; return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        QCOMPARE(confirms, 1);
        QFile f(target);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArray("written!"));
    }

    void llmSafeModeAutoApprovesReadonly() {
        QTemporaryDir dir;
        QString file = dir.path() + "/note.txt";
        { QFile f(file); f.open(QIODevice::WriteOnly); f.write("safe read"); }

        StubLlmServer stub;
        stub.responses
            << llmCompletion("", QJsonArray{llmToolCall("tc1", "read_file",
                                 QJsonObject{{"path", file}})})
            << llmCompletion("done");

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("read")};
        p.toolConfirmation = "safe";

        int confirms = 0;
        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            [&]() { confirms++; return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        QCOMPARE(confirms, 0);
        QVERIFY(events[2]["content"].toString().contains("safe read"));
    }

    void llmDeclineFeedsDeclinedMessage() {
        QTemporaryDir dir;
        QString target = dir.path() + "/out.txt";

        StubLlmServer stub;
        stub.responses
            << llmCompletion("", QJsonArray{llmToolCall("tc1", "write_file",
                                 QJsonObject{{"path", target}, {"content", "x"}})})
            << llmCompletion("understood");

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("write")};
        p.toolConfirmation = "none";

        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(false, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        QJsonObject result = events[2];
        QCOMPARE(result["type"].toString(), QString("tool_result"));
        QCOMPARE(result["declined"].toBool(), true);
        QVERIFY(!QFile::exists(target));

        QJsonArray msgs = stub.requests[1]["messages"].toArray();
        QCOMPARE(msgs.last().toObject()["content"].toString(),
                 QString("Tool execution was declined by user."));
    }

    void llmYoloTurnSkipsRemainingConfirms() {
        QTemporaryDir dir;
        QString f1 = dir.path() + "/a.txt";
        QString f2 = dir.path() + "/b.txt";

        StubLlmServer stub;
        stub.responses
            << llmCompletion("", QJsonArray{
                   llmToolCall("tc1", "write_file", QJsonObject{{"path", f1}, {"content", "one"}}),
                   llmToolCall("tc2", "write_file", QJsonObject{{"path", f2}, {"content", "two"}})})
            << llmCompletion("done");

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("write both")};
        p.toolConfirmation = "none";

        int confirms = 0;
        LlmClient().run(p, [](const QJsonObject&) {},
            [&]() { confirms++; return std::make_pair(true, true); },  // yolo turn
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        QCOMPARE(confirms, 1);  // second tool call must not re-prompt
        QVERIFY(QFile::exists(f1));
        QVERIFY(QFile::exists(f2));
    }

    void llmYoloTurnResetsNextRound() {
        QTemporaryDir dir;
        QString f1 = dir.path() + "/a.txt";
        QString f2 = dir.path() + "/b.txt";

        StubLlmServer stub;
        stub.responses
            << llmCompletion("", QJsonArray{llmToolCall("tc1", "write_file",
                                 QJsonObject{{"path", f1}, {"content", "one"}})})
            << llmCompletion("", QJsonArray{llmToolCall("tc2", "write_file",
                                 QJsonObject{{"path", f2}, {"content", "two"}})})
            << llmCompletion("done");

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("write twice")};
        p.toolConfirmation = "none";

        int confirms = 0;
        LlmClient().run(p, [](const QJsonObject&) {},
            [&]() { confirms++; return std::make_pair(true, true); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        // yolo from round 1 must not leak into round 2
        QCOMPARE(confirms, 2);
        QVERIFY(QFile::exists(f2));
    }

    void llmPreserveReasoningKeepsFields() {
        QTemporaryDir dir;
        QString file = dir.path() + "/a.txt";
        { QFile f(file); f.open(QIODevice::WriteOnly); f.write("data"); }

        StubLlmServer stub;
        stub.responses
            << llmCompletion("", QJsonArray{llmToolCall("tc1", "read_file",
                                 QJsonObject{{"path", file}})}, 10, 5,
                             QJsonObject{{"reasoning_content", "thinking..."}})
            << llmCompletion("done");

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("read")};
        p.toolConfirmation = "all";
        p.preserveReasoning = true;

        LlmClient().run(p, [](const QJsonObject&) {},
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        QJsonArray msgs = stub.requests[1]["messages"].toArray();
        bool found = false;
        for (const QJsonValue& v : msgs) {
            QJsonObject m = v.toObject();
            if (m["role"].toString() == "assistant" &&
                m["reasoning_content"].toString() == "thinking...") found = true;
        }
        QVERIFY2(found, "reasoning_content should be preserved in follow-up request");
    }

    void llmProxyStateRoundTripAndResume() {
        StubLlmServer stub;
        QTemporaryDir dir;
        const QString file = dir.path() + "/note.txt";
        { QFile f(file); QVERIFY(f.open(QIODevice::WriteOnly)); f.write("hello"); }
        const QJsonObject envelope{{"format", "openai-proxy/reasoning-v1"},
            {"provider", "openai_responses"}, {"proxy_model", "stub-model"},
            {"model", "upstream-stub"}, {"blocks", QJsonArray{QJsonObject{
                {"type", "reasoning"}, {"encrypted_content", "opaque-test"}}}}};
        stub.responses << llmCompletion("", QJsonArray{llmToolCall("tc1", "read_file",
            QJsonObject{{"path", file}})}, 10, 5,
            QJsonObject{{"reasoning_details", envelope}, {"reasoning_content", "ordinary"}})
            << llmCompletion("done", {}, 10, 5, QJsonObject{{"reasoning_details", envelope}})
            << llmCompletion("resumed") << llmCompletion("switched");
        LlmParams p;
        p.baseUrl = stub.baseUrl(); p.apiKey = "test"; p.model = "stub-model";
        p.messages = QJsonArray{userMsg("read")}; p.toolConfirmation = "all";
        p.preserveReasoning = false;
        QList<QJsonObject> events;
        auto collect = [&events](const QJsonObject& e) { events.append(e); };
        auto confirm = []() { return std::make_pair(true, false); };
        auto cancel = []() { return false; };
        LlmClient().run(p, collect, confirm, cancel, nullptr);
        QCOMPARE(stub.requests.size(), 2);
        const auto assistant = stub.requests[1]["messages"].toArray()[1].toObject();
        QCOMPARE(assistant["reasoning_details"].toObject(), envelope);
        QVERIFY(!assistant.contains("reasoning_content"));
        QCOMPARE(events.first()["message"].toObject()["reasoning_details"].toObject(), envelope);
        const auto finalMessage = events.last()["message"].toObject();
        QCOMPARE(finalMessage["reasoning_details"].toObject(), envelope);
        // Exercise actual persisted chat JSON before resuming.
        QJsonObject chat = chatCreate("Opaque state");
        chat["messages"] = QJsonArray{finalMessage, userMsg("again")};
        chatSave(chat);
        p.messages = chatGet(chat["id"].toString())["messages"].toArray();
        const QJsonArray original = p.messages;
        LlmClient().run(p, collect, confirm, cancel, nullptr);
        QCOMPARE(stub.requests.size(), 3);
        QCOMPARE(stub.requests[2]["messages"].toArray()[0].toObject()["reasoning_details"].toObject(), envelope);
        p.model = "different-model";
        LlmClient().run(p, collect, confirm, cancel, nullptr);
        QCOMPARE(stub.requests.size(), 4);
        QVERIFY(!stub.requests[3]["messages"].toArray()[0].toObject().contains("reasoning_details"));
        QCOMPARE(p.messages, original);
    }

    void llmForeignReasoningRespectsToggle() {
        for (bool preserve : {false, true}) {
            StubLlmServer stub;
            const QJsonArray details{QJsonObject{{"type", "other"}, {"text", "ordinary"}}};
            stub.responses << llmCompletion("ok", {}, 10, 5, QJsonObject{{"reasoning_details", details}});
            LlmParams p;
            p.baseUrl = stub.baseUrl(); p.apiKey = "test"; p.model = "stub-model";
            p.messages = QJsonArray{userMsg("hi")}; p.preserveReasoning = preserve;
            QJsonObject final;
            LlmClient().run(p, [&final](const QJsonObject& e) { final = e; },
                []() { return std::make_pair(true, false); }, []() { return false; }, nullptr);
            QCOMPARE(final["type"].toString(), QString("final_response"));
            QCOMPARE(final["message"].toObject().contains("reasoning_details"), preserve);
            if (preserve) QCOMPARE(final["message"].toObject()["reasoning_details"].toArray(), details);
        }
    }

    // Renamed from llmHttpErrorProducesApiError: a non-2xx used to arrive as a
    // final_response whose "content" was the error, which every frontend then
    // drew in the assistant's own block and stored as a message from the model.
    // It is an error event now, and it stays one.
    void llmHttpErrorProducesErrorEvent() {
        StubLlmServer stub;
        // A 500 buys one retry, so the stub answers twice; the last provider
        // answer is what the user gets.
        stub.responses << QByteArray(R"({"error": {"message": "boom"}})")
                       << QByteArray(R"({"error": {"message": "boom"}})");
        stub.statuses << 500 << 500;

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("hi")};
        p.toolConfirmation = "none";

        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        // A 500 now buys one retry, so the retry notice arrives first.  The
        // contract this test pins is unchanged: the failure is an error event
        // carrying the endpoint's own detail, never a final response.
        QCOMPARE(events.size(), 3);
        QCOMPARE(events[0]["type"].toString(), QString("retrying"));
        QCOMPARE(events[0]["reason"].toString(), QString("server"));
        // The retry's launch notice sits between the announcement and the
        // second failure that spends the 500's single-retry budget.
        QCOMPARE(events[1]["type"].toString(), QString("request_started"));
        QCOMPARE(events[1]["stage"].toString(), QString("turn"));
        QCOMPARE(events[1]["attempt"].toInt(), 1);
        QCOMPARE(events[2]["type"].toString(), QString("error"));
        QCOMPARE(events[2]["kind"].toString(), QString("error"));
        // A genuine server fault keeps the endpoint's detail -- it is the only
        // thing that helps -- but is never dressed as an answer.
        const QString msg = events[2]["message"].toString();
        QVERIFY2(msg.contains("API error"), qPrintable(msg));
        QVERIFY2(msg.contains("boom"), qPrintable(msg));
    }

    // A surface that has just shown "retrying in Xs" must hear when the pause
    // is over and the attempt is in flight, or it advertises a finished
    // backoff for the whole (llmTimeout-bounded) attempt -- the frozen
    // "retrying in 0.9s" hang. Each launch notice carries the same attempt
    // number its announcement promised, and follows it, never precedes it.
    // Mirrors every_retry_announcement_is_followed_by_a_launch_notice in the
    // Rust edition's tests/ffi_event_contract.rs.
    void llmRetryAdmissionClockClosesAtBoundary() {
        qint64 started = 0;
        QVERIFY(retryChainOpenForTest(started, 1000));
        QCOMPARE(started, qint64(1000));
        QVERIFY(retryChainOpenForTest(started, 31999));
        QVERIFY(!retryChainOpenForTest(started, 32000));
        QVERIFY(!retryChainOpenForTest(started, 33000));
        QCOMPARE(started, qint64(1000)); // never silently reopen a spent chain
    }

    void llmSlowTrickleCannotExtendWallDeadline() {
        StubLlmServer stub;
        stub.trickle = true;
        LlmParams p; p.baseUrl = stub.baseUrl(); p.model = "stub";
        p.messages = QJsonArray{userMsg("hi")}; p.llmTimeout = 1;
        bool cancelled = false;
        QList<QJsonObject> events;
        QElapsedTimer elapsed; elapsed.start();
        LlmClient().run(p, [&](const QJsonObject& ev) {
            events.append(ev);
            if (ev["type"].toString() == "retrying") cancelled = true;
        }, [] { return std::make_pair(true, false); }, [&] { return cancelled; }, nullptr);
        QVERIFY2(elapsed.elapsed() < 3000, "regular incoming bytes must not reset the wall deadline");
        QVERIFY(!events.isEmpty());
        QCOMPARE(events[0]["type"].toString(), QString("retrying"));
        QCOMPARE(events[0]["reason"].toString(), QString("timeout"));
        QCOMPARE(stub.requests.size(), 1);
    }

    void llmStopAbortsInFlightRequest() {
        StubLlmServer stub; stub.silent = true;
        LlmParams p; p.baseUrl = stub.baseUrl(); p.model = "stub";
        p.messages = QJsonArray{userMsg("hi")}; p.llmTimeout = 30;
        bool cancelled = false;
        QTimer::singleShot(200, [&] { cancelled = true; });
        QElapsedTimer elapsed; elapsed.start();
        QList<QJsonObject> events;
        LlmClient().run(p, [&](const QJsonObject& ev) { events.append(ev); },
            [] { return std::make_pair(true, false); }, [&] { return cancelled; }, nullptr);
        QVERIFY(elapsed.elapsed() < 2000);
        QVERIFY(events.isEmpty());
        QCOMPARE(stub.requests.size(), 1);
    }

    void llmSummaryRetriesAnnounceLiveProgress() {
        StubLlmServer stub;
        stub.statuses << 413 << 408 << 200 << 200;
        stub.responses << QByteArray(R"({"error":{"code":"context_length_exceeded","message":"context length exceeded"}})")
            << QByteArray(R"({"error":{"message":"timeout"}})")
            << llmCompletion("HARBOR_17 requirements retained") << llmCompletion("done");
        LlmParams p; p.baseUrl = stub.baseUrl(); p.model = "stub";
        p.messages = recoverableHistory();
        QList<QJsonObject> events;
        QList<int> counts;
        LlmClient().run(p, [&](const QJsonObject& ev) {
            events.append(ev); counts.append(stub.requests.size());
        }, [] { return std::make_pair(true, false); }, [] { return false; }, nullptr);
        QCOMPARE(events.size(), 5);
        QCOMPARE(events[0]["type"].toString(), QString("request_started"));
        QCOMPARE(events[0]["stage"].toString(), QString("summary"));
        QCOMPARE(counts[0], 1);
        QCOMPARE(events[1]["type"].toString(), QString("retrying"));
        QCOMPARE(events[1]["reason"].toString(), QString("timeout"));
        QCOMPARE(events[2]["type"].toString(), QString("request_started"));
        QCOMPARE(events[2]["stage"].toString(), QString("summary"));
        QCOMPARE(counts[2], 2);
        QCOMPARE(events.last()["type"].toString(), QString("final_response"));
    }

    void llmEveryRetryAnnouncementIsFollowedByALaunchNotice() {
        StubLlmServer stub;
        stub.statuses << 408 << 408 << 200;
        stub.responses << QByteArray(R"({"error":{"message":"Request timed out","type":"timeout"}})")
                       << QByteArray(R"({"error":{"message":"Request timed out","type":"timeout"}})")
                       << llmCompletion("recovered");
        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("hi")};
        p.toolConfirmation = "none";
        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });
        QCOMPARE(events.size(), 5);
        QCOMPARE(events[0]["type"].toString(), QString("retrying"));
        QCOMPARE(events[0]["reason"].toString(), QString("timeout"));
        QCOMPARE(events[1]["type"].toString(), QString("request_started"));
        QCOMPARE(events[1]["stage"].toString(), QString("turn"));
        QCOMPARE(events[1]["attempt"].toInt(), events[0]["attempt"].toInt());
        QCOMPARE(events[2]["type"].toString(), QString("retrying"));
        QCOMPARE(events[3]["type"].toString(), QString("request_started"));
        QCOMPARE(events[3]["attempt"].toInt(), events[2]["attempt"].toInt());
        QCOMPARE(events[4]["type"].toString(), QString("final_response"));
        QCOMPARE(events[4]["content"].toString(), QString("recovered"));
        QCOMPARE(stub.requests.size(), 3);
    }

    // A fresh install, no usable credentials: this is the case that started the
    // change. The endpoint's 401 text cannot be acted on by a Pengy user.
    //
    // Note the deliberate "did not": an apostrophe inside a raw string literal
    // here makes moc 6.10.2's lexer derail (it reads the rest of the file as a
    // character literal) and silently emit no class at all -- the build then
    // fails with "undefined reference to vtable for PengyTests".
    void llmRejectedCredentialsBecomePengyInstructions() {
        StubLlmServer stub;
        stub.responses << QByteArray(
            R"({"error": {"message": "You did not provide an API key. You need to provide your API key in an Authorization header using Bearer auth."}})");
        stub.statuses << 401;

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("hi")};
        p.toolConfirmation = "none";

        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        QCOMPARE(events.size(), 1);
        QCOMPARE(events[0]["type"].toString(), QString("error"));
        QCOMPARE(events[0]["kind"].toString(), QString("credentials"));
        const QString msg = events[0]["message"].toString();
        QVERIFY2(msg.contains("No API credentials are configured"), qPrintable(msg));
        QVERIFY2(msg.contains(stub.baseUrl()), qPrintable(msg));
        QVERIFY2(msg.contains("/apikey"), qPrintable(msg));
        QVERIFY2(msg.contains("/baseurl"), qPrintable(msg));
        // The endpoint's advice is replaced, not merely prefixed.
        QVERIFY2(!msg.contains("Authorization header"), qPrintable(msg));
    }

    void credentialDetectionCoversStatusAndWording() {
        // 401/403 are unambiguous.
        QVERIFY(looksLikeCredentialProblem(401, QString()));
        QVERIFY(looksLikeCredentialProblem(403, "nope"));
        // Compatible servers answer 400 with their own wording.
        QVERIFY(looksLikeCredentialProblem(400, "api key is required"));
        QVERIFY(looksLikeCredentialProblem(0, "Incorrect API key provided: sk-x"));
        QVERIFY(looksLikeCredentialProblem(200, "Unauthorized"));
        // Ordinary failures are not credential failures, or every error would
        // tell a user to configure a key they already have.
        QVERIFY(!looksLikeCredentialProblem(500, "boom"));
        QVERIFY(!looksLikeCredentialProblem(404, "model not found"));
        QVERIFY(!looksLikeCredentialProblem(0, "Connection refused"));
    }

    void credentialHelpNamesTheRealControls() {
        const QString help = credentialHelp("https://api.openai.com/v1");
        QVERIFY2(help.contains("https://api.openai.com/v1"), qPrintable(help));
        for (const QString& expected : {"/apikey", "/baseurl", "/model", "/config",
                                        "settings.json", "pengy-web", "NOT used"}) {
            QVERIFY2(help.contains(expected), qPrintable(expected + " missing from " + help));
        }
        // It must name THIS edition's config file, not a hardcoded guess.
        QVERIFY2(help.contains(pengyConfigDirPath()), qPrintable(help));
    }

    // ── CLI tests (subprocess) ───────────────────────────────────────

    void localEndpointDetection() {
        for (const QString& url : {"http://127.0.0.1:11434/v1", "http://127.0.0.1:8080/v1",
                                 "http://localhost:11434/v1", "http://0.0.0.0:11434/v1",
                                 "http://[::1]:11434/v1"}) {
            QVERIFY2(isLocalEndpoint(url), qPrintable(url));
        }
        for (const QString& url : {"https://api.openai.com/v1", "https://api.groq.com/openai/v1",
                                  "http://192.168.1.50:11434/v1", ""}) {
            QVERIFY2(!isLocalEndpoint(url), qPrintable(url));
        }
    }

    void helpTextsNameTheRealControls() {
        const QString noModel = noModelHelp("http://127.0.0.1:11434/v1");
        for (const QString& expected : {"No model is selected", "http://127.0.0.1:11434/v1",
                                        "/models", "/model ", "ollama pull", "Fetch Models"}) {
            QVERIFY2(noModel.contains(expected), qPrintable(expected + " missing from " + noModel));
        }

        const QString local = unreachableHelp("http://127.0.0.1:11434/v1", "Connection refused");
        QVERIFY2(local.contains("Nothing answered at http://127.0.0.1:11434/v1"), qPrintable(local));
        QVERIFY2(local.contains("Connection refused"), qPrintable(local));
        QVERIFY2(local.contains("ollama serve"), qPrintable(local));
        QVERIFY2(local.contains("/baseurl"), qPrintable(local));

        // A remote endpoint is not told to start Ollama.
        const QString remote = unreachableHelp("https://api.example.com/v1", "timed out");
        QVERIFY2(remote.contains("Could not reach https://api.example.com/v1"), qPrintable(remote));
        QVERIFY2(!remote.toLower().contains("ollama"), qPrintable(remote));
    }

    // The shipped default: a local endpoint and no model, because a local server
    // ships none of its own (a fresh `ollama list` is empty).  The turn must not
    // become a request that asks the endpoint what it thinks of an empty model.
    void llmNoModelIsReportedWithoutTouchingTheEndpoint() {
        StubLlmServer stub;

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "   ";
        p.messages = QJsonArray{userMsg("hi")};
        p.toolConfirmation = "none";

        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        QCOMPARE(events.size(), 1);
        QCOMPARE(events[0]["type"].toString(), QString("error"));
        QCOMPARE(events[0]["kind"].toString(), QString("config"));
        const QString msg = events[0]["message"].toString();
        QVERIFY2(msg.contains("No model is selected"), qPrintable(msg));
        QVERIFY2(msg.contains("/models"), qPrintable(msg));
        QVERIFY2(stub.requests.isEmpty(), "no request may reach the endpoint");
    }

    void llmContextOverflowAfterRealToolKeepsFullEvent() {
        StubLlmServer stub;
        stub.statuses << 200 << 400 << 200;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString file = dir.path() + "/note.txt";
        const QString text = QString("source-data-").repeated(1000);
        { QFile f(file); QVERIFY(f.open(QIODevice::WriteOnly)); f.write(text.toUtf8()); }
        stub.responses << llmCompletion("", QJsonArray{llmToolCall("tc1", "read_file", {{"path", file}})})
                       << R"({"error":{"message":"maximum context length exceeded"}})"
                       << llmCompletion("OK");
        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("read it")};
        p.toolConfirmation = "all";
        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });
        QCOMPARE(stub.requests.size(), 3);
        QStringList types;
        for (const QJsonObject& ev : events) types << ev["type"].toString();
        QCOMPARE(types, (QStringList{"assistant_tool_calls", "tool_request", "tool_result",
                                     "context_compacted", "final_response"}));
        QCOMPARE(events[2]["content"].toString(), text);
        QCOMPARE(stub.requests[1]["messages"].toArray()[2].toObject()["content"].toString(), text);
        QVERIFY(stub.requests[2]["messages"].toArray()[2].toObject()["content"].toString().size() < 4000);
        QCOMPARE(stub.requests[2]["messages"].toArray()[2].toObject()["tool_call_id"].toString(), QString("tc1"));
    }

    void llmHalogenPromptOverflowIsRecognized() {
        // peonist-ai/halogen-flash-server: the 400 over HALOGEN_CTX has type
        // invalid_request_error and code null, so only the message says the
        // prompt is over the context (halogen-flash-server issue #178).
        StubLlmServer stub;
        stub.statuses << 200 << 400 << 200;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString file = dir.path() + "/note.txt";
        const QString text = QString("source-data-").repeated(1000);
        { QFile f(file); QVERIFY(f.open(QIODevice::WriteOnly)); f.write(text.toUtf8()); }
        stub.responses << llmCompletion("", QJsonArray{llmToolCall("tc1", "read_file", {{"path", file}})})
                       << R"({"error":{"message":"the prompt does not fit: it is 578334 tokens and the context is 262144, 316190 tokens over. Shorten the prompt, or raise the context (HALOGEN_CTX, and HALOGEN_ROPE_YARN for more than the native 262144).","type":"invalid_request_error","param":null,"code":null}})"
                       << llmCompletion("OK");
        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("read it")};
        p.toolConfirmation = "all";
        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });
        QStringList types;
        for (const QJsonObject& ev : events) types << ev["type"].toString();
        QCOMPARE(types, (QStringList{"assistant_tool_calls", "tool_request", "tool_result",
                                     "context_compacted", "final_response"}));
    }

    void llmHalogenMaxTokensDoesNotFitIsNotContextOverflow() {
        // A max_tokens budget that does not fit a prompt that DOES fit is not a
        // context overflow: compacting the history would lose context for nothing.
        StubLlmServer stub;
        stub.statuses << 400;
        stub.responses << R"({"error":{"message":"max_tokens 63014 does not fit: prompt is 199896 tokens and the context is 262144, leaving room for 62248.","type":"invalid_request_error","param":null,"code":null}})";
        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("hello")};
        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });
        QCOMPARE(stub.requests.size(), 1);
        QCOMPARE(events.size(), 1);
        QCOMPARE(events[0]["type"].toString(), QString("error"));
        QVERIFY(!events[0]["message"].toString().contains("Model context limit reached"));
    }

    void llmContextOverflowCompactsOnlyProviderCopy() {
        StubLlmServer stub;
        stub.statuses << 400 << 200;
        stub.responses << R"({"error":{"code":"context_length_exceeded","message":"maximum context length exceeded"}})"
                       << llmCompletion("OK");
        const QString first(12000, QChar('a'));
        const QString latest(12000, QChar('b'));
        const QJsonObject callA = llmToolCall("a", "run_python", {{"code", "print(1)"}});
        const QJsonObject callB = llmToolCall("b", "run_python", {{"code", "print(2)"}});
        const QJsonArray history{
            userMsg("say OK"),
            QJsonObject{{"role", "assistant"}, {"content", ""}, {"tool_calls", QJsonArray{callA}}},
            QJsonObject{{"role", "tool"}, {"tool_call_id", "a"}, {"content", first}},
            QJsonObject{{"role", "assistant"}, {"content", ""}, {"tool_calls", QJsonArray{callB}}},
            QJsonObject{{"role", "tool"}, {"tool_call_id", "b"}, {"content", latest}},
        };
        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = history;
        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });
        QCOMPARE(stub.requests.size(), 2);
        QCOMPARE(events.size(), 2);
        QCOMPARE(events[0]["type"].toString(), QString("context_compacted"));
        QCOMPARE(events[0]["attempt"].toInt(), 1);
        QVERIFY(events[0]["chars_removed"].toInt() > 8000);
        QCOMPARE(events[1]["type"].toString(), QString("final_response"));
        QCOMPARE(events[1]["content"].toString(), QString("OK"));
        const QJsonArray before = stub.requests[0]["messages"].toArray();
        const QJsonArray after = stub.requests[1]["messages"].toArray();
        QCOMPARE(before[2].toObject()["content"].toString(), first);
        QVERIFY(after[2].toObject()["content"].toString().size() < 4000);
        QCOMPARE(after[4].toObject()["content"].toString(), latest);
        QCOMPARE(after[2].toObject()["tool_call_id"].toString(), QString("a"));
        QCOMPARE(after[3].toObject(), before[3].toObject());
        QCOMPARE(p.messages, history);
    }

    void llmContextOverflowWithoutToolContentDoesNotRetry() {
        StubLlmServer stub;
        stub.statuses << 400;
        stub.responses << R"({"error":{"message":"context length exceeded"}})";
        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("hello")};
        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });
        QCOMPARE(stub.requests.size(), 1);
        QCOMPARE(events.size(), 1);
        QCOMPARE(events[0]["type"].toString(), QString("error"));
        QVERIFY(events[0]["message"].toString().contains("Model context limit reached"));
    }

    void llmUnrelatedBadRequestIsNotRetried() {
        StubLlmServer stub;
        stub.statuses << 400;
        stub.responses << R"({"error":{"message":"Invalid model; images unsupported"}})";
        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("hello")};
        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });
        QCOMPARE(stub.requests.size(), 1);
        QCOMPARE(events.size(), 1);
        QCOMPARE(events[0]["type"].toString(), QString("error"));
        QVERIFY(events[0]["message"].toString().contains("Invalid model"));
    }

    // Loopback port 1: nothing listens.  With a local default this is the
    // likeliest first-run failure, so it must name the URL and point at the
    // server the user has to start, not just relay Qt's error text.
    void llmUnreachableEndpointExplainsItself() {
        LlmParams p;
        p.baseUrl = "http://127.0.0.1:1";
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("hi")};
        p.toolConfirmation = "none";

        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        QCOMPARE(events.size(), 1);
        QCOMPARE(events[0]["type"].toString(), QString("error"));
        QCOMPARE(events[0]["kind"].toString(), QString("error"));
        const QString msg = events[0]["message"].toString();
        QVERIFY2(msg.contains("Nothing answered at http://127.0.0.1:1"), qPrintable(msg));
        QVERIFY2(msg.contains("ollama serve"), qPrintable(msg));
    }

    // A provider that answers "I ran out of time" -- 408, or 504 from a proxy --
    // is a busy endpoint, not a broken request, so the turn re-sends the request.
    // The budget is deliberately small (3, not the 5 used for 429/529): this
    // request is non-streaming, so the configured timeout is total wall clock per
    // attempt and a long chain is a long freeze.
    void llmProviderTimeoutIsRetried() {        for (int status : {408, 504}) {
            StubLlmServer stub;
            stub.statuses << status << 200;
            stub.responses << QByteArray(
                R"({"error":{"message":"Request timed out","type":"timeout"}})")
                           << llmCompletion("recovered");

            LlmParams p;
            p.baseUrl = stub.baseUrl();
            p.model = "stub-model";
            p.messages = QJsonArray{userMsg("go")};
            p.toolConfirmation = "all";
            QList<QJsonObject> events;
            LlmClient().run(p,
                [&](const QJsonObject& ev) { events.append(ev); },
                []() { return std::make_pair(true, false); },
                []() { return false; },
                [](const QJsonArray&) { return QStringList(); });

            QCOMPARE(stub.requests.size(), 2);
            int notices = 0;
            for (const QJsonObject& ev : qAsConst(events)) {
                if (ev["type"].toString() != QLatin1String("retrying")) continue;
                QCOMPARE(ev["reason"].toString(), QString("timeout"));
                QCOMPARE(ev["status_code"].toInt(), status);
                QCOMPARE(ev["max_attempts"].toInt(), 3);
                ++notices;
            }
            QCOMPARE(notices, 1);
            QCOMPARE(events.last()["type"].toString(), QString("final_response"));
            QVERIFY2(events.last()["content"].toString().contains("recovered"),
                     qPrintable(QJsonDocument(events.last()).toJson()));
        }
    }

    // Our own transfer deadline firing (the configured llm_timeout, no HTTP
    // status at all) is the same failure and gets the same treatment.
    void llmClientSideTimeoutIsRetried() {
        StubLlmServer stub;
        stub.silent = true;   // accept the request, never answer

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("hi")};
        p.toolConfirmation = "none";
        p.llmTimeout = 1;
        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        int notices = 0;
        for (const QJsonObject& ev : qAsConst(events)) {
            if (ev["type"].toString() == QLatin1String("retrying")
                && ev["reason"].toString() == QLatin1String("timeout")) {
                // A transport deadline has no HTTP status to report.
                QCOMPARE(ev["status_code"].toInt(), 0);
                ++notices;
            }
        }
        QCOMPARE(notices, 3);
        // The give-up text is Pengy's existing unreachable/timeout help.
        QCOMPARE(events.last()["type"].toString(), QString("error"));
        QVERIFY2(events.last()["message"].toString().contains("Nothing answered"),
                 qPrintable(events.last()["message"].toString()));
    }

    void llmTimeoutBudgetIsFinite() {
        StubLlmServer stub;
        for (int i = 0; i < 8; ++i) stub.statuses << 408;

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("go")};
        p.toolConfirmation = "none";
        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        int notices = 0;
        for (const QJsonObject& ev : qAsConst(events))
            if (ev["type"].toString() == QLatin1String("retrying")
                && ev["reason"].toString() == QLatin1String("timeout")) ++notices;
        QCOMPARE(notices, 3);
        // 1 request + the budget, and no silent extra attempt.
        QCOMPARE(stub.requests.size(), 4);
        QCOMPARE(events.last()["type"].toString(), QString("error"));
    }

    // Negative controls: "the endpoint is not there" and "the request was wrong"
    // must keep failing fast, and 429/529 must keep their own budget and label.
    void llmTimeoutRetriesDoNotSwallowOtherFailures() {
        struct Case { int status; const char* body; };
        const Case cases[] = {
            {400, R"({"error":{"message":"Invalid request"}})"},
            {401, R"({"error":{"message":"Incorrect API key provided"}})"},
        };
        for (const Case& c : cases) {
            StubLlmServer stub;
            stub.statuses << c.status << 200 << 200 << 200 << 200;
            stub.responses << QByteArray(c.body);
            LlmParams p;
            p.baseUrl = stub.baseUrl();
            p.model = "stub-model";
            p.messages = QJsonArray{userMsg("go")};
            p.toolConfirmation = "none";
            QList<QJsonObject> events;
            LlmClient().run(p,
                [&](const QJsonObject& ev) { events.append(ev); },
                []() { return std::make_pair(true, false); },
                []() { return false; },
                [](const QJsonArray&) { return QStringList(); });

            for (const QJsonObject& ev : qAsConst(events))
                QVERIFY(ev["reason"].toString() != QLatin1String("timeout"));
            QCOMPARE(stub.requests.size(), 1);
        }

        // 429 keeps its 5-attempt budget and no timeout reason.
        StubLlmServer stub;
        for (int i = 0; i < 8; ++i) stub.statuses << 429;
        stub.responses << QByteArray(R"({"error":{"message":"Too Many Requests"}})");
        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("go")};
        p.toolConfirmation = "none";
        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        int overloaded = 0;
        for (const QJsonObject& ev : qAsConst(events)) {
            if (ev["type"].toString() != QLatin1String("retrying")) continue;
            QVERIFY(ev["reason"].toString() != QLatin1String("timeout"));
            QCOMPARE(ev["max_attempts"].toInt(), 5);
            ++overloaded;
        }
        QCOMPARE(overloaded, 5);
    }

    // 502/503 mean "the proxy or upstream is not available right now" -- a
    // restart, a rolling deploy, a worker crash.  A ten-second blip used to kill
    // a multi-hour task; now the turn rides it out.
    void llmServerErrorIsRetried() {
        for (int status : {502, 503}) {
            StubLlmServer stub;
            stub.statuses << status << 200;
            stub.responses << QByteArray(R"({"error":{"message":"Bad gateway"}})")
                           << llmCompletion("recovered");

            LlmParams p;
            p.baseUrl = stub.baseUrl();
            p.model = "stub-model";
            p.messages = QJsonArray{userMsg("go")};
            p.toolConfirmation = "all";
            QList<QJsonObject> events;
            LlmClient().run(p,
                [&](const QJsonObject& ev) { events.append(ev); },
                []() { return std::make_pair(true, false); },
                []() { return false; },
                [](const QJsonArray&) { return QStringList(); });

            QCOMPARE(stub.requests.size(), 2);
            int notices = 0;
            for (const QJsonObject& ev : qAsConst(events)) {
                if (ev["type"].toString() != QLatin1String("retrying")) continue;
                QCOMPARE(ev["reason"].toString(), QString("server"));
                QCOMPARE(ev["status_code"].toInt(), status);
                QCOMPARE(ev["max_attempts"].toInt(), 3);
                ++notices;
            }
            QCOMPARE(notices, 1);
            QCOMPARE(events.last()["type"].toString(), QString("final_response"));
            QVERIFY2(events.last()["content"].toString().contains("recovered"),
                     qPrintable(QJsonDocument(events.last()).toJson()));
        }
    }

    // A 500 is often the request's own fault, so it buys one retry, not a chain.
    void llmInternalErrorGetsOneRetryOnly() {
        StubLlmServer stub;
        for (int i = 0; i < 8; ++i) stub.statuses << 500;
        stub.responses << QByteArray(R"({"error":{"message":"Internal server error"}})");

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("go")};
        p.toolConfirmation = "none";
        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        int notices = 0;
        for (const QJsonObject& ev : qAsConst(events)) {
            if (ev["type"].toString() != QLatin1String("retrying")) continue;
            QCOMPARE(ev["reason"].toString(), QString("server"));
            QCOMPARE(ev["max_attempts"].toInt(), 1);
            ++notices;
        }
        QCOMPARE(notices, 1);
        QCOMPARE(stub.requests.size(), 2);
        QCOMPARE(events.last()["type"].toString(), QString("error"));
    }

    // A connection failure *after* this endpoint answered is a dropped route --
    // a restart, an OOM kill, a sleep/wake, a VM's address changing -- not a bad
    // URL.  These failures are instant, so the retries cost seconds.
    void llmMidSessionRefusalIsRetried() {
        StubLlmServer stub;
        stub.responses << llmCompletion("first answer");
        const QString base = stub.baseUrl();

        LlmParams p;
        p.baseUrl = base;
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("hi")};
        p.toolConfirmation = "none";
        auto run = [&](void) {
            QList<QJsonObject> evs;
            LlmClient().run(p,
                [&](const QJsonObject& ev) { evs.append(ev); },
                []() { return std::make_pair(true, false); },
                []() { return false; },
                [](const QJsonArray&) { return QStringList(); });
            return evs;
        };

        // First contact succeeds: the endpoint is real, and that is remembered.
        const QList<QJsonObject> first = run();
        QCOMPARE(first.last()["type"].toString(), QString("final_response"));

        stub.stop();   // the endpoint goes away
        const QList<QJsonObject> events = run();

        int notices = 0;
        for (const QJsonObject& ev : qAsConst(events)) {
            if (ev["type"].toString() != QLatin1String("retrying")) continue;
            QCOMPARE(ev["reason"].toString(), QString("unreachable"));
            QCOMPARE(ev["status_code"].toInt(), 0);
            ++notices;
        }
        QCOMPARE(notices, 3);
        QCOMPARE(events.last()["type"].toString(), QString("error"));
        QVERIFY2(events.last()["message"].toString().contains("Nothing answered"),
                 qPrintable(events.last()["message"].toString()));
    }

    // A 200 that carries no choices is the shape a proxy answers when it loses
    // its upstream mid-generation.  Python used to raise IndexError here; C++
    // said "No choices in API response" with no retry.  Now: one retry, then a
    // message that says what happened and what to check.
    void llmNoChoicesIsRetriedThenReported() {
        for (const char* payload : {R"({"choices":[],"usage":null})",
                                    R"({"id":"cmpl-stub","object":"chat.completions"})"}) {
            StubLlmServer stub;
            for (int i = 0; i < 4; ++i) { stub.statuses << 200; stub.responses << QByteArray(payload); }

            LlmParams p;
            p.baseUrl = stub.baseUrl();
            p.model = "stub-model";
            p.messages = QJsonArray{userMsg("go")};
            p.toolConfirmation = "none";
            QList<QJsonObject> events;
            LlmClient().run(p,
                [&](const QJsonObject& ev) { events.append(ev); },
                []() { return std::make_pair(true, false); },
                []() { return false; },
                [](const QJsonArray&) { return QStringList(); });

            int notices = 0;
            for (const QJsonObject& ev : qAsConst(events)) {
                if (ev["type"].toString() != QLatin1String("retrying")) continue;
                QCOMPARE(ev["reason"].toString(), QString("empty"));
                QCOMPARE(ev["max_attempts"].toInt(), 1);
                ++notices;
            }
            QCOMPARE(notices, 1);
            QCOMPARE(stub.requests.size(), 2);
            QCOMPARE(events.last()["type"].toString(), QString("error"));
            QCOMPARE(events.last()["kind"].toString(), QString("empty"));
            const QString msg = events.last()["message"].toString();
            QVERIFY2(msg.contains("no choices"), qPrintable(msg));
            QVERIFY2(!msg.contains("index out of range"), qPrintable(msg));
        }
    }

    // An empty answer is not an answer.  It used to end the turn as a completed
    // reply, so the chat stored a blank assistant message that the next turn
    // reads back as something the model said.
    void llmEmptyReplyIsReportedNotDelivered() {
        StubLlmServer stub;
        stub.statuses << 200;
        stub.responses << QByteArray(R"({"choices":[{"index":0,"message":{"role":"assistant","content":null},"finish_reason":"stop"}],"usage":null})");

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("go")};
        p.toolConfirmation = "none";
        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        for (const QJsonObject& ev : qAsConst(events))
            QVERIFY(ev["type"].toString() != QLatin1String("final_response"));
        QCOMPARE(events.last()["kind"].toString(), QString("empty"));
        QVERIFY2(events.last()["message"].toString().contains("empty reply"),
                 qPrintable(events.last()["message"].toString()));
        // An empty answer is the endpoint's shape, not a blip: no full-cost chain.
        QCOMPARE(stub.requests.size(), 1);
    }

    // The field signature (BotTalk ff4f1c1f): a reasoning model whose whole
    // output allowance goes to reasoning tokens answers with empty content.
    void llmEmptyReplyWithReasoningNamesTheBudget() {
        StubLlmServer stub;
        stub.statuses << 200;
        stub.responses << QByteArray(R"({"choices":[{"index":0,"message":{"role":"assistant","content":"","reasoning_content":"thinking thinking thinking"},"finish_reason":"stop"}],"usage":{"prompt_tokens":40,"completion_tokens":1500,"total_tokens":1540}})");

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("go")};
        p.toolConfirmation = "none";
        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        const QString msg = events.last()["message"].toString();
        QCOMPARE(events.last()["kind"].toString(), QString("empty"));
        QVERIFY2(msg.contains("reasoning"), qPrintable(msg));
        QVERIFY2(msg.contains("output allowance"), qPrintable(msg));
        QVERIFY2(msg.contains("1500"), qPrintable(msg));
    }

    // ── Streaming transport (same contract as Python and Rust) ──────

    void llmStreamTextEndToEnd() {
        StreamStubServer stub;
        StreamStubServer::Plan plan;
        plan.frames = sseTextFrames(QStringLiteral("Hello streaming world, nice to meet you."));
        stub.script << plan;

        const QList<QJsonObject> events = runStreamTurn(stub.baseUrl(), true);
        for (const QJsonObject& ev : events)
            QVERIFY2(ev["type"].toString() != "error", qPrintable(QJsonDocument(ev).toJson()));
        const QString text = QStringLiteral("Hello streaming world, nice to meet you.");
        QCOMPARE(joinedDelta(events), text);
        QCOMPARE(events.last()["type"].toString(), QString("final_response"));
        QCOMPARE(events.last()["content"].toString(), text);
        QCOMPARE(events.last()["usage"].toObject()["prompt_tokens"].toInt(), 5);
        QCOMPARE(events.last()["usage"].toObject()["total_tokens"].toInt(), 25);
        QCOMPARE(stub.requests.size(), 1);
        QCOMPARE(stub.requests[0]["stream"].toBool(), true);
        QCOMPARE(stub.requests[0]["stream_options"].toObject()["include_usage"].toBool(), true);
    }

    void llmStreamDeltasAreCoalesced() {
        StreamStubServer stub;
        StreamStubServer::Plan plan;
        const QString text = QStringLiteral("abcdef").repeated(60);
        plan.frames = sseTextFrames(text);
        stub.script << plan;

        const QList<QJsonObject> events = runStreamTurn(stub.baseUrl(), true);
        for (const QJsonObject& ev : events)
            QVERIFY2(ev["type"].toString() != "error", qPrintable(QJsonDocument(ev).toJson()));
        QStringList pieces;
        for (const QJsonObject& ev : events)
            if (ev["type"].toString() == "delta") pieces << ev["text"].toString();
        QCOMPARE(pieces.join(QString()), text);
        QVERIFY2(pieces.size() < 60, qPrintable(QString("expected coalescing, got %1 deltas").arg(pieces.size())));
        for (int i = 0; i + 1 < pieces.size(); ++i)
            QVERIFY2(pieces[i].size() <= 64 + 6,
                     qPrintable(QString("coalesced delta too large: %1").arg(pieces[i].size())));
    }

    void llmStreamToolCallFragmentsAssemble() {
        StreamStubServer stub;
        StreamStubServer::Plan callPlan;
        callPlan.frames = sseToolCallFrames(
            QStringLiteral("read_file"),
            QStringList{QStringLiteral("{\"path\": \"mi"), QStringLiteral("ssing.txt\"}")},
            QStringLiteral("Checking the file. "));
        StreamStubServer::Plan donePlan;
        donePlan.frames = sseTextFrames(QStringLiteral("Done."));
        stub.script << callPlan << donePlan;

        const QList<QJsonObject> events = runStreamTurn(stub.baseUrl(), true, 30, false,
                                                        QStringLiteral("all"));
        for (const QJsonObject& ev : events)
            QVERIFY2(ev["type"].toString() != "error", qPrintable(QJsonDocument(ev).toJson()));
        QCOMPARE(events.last()["content"].toString(), QString("Done."));
        QJsonObject callMsg;
        QJsonObject toolRequest;
        for (const QJsonObject& ev : events) {
            if (ev["type"].toString() == "assistant_tool_calls") callMsg = ev["message"].toObject();
            if (ev["type"].toString() == "tool_request") toolRequest = ev;
        }
        const QJsonArray tcs = callMsg["tool_calls"].toArray();
        QCOMPARE(tcs.size(), 1);
        const QJsonObject tc = tcs.first().toObject();
        QCOMPARE(tc["id"].toString(), QString("call_1"));
        QCOMPARE(tc["function"].toObject()["name"].toString(), QString("read_file"));
        const QJsonObject args = QJsonDocument::fromJson(
            tc["function"].toObject()["arguments"].toString().toUtf8()).object();
        QCOMPARE(args["path"].toString(), QString("missing.txt"));
        QCOMPARE(toolRequest["args"].toObject()["path"].toString(), QString("missing.txt"));
        QVERIFY(joinedDelta(events).startsWith("Checking the file. "));
        QCOMPARE(stub.requests.size(), 2);
    }

    void llmMidStreamDropResetsAndRetriesOnce() {
        StreamStubServer stub;
        const QString partial = QStringLiteral("This first attempt will be thrown away. ").repeated(3);
        StreamStubServer::Plan drop;
        drop.frames = ssePartialFrames(partial);
        drop.dropAfter = true;
        StreamStubServer::Plan retry;
        retry.frames = sseTextFrames(QStringLiteral("The retry answer."));
        stub.script << drop << retry;

        const QList<QJsonObject> events = runStreamTurn(stub.baseUrl(), true);
        for (const QJsonObject& ev : events)
            QVERIFY2(ev["type"].toString() != "error", qPrintable(QJsonDocument(ev).toJson()));
        QCOMPARE(countType(events, "stream_reset"), 1);
        int resetAt = -1;
        for (int i = 0; i < events.size(); ++i)
            if (events[i]["type"].toString() == "stream_reset") { resetAt = i; break; }
        QString shown;
        for (int i = 0; i < resetAt; ++i)
            if (events[i]["type"].toString() == "delta") shown += events[i]["text"].toString();
        QVERIFY2(partial.startsWith(shown), qPrintable(shown));
        QVERIFY2(shown.size() >= 64, qPrintable(QString::number(shown.size())));
        QCOMPARE(events.last()["content"].toString(), QString("The retry answer."));
        QString after;
        for (int i = resetAt; i < events.size(); ++i)
            if (events[i]["type"].toString() == "delta") after += events[i]["text"].toString();
        QCOMPARE(after, QString("The retry answer."));
        QCOMPARE(stub.requests.size(), 2);
    }

    void llmSecondMidStreamDropReportsInterrupted() {
        StreamStubServer stub;
        const QString partial = QStringLiteral("partial answer that will vanish. ").repeated(3);
        for (int i = 0; i < 2; ++i) {
            StreamStubServer::Plan drop;
            drop.frames = ssePartialFrames(partial);
            drop.dropAfter = true;
            stub.script << drop;
        }
        const QList<QJsonObject> events = runStreamTurn(stub.baseUrl(), true);
        QCOMPARE(events.last()["type"].toString(), QString("error"));
        QCOMPARE(events.last()["kind"].toString(), QString("stream_interrupted"));
        QCOMPARE(countType(events, "final_response"), 0);
        QCOMPARE(countType(events, "stream_reset"), 1);
        QVERIFY(joinedDelta(events).contains("partial answer"));
    }

    void llmPreDeltaStreamDropIsAnInvisibleRetry() {
        StreamStubServer stub;
        StreamStubServer::Plan drop;
        drop.dropAfter = true;   // 200 headers, then gone: no chunks
        StreamStubServer::Plan retry;
        retry.frames = sseTextFrames(QStringLiteral("Recovered after an invisible retry."));
        stub.script << drop << retry;

        const QList<QJsonObject> events = runStreamTurn(stub.baseUrl(), true);
        for (const QJsonObject& ev : events)
            QVERIFY2(ev["type"].toString() != "error", qPrintable(QJsonDocument(ev).toJson()));
        QCOMPARE(countType(events, "stream_reset"), 0);
        QCOMPARE(events.last()["type"].toString(), QString("final_response"));
        QCOMPARE(events.last()["content"].toString(),
                 QString("Recovered after an invisible retry."));
        QVERIFY2(countType(events, "retrying") >= 1, qPrintable(QString::number(countType(events, "retrying"))));
        QCOMPARE(stub.requests.size(), 2);
    }

    void llmStreamOptionsRejectedIsRetriedWithout() {
        StreamStubServer stub;
        StreamStubServer::Plan reject;
        reject.kind = StreamStubServer::Plan::RejectIfStreamOptions;
        StreamStubServer::Plan plan;
        plan.frames = sseTextFrames(QStringLiteral("Still streams."));
        stub.script << reject << plan;

        const QList<QJsonObject> events = runStreamTurn(stub.baseUrl(), true);
        for (const QJsonObject& ev : events)
            QVERIFY2(ev["type"].toString() != "error", qPrintable(QJsonDocument(ev).toJson()));
        QCOMPARE(events.last()["content"].toString(), QString("Still streams."));
        QCOMPARE(stub.requests.size(), 2);
        QCOMPARE(stub.requests[0]["stream_options"].toObject()["include_usage"].toBool(), true);
        QVERIFY(!stub.requests[1].contains("stream_options"));
        QCOMPARE(stub.requests[1]["stream"].toBool(), true);
    }

    void llmReasoningStreamsAsReasoningDelta() {
        StreamStubServer stub;
        StreamStubServer::Plan plan;
        plan.frames = sseTextFrames(QStringLiteral("Answer."), 6,
                                    QJsonValue(QStringLiteral("stop")),
                                    QStringLiteral("thinking out loud "));
        stub.script << plan;

        const QList<QJsonObject> events = runStreamTurn(stub.baseUrl(), true, 30, true);
        for (const QJsonObject& ev : events)
            QVERIFY2(ev["type"].toString() != "error", qPrintable(QJsonDocument(ev).toJson()));
        QCOMPARE(joinedDelta(events), QString("Answer."));
        QCOMPARE(joinedDelta(events, "reasoning_delta"), QString("thinking out loud "));
        QCOMPARE(events.last()["message"].toObject()["reasoning_content"].toString(),
                 QString("thinking out loud "));
    }

    void llmBatchModeUnchanged() {
        StreamStubServer stub;
        StreamStubServer::Plan plan;
        plan.kind = StreamStubServer::Plan::Json;
        QJsonObject message{{"role", "assistant"}, {"content", "Batch answer."}};
        QJsonObject choice{{"index", 0}, {"finish_reason", "stop"}, {"message", message}};
        QJsonObject usage{{"prompt_tokens", 5}, {"completion_tokens", 20}, {"total_tokens", 25}};
        QJsonObject body{
            {"id", "chatcmpl-1"}, {"object", "chat.completion"}, {"created", 1700000000},
            {"model", "fake-model"}, {"choices", QJsonArray{choice}}, {"usage", usage}};
        plan.body = QJsonDocument(body).toJson(QJsonDocument::Compact);
        stub.script << plan;

        const QList<QJsonObject> events = runStreamTurn(stub.baseUrl(), false);
        QCOMPARE(events.last()["content"].toString(), QString("Batch answer."));
        QCOMPARE(countType(events, "delta"), 0);
        QCOMPARE(countType(events, "stream_reset"), 0);
        QVERIFY(!stub.requests[0].value("stream").toBool());
        QVERIFY(!stub.requests[0].contains("stream_options"));
    }

    void llmCancelMidStreamEndsTheTurn() {
        StreamStubServer stub;
        StreamStubServer::Plan plan;
        // Frames arrive slowly enough that Stop is seen after the first delta:
        // the turn must end quietly -- no stream_reset, no stream_interrupted.
        const auto slow = sseTextFrames(QStringLiteral("A long answer ").repeated(20));
        for (const auto& f : slow) plan.frames.append({40, f.data});
        stub.script << plan;

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "fake-model";
        p.messages = QJsonArray{userMsg("hi")};
        p.toolConfirmation = "none";
        p.stream = true;

        bool cancel = false;
        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) {
                if (ev["type"].toString() == "delta") cancel = true;
                events.append(ev);
            },
            []() { return std::make_pair(true, false); },
            [&]() { return cancel; },
            [](const QJsonArray&) { return QStringList(); });

        QVERIFY(countType(events, "delta") >= 1);
        QCOMPARE(countType(events, "stream_reset"), 0);
        for (const QJsonObject& ev : events)
            QVERIFY(ev["kind"].toString() != "stream_interrupted");
    }

    void llmStreamTimeoutIsAGapNotATotal() {
        // Total stream time (~2 s) exceeds llmTimeout (1 s) while every gap is
        // well under it: llmTimeout bounds the silence between chunks, never
        // the total (Pengy spec, "Request shape").
        StreamStubServer stub;
        StreamStubServer::Plan plan;
        const QStringList parts = {"slow ", "steady ", "stream ", "still ", "here."};
        for (const QString& part : parts)
            plan.frames.append({400, sseFrame(QJsonObject{{"content", part}})});
        plan.frames.append({0, sseFrame(QJsonObject(), QJsonValue(QStringLiteral("stop")))});
        plan.frames.append({0, sseUsageFrame()});
        stub.script << plan;

        const QList<QJsonObject> events = runStreamTurn(stub.baseUrl(), true, 1);
        for (const QJsonObject& ev : events)
            QVERIFY2(ev["type"].toString() != "error", qPrintable(QJsonDocument(ev).toJson()));
        QCOMPARE(countType(events, "stream_reset"), 0);
        QCOMPARE(countType(events, "retrying"), 0);
        QCOMPARE(events.last()["content"].toString(),
                 QString("slow steady stream still here."));
        QCOMPARE(stub.requests.size(), 1);
    }

    void llmStreamGapLongerThanTimeoutIsTheDropPath() {
        // After a delta has been shown, a silence longer than llmTimeout is the
        // mid-reply drop path: stream_reset, one retry, then the retry's answer.
        StreamStubServer stub;
        StreamStubServer::Plan first;
        first.frames = ssePartialFrames(QStringLiteral(
            "partial text that reaches the flush threshold, which needs more than sixty-four characters. "));
        first.frames.append({1500, sseFrame(QJsonObject{{"content", "too late"}})});
        StreamStubServer::Plan retry;
        retry.frames = sseTextFrames(QStringLiteral("Retry after the gap."));
        stub.script << first << retry;

        const QList<QJsonObject> events = runStreamTurn(stub.baseUrl(), true, 1);
        for (const QJsonObject& ev : events)
            QVERIFY2(ev["type"].toString() != "error", qPrintable(QJsonDocument(ev).toJson()));
        QCOMPARE(countType(events, "stream_reset"), 1);
        QCOMPARE(events.last()["content"].toString(), QString("Retry after the gap."));
        QCOMPARE(stub.requests.size(), 2);
    }

    // Negative controls: content:"" with tool calls is a normal round, and a
    // length-truncated empty answer stays on the generation-limit path.
    void llmEmptyAnswerWithToolCallsIsStillNormal() {
        StubLlmServer stub;
        stub.statuses << 200 << 200;
        stub.responses << llmCompletion("", QJsonArray{llmToolCall("tc1", "read_file",
                                     QJsonObject{{"path", "/does/not/exist.txt"}})})
                       << llmCompletion("after the tool");

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("go")};
        p.toolConfirmation = "safe";
        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        QVERIFY2(events.last()["content"].toString().contains("after the tool"),
                 qPrintable(QJsonDocument(events.last()).toJson()));
    }

    void llmTruncatedEmptyAnswerKeepsTheGenerationLimitPath() {
        StubLlmServer stub;
        for (int i = 0; i < 4; ++i) {
            stub.statuses << 200;
            QJsonObject message{{"role", "assistant"}, {"content", ""}};
            stub.responses << QJsonDocument(QJsonObject{
                {"choices", QJsonArray{QJsonObject{
                    {"index", 0}, {"message", message}, {"finish_reason", "length"}}}},
                {"usage", QJsonObject{{"prompt_tokens", 10}, {"completion_tokens", 48},
                                      {"total_tokens", 58}}},
            }).toJson(QJsonDocument::Compact);
        }

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("go")};
        p.toolConfirmation = "none";
        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        QCOMPARE(events.last()["kind"].toString(), QString("truncated"));
        QVERIFY2(events.last()["message"].toString().contains("finish_reason=length"),
                 qPrintable(events.last()["message"].toString()));
    }

    // A headless run (cron, script, CI) has nobody to confirm a tool.  "Declined
    // by user" reads as a refusal and stopped unattended runs cold; the model
    // must be told the truth instead.
    void llmHeadlessDeclineTellsTheModel() {
        auto decline = []() { return std::make_pair(false, false); };
        auto runWith = [&](bool noUserAvailable) {
            StubLlmServer stub;
            stub.statuses << 200 << 200;
            stub.responses << llmCompletion("", QJsonArray{llmToolCall("tc1", "run_bash",
                                         QJsonObject{{"command", "echo hi"}})})
                           << llmCompletion("carried on");
            LlmParams p;
            p.baseUrl = stub.baseUrl();
            p.model = "stub-model";
            p.messages = QJsonArray{userMsg("go")};
            p.toolConfirmation = "none";
            p.noUserAvailable = noUserAvailable;
            QList<QJsonObject> events;
            LlmClient().run(p,
                [&](const QJsonObject& ev) { events.append(ev); },
                decline, []() { return false; },
                [](const QJsonArray&) { return QStringList(); });
            return events;
        };

        const QList<QJsonObject> headless = runWith(true);
        QString toolResult;
        for (const QJsonObject& ev : qAsConst(headless))
            if (ev["type"].toString() == QLatin1String("tool_result"))
                toolResult = ev["content"].toString();
        QVERIFY2(toolResult.contains("No user is available"), qPrintable(toolResult));
        QVERIFY2(!toolResult.contains("declined by user"), qPrintable(toolResult));

        // Negative control: a real user decline keeps its wording.
        const QList<QJsonObject> declined = runWith(false);
        QString declinedResult;
        for (const QJsonObject& ev : qAsConst(declined))
            if (ev["type"].toString() == QLatin1String("tool_result"))
                declinedResult = ev["content"].toString();
        QVERIFY2(declinedResult.contains("declined by user"), qPrintable(declinedResult));
    }

    // Retrying must never change what the user is told about the failure: the
    // chain started with the provider's own 500, and the retry hitting a closed
    // port must not replace that diagnosis with a transport message.
    void llmRetryFailureKeepsTheOriginalError() {
        StubLlmServer stub;
        stub.statuses << 500;
        stub.responses << QByteArray(R"({"error":{"message":"boom"}})");
        stub.stopAfterFirst = true;   // the retry cannot get through

        LlmParams p;
        p.baseUrl = stub.baseUrl();
        p.model = "stub-model";
        p.messages = QJsonArray{userMsg("hi")};
        p.toolConfirmation = "none";
        QList<QJsonObject> events;
        LlmClient().run(p,
            [&](const QJsonObject& ev) { events.append(ev); },
            []() { return std::make_pair(true, false); },
            []() { return false; },
            [](const QJsonArray&) { return QStringList(); });

        const QString msg = events.last()["message"].toString();
        QVERIFY2(msg.contains("boom"), qPrintable(msg));
        QVERIFY2(!msg.contains("Nothing answered"), qPrintable(msg));
    }

    // Mid-turn persistence is best effort: chatSave reports a failed write
    // instead of throwing, so a full disk cannot end a finished turn.
    void chatSaveReportsFailureOnUnwritableDir() {
        const QJsonObject chat = chatCreate("Unwritable");
        QVERIFY(chatSave(chat));   // baseline: the directory is writable

        const QString chats = pengyConfigDirPath() + "/chats";
        // Read-only directory: the atomic write cannot create its temp file.
        // Restore permissions before asserting so teardown can clean up.
        QVERIFY(QFile::setPermissions(chats, QFile::ReadOwner | QFile::ExeOwner));
        const bool saved = chatSave(QJsonObject{{"id", chat["id"]},
                                                {"title", "T"},
                                                {"messages", QJsonArray{userMsg("x")}}});
        QVERIFY(QFile::setPermissions(chats,
            QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QVERIFY2(!saved, "an unwritable chat directory must report failure, not throw");
        chatDelete(chat["id"].toString());
    }

    // The desktop GUI has no per-call timeout argument: MainWindow passes
    // config.llmTimeout into ChatWorker::start, which is the only path the
    // setting has.  This pins the regression that ChatWorker used to build
    // LlmParams *without* the llmTimeout field, silently falling back to the
    // struct default 300 and ignoring the setting the Settings dialog still
    // wrote.  A one-second timeout against a stub that never answers must abort
    // long before the 300s default would.
    void chatWorkerHonoursConfiguredLlmTimeout() {
        StubLlmServer stub;
        stub.silent = true;   // accept the request, never respond

        ChatWorker worker;
        QStringList events;
        QObject::connect(&worker, &ChatWorker::eventReceived,
                         [&events](const QString& json) { events << json; });
        QElapsedTimer timer;
        timer.start();
        worker.start(stub.baseUrl(), "", "stub-model", QJsonArray{userMsg("hi")},
                     "none", "", false, /*llmTimeout=*/1);
        QVERIFY(worker.wait(60000));
        const qint64 elapsedMs = timer.elapsed();

        // Since timeout auto-retry landed, the turn spends its retry budget
        // before reporting the timeout.  What this pins is unchanged: every
        // attempt dies on the *configured* 1s deadline, so the chain stays
        // bounded -- the old hardcoded 300s default would sit through the whole
        // thing and hang the turn instead.
        QVERIFY2(elapsedMs < 30000,
                 qPrintable(QString("a 1s llm_timeout must bound the retry chain; "
                                    "waited %1ms").arg(elapsedMs)));

        int timeoutNotices = 0;
        for (const QString& json : qAsConst(events)) {
            const QJsonObject ev = QJsonDocument::fromJson(json.toUtf8()).object();
            if (ev["type"].toString() == QLatin1String("retrying")
                && ev["reason"].toString() == QLatin1String("timeout"))
                ++timeoutNotices;
        }
        QCOMPARE(timeoutNotices, 3);
    }

    // A fresh install with the shipped defaults: local endpoint, no key, no model.
    // The CLI must say how to choose one rather than sending an empty model name.
    void cliFreshInstallAsksForAModel() {
        if (!QFile::exists(cliBin()))
            QSKIP("pengy-cli not built yet");

        const Config original = configLoad();
        Config cfg = original;
        cfg.baseUrl = "http://127.0.0.1:11434/v1";
        cfg.apiKey  = "";
        cfg.model   = "";   // the shipped default
        QVERIFY(configSave(cfg));

        QString errOut;
        const QString out = runCli({"hello there"}, 10000, &errOut);
        QVERIFY(configSave(original));   // before asserting, so nothing leaks

        QVERIFY2(errOut.contains("No model is selected"), qPrintable(errOut));
        QVERIFY2(errOut.contains("/models"), qPrintable(errOut));
        QVERIFY2(errOut.contains("ollama pull"), qPrintable(errOut));
        QVERIFY2(!errOut.contains("api.openai.com"), qPrintable(errOut));
        QVERIFY2(!out.contains("No model is selected"), qPrintable(out));
    }

    // A failed turn must be reported on stderr and must not be stored as a
    // message. The LLM-level contract is pinned above; this proves the CLI end
    // of it. base_url is pointed at a closed port instead of a StubLlmServer
    // because QProcess::waitForFinished() does not reliably pump an in-process
    // stub's event loop (see CLAUDE.md) -- a transport failure needs no server.
    // SIGTERM / SIGINT / SIGHUP during a one-shot run.  pengy-cli is mostly run
    // by other programs as a subagent, and a parent that gives up on it sends
    // one of these.  Each must kill the running tool's process group (its own
    // session, so the signal never reaches it), repair and save the chat, keep
    // --output json stdout a valid document, and die by that same signal,
    // promptly -- never exit 0.  The Python and Rust editions carry the same
    // cases (tests/test_cli_signals.py, cli/tests/signals.rs).  "Promptly" is
    // under 3s: the CLI takes tens of milliseconds, but the bound must hold on
    // a loaded machine, and waiting for the model or the 60s tool still blows it.
    void cliSignalCleansUpAndDiesBySignal_data() {
        QTest::addColumn<int>("sig");
        QTest::addColumn<bool>("inTool");
#ifdef Q_OS_UNIX
        QTest::newRow("SIGTERM mid-tool")    << int(SIGTERM) << true;
        QTest::newRow("SIGINT mid-tool")     << int(SIGINT)  << true;
        QTest::newRow("SIGHUP mid-tool")     << int(SIGHUP)  << true;
        QTest::newRow("SIGTERM mid-request") << int(SIGTERM) << false;
#endif
    }

    void cliSignalCleansUpAndDiesBySignal() {
#ifndef Q_OS_UNIX
        QSKIP("POSIX signals");
#else
        if (!QFile::exists(cliBin()))
            QSKIP("pengy-cli not built yet");
        QFETCH(int, sig);
        QFETCH(bool, inTool);

        QTemporaryDir work;
        const QString pidFile = work.path() + "/tool.pid";
        ThreadedStub stub(inTool
            ? llmCompletion("", QJsonArray{llmToolCall("call_1", "run_bash", QJsonObject{
                  {"command", QString("echo $$ > '%1'; exec sleep 60").arg(pidFile)}})})
            : QByteArray());

        const Config original = configLoad();
        Config cfg = original;
        cfg.baseUrl = stub.baseUrl();
        cfg.apiKey  = "test";
        cfg.model   = "stub-model";
        cfg.toolConfirmation = "all";
        QVERIFY(configSave(cfg));

        QProcess proc;
        proc.setProgram(cliBin());
        proc.setArguments({"--output", "json", "run it"});
        proc.setProcessEnvironment(QProcessEnvironment::systemEnvironment());
        proc.setStandardInputFile(QProcess::nullDevice());
        proc.start();
        QVERIFY(proc.waitForStarted(2000));

        qint64 toolPid = 0;
        QElapsedTimer started;
        started.start();
        while (started.elapsed() < 15000) {
            if (inTool) {
                QFile f(pidFile);
                if (f.open(QIODevice::ReadOnly) && (toolPid = f.readAll().trimmed().toLongLong()) > 0)
                    break;
            } else if (stub.received()) {
                break;  // the request is in flight
            }
            QThread::msleep(20);
        }
        if (inTool) QVERIFY2(toolPid > 0, "the tool never started");
        else        QVERIFY2(stub.received(), "the request never arrived");

        QElapsedTimer sent;
        sent.start();
        ::kill(static_cast<pid_t>(proc.processId()), sig);
        const bool finished = proc.waitForFinished(10000);
        const qint64 took = sent.elapsed();
        if (!finished) proc.kill();
        const bool toolGone = !inTool || processGone(toolPid, 1000);
        if (!toolGone) ::kill(static_cast<pid_t>(toolPid), SIGKILL);
        QVERIFY(configSave(original));   // before asserting, so nothing leaks

        QVERIFY(finished);
        QCOMPARE(proc.exitStatus(), QProcess::CrashExit);  // killed by a signal...
        QCOMPARE(proc.exitCode(), sig);                     // ...this one
        QVERIFY2(took < 3000, qPrintable(QString("took %1 ms").arg(took)));
        QVERIFY2(toolGone, "the tool's process outlived the CLI");

        QJsonParseError parseError;
        const QJsonDocument doc = QJsonDocument::fromJson(proc.readAllStandardOutput(), &parseError);
        QCOMPARE(parseError.error, QJsonParseError::NoError);
        QCOMPARE(doc.object()["error"].toObject()["type"].toString(), QString("interrupted"));

        // No assistant tool_calls left without a result.
        const QJsonArray chats = chatsLoadIndex();
        QVERIFY(!chats.isEmpty());
        for (const QJsonValue& entry : chats) {
            const QJsonArray msgs = chatGet(entry.toObject()["id"].toString())["messages"].toArray();
            QSet<QString> answered;
            for (const QJsonValue& m : msgs)
                if (m.toObject()["role"].toString() == "tool")
                    answered.insert(m.toObject()["tool_call_id"].toString());
            for (const QJsonValue& m : msgs)
                for (const QJsonValue& call : m.toObject()["tool_calls"].toArray())
                    QVERIFY2(answered.contains(call.toObject()["id"].toString()), "dangling tool call");
        }
#endif
    }

    // /rename marks the title "user" (Bulk Rename never touches it); /title on a
    // chat with nothing to name it from reports why and keeps the title.
    void cliRenameMarksUserAndTitleNeedsMessages() {
        if (!QFile::exists(cliBin()))
            QSKIP("pengy-cli not built yet");
        const QString out = runCli({"/rename By Hand", "/title"});
        QVERIFY2(out.contains("no messages to generate a title from"), qPrintable(out));
        const QJsonObject newest = chatsLoadIndex().first().toObject();
        QCOMPARE(newest["title"].toString(), QString("By Hand"));
        QCOMPARE(chatGet(newest["id"].toString())["title_source"].toString(), kTitleSourceUser);
    }

    void cliFailedTurnGoesToStderrAndIsNotStored() {
        if (!QFile::exists(cliBin()))
            QSKIP("pengy-cli not built yet");

        const Config original = configLoad();
        Config cfg = original;
        cfg.baseUrl = "http://127.0.0.1:1";   // connection refused, fast
        cfg.apiKey  = "test";
        cfg.model   = "stub-model";           // or the no-model guard answers instead
        cfg.toolConfirmation = "all";
        QVERIFY(configSave(cfg));

        QString errOut;
        const QString out = runCli({"hello there"}, 10000, &errOut);

        // Restore first, so an assertion failure can't leak the dead endpoint
        // into every later CLI test in this suite.
        QVERIFY(configSave(original));

        // Reported on stderr, where a script or a cron log is not parsing...
        // A dead local port is also the likeliest first-run failure with a local
        // default, so the text names the URL and points at the server to start.
        QVERIFY2(errOut.contains("Nothing answered at http://127.0.0.1:1"), qPrintable(errOut));
        QVERIFY2(errOut.contains("ollama serve"), qPrintable(errOut));
        // ...and never on stdout.
        QVERIFY2(!out.contains("Nothing answered at"), qPrintable(out));

        // Now the half that matters: nothing was written down as an answer.
        // Scan every chat (rather than trusting which one the CLI resumed).
        QJsonObject probeChat;
        QString storedFailure;
        QDir dir(pengyConfigDirPath() + "/chats");
        for (const QString& f : dir.entryList({"*.json"}, QDir::Files)) {
            QFile fh(dir.filePath(f));
            if (!fh.open(QIODevice::ReadOnly)) continue;
            const QJsonObject c = QJsonDocument::fromJson(fh.readAll()).object();
            if (c.isEmpty()) continue;              // index.json has no chat
            bool hasProbe = false;
            for (const QJsonValue& m : c["messages"].toArray()) {
                const QString content = m.toObject()["content"].toString();
                if (content.contains("API error") || content.contains("API credentials"))
                    storedFailure = f;
                if (content.contains("hello there")) hasProbe = true;
            }
            if (hasProbe) probeChat = c;
        }
        QVERIFY2(storedFailure.isEmpty(),
                 qPrintable("a failed turn was persisted in " + storedFailure));
        QVERIFY2(!probeChat.isEmpty(), "the user's own message was not stored");
        for (const QJsonValue& m : probeChat["messages"].toArray()) {
            QVERIFY2(m.toObject()["role"].toString() != "assistant",
                     qPrintable(QString::fromUtf8(
                         QJsonDocument(probeChat["messages"].toArray()).toJson())));
        }
    }

    void cliHelp() {
        if (!QFile::exists(cliBin()))
            QSKIP("pengy-cli not built yet");

        QString out = runCli({"/help"});
        QVERIFY2(!out.isEmpty(), "pengy-cli produced no output");
        QVERIFY(out.contains("Commands:"));
        QVERIFY(out.contains("/new"));
        QVERIFY(out.contains("/model"));
        QVERIFY(out.contains("/quit"));
        QVERIFY(out.contains("/yolo"));
    }

    void cliConfig() {
        if (!QFile::exists(cliBin()))
            QSKIP("pengy-cli not built yet");

        QString out = runCli({"/config"});
        QVERIFY(!out.isEmpty());
        QVERIFY(out.contains("Configuration:"));
        QVERIFY(out.contains("base_url"));
        QVERIFY(out.contains("model"));
        QVERIFY(out.contains("tool_confirm"));
        QVERIFY(out.contains("api_key"));
    }

    void cliNewAndList() {
        if (!QFile::exists(cliBin()))
            QSKIP("pengy-cli not built yet");

        // Create a new chat, then list all
        QString out = runCli({"/new", "/list"});
        QVERIFY(!out.isEmpty());
        QVERIFY(out.contains("Chats:"));
        // At minimum the auto-created chat and the /new chat appear
        QVERIFY(out.contains("New Chat"));
    }

    void cliLengthSingleShotFailsWithJsonErrorAndNoAssistantHistory() {
        for (const QString& content : {QString(""), QString::fromUtf8("Only the first step… 🐧"), QString("after-tool")}) {
            QTemporaryDir configDir;
            StubLlmServer stub;
            const bool afterTool = content == "after-tool";
            if (afterTool)
                stub.responses << llmCompletion("", QJsonArray{llmToolCall("tc1", "write_file",
                    {{"path", configDir.path() + "/done.txt"}, {"content", "done"}})});
            QJsonObject reply = QJsonDocument::fromJson(llmCompletion(afterTool ? QString() : content)).object();
            QJsonObject choice = reply["choices"].toArray()[0].toObject();
            choice["finish_reason"] = "length";
            reply["choices"] = QJsonArray{choice};
            stub.responses << QJsonDocument(reply).toJson();
            Config cfg;
            cfg.baseUrl = stub.baseUrl(); cfg.model = "stub-model"; cfg.toolConfirmation = "all";
            QFile settings(configDir.path() + "/settings.json");
            QVERIFY(settings.open(QIODevice::WriteOnly));
            settings.write(QJsonDocument(cfg.toJson()).toJson()); settings.close();
            QProcess proc;
            proc.setProgram(cliBin());
            proc.setArguments({"--config-dir", configDir.path(), "--output", "json", "think hard"});
            proc.start();
            QVERIFY(proc.waitForStarted(3000));
            // Pump the stub server while the child waits for its HTTP response.
            QElapsedTimer timer; timer.start();
            while (proc.state() != QProcess::NotRunning && timer.elapsed() < 10000)
                QTest::qWait(10);
            if (proc.state() != QProcess::NotRunning) { proc.kill(); proc.waitForFinished(); QFAIL("CLI timed out"); }
            QCOMPARE(proc.exitCode(), 1);
            const QJsonObject payload = QJsonDocument::fromJson(proc.readAllStandardOutput()).object();
            QCOMPARE(payload["error"].toObject()["type"].toString(), QString("truncated"));
            QVERIFY(QString::fromUtf8(proc.readAllStandardError()).contains("Generation limit reached"));
            if (!content.isEmpty() && !afterTool) QVERIFY(payload["error"].toObject()["message"].toString().contains(content));
            const QStringList files = QDir(configDir.path() + "/chats").entryList({"*.json"}, QDir::Files);
            int chats = 0;
            for (const QString& name : files) {
                if (name == "index.json") continue;
                QFile file(configDir.path() + "/chats/" + name);
                QVERIFY(file.open(QIODevice::ReadOnly));
                const QJsonArray messages = QJsonDocument::fromJson(file.readAll()).object()["messages"].toArray();
                QCOMPARE(messages.size(), afterTool ? 3 : 1);
                QCOMPARE(messages[0].toObject()["role"].toString(), QString("user"));
                if (afterTool) {
                    QCOMPARE(messages[1].toObject()["tool_calls"].toArray().size(), 1);
                    QCOMPARE(messages[2].toObject()["role"].toString(), QString("tool"));
                }
                ++chats;
            }
            QCOMPARE(chats, 1);
            QCOMPARE(stub.requests.size(), afterTool ? 2 : 1);
            if (afterTool) {
                QFile file(configDir.path() + "/done.txt"); QVERIFY(file.open(QIODevice::ReadOnly));
                QCOMPARE(file.readAll(), QByteArray("done"));
            }
        }
    }

    void cliQuitExitsCleanly() {
        if (!QFile::exists(cliBin()))
            QSKIP("pengy-cli not built yet");

        QProcess proc;
        proc.setProgram(cliBin());
        // The REPL is driven through a pipe here, so it needs the escape hatch:
        // a piped stdin with no argv prompt is a single-shot prompt now.
        proc.setArguments({"-i"});
        proc.setProcessEnvironment(QProcessEnvironment::systemEnvironment());
        proc.start();
        QVERIFY(proc.waitForStarted(2000));
        proc.write("/quit\n");
        QVERIFY(proc.waitForFinished(4000));
        QCOMPARE(proc.exitCode(), 0);
    }

    void cliHelpListsRedactAndTasks() {
        if (!QFile::exists(cliBin()))
            QSKIP("pengy-cli not built yet");

        QString out = runCli({"/help"});
        QVERIFY(out.contains("/redact"));
        QVERIFY(out.contains("/tasks"));
        QVERIFY(out.contains("/task"));
    }

    // /redact operates on whichever chat the CLI auto-loads at startup
    // (newest by created_at), so this chat is given a far-future timestamp
    // to make it unambiguously "newest" regardless of what other tests in
    // this suite created around the same wall-clock second.
    void cliRedactRemovesLastMessage() {
        if (!QFile::exists(cliBin()))
            QSKIP("pengy-cli not built yet");

        QJsonObject chat;
        chat["id"] = QUuid::createUuid().toString(QUuid::WithoutBraces);
        chat["title"] = "Redact CLI Test";
        chat["created_at"] = "2999-01-01T00:00:00";
        chat["messages"] = QJsonArray{userMsg("hi"), assistantMsg("hello")};
        chatSave(chat);

        QString out = runCli({"/redact"});
        QVERIFY2(out.contains("Redacted 1 message"), qPrintable(out));

        QJsonArray after = chatGet(chat["id"].toString())["messages"].toArray();
        QCOMPARE(after.size(), 1);
        QCOMPARE(after[0].toObject()["role"].toString(), "user");

        chatDelete(chat["id"].toString());
    }

    void cliTaskRendersAndSends() {
        if (!QFile::exists(cliBin()))
            QSKIP("pengy-cli not built yet");

        // A closed local port fails the connection immediately (unlike a
        // real unreachable host, which can hang on DNS/routing) -- a
        // StubLlmServer in this test process isn't reliably serviced while
        // QProcess::waitForFinished() blocks, so the point here is just to
        // fail fast, not to complete a turn. The persist-before-network-call
        // ordering in runLlm() means the rendered user message reaches disk
        // regardless of what happens to the request afterward.
        Config cfg = configLoad();
        cfg.baseUrl = "http://127.0.0.1:1";
        configSave(cfg);

        QJsonObject task = taskCreate("Greet", "Say hello to %name%");

        QJsonObject chat;
        chat["id"] = QUuid::createUuid().toString(QUuid::WithoutBraces);
        chat["title"] = "New Chat";
        chat["created_at"] = "2999-01-01T00:00:01";
        chat["messages"] = QJsonArray();
        chatSave(chat);

        // /task 1 prompts once for %name%; the next line answers that prompt.
        QString out = runCli({"/task 1", "Ada", "/quit"});
        QVERIFY2(out.contains("name:"), qPrintable(out));

        QJsonArray msgs = chatGet(chat["id"].toString())["messages"].toArray();
        QVERIFY(!msgs.isEmpty());
        QCOMPARE(msgs[0].toObject()["role"].toString(), "user");
        QCOMPARE(msgs[0].toObject()["content"].toString(), QString("Say hello to Ada"));

        chatDelete(chat["id"].toString());
        taskDelete(task["id"].toString());
    }
};

QTEST_MAIN(PengyTests)
#include "tests.moc"
