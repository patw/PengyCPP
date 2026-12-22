#include "webserver.h"
#include "../config.h"
#include "../chatmanager.h"
#include "../taskmanager.h"
#include "../tools.h"
#include "../image_utils.h"
#include "../attachments.h"
#include "../provider_messages.h"
#include "../about.h"
#include "../titlegen.h"
#include "../chatsearch.h"
#include <QUrlQuery>
#include <QTcpSocket>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QFile>
#include <QUrl>
#include <QTextStream>
#include <QDateTime>
#include <QRegularExpression>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QEventLoop>
#include <QTimer>
#include <QDir>
#include <QUuid>
#include <QSet>
#include <QPointer>
#include <QThread>
#include <QCoreApplication>
#include <algorithm>

WebServer::WebServer(const QString& host, quint16 port, QObject* parent)
    : QObject(parent), m_host(host), m_port(port),
      m_server(new QTcpServer(this))
{
    connect(m_server, &QTcpServer::newConnection, this, &WebServer::onNewConnection);
}

bool WebServer::start() {
    QHostAddress addr = (m_host == "0.0.0.0")
                            ? QHostAddress::Any
                            : QHostAddress(m_host);
    return m_server->listen(addr, m_port);
}

// ── Connection handling ──────────────────────────────────────────────

void WebServer::onNewConnection() {
    while (m_server->hasPendingConnections()) {
        auto* socket = m_server->nextPendingConnection();
        m_buffers[socket] = QByteArray();
        connect(socket, &QTcpSocket::readyRead,       this, &WebServer::onReadyRead);
        connect(socket, &QTcpSocket::disconnected,    this, &WebServer::onSocketDisconnected);
    }
}

void WebServer::onReadyRead() {
    auto* socket = qobject_cast<QTcpSocket*>(sender());
    if (!socket || m_sseSockets.contains(socket)) return;

    m_buffers[socket] += socket->readAll();
    QByteArray& buf = m_buffers[socket];

    int headerEnd = buf.indexOf("\r\n\r\n");
    if (headerEnd < 0) return;

    // Find content-length
    QByteArray headers = buf.left(headerEnd);
    int contentLength = 0;
    for (const QByteArray& line : headers.split('\n')) {
        if (line.toLower().trimmed().startsWith("content-length:"))
            contentLength = line.mid(line.indexOf(':') + 1).trimmed().toInt();
    }

    int total = headerEnd + 4 + contentLength;
    if (buf.size() < total) return;

    HttpRequest req = parseRequest(buf.left(total));
    buf.remove(0, total);
    handleRequest(req, socket);
}

void WebServer::onSocketDisconnected() {
    auto* socket = qobject_cast<QTcpSocket*>(sender());
    if (!socket) return;
    m_buffers.remove(socket);
    m_sseSockets.remove(socket);
    m_sseRetrySent.remove(socket);
    for (auto it = m_sse.begin(); it != m_sse.end(); ++it)
        it->removeAll(socket);
    // Keep the prompt lease's viewer count honest when a stream drops without a
    // later broadcast to refresh it.
    for (auto wit = m_workers.begin(); wit != m_workers.end(); ++wit)
        if (auto* w = wit.value()) w->setViewers(m_sse.value(wit.key()).size());
    socket->deleteLater();
}

// ── Request origin guard ─────────────────────────────────────────────
//
// Pengy Web has no authentication: anything that can reach it runs tools as
// the current user. Two browser-driven attacks defeat a loopback bind, since
// both are issued by the user's own browser:
//
//   CSRF          — a page on any origin auto-submits a form to 127.0.0.1 and
//                   rewrites settings (base_url, system_message, YOLO mode).
//   DNS rebinding — an attacker domain re-resolves to 127.0.0.1, so the
//                   browser treats it as same-origin and can *read* replies.
//
// Two cheap checks close both, with no tokens or sessions to thread through
// the templates.

// Strip any :port from a Host/Origin authority, keeping [::1] intact.
static QString hostOnly(const QString& value) {
    QString v = value.trimmed();
    if (v.startsWith('[')) {                       // bracketed IPv6 literal
        int end = v.indexOf(']');
        if (end != -1) return v.left(end + 1).toLower();
    }
    // Only strip a trailing :port when it is unambiguous. A bare IPv6 literal
    // such as "::1" (from --host ::1) has many colons and no port.
    if (v.count(':') == 1) v = v.left(v.indexOf(':'));
    return v.toLower();
}

static bool isLoopbackHost(const QString& host) {
    static const QSet<QString> kLoopback = {"localhost", "127.0.0.1", "::1", "[::1]"};
    return kLoopback.contains(host);
}

void WebServer::setTrustedHosts(const QStringList& hosts) {
    m_trustedHosts.clear();
    for (const QString& h : hosts)
        if (!h.trimmed().isEmpty())
            m_trustedHosts.insert(hostOnly(h));
}

bool WebServer::checkRequestOrigin(const HttpRequest& req, QTcpSocket* socket) {
    const QString host = hostOnly(req.headers.value("host"));

    // 1. DNS rebinding: when bound to loopback the browser should only ever
    //    address us as localhost (or a --trusted-host name, for a proxy). An
    //    attacker-controlled name resolving to 127.0.0.1 arrives with that
    //    name in Host, so it fails here. Skipped when the operator explicitly
    //    bound a non-loopback address — they are fronting this with a proxy or
    //    VM boundary, and Host is then an arbitrary domain of their choosing.
    if (isLoopbackHost(hostOnly(m_host))) {
        if (!isLoopbackHost(host) && !m_trustedHosts.contains(host)) {
            sendJson(socket, 403, {{"error", "Invalid Host header"}});
            return false;
        }
    }

    // 2. CSRF: accept an Origin matching the Host the request was actually
    //    sent to, or any --trusted-host (a proxy may forward its own upstream
    //    Host while the browser reports the public origin). An attacker page's
    //    Origin is its own, and never either of those. Origin is absent on
    //    non-browser clients (curl) and on same-origin GETs, so only enforce
    //    it when present.
    if (req.method != "GET" && req.method != "HEAD" && req.method != "OPTIONS") {
        const QString origin = req.headers.value("origin");
        if (!origin.isEmpty()) {
            const QString originHost = hostOnly(QUrl(origin).authority());
            if (originHost != host && !m_trustedHosts.contains(originHost)) {
                sendJson(socket, 403, {{"error", "Cross-origin request blocked"}});
                return false;
            }
        }
    }

    return true;
}

// ── Routing ──────────────────────────────────────────────────────────

void WebServer::handleRequest(const HttpRequest& req, QTcpSocket* socket) {
    if (!checkRequestOrigin(req, socket)) return;

    QString path = req.path;
    int q = path.indexOf('?');
    if (q >= 0) path = path.left(q);

    const QStringList parts = path.split('/', Qt::SkipEmptyParts);

    if (parts.isEmpty()) {
        routeRoot(socket);
    } else if (parts[0] == "settings") {
        routeSettings(req, socket);
    } else if (parts[0] == "about" && req.method == "GET") {
        routeAbout(socket);
    } else if (parts[0] == "models" && req.method == "GET") {
        routeModels(socket);
    } else if (parts[0] == "files" && req.method == "GET") {
        routeFile(req, socket);
    } else if (parts[0] == "attachments" && parts.size() == 3 && req.method == "GET") {
        routeAttachment(req, socket);
    } else if (parts[0] == "search" && parts.size() == 1 && req.method == "GET") {
        routeSearch(req, socket);
    } else if (parts[0] == "tasks" && parts.size() == 1 && req.method == "GET") {
        routeTasks(socket);
    } else if (parts[0] == "tasks" && parts.size() == 2 && parts[1] == "render" && req.method == "POST") {
        routeTasksRender(req, socket);
    } else if (parts[0] == "chat") {
        if (parts.size() == 1) {
            routeRoot(socket);
        } else if (parts[1] == "new" && req.method == "POST") {
            routeChatNew(socket);
        } else if (parts.size() == 2) {
            routeChatView(parts[1], socket);
        } else if (parts.size() == 4 && parts[2] == "title" && parts[3] == "generate"
                   && req.method == "POST") {
            routeChatGenerateTitle(parts[1], req, socket);
        } else if (parts.size() == 4 && parts[2] == "export" && req.method == "GET") {
            routeChatExportBundle(parts[1], parts[3], socket);
        } else if (parts.size() == 3) {
            const QString& id  = parts[1];
            const QString& act = parts[2];
            if      (act == "send"    && req.method == "POST") routeChatSend(id, req, socket);
            else if (act == "stream"  && req.method == "GET")  routeChatStream(id, req, socket);
            else if (act == "confirm" && req.method == "POST") routeChatConfirm(id, req, socket);
            else if (act == "answer"  && req.method == "POST") routeChatAnswer(id, req, socket);
            else if (act == "sudo"    && req.method == "POST") routeChatSudo(id, req, socket);
            else if (act == "stop"    && req.method == "POST") routeChatStop(id, socket);
            else if (act == "delete"  && req.method == "POST") routeChatDelete(id, socket);
            else if (act == "export"  && req.method == "GET")  routeChatExport(id, socket);
            else if (act == "rename"  && req.method == "POST") routeChatRename(id, req, socket);
            else if (act == "redact"  && req.method == "POST") routeChatRedact(id, req, socket);
            else if (act == "command" && req.method == "POST") routeChatCommand(id, req, socket);
            else sendJson(socket, 404, {{"error","not found"}});
        } else {
            sendJson(socket, 404, {{"error","not found"}});
        }
    } else {
        sendJson(socket, 404, {{"error","not found"}});
    }
}

