#include "chatworker.h"
#include "llmclient.h"
#include "tools.h"
#include <QThread>
#include <QJsonDocument>

ChatWorker::ChatWorker(QObject* parent) : QObject(parent) {}

void ChatWorker::start(const QString& baseUrl, const QString& apiKey,
                       const QString& model, const QJsonArray& messages,
                       const QString& toolConfirmation, const QString& reasoningEffort,
                       bool preserveReasoning, int llmTimeout,
                       const QString& timestampsInProviderView, bool stream) {
    m_baseUrl           = baseUrl;
    m_apiKey            = apiKey;
    m_model             = model;
    m_messages          = messages;
    m_toolConfirmation  = toolConfirmation;
    m_reasoningEffort   = reasoningEffort;
    m_preserveReasoning = preserveReasoning;
    m_llmTimeout        = llmTimeout;
    m_timestampsInProviderView = timestampsInProviderView;
    m_stream            = stream;
    m_cancelled         = false;

    {
        QMutexLocker lock(&m_mutex);
        m_confirmState = ConfirmState{};
    }
    {
        QMutexLocker lock(&m_sudoMutex);
        m_sudoPending = false;
        m_sudoPassword.clear();
    }

    // Install a per-run sudo password provider that blocks on QWaitCondition.
    // Scoped to this worker's ToolContext so concurrent tabs never clobber
    // one another's provider or cached password.
    m_toolContext.setSudoProvider([this](const QString& host) -> QString {
        QMutexLocker lock(&m_sudoMutex);
        m_sudoHost    = host;
        m_sudoPending = true;
        // Wait for main thread to provide password or cancel
        while (m_sudoPending && !m_cancelled) {
            m_sudoCond.wait(&m_sudoMutex);
        }
        if (m_cancelled) return QString();
        return m_sudoPassword;
    });

    auto* thread = QThread::create([this] {
        LlmParams params;
        params.baseUrl = m_baseUrl;
        params.apiKey = m_apiKey;
        params.model = m_model;
        params.messages = m_messages;
        params.toolConfirmation = m_toolConfirmation;
        params.reasoningEffort = m_reasoningEffort;
        params.preserveReasoning = m_preserveReasoning;
        params.llmTimeout = m_llmTimeout;
        params.stream = m_stream;
        params.toolContext = &m_toolContext;
        params.recovery = recoveryOptions;
        params.timestampsInProviderView = m_timestampsInProviderView;

        LlmClient::EventFn onEvent = [this](const QJsonObject& ev) {
            if (m_cancelled) return;
            emit eventReceived(QJsonDocument(ev).toJson(QJsonDocument::Compact));
        };

        LlmClient::CancelFn isCancelled = [this]() -> bool {
            return m_cancelled;
        };

        LlmClient::ConfirmFn onConfirm = [this]() -> std::pair<bool,bool> {
            QMutexLocker lock(&m_mutex);
            while (m_confirmState.status == 0 && !m_cancelled) {
                m_cond.wait(&m_mutex);
            }
            if (m_cancelled) return {false, false};
            bool confirmed = (m_confirmState.status == 2);
            bool yolo      = m_confirmState.yoloTurn;
            m_confirmState.status = 0;
            return {confirmed, yolo};
        };

        LlmClient::QuestionFn onQuestion = [this](const QJsonArray& questions) -> QStringList {
            m_pendingQuestions = questions;
            m_questionPending = true;
            emit questionRequested();
            QMutexLocker lock(&m_questionMutex);
            while (m_questionPending && !m_cancelled) {
                m_questionCond.wait(&m_questionMutex);
            }
            if (m_cancelled) return QStringList();
            return m_questionAnswers;
        };

        LlmClient client;
        client.run(params, onEvent, onConfirm, isCancelled, onQuestion);

        m_toolContext.clearSudo();
        emit finished();
    });

    m_thread = thread;
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    connect(thread, &QThread::finished, this, [this] { m_thread = nullptr; });
    thread->start();
}

bool ChatWorker::isRunning() const {
    return m_thread && m_thread->isRunning();
}

bool ChatWorker::wait(unsigned long ms) {
    return m_thread ? m_thread->wait(ms) : true;
}

void ChatWorker::cancel() {
    m_cancelled = true;
    m_toolContext.killAll();
    {
        QMutexLocker lock(&m_mutex);
        m_confirmState.status = 3;  // declined
        m_cond.wakeAll();
    }
    {
        QMutexLocker lock(&m_sudoMutex);
        m_sudoPending = false;
        m_sudoCond.wakeAll();
    }
    {
        QMutexLocker lock(&m_questionMutex);
        m_questionPending = false;
        m_questionCond.wakeAll();
    }
}

void ChatWorker::sendConfirmation(bool confirmed, bool yoloTurn) {
    QMutexLocker lock(&m_mutex);
    m_confirmState.status   = confirmed ? 2 : 3;
    m_confirmState.yoloTurn = yoloTurn;
    m_cond.wakeAll();
}

bool ChatWorker::isSudoPending() const {
    QMutexLocker lock(&m_sudoMutex);
    return m_sudoPending;
}

QString ChatWorker::sudoHost() const {
    QMutexLocker lock(&m_sudoMutex);
    return m_sudoHost;
}

void ChatWorker::sendSudoPassword(const QString& password) {
    QMutexLocker lock(&m_sudoMutex);
    m_sudoPassword = password;
    m_sudoPending  = false;
    m_sudoCond.wakeAll();
}

void ChatWorker::cancelSudo() {
    QMutexLocker lock(&m_sudoMutex);
    m_sudoPassword.clear();
    m_sudoPending = false;
    m_sudoCond.wakeAll();
}

void ChatWorker::sendQuestionAnswers(const QStringList& answers) {
    QMutexLocker lock(&m_questionMutex);
    m_questionAnswers = answers;
    m_questionPending = false;
    m_questionCond.wakeAll();
}

bool ChatWorker::isQuestionPending() const {
    return m_questionPending;
}