// ── Route handlers ───────────────────────────────────────────────────

void WebServer::routeRoot(QTcpSocket* socket) {
    QJsonArray chats = chatsLoadIndex();
    if (!chats.isEmpty()) {
        sendRedirect(socket, "/chat/" + chats.first().toObject()["id"].toString());
    } else {
        QJsonObject chat = chatCreate("New Chat");
        sendRedirect(socket, "/chat/" + chat["id"].toString());
    }
}

void WebServer::routeChatNew(QTcpSocket* socket) {
    QJsonArray chats = chatsLoadIndex();
    if (!chats.isEmpty()) {
        QJsonObject first = chats[0].toObject();
        if (first["title"].toString() == "New Chat" && first["msg_count"].toInt() == 0) {
            sendRedirect(socket, "/chat/" + first["id"].toString());
            return;
        }
    }
    QJsonObject chat = chatCreate("New Chat");
    sendRedirect(socket, "/chat/" + chat["id"].toString());
}

void WebServer::routeChatView(const QString& chatId, QTcpSocket* socket) {
    QJsonObject chat = chatGet(chatId);
    if (chat.isEmpty()) {
        sendRedirect(socket, "/");
        return;
    }
    sendResponse(socket, 200, "text/html; charset=utf-8", renderChatPage(chatId));
}

void WebServer::persistTurnProgress(const QString& chatId, const QJsonArray& turnMsgs,
                                     bool repairDangling) {
    QJsonObject chat = chatGet(chatId);
    if (chat.isEmpty()) return;

    QJsonArray msgs = chat["messages"].toArray();
    const int already = m_persistedCount.value(chatId, 0);
    for (int i = already; i < turnMsgs.size(); ++i)
        msgs.append(turnMsgs[i]);
    m_persistedCount[chatId] = turnMsgs.size();

    if (repairDangling)
        msgs = cleanDanglingToolCalls(msgs);

    chat["messages"] = msgs;
    chatSave(chat);
}

void WebServer::routeChatSend(const QString& chatId,
                               const HttpRequest& req, QTcpSocket* socket) {
    QJsonObject body = bodyJson(req);
    QString content = body["content"].toString().trimmed();

    // Attached files arrive base64-encoded from the browser.
    // Detect images vs text and handle accordingly.
    const QJsonArray files = body["files"].toArray();
    QStringList textBlocks;
    QJsonArray imageParts;
    QJsonArray attachmentRefs;
    QStringList displayParts;
    Config cfg = configLoad();

    if (!files.isEmpty()) {
        for (const QJsonValue& v : files) {
            QJsonObject f = v.toObject();
            QString fname = f["name"].toString();
            if (fname.isEmpty()) fname = "file";
            QByteArray raw = QByteArray::fromBase64(f["data"].toString().toUtf8());

            // Detect image by extension
            QString lower = fname.toLower();
            bool isImage = lower.endsWith(".png") || lower.endsWith(".jpg")
                || lower.endsWith(".jpeg") || lower.endsWith(".gif")
                || lower.endsWith(".webp") || lower.endsWith(".bmp");

            if (isImage) {
                // Write to temp for preprocessing
                QString ext = fname.section('.', -1).toLower();
                if (ext.isEmpty()) ext = "png";
                QString tmpPath = QDir::temp().filePath(
                    QString("pengy_web_%1.%2").arg(QUuid::createUuid().toString(QUuid::WithoutBraces), ext));
                QFile tmpFile(tmpPath);
                if (tmpFile.open(QIODevice::WriteOnly)) {
                    tmpFile.write(raw);
                    tmpFile.close();
                    QJsonObject ref = attachmentImportImage(tmpPath, fname, cfg.imageMaxDimension, cfg.imageMaxMb, cfg.imageQuality);
                    QFile::remove(tmpPath);
                    if (!ref.isEmpty()) {
                        QString url = attachmentImageDataUrl(ref, cfg.imageMaxDimension, cfg.imageMaxMb, cfg.imageQuality);
                        if (!url.isEmpty()) {
                            imageParts.append(QJsonObject{{"type","image_url"},{"image_url",QJsonObject{{"url",url}}}});
                            attachmentRefs.append(ref);
                            displayParts.append(QString("[Image: %1]").arg(fname));
                        }
                    }
                }
            } else {
                textBlocks.append(QString("[File: %1]\n```\n%2\n```")
                    .arg(fname, QString::fromUtf8(raw)));
            }
        }
    }

    // Build display content and API message content
    QString displayContent;
    QString apiTextContent;

    if (!imageParts.isEmpty()) {
        // Multimodal: display is placeholders + text + textBlocks
        QStringList disp = displayParts;
        if (!textBlocks.isEmpty()) disp.append(textBlocks.join("\n\n"));
        if (!content.isEmpty()) disp.append(content);
        displayContent = disp.join("\n");

        apiTextContent = textBlocks.join("\n\n");
        if (!content.isEmpty()) {
            if (!apiTextContent.isEmpty()) apiTextContent += "\n";
            apiTextContent += content;
        }
    } else if (!textBlocks.isEmpty()) {
        displayContent = textBlocks.join("\n\n") + "\n" + content;
        apiTextContent = displayContent;
    } else {
        displayContent = content;
        apiTextContent = content;
    }

    if (displayContent.trimmed().isEmpty()) {
        sendJson(socket, 400, {{"error","empty message"}});
        return;
    }

    QJsonObject chat = chatGet(chatId);
    if (chat.isEmpty()) {
        sendJson(socket, 404, {{"error","chat not found"}});
        return;
    }

    // Cancel any running worker for this chat
    if (auto* w = m_workers.value(chatId)) {
        w->cancel();
        m_workers.remove(chatId);
    }
    // Start with a fresh event log for the new task
    m_eventQueue.remove(chatId);
    m_workerDone.remove(chatId);
    m_completedAt.remove(chatId);
    m_eventBase.remove(chatId);

    Tools::setUserAgent(cfg.userAgent);
    Tools::setTimeout(cfg.toolTimeout);
    Tools::setToolOutputMaxChars(cfg.toolOutputMaxChars);
    Tools::setDownloadMaxMb(cfg.downloadMaxMb);
    Tools::setImageLimits(cfg.imageMaxDimension, cfg.imageMaxMb, cfg.imageQuality);

    QJsonArray hist = chat["messages"].toArray();
    // Preserve injected text-file context in the textual history; image bytes
    // remain durable refs and are represented only in provider payloads.
    QString persistedContent = imageParts.isEmpty() ? displayContent : content;
    // Display-only metadata: recorded once, at creation; the provider view
    // renders it per the flag and the key never travels.
    QJsonObject persistedUser{{"role","user"},{"content", persistedContent},{"ts", nowTs()}};
    if (!attachmentRefs.isEmpty()) persistedUser["attachments"] = attachmentRefs;
    hist.append(persistedUser);
    hist = cleanDanglingToolCalls(hist);
    if (cfg.contextKeepTurns > 0)
        hist = elideOldToolResults(hist, cfg.contextKeepTurns);

    // Update title from first message
    if (chat["title"].toString() == "New Chat" && !displayContent.isEmpty()) {
        QString t = displayContent.left(60).replace('\n', ' ');
        chat["title"] = t;
    }

    QJsonArray sendMsgs;
    if (!cfg.systemMessage.isEmpty())
        sendMsgs.append(QJsonObject{
            {"role","system"},
            {"content", configRenderSystemMessage(cfg.systemMessage)}
        });
    // Transform the persisted copy at the storage/provider boundary. This
    // resolves only retained historical images and strips local metadata.
    QJsonArray providerMessages = messagesForProvider(
        hist, cfg.attachmentContextKeepTurns,
        cfg.imageMaxDimension, cfg.imageMaxMb, cfg.imageQuality,
        cfg.timestampsInProviderView);
    for (const QJsonValue& v : providerMessages)
        sendMsgs.append(v);

    m_pending[chatId] = displayContent;

    // Persist the user message (and the derived title) up front, then let the
    // worker's progress signal extend the same turn.  Nothing about the turn
    // should wait on the turn finishing to reach disk.
    {
        QJsonArray stored = chat["messages"].toArray();
        stored.append(persistedUser);
        chat["messages"] = stored;
        chatSave(chat);
    }
    m_persistedCount[chatId] = 0;

    auto* worker = new WebChatWorker(this);
    worker->recoveryOptions = ContextRecovery::Options::configured(cfg, chatId);
    m_workers[chatId] = worker;

    // Push most events straight to SSE; enrich final_response with updated title
    connect(worker, &WebChatWorker::eventReady, this,
            [this, chatId](const QJsonObject& ev) {
        if (ev["type"].toString() == "final_response") {
            QString userInput = m_pending.value(chatId);
            QJsonObject curChat = chatGet(chatId);
            QString title = curChat["title"].toString();
            if (title == "New Chat" && !userInput.isEmpty())
                title = userInput.left(60).replace('\n', ' ');
            // Accumulate into chat["usage"] rather than overwrite: LlmClient
            // reports usage per turn only, and the chat's running total is a
            // more useful "how much context has this chat burned through"
            // signal than the last turn alone. Saved immediately (not left
            // to persistTurnProgress, which only ever touches "messages") so
            // a page reload right after this event still sees it.
            curChat = chatAddUsage(curChat, ev["usage"].toObject());
            chatSave(curChat);
            QJsonObject enriched = ev;
            enriched["chat_title"] = title;
            enriched["cumulative_usage"] = curChat["usage"].toObject();
            pushSse(chatId, enriched);
        } else if (ev["usage"].isObject()) {
            // Mid-turn event carrying the running turn usage (tool_request /
            // question_request): enrich it with the chat's cumulative total
            // *including this in-flight turn* so the navbar token badge can
            // advance after every model round instead of only at the end. The
            // persisted total is untouched here -- chatAddUsage on the final
            // response writes the authoritative value.
            QJsonObject enriched = ev;
            enriched["cumulative_usage"] =
                midTurnCumulativeUsage(chatGet(chatId)["usage"].toObject(),
                                       ev["usage"].toObject());
            pushSse(chatId, enriched);
        } else {
            pushSse(chatId, ev);
        }
    });

    connect(worker, &WebChatWorker::sudoRequired, this,
            [this, chatId](const QString& host) {
        // host is null for the local machine; the modal names a remote host.
        pushSse(chatId, QJsonObject{{"type","sudo_request"},
                                    {"host", host.isEmpty() ? QJsonValue() : QJsonValue(host)}});
    });

    connect(worker, &WebChatWorker::progress, this,
            [this, chatId](const QJsonArray& newMsgs) {
        persistTurnProgress(chatId, newMsgs, /*repairDangling=*/false);
    });

    connect(worker, &WebChatWorker::finished, this,
            [this, chatId, worker](const QJsonArray& newMsgs) {
        m_pending.remove(chatId);
        // A cancel or an error ends the run mid-turn, where the last assistant
        // message can hold tool_calls with no result behind them (the API 400s
        // on that next request) -- repair before the final write.
        persistTurnProgress(chatId, newMsgs, /*repairDangling=*/true);
        m_persistedCount.remove(chatId);
        m_workerDone[chatId] = true;
        const qint64 completedAt = QDateTime::currentMSecsSinceEpoch();
        m_completedAt[chatId] = completedAt;
        scheduleCompletedLogCleanup(chatId, completedAt);
        m_workers.remove(chatId);
        worker->deleteLater();
    });

    // No model configured (a local endpoint ships none of its own): fall back to the
    // first one this endpoint last offered, so a chat whose navbar shows a model
    // can actually be sent.  With no cache either, llmclient's guard explains how
    // to choose one.
    QString sendModel = cfg.model;
    if (sendModel.trimmed().isEmpty()) {
        const QStringList cachedModels = modelCacheForBaseUrl(cfg.baseUrl);
        if (!cachedModels.isEmpty()) sendModel = cachedModels.first();
    }
    worker->start(cfg.baseUrl, cfg.apiKey, sendModel, sendMsgs, cfg.toolConfirmation, cfg.reasoningEffort, cfg.preserveReasoning, cfg.llmTimeout, cfg.timestampsInProviderView, cfg.stream);
    sendJson(socket, 200, {{"status","started"}});
}

void WebServer::routeChatStream(const QString& chatId,
                                 const HttpRequest& req, QTcpSocket* socket) {
    QByteArray headers =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: keep-alive\r\n"
        "X-Accel-Buffering: no\r\n"
        "\r\n";
    socket->write(headers);
    socket->flush();

    m_sseSockets.insert(socket);
    m_sse[chatId].append(socket);
    // Count the viewer now: a run blocked on a prompt broadcasts nothing until
    // the next lease notice, so a browser reopened in the lease's last minute
    // was still counted as absent and the run stopped under it.
    if (auto* w = m_workers.value(chatId)) w->setViewers(m_sse.value(chatId).size());

    // Browsers auto-reconnect after ~1s; tell them to retry faster.
    if (!m_sseRetrySent.contains(socket)) {
        m_sseRetrySent.insert(socket);
        socket->write("retry: 1000\n\n");
    }

    // Replay missed events on reconnect. Native reconnects send
    // Last-Event-ID; manually rebuilt EventSources provide ?after=.
    bool lastIdOk = false;
    int lastId = -1;
    const int queryStart = req.path.indexOf('?');
    if (queryStart >= 0) {
        for (const QString& pair : req.path.mid(queryStart + 1).split('&')) {
            const int equals = pair.indexOf('=');
            if (equals > 0 && pair.left(equals) == "after") {
                lastId = urlDecode(pair.mid(equals + 1).toUtf8()).toInt(&lastIdOk);
                break;
            }
        }
    }
    if (!lastIdOk)
        lastId = req.headers.value("last-event-id").toInt(&lastIdOk);
    socket->write(replayEvents(chatId, lastId, lastIdOk && lastId >= 0));
    socket->flush();
}

void WebServer::routeChatConfirm(const QString& chatId,
                                  const HttpRequest& req, QTcpSocket* socket) {
    QJsonObject body = bodyJson(req);
    bool confirmed = body["confirmed"].toBool(true);
    bool yolo      = body["yolo_turn"].toBool(false);
    if (auto* w = m_workers.value(chatId))
        w->sendConfirmation(confirmed, yolo);
    sendJson(socket, 200, {{"status","ok"}});
}

// Answers to a pending ask_user_question.  "answered" with nothing selected is
// a cancel, which the harness reports to the model as a cancelled question.
void WebServer::routeChatAnswer(const QString& chatId,
                                 const HttpRequest& req, QTcpSocket* socket) {
    QJsonObject body = bodyJson(req);
    QStringList answers;
    if (body["answered"].toBool(false)) {
        for (const QJsonValue& v : body["answers"].toArray()) {
            answers.append(v.toString());
        }
        if (std::all_of(answers.cbegin(), answers.cend(),
                        [](const QString& a) { return a.trimmed().isEmpty(); })) {
            answers.clear();
        }
    }
    if (auto* w = m_workers.value(chatId))
        w->sendAnswers(answers);
    sendJson(socket, 200, {{"status","ok"}});
}

void WebServer::routeChatSudo(const QString& chatId,
                               const HttpRequest& req, QTcpSocket* socket) {
    QJsonObject body = bodyJson(req);
    auto* w = m_workers.value(chatId);
    if (!w) { sendJson(socket, 200, {{"status","ok"}}); return; }
    if (body["cancel"].toBool())
        w->cancelSudo();
    else
        w->sendSudoPassword(body["password"].toString());
    sendJson(socket, 200, {{"status","ok"}});
}

void WebServer::routeChatStop(const QString& chatId, QTcpSocket* socket) {
    if (auto* w = m_workers.value(chatId)) {
        w->cancel();
        m_workers.remove(chatId);
        m_pending.remove(chatId);
    }
    sendJson(socket, 200, {{"status","stopped"}});
}

void WebServer::routeChatDelete(const QString& chatId, QTcpSocket* socket) {
    if (auto* w = m_workers.value(chatId)) {
        w->cancel();
        m_workers.remove(chatId);
    }
    m_eventQueue.remove(chatId);
    m_eventBase.remove(chatId);
    m_workerDone.remove(chatId);
    m_completedAt.remove(chatId);
    chatDelete(chatId);
    sendRedirect(socket, "/");
}

void WebServer::routeChatExport(const QString& chatId, QTcpSocket* socket) {
    QJsonObject chat = chatGet(chatId);
    if (chat.isEmpty()) {
        sendJson(socket, 404, {{"error","chat not found"}});
        return;
    }

    QStringList lines;
    lines << "# " + chat["title"].toString("Chat");
    lines << "*Exported " + QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss") + "*";
    lines << "";

    const QJsonArray msgs = chat["messages"].toArray();
    for (const QJsonValue& v : msgs) {
        QJsonObject msg = v.toObject();
        const QString role = msg["role"].toString();

        // Multimodal content arrives as an array of parts; flatten to text
        QString content;
        if (msg["content"].isArray()) {
            QStringList parts;
            for (const QJsonValue& pv : msg["content"].toArray()) {
                QJsonObject p = pv.toObject();
                if (p["type"].toString() == "text")            parts << p["text"].toString();
                else if (p["type"].toString() == "image_url")  parts << "[image]";
            }
            content = parts.join(' ');
        } else {
            content = msg["content"].toString();
        }

        if (role == "user") {
            lines << "### 🧑 You" << content << "";
        } else if (role == "assistant") {
            const QJsonArray toolCalls = msg["tool_calls"].toArray();
            if (!toolCalls.isEmpty()) {
                lines << "### 🤖 Assistant (tool calls)";
                for (const QJsonValue& tcv : toolCalls) {
                    QJsonObject fn = tcv.toObject()["function"].toObject();
                    lines << "- **" + fn["name"].toString("?") + "**";
                    QJsonParseError perr;
                    QJsonDocument argsDoc = QJsonDocument::fromJson(
                        fn["arguments"].toString("{}").toUtf8(), &perr);
                    if (perr.error == QJsonParseError::NoError && argsDoc.isObject()) {
                        QString pretty = QString::fromUtf8(argsDoc.toJson(QJsonDocument::Indented)).trimmed();
                        pretty.replace("\n", "\n  ");
                        lines << "  ```json\n  " + pretty + "\n  ```";
                    } else {
                        lines << "  `" + fn["arguments"].toString() + "`";
                    }
                }
                lines << "";
            }
            if (!content.isEmpty()) {
                lines << "### 🤖 Assistant" << content << "";
            }
        } else if (role == "tool") {
            lines << "#### 🔧 Tool result (`" + msg["tool_call_id"].toString("?") + "`)";
            lines << "```" << content << "```" << "";
        } else if (role == "system") {
            lines << "*System: " + content.left(200) + "*" << "";
        }
    }

    QString safeTitle = chat["title"].toString("chat");
    safeTitle.remove(QRegularExpression("[^a-zA-Z0-9 _-]"));
    safeTitle = safeTitle.trimmed().left(50);
    if (safeTitle.isEmpty()) safeTitle = "chat";

    const QByteArray bodyBytes = lines.join('\n').toUtf8();
    QByteArray resp = QString(
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/markdown; charset=utf-8\r\n"
        "Content-Disposition: attachment; filename=\"%1.md\"\r\n"
        "Content-Length: %2\r\n"
        "Connection: close\r\n"
        "\r\n"
    ).arg(safeTitle).arg(bodyBytes.size()).toUtf8();
    socket->write(resp);
    socket->write(bodyBytes);
    socket->flush();
    socket->disconnectFromHost();
}

static QByteArray exportHtmlForChat(const QJsonObject& chat) {
    const QString title = chat["title"].toString("Chat").toHtmlEscaped();
    QString html = "<!doctype html><meta charset=\"utf-8\"><title>" + title + "</title><h1>" + title + "</h1>";
    for (const QJsonValue& v : chat["messages"].toArray()) {
        const QJsonObject msg = v.toObject();
        QString text;
        if (msg["content"].isArray()) {
            for (const QJsonValue& pv : msg["content"].toArray()) {
                const QJsonObject part = pv.toObject();
                if (part["type"].toString() == "text") text += part["text"].toString() + "\\n";
                else if (part["type"].toString() == "image_url") text += "[image]\\n";
            }
        } else text = msg["content"].toString();
        if (!text.isEmpty()) html += "<section><h3>" + msg["role"].toString().toHtmlEscaped() + "</h3><pre>" + text.toHtmlEscaped() + "</pre></section>";
    }
    return html.toUtf8();
}

void WebServer::routeChatExportBundle(const QString& chatId, const QString& format, QTcpSocket* socket) {
    const QJsonObject chat = chatGet(chatId);
    if (chat.isEmpty()) { sendJson(socket, 404, {{"error", "chat not found"}}); return; }
    QString safe = chat["title"].toString("chat"); safe.remove(QRegularExpression("[^a-zA-Z0-9 _-]")); safe = safe.trimmed().left(50); if (safe.isEmpty()) safe = "chat";
    if (format == "html") { sendResponse(socket, 200, "text/html; charset=utf-8", exportHtmlForChat(chat)); return; }
    if (format == "zip") {
        // Minimal standards-compliant stored ZIP containing index.html.
        const QByteArray data = exportHtmlForChat(chat), name = "index.html";
        auto u16=[](quint16 v){ QByteArray b; b.append(char(v)); b.append(char(v>>8)); return b; };
        auto u32=[](quint32 v){ QByteArray b; for(int i=0;i<4;++i){b.append(char(v));v>>=8;} return b; };
        quint32 crc=0xffffffffu; for(unsigned char c:data){crc^=c;for(int i=0;i<8;++i)crc=(crc>>1)^(0xedb88320u&-(crc&1));} crc^=0xffffffffu;
        QByteArray zip=QByteArray::fromHex("504b0304")+u16(20)+u16(0)+u16(0)+u32(crc)+u32(data.size())+u32(data.size())+u16(name.size())+u16(0)+name+data;
        quint32 central=zip.size(); zip+=QByteArray::fromHex("504b0102")+u16(20)+u16(20)+u16(0)+u16(0)+u32(crc)+u32(data.size())+u32(data.size())+u16(name.size())+u16(0)+u16(0)+u16(0)+u16(0)+u32(0)+u32(0)+name;
        zip+=QByteArray::fromHex("504b0506")+u16(0)+u16(0)+u16(1)+u16(1)+u32(zip.size()-central)+u32(central)+u16(0);
        QByteArray hdr=QString("HTTP/1.1 200 OK\\r\\nContent-Type: application/zip\\r\\nContent-Disposition: attachment; filename=\\\"%1.zip\\\"\\r\\nContent-Length: %2\\r\\nConnection: close\\r\\n\\r\\n").arg(safe).arg(zip.size()).toUtf8(); socket->write(hdr); socket->write(zip); socket->flush(); socket->disconnectFromHost(); return;
    }
    sendJson(socket, 400, {{"error", "format must be html or zip"}});
}

void WebServer::routeChatRename(const QString& chatId,
                                 const HttpRequest& req, QTcpSocket* socket) {
    QJsonObject body = bodyJson(req);
    const QString newTitle = body["title"].toString().trimmed();
    if (newTitle.isEmpty()) {
        sendJson(socket, 400, {{"error","empty title"}});
        return;
    }
    QJsonObject chat = chatGet(chatId);
    if (chat.isEmpty()) {
        sendJson(socket, 404, {{"error","chat not found"}});
        return;
    }
    // "model" when the client saves an unedited generated title; anything a
    // person typed is "user", which Bulk Rename never overwrites.
    const QString source = body["source"].toString() == kTitleSourceModel ? kTitleSourceModel
                                                                          : kTitleSourceUser;
    chat["title"] = newTitle;
    chat["title_source"] = source;
    chatSave(chat);
    sendJson(socket, 200, {{"status","ok"},{"title",newTitle}});
}

// Suggest a title with the configured model. Does not save it.
void WebServer::routeChatGenerateTitle(const QString& chatId,
                                       const HttpRequest&, QTcpSocket* socket) {
    QJsonObject chat = chatGet(chatId);
    if (chat.isEmpty()) {
        sendJson(socket, 404, {{"error","chat not found"}});
        return;
    }
    sendJsonAsync(socket, [chat]() -> std::pair<int, QJsonObject> {
        const TitleResult r = generateTitle(configLoad(), chat);
        if (r.ok()) return {200, {{"title", r.title}}};
        return {r.unusable ? 400 : 502, {{"error", r.error}}};
    });
}

// Sidebar chat search (Enter in the search box): every result at once, as
// {"results": [...], "truncated": bool} -- same shape as the Python edition.
// Scans chat files, so it runs off the (single) server thread.
void WebServer::routeSearch(const HttpRequest& req, QTcpSocket* socket) {
    const int q = req.path.indexOf('?');
    const QString query = q < 0 ? QString()
        : QUrlQuery(req.path.mid(q + 1)).queryItemValue("q", QUrl::FullyDecoded);
    sendJsonAsync(socket, [query]() -> std::pair<int, QJsonObject> {
        QJsonArray results;
        bool truncated = false;
        ChatSearch::run(query, ChatSearch::kMaxResults, [&](const QJsonObject& event) {
            if (event["type"] == "result") results.append(event);
            else if (event["type"] == "done") truncated = event["truncated"].toBool();
            return true;
        });
        return {200, {{"results", results}, {"truncated", truncated}}};
    });
}

void WebServer::sendJsonAsync(QTcpSocket* socket,
                              std::function<std::pair<int, QJsonObject>()> work) {
    QPointer<WebServer> self(this);
    QPointer<QTcpSocket> sock(socket);
    QThread* thread = QThread::create([self, sock, work]() {
        const auto result = work();
        QMetaObject::invokeMethod(QCoreApplication::instance(), [self, sock, result]() {
            if (self && sock) self->sendJson(sock, result.first, result.second);
        }, Qt::QueuedConnection);
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

// Delete the last N raw messages (default 1) from the chat -- the
// context-pruning "undo" button, repeatable all the way to an empty chat.
// Refused while a turn is in flight for this chat, since popping messages
// out from under an in-progress WebChatWorker (which holds its own
// snapshot mid-run) would race with the worker's own saves.
void WebServer::routeChatRedact(const QString& chatId,
                                const HttpRequest& req, QTcpSocket* socket) {
    if (m_workers.contains(chatId)) {
        sendJson(socket, 409, {{"error","Cannot redact while a response is in progress"}});
        return;
    }

    QJsonObject body = bodyJson(req);
    int n = 1;
    if (body.contains("count")) {
        QJsonValue v = body["count"];
        if (v.isDouble()) {
            n = v.toInt(-1);
        } else {
            sendJson(socket, 400, {{"error","count must be an integer"}});
            return;
        }
    }
    if (n < 1) {
        sendJson(socket, 400, {{"error","count must be an integer"}});
        return;
    }

    QJsonObject chat = chatGet(chatId);
    if (chat.isEmpty()) {
        sendJson(socket, 404, {{"error","Chat not found"}});
        return;
    }

    QJsonArray msgs = chat["messages"].toArray();
    int before = msgs.size();
    for (int i = 0; i < n && !msgs.isEmpty(); ++i)
        msgs = messagesRedactLast(msgs);
    chat["messages"] = msgs;
    chatSave(chat);

    sendJson(socket, 200, {
        {"status","ok"},
        {"removed", before - msgs.size()},
        {"message_count", msgs.size()}
    });
}

// ── Tasks (prompt templates) ────────────────────────────────────────
// Chat-independent: same store (tasks.json) as the GUI's Tasks dialog. The
// client fills placeholders, renders here, then feeds the result through
// the normal /send path.

void WebServer::routeTasks(QTcpSocket* socket) {
    QJsonArray tasks = tasksLoad();
    QJsonArray out;
    for (const QJsonValue& v : tasks) {
        QJsonObject t = v.toObject();
        QJsonArray placeholders;
        for (const QString& p : extractPlaceholders(t["template"].toString()))
            placeholders.append(p);
        out.append(QJsonObject{
            {"id", t["id"]},
            {"title", t["title"]},
            {"template", t["template"]},
            {"placeholders", placeholders}
        });
    }
    sendJson(socket, 200, {{"tasks", out}});
}

void WebServer::routeTasksRender(const HttpRequest& req, QTcpSocket* socket) {
    QJsonObject body = bodyJson(req);
    QString id = body["id"].toString();
    QJsonObject task = taskGet(id);
    if (task.isEmpty()) {
        sendJson(socket, 404, {{"error","Task not found"}});
        return;
    }

    QJsonValue valuesRaw = body["values"];
    if (!valuesRaw.isObject() && !valuesRaw.isUndefined() && !valuesRaw.isNull()) {
        sendJson(socket, 400, {{"error","values must be an object"}});
        return;
    }
    QMap<QString, QString> values;
    QJsonObject valuesObj = valuesRaw.toObject();
    for (auto it = valuesObj.begin(); it != valuesObj.end(); ++it)
        values[it.key()] = it.value().toString();

    QString prompt = renderTaskTemplate(task["template"].toString(), values).trimmed();
    sendJson(socket, 200, {{"prompt", prompt}});
}

void WebServer::routeChatCommand(const QString& chatId,
                                  const HttpRequest& req, QTcpSocket* socket) {
    QJsonObject body = bodyJson(req);
    const QString cmdText = body["command"].toString().trimmed();
    if (!cmdText.startsWith('/')) {
        sendJson(socket, 400, {{"error","Not a command"}});
        return;
    }

    const QStringList parts = cmdText.split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
    const QString cmd = parts[0].toLower();
    const QStringList args = parts.mid(1);

    Config cfg = configLoad();

    if (cmd == "/yolo") {
        const QStringList modes = {"none", "safe", "all"};
        QString newMode;
        if (!args.isEmpty() && modes.contains(args[0].toLower())) {
            newMode = args[0].toLower();
        } else {
            int idx = modes.indexOf(cfg.toolConfirmation);
            newMode = modes[(idx + 1) % 3];
        }
        cfg.toolConfirmation = newMode;
        configSave(cfg);
        const QString label = newMode == "all" ? "YOLO" : newMode == "safe" ? "Safe" : "Confirm All";
        sendJson(socket, 200, {
            {"type","config"},
            {"message","Tool Confirmation: " + label},
            {"config", QJsonObject{{"model",cfg.model},{"tool_confirmation",newMode}}}
        });
        return;
    }

    if (cmd == "/model" && !args.isEmpty()) {
        cfg.model = args[0];
        configSave(cfg);
        sendJson(socket, 200, {
            {"type","config"},
            {"message","Model: " + cfg.model},
            {"config", QJsonObject{{"model",cfg.model},{"tool_confirmation",cfg.toolConfirmation}}}
        });
        return;
    }

    if (cmd == "/new") {
        QJsonObject chat = chatCreate("New Chat");
        sendJson(socket, 200, {{"type","redirect"},{"url","/chat/" + chat["id"].toString()}});
        return;
    }

    if (cmd == "/export") {
        sendJson(socket, 200, {{"type","redirect"},{"url","/chat/" + chatId + "/export"}});
        return;
    }

    if (cmd == "/rename" && !args.isEmpty()) {
        const QString newTitle = args.join(' ');
        QJsonObject chat = chatGet(chatId);
        if (!chat.isEmpty()) {
            chat["title"] = newTitle;
            chat["title_source"] = kTitleSourceUser;
            chatSave(chat);
            sendJson(socket, 200, {{"type","rename"},{"title",newTitle}});
            return;
        }
    }

    if (cmd == "/title") {
        QJsonObject chat = chatGet(chatId);
        if (!chat.isEmpty()) {
            sendJsonAsync(socket, [chatId, chat]() -> std::pair<int, QJsonObject> {
                const TitleResult r = generateTitle(configLoad(), chat);
                if (!r.ok())
                    return {200, {{"type","message"},
                                  {"message","Couldn't generate a title: " + r.error}}};
                chatSetTitle(chatId, r.title, kTitleSourceModel);
                return {200, {{"type","rename"},{"title",r.title}}};
            });
            return;
        }
    }

    if (cmd == "/help") {
        sendJson(socket, 200, {{"type","message"},{"message",
            "Slash commands: /new /yolo [none|safe|all] /model <name> "
            "/rename <title> /title /export /help"}});
        return;
    }

    sendJson(socket, 200, {{"type","message"},
                           {"message","Unknown command: " + cmd + ". Try /help."}});
}

void WebServer::routeModels(QTcpSocket* socket) {
    Config cfg = configLoad();
    QString baseUrl = cfg.baseUrl;
    while (baseUrl.endsWith('/')) baseUrl.chop(1);

    QNetworkAccessManager nam;
    QNetworkRequest request(QUrl(baseUrl + "/models"));
    request.setRawHeader("Authorization", ("Bearer " + cfg.apiKey).toUtf8());
    request.setRawHeader("api-key", cfg.apiKey.toUtf8());
    request.setRawHeader("User-Agent", cfg.userAgent.toUtf8());

    QNetworkReply* reply = nam.get(request);
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    timeout.start(10000);
    loop.exec();

    if (!reply->isFinished()) {
        reply->abort();
        reply->deleteLater();
        sendJson(socket, 502, {{"error","timed out fetching models"}});
        return;
    }
    if (reply->error() != QNetworkReply::NoError) {
        QString err = reply->errorString();
        reply->deleteLater();
        sendJson(socket, 502, {{"error",err}});
        return;
    }

    QJsonObject data = QJsonDocument::fromJson(reply->readAll()).object();
    reply->deleteLater();

    QStringList ids;
    for (const QJsonValue& v : data["data"].toArray()) {
        const QString id = v.toObject()["id"].toString();
        if (!id.isEmpty()) ids << id;
    }
    ids.sort();
    sendJson(socket, 200, {{"models", QJsonArray::fromStringList(ids)}});
}

// ── File serving for local images ──────────────────────────────────

void WebServer::routeAttachment(const HttpRequest& req, QTcpSocket* socket) {
    const QStringList parts = req.path.split('?', Qt::SkipEmptyParts).first().split('/', Qt::SkipEmptyParts);
    if (parts.size() != 3) { sendJson(socket, 400, {{"error","invalid attachment"}}); return; }
    const QString id = "sha256:" + parts[1];
    const QString name = parts[2] == "thumbnail" ? "thumbnail-256-v1.jpg" : parts[2] == "display" ? "image-display-v1.jpg" : QString();
    if (!attachmentIdIsValid(id) || name.isEmpty()) { sendJson(socket, 400, {{"error","invalid attachment"}}); return; }
    QFile file(attachmentDerivativePath(id, name));
    if (!file.open(QIODevice::ReadOnly)) { sendJson(socket, 404, {{"error","attachment not found"}}); return; }
    QByteArray data = file.readAll();
    QByteArray resp = QString("HTTP/1.1 200 OK\\r\\nContent-Type: image/jpeg\\r\\nX-Content-Type-Options: nosniff\\r\\nCache-Control: private, no-store\\r\\nContent-Length: %1\\r\\nConnection: close\\r\\n\\r\\n").arg(data.size()).toUtf8();
    socket->write(resp); socket->write(data); socket->flush(); socket->disconnectFromHost();
}


void WebServer::routeFile(const HttpRequest& req, QTcpSocket* socket) {
    // Extract the 'path' query parameter
    QString rawPath;
    int qPos = req.path.indexOf('?');
    if (qPos >= 0) {
        QString query = req.path.mid(qPos + 1);
        for (const QString& pair : query.split('&')) {
            int eq = pair.indexOf('=');
            if (eq >= 0 && pair.left(eq) == "path") {
                rawPath = urlDecode(pair.mid(eq + 1).toUtf8());
                break;
            }
        }
    }

    if (rawPath.isEmpty()) {
        sendJson(socket, 400, {{"error","Missing path parameter"}});
        return;
    }

    // Expand ~ to home directory
    if (rawPath.startsWith('~')) {
        rawPath = QDir::homePath() + rawPath.mid(1);
    }

    QFileInfo fi(rawPath);
    QString canonical = fi.canonicalFilePath();

    if (canonical.isEmpty() || !QFile::exists(canonical)) {
        sendJson(socket, 404, {{"error","File not found"}});
        return;
    }

    // Security: only serve files under allowed directories
    QString home = QDir::homePath();
    QStringList allowed = {
        home + "/Pictures",
        home + "/Downloads",
        home + "/Desktop",
        "/tmp",
    };

    bool ok = false;
    for (const QString& root : allowed) {
        QFileInfo rootFi(root);
        QString rootCanon = rootFi.canonicalFilePath();
        if (canonical == rootCanon || canonical.startsWith(rootCanon + "/")) {
            ok = true;
            break;
        }
    }

    if (!ok) {
        sendJson(socket, 403, {{"error","Access denied"}});
        return;
    }

    // Guess MIME type
    QString mime = "image/png"; // default
    if (canonical.endsWith(".jpg", Qt::CaseInsensitive) || canonical.endsWith(".jpeg", Qt::CaseInsensitive))
        mime = "image/jpeg";
    else if (canonical.endsWith(".gif", Qt::CaseInsensitive))
        mime = "image/gif";
    else if (canonical.endsWith(".webp", Qt::CaseInsensitive))
        mime = "image/webp";
    else if (canonical.endsWith(".svg", Qt::CaseInsensitive))
        mime = "image/svg+xml";
    else if (canonical.endsWith(".bmp", Qt::CaseInsensitive))
        mime = "image/bmp";

    QFile file(canonical);
    if (!file.open(QIODevice::ReadOnly)) {
        sendJson(socket, 500, {{"error","Cannot read file"}});
        return;
    }

    QByteArray data = file.readAll();
    file.close();

    QByteArray resp = QString(
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: %1\r\n"
        "Content-Length: %2\r\n"
        "Connection: close\r\n"
        "\r\n"
    ).arg(mime).arg(data.size()).toUtf8();
    socket->write(resp);
    socket->write(data);
    socket->flush();
    socket->disconnectFromHost();
}

void WebServer::routeSettings(const HttpRequest& req, QTcpSocket* socket) {
    if (req.method == "POST") {
        const QHash<QString, QString>& f = req.form;
        Config cfg = configLoad();
        if (f.contains("base_url"))          cfg.baseUrl          = f["base_url"];
        if (f.contains("api_key") && !f["api_key"].isEmpty())
                                             cfg.apiKey           = f["api_key"];
        if (f.contains("model"))             cfg.model            = f["model"];
        if (f.contains("system_message"))    cfg.systemMessage    = f["system_message"];
        if (f.contains("tool_confirmation")) cfg.toolConfirmation = f["tool_confirmation"];
        // Provider-view timestamps; anything outside the three modes is ignored.
        if (f.contains("timestamps_in_provider_view")) {
            const QString ts = f["timestamps_in_provider_view"];
            if (ts == "off" || ts == "tools" || ts == "tools+user") cfg.timestampsInProviderView = ts;
        }
        // Shared with the desktop app; anything but the three modes is ignored.
        if (f.contains("theme_mode")) {
            const QString mode = f["theme_mode"];
            if (mode == "system" || mode == "light" || mode == "dark") cfg.themeMode = mode;
        }
        if (f.contains("reasoning_effort"))   cfg.reasoningEffort  = f["reasoning_effort"];
        if (f.contains("user_agent"))        cfg.userAgent        = f["user_agent"];
        cfg.preserveReasoning = f.contains("preserve_reasoning");
        if (f.contains("llm_timeout"))        cfg.llmTimeout       = f["llm_timeout"].toInt();
        if (f.contains("tool_timeout"))      cfg.toolTimeout      = f["tool_timeout"].toInt();
        if (f.contains("tool_output_max_chars")) cfg.toolOutputMaxChars = f["tool_output_max_chars"].toInt();
        if (f.contains("download_max_mb"))       cfg.downloadMaxMb       = f["download_max_mb"].toInt();
        if (f.contains("context_keep_turns")) cfg.contextKeepTurns = qMax(0, f["context_keep_turns"].toInt());
        if (f.contains("attachment_context_keep_turns")) cfg.attachmentContextKeepTurns = qMax(0, f["attachment_context_keep_turns"].toInt());
        if(f.contains("compaction_mode")){
            QString selected=f.value("compaction_model",f.value("model"));bool ok=true;
            quint64 window=f["compaction_mode"]=="explicit"?f.value("compaction_window").toULongLong(&ok):0;
            bool percentOk;int percent=f.value("compact_at_percent",QString::number(cfg.compactAtPercent)).toInt(&percentOk);
            QString error;
            if(selected!=cfg.model||!ok||!percentOk||!setCompactionPolicy(cfg,selected,f["compaction_mode"],window,percent,error)){
                sendResponse(socket,400,"text/plain; charset=utf-8",error.isEmpty()?QByteArray("Invalid compaction settings or model mismatch"):error.toUtf8());return;
            }
        }
        configSave(cfg);
        sendRedirect(socket, "/settings?saved=1");
    } else {
        sendResponse(socket, 200, "text/html; charset=utf-8", renderSettingsPage());
    }
}

void WebServer::routeAbout(QTcpSocket* socket) {
    sendResponse(socket, 200, "text/html; charset=utf-8", renderAboutPage());
}

// ── SSE push ─────────────────────────────────────────────────────────

QJsonObject midTurnCumulativeUsage(const QJsonObject& base, const QJsonObject& turn) {
    return QJsonObject{
        {"prompt_tokens",     base["prompt_tokens"].toInt()     + turn["prompt_tokens"].toInt()},
        {"completion_tokens", base["completion_tokens"].toInt() + turn["completion_tokens"].toInt()},
        {"total_tokens",      base["total_tokens"].toInt()      + turn["total_tokens"].toInt()},
    };
}

QByteArray WebServer::formatSseEvent(int id, const QJsonObject& event) {
    return QString("id: %1\ndata: %2\n\n")
        .arg(id)
        .arg(QString::fromUtf8(QJsonDocument(event).toJson(QJsonDocument::Compact)))
        .toUtf8();
}

QByteArray WebServer::replayEvents(const QString& chatId, int after, bool hasCursor) const {
    const auto log = m_eventQueue.value(chatId);
    const int eventBase = m_eventBase.value(chatId, 0);
    int startId = eventBase;
    if (hasCursor) {
        startId = qMax(eventBase, after + 1);
    } else if (m_workerDone.value(chatId, false)) {
        // Persisted chat history already renders prior progress on a fresh
        // page load, so a completed log need only provide its terminal event.
        startId = qMax(eventBase, eventBase + log.size() - 1);
    }

    QByteArray replay;
    for (int i = startId - eventBase; i < log.size(); ++i)
        replay += formatSseEvent(eventBase + i, log[i]);
    return replay;
}

#ifdef PENGY_UNIT_TEST
QByteArray WebServer::testReplay(const QString& chatId, int after) const {
    return replayEvents(chatId, after, after >= 0);
}

void WebServer::testCleanupCompleted(const QString& chatId) {
    m_eventQueue.remove(chatId);
    m_eventBase.remove(chatId);
    m_workerDone.remove(chatId);
    m_completedAt.remove(chatId);
}
#endif

void WebServer::pushSse(const QString& chatId, const QJsonObject& event) {
    // Active logs are bounded defensively. A normal task produces only a
    // small number of events; retaining the newest events prevents an
    // unresponsive producer from consuming unbounded memory.
    constexpr int kMaxActiveLogEvents = 1000;
    auto& log = m_eventQueue[chatId];
    int& eventBase = m_eventBase[chatId];
    int eventId = eventBase + log.size();
    log.append(event);
    if (log.size() > kMaxActiveLogEvents) {
        log.removeFirst();
        ++eventBase;
    }

    QByteArray data = formatSseEvent(eventId, event);
    const auto& clients = m_sse.value(chatId);
    // The worker's prompt lease keys on the attached-viewer count.
    if (auto* w = m_workers.value(chatId)) w->setViewers(clients.size());
    for (auto* sock : clients) {
        if (sock->isOpen()) {
            if (!m_sseRetrySent.contains(sock)) {
                m_sseRetrySent.insert(sock);
                sock->write("retry: 1000\n\n");
            }
            sock->write(data);
            sock->flush();
        }
    }
}

void WebServer::scheduleCompletedLogCleanup(const QString& chatId, qint64 completedAt) {
    constexpr int kReplayGraceMs = 10 * 60 * 1000;
    QTimer::singleShot(kReplayGraceMs, this, [this, chatId, completedAt]() {
        // A newer task may have reused this chat ID in the meantime.
        if (m_completedAt.value(chatId) != completedAt)
            return;
        m_eventQueue.remove(chatId);
        m_eventBase.remove(chatId);
        m_workerDone.remove(chatId);
        m_completedAt.remove(chatId);
    });
}

// ── Template rendering ────────────────────────────────────────────────

static QString safeJs(const QByteArray& json) {
    // Prevent </script> from closing the script tag
    return QString::fromUtf8(json).replace("</", "<\\/");
}

// The configured theme mode, validated; "system" is resolved client-side.
static QString themeMode(const Config& cfg) {
    return (cfg.themeMode == "light" || cfg.themeMode == "dark") ? cfg.themeMode : QStringLiteral("system");
}

// Fill in the parts every page shares: the theme (an explicit light/dark is
// rendered here so it works without JS; theme-head.html resolves "system"),
// and the sidebar chat search and search-hit reveal scripts.  All three files
// are shared verbatim with the Rust edition (and match Python's templates).
// Done before any chat data is substituted, so text inside a chat can never
// be taken for a placeholder.
static QString withSharedParts(QString html) {
    for (const auto& [placeholder, file] : {std::pair{"{{THEME_HEAD}}", "theme-head.html"},
                                            std::pair{"{{CHAT_SEARCH_JS}}", "chat-search.js"},
                                            std::pair{"{{SEARCH_HITS_JS}}", "search-hits.js"}}) {
        QFile f(QStringLiteral(":/web/templates/") + file);
        if (f.open(QIODevice::ReadOnly)) html.replace(placeholder, QString::fromUtf8(f.readAll()));
    }
    const QString mode = themeMode(configLoad());
    html.replace("{{THEME_MODE}}", mode);
    html.replace("{{BS_THEME}}", mode == "dark" ? "dark" : "light");
    return html;
}

QByteArray WebServer::renderChatPage(const QString& chatId) {
    QFile f(":/web/templates/chat.html");
    if (!f.open(QIODevice::ReadOnly)) return "<h1>Template missing</h1>";
    QString html = withSharedParts(QString::fromUtf8(f.readAll()));

    Config cfg = configLoad();
    QJsonObject chat = chatGet(chatId);
    // Sidebar summaries only — this is serialised into the page, so sending
    // every message of every chat to the browser is pure waste.
    QJsonArray chats = chatsLoadIndex();

    html.replace("{{CHAT_ID}}",          chatId);
    html.replace("{{CHAT_TITLE}}",       chat["title"].toString().toHtmlEscaped());
    html.replace("{{MODEL}}",            cfg.model.toHtmlEscaped());
    html.replace("{{TOOL_CONFIRMATION}}",cfg.toolConfirmation.toHtmlEscaped());
    html.replace("{{MESSAGES_JSON}}",
        safeJs(QJsonDocument(chat["messages"].toArray()).toJson(QJsonDocument::Compact)));
    html.replace("{{CHATS_JSON}}",
        safeJs(QJsonDocument(chats).toJson(QJsonDocument::Compact)));
    html.replace("{{CUMULATIVE_TOKENS}}",
        QString::number(chat["usage"].toObject()["total_tokens"].toInt()));

    return html.toUtf8();
}

QByteArray WebServer::renderSettingsPage() {
    QFile f(":/web/templates/settings.html");
    if (!f.open(QIODevice::ReadOnly)) return "<h1>Template missing</h1>";
    QString html = withSharedParts(QString::fromUtf8(f.readAll()));

    Config cfg = configLoad();
    QJsonArray chats = chatsLoadIndex();

    QJsonObject policy{{"context_window",qint64(cfg.contextWindow)},{"context_windows",cfg.contextWindows},{"context_window_modes",cfg.contextWindowModes},{"context_window_auto",cfg.contextWindowAuto}};
    html.replace("{{COMPACTION_JSON}}",safeJs(QJsonDocument(policy).toJson(QJsonDocument::Compact)));
    html.replace("{{COMPACT_PERCENT}}",QString::number(cfg.compactAtPercent));
    html.replace("{{BASE_URL}}",         cfg.baseUrl.toHtmlEscaped());
    html.replace("{{API_KEY_STATUS}}",   cfg.apiKey.isEmpty() ? "not set" : "set");
    html.replace("{{MODEL}}",            cfg.model.toHtmlEscaped());
    html.replace("{{SYSTEM_MESSAGE}}",   cfg.systemMessage.toHtmlEscaped());
    html.replace("{{LLM_TIMEOUT}}",     QString::number(cfg.llmTimeout));
    html.replace("{{TOOL_TIMEOUT}}",     QString::number(cfg.toolTimeout));
    html.replace("{{TOOL_OUTPUT_MAX}}",  QString::number(cfg.toolOutputMaxChars));
    html.replace("{{DOWNLOAD_MAX}}",      QString::number(cfg.downloadMaxMb));
    html.replace("{{CONTEXT_KEEP_TURNS}}",QString::number(cfg.contextKeepTurns));
    html.replace("{{USER_AGENT}}",       cfg.userAgent.toHtmlEscaped());
    html.replace("{{CHATS_JSON}}",
        safeJs(QJsonDocument(chats).toJson(QJsonDocument::Compact)));
    html.replace("{{TC_NONE}}",  cfg.toolConfirmation == "none"  ? "selected" : "");
    // Unknown stored value highlights the shipped default rather than nothing.
    {
        const QString ts = (cfg.timestampsInProviderView == "off" ||
                            cfg.timestampsInProviderView == "tools" ||
                            cfg.timestampsInProviderView == "tools+user")
            ? cfg.timestampsInProviderView : QStringLiteral("tools");
        html.replace("{{TS_OFF}}",        ts == "off"        ? "selected" : "");
        html.replace("{{TS_TOOLS}}",      ts == "tools"      ? "selected" : "");
        html.replace("{{TS_TOOLS_USER}}", ts == "tools+user" ? "selected" : "");
    }
    html.replace("{{TC_SAFE}}",  cfg.toolConfirmation == "safe"  ? "selected" : "");
    html.replace("{{TC_ALL}}",   cfg.toolConfirmation == "all"   ? "selected" : "");
    html.replace("{{THEME_SYSTEM}}", themeMode(cfg) == "system" ? "selected" : "");
    html.replace("{{THEME_LIGHT}}",  themeMode(cfg) == "light"  ? "selected" : "");
    html.replace("{{THEME_DARK}}",   themeMode(cfg) == "dark"   ? "selected" : "");
    html.replace("{{REASONING_DEFAULT}}", cfg.reasoningEffort.isEmpty() ? "selected" : "");
    html.replace("{{REASONING_NONE}}",    cfg.reasoningEffort == "none" ? "selected" : "");
    html.replace("{{REASONING_LOW}}",     cfg.reasoningEffort == "low" ? "selected" : "");
    html.replace("{{REASONING_MEDIUM}}",  cfg.reasoningEffort == "medium" ? "selected" : "");
    html.replace("{{REASONING_HIGH}}",    cfg.reasoningEffort == "high" ? "selected" : "");
    html.replace("{{REASONING_XHIGH}}",   cfg.reasoningEffort == "xhigh" ? "selected" : "");
    html.replace("{{REASONING_MAX}}",     cfg.reasoningEffort == "max" ? "selected" : "");
    html.replace("{{PRESERVE_REASONING}}", cfg.preserveReasoning ? "checked" : "");

    return html.toUtf8();
}

QByteArray WebServer::renderAboutPage() {
    QFile f(":/web/templates/about.html");
    if (!f.open(QIODevice::ReadOnly)) return "<h1>Template missing</h1>";
    QString html = withSharedParts(QString::fromUtf8(f.readAll()));

    QJsonArray chats = chatsLoadIndex();

    html.replace("{{EDITION_LINE}}",  pengyEditionLine("C++").toHtmlEscaped());
    html.replace("{{GITHUB_URL}}",    kPengyGithubUrl.toHtmlEscaped());
    html.replace("{{WEBSITE_URL}}",   kPengyWebsiteUrl.toHtmlEscaped());
    html.replace("{{DESCRIPTION}}",   kPengyDescription.toHtmlEscaped());
    html.replace("{{CATBEE_BLURB}}",  kCatbeeBlurb.toHtmlEscaped());
    html.replace("{{CATBEE_URL}}",    kCatbeeUrl.toHtmlEscaped());
    html.replace("{{COPYRIGHT}}",     pengyCopyrightLine().toHtmlEscaped());
    html.replace("{{LICENSE_NAME}}",  kPengyLicenseName.toHtmlEscaped());
    html.replace("{{LICENSE_URL}}",   kPengyLicenseUrl.toHtmlEscaped());
    html.replace("{{CHATS_JSON}}",
        safeJs(QJsonDocument(chats).toJson(QJsonDocument::Compact)));

    return html.toUtf8();
}

// ── HTTP helpers ──────────────────────────────────────────────────────

void WebServer::sendResponse(QTcpSocket* socket, int status,
                              const QString& contentType, const QByteArray& body) {
    static const auto statusText = [](int s) -> const char* {
        switch (s) {
            case 200: return "OK";
            case 302: return "Found";
            case 400: return "Bad Request";
            case 404: return "Not Found";
            case 502: return "Bad Gateway";
            default:  return "Internal Server Error";
        }
    };
    QByteArray resp = QString(
        "HTTP/1.1 %1 %2\r\n"
        "Content-Type: %3\r\n"
        "Content-Length: %4\r\n"
        "Connection: close\r\n"
        "\r\n"
    ).arg(status).arg(statusText(status))
     .arg(contentType).arg(body.size())
     .toUtf8();
    socket->write(resp);
    socket->write(body);
    socket->flush();
    socket->disconnectFromHost();
}

void WebServer::sendJson(QTcpSocket* socket, int status, const QJsonObject& obj) {
    sendResponse(socket, status, "application/json",
                 QJsonDocument(obj).toJson(QJsonDocument::Compact));
}

void WebServer::sendRedirect(QTcpSocket* socket, const QString& location) {
    QByteArray resp = QString(
        "HTTP/1.1 302 Found\r\n"
        "Location: %1\r\n"
        "Content-Length: 0\r\n"
        "Connection: close\r\n"
        "\r\n"
    ).arg(location).toUtf8();
    socket->write(resp);
    socket->flush();
    socket->disconnectFromHost();
}

// ── Request parsing ───────────────────────────────────────────────────

HttpRequest WebServer::parseRequest(const QByteArray& data) {
    HttpRequest req;
    int headerEnd = data.indexOf("\r\n\r\n");
    QByteArray headerPart = headerEnd >= 0 ? data.left(headerEnd) : data;
    req.body = headerEnd >= 0 ? data.mid(headerEnd + 4) : QByteArray();

    const QList<QByteArray> lines = headerPart.split('\n');
    if (lines.isEmpty()) return req;

    const QList<QByteArray> rl = lines[0].trimmed().split(' ');
    if (rl.size() >= 2) {
        req.method = QString::fromUtf8(rl[0]).toUpper();
        req.path   = QString::fromUtf8(rl[1]);
    }

    for (int i = 1; i < lines.size(); i++) {
        const QByteArray line = lines[i].trimmed();
        int colon = line.indexOf(':');
        if (colon < 0) continue;
        req.headers[QString::fromUtf8(line.left(colon)).trimmed().toLower()] =
            QString::fromUtf8(line.mid(colon + 1)).trimmed();
    }

    const QString ct = req.headers.value("content-type");
    if (ct.startsWith("application/x-www-form-urlencoded"))
        req.form = parseForm(req.body);

    return req;
}

QHash<QString, QString> WebServer::parseForm(const QByteArray& body) {
    QHash<QString, QString> result;
    for (const QByteArray& pair : body.split('&')) {
        int eq = pair.indexOf('=');
        if (eq < 0) continue;
        result[urlDecode(pair.left(eq))] = urlDecode(pair.mid(eq + 1));
    }
    return result;
}

QString WebServer::urlDecode(const QByteArray& s) {
    QByteArray tmp = s;
    tmp.replace('+', ' ');
    return QUrl::fromPercentEncoding(tmp);
}

QJsonObject WebServer::bodyJson(const HttpRequest& req) {
    if (req.body.isEmpty()) return {};
    return QJsonDocument::fromJson(req.body).object();
}
