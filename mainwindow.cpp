#include "mainwindow.h"
#include <QTimer>
#include "toolconfirmdialog.h"
#include "wrappingradio.h"
#include "questionotherchoice.h"
#include "chathistory.h"
#include "chatview.h"
#include "chatinput.h"
#include <QMimeData>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDragLeaveEvent>
#include <QDropEvent>
#include "chatworker.h"
#include "settingsdialog.h"
#include "tasksdialog.h"
#include "editchatdialog.h"
#include "bulkrename.h"
#include "chattitle.h"
#include "themehelper.h"
#include "iconhelper.h"
#include "statusdot.h"
#include <QTabBar>
#include <QStackedWidget>
#include <QToolButton>
#include "config.h"
#include "chatmanager.h"
#include "tools.h"
#include "image_utils.h"
#include "attachments.h"
#include "provider_messages.h"

#include <QSplitter>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QPushButton>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QMessageBox>
#include <QFile>
#include <QFileInfo>
#include <QMimeDatabase>
#include <QMimeType>
#include <QLabel>
#include <QDialog>
#include <QPlainTextEdit>
#include <QTextOption>
#include <QInputDialog>
#include <QLineEdit>
#include <QCloseEvent>
#include <QShortcut>
#include <QScreen>
#include <QScrollArea>
#include <QGroupBox>
#include <QButtonGroup>
#include <QRadioButton>

MainWindow::MainWindow(QWidget* parent) : QMainWindow(parent) {
    m_config = configLoad();
    m_runtimeUiScale = m_config.uiScale;
    setupUi();
    applyTheme();

    // Attached text is paid for in context, so the per-file budget follows the
    // context window configured for the model in play.
    const qulonglong window = m_config.contextWindows.value(m_config.model)
                                  .toVariant().toULongLong();

    Tools::setUserAgent(m_config.userAgent);
    Tools::setTimeout(m_config.toolTimeout);
    Tools::setToolOutputMaxChars(m_config.toolOutputMaxChars);
    Tools::setDownloadMaxMb(m_config.downloadMaxMb);
    Tools::setImageLimits(m_config.imageMaxDimension, m_config.imageMaxMb, m_config.imageQuality);

    // Poll for sudo password requests from any tab's worker
    m_confirmTimer = new QTimer(this);
    m_confirmTimer->setInterval(100);
    connect(m_confirmTimer, &QTimer::timeout, this, &MainWindow::pollToolConfirmation);

    loadChatList();
    refreshModelCombo();

    // Restore open tabs from config, or create initial chat
    QStringList openIds = m_config.openTabs;

    if (!openIds.isEmpty()) {
        for (const QString& cid : openIds) {
            QJsonObject chat = chatGet(cid);
            if (!chat.isEmpty())
                addTab(chat, (cid == openIds.last()));
        }
    }

    if (m_openTabs.isEmpty()) {
        if (m_chats.isEmpty())
            createNewChat();
        else
            loadIntoNewTab(m_chats[0].toObject()["id"].toString());
    }
}

// ── UI setup ──────────────────────────────────────────────────────

void MainWindow::setupUi() {
    setWindowTitle("Pengy 🐧");
    resize(1100, 700);

    auto* central = new QWidget;
    setCentralWidget(central);
    auto* mainLayout = new QHBoxLayout(central);
    mainLayout->setSpacing(0);
    mainLayout->setContentsMargins(0, 0, 0, 0);

    // Left sidebar
    auto* leftSplitter = new QSplitter(Qt::Vertical);
    m_chatHistory = new ChatHistoryWidget;
    m_chatHistory->setStatusDotStyle(m_config.statusDotStyle);
    connect(m_chatHistory, &ChatHistoryWidget::chatSelected,     this, &MainWindow::loadChat);
    connect(m_chatHistory, &ChatHistoryWidget::newChatRequested, this, &MainWindow::createNewChat);
    connect(m_chatHistory, &ChatHistoryWidget::settingsRequested,this, &MainWindow::openSettings);
    connect(m_chatHistory, &ChatHistoryWidget::tasksRequested,   this, &MainWindow::openTasks);
    connect(m_chatHistory, &ChatHistoryWidget::deleteRequested,  this, &MainWindow::deleteChat);
    connect(m_chatHistory, &ChatHistoryWidget::editRequested,    this, &MainWindow::editChat);
    connect(m_chatHistory, &ChatHistoryWidget::searchHitSelected, this, &MainWindow::onSearchHitSelected);
    for (const QKeySequence& keys : {QKeySequence("Ctrl+K"), QKeySequence("Ctrl+Shift+F")}) {
        auto* shortcut = new QShortcut(keys, this);
        connect(shortcut, &QShortcut::activated, m_chatHistory, &ChatHistoryWidget::focusSearch);
    }
    connect(m_chatHistory, &ChatHistoryWidget::modelChanged,     this, &MainWindow::onModelChanged);
    connect(m_chatHistory, &ChatHistoryWidget::effortChanged, this, &MainWindow::onEffortChanged);
    leftSplitter->addWidget(m_chatHistory);

    // Right pane: tab widget + input row
    auto* rightSplitter = new QSplitter(Qt::Vertical);

    m_tabWidget = new QTabWidget;
    m_tabWidget->setTabsClosable(false);
    m_tabWidget->tabBar()->setExpanding(false);
    m_tabWidget->setMovable(true);
    m_tabWidget->setUsesScrollButtons(true);
    connect(m_tabWidget, &QTabWidget::tabCloseRequested, this, &MainWindow::closeTab);
    connect(m_tabWidget, &QTabWidget::currentChanged,    this, &MainWindow::onTabChanged);
    rightSplitter->addWidget(m_tabWidget);

    // Input row: each tab gets a composer; the stack displays the active one.
    auto* inputRow = new QWidget;
    auto* inputLayout = new QHBoxLayout(inputRow);
    inputLayout->setContentsMargins(8, 4, 8, 4);
    m_composerStack = new QStackedWidget;
    m_chatInput = new ChatInputWidget; // placeholder before the first tab
    m_composerStack->addWidget(m_chatInput);
    inputLayout->addWidget(m_composerStack);

    m_redactBtn = new QPushButton("Redact");
    m_redactBtn->setFixedHeight(scaledSize(32, m_runtimeUiScale));
    applyPengyIcon(m_redactBtn, "delete", makeTheme(m_config.themeMode, m_config.themeAccent), 16, "muted", "danger");
    m_redactBtn->setToolTip(
        "Delete the last message from the active chat. Repeatable up to "
        "the top — a way to prune context after the model goes down a "
        "wrong path. Wrecks prompt caching for this chat.");
    m_redactBtn->setAccessibleName("Redact last message");
    connect(m_redactBtn, &QPushButton::clicked, this, &MainWindow::redactLast);
    inputLayout->addWidget(m_redactBtn);

    m_stopBtn = new QPushButton("Stop");
    m_stopBtn->setFixedHeight(scaledSize(32, m_runtimeUiScale));
    applyPengyIcon(m_stopBtn, "stop", makeTheme(m_config.themeMode, m_config.themeAccent), 16, "primary_fg", "primary_fg");
    m_stopBtn->setStyleSheet(
        "QPushButton { background-color: #d20f39; color: white; border: none; "
        "border-radius: 8px; padding: 4px 14px; font-weight: bold; font-size: 11pt; }"
        "QPushButton:hover { background-color: #e64553; }");
    m_stopBtn->hide();
    connect(m_stopBtn, &QPushButton::clicked, this, &MainWindow::stopWorker);
    inputLayout->addWidget(m_stopBtn);

    rightSplitter->addWidget(inputRow);
    rightSplitter->setStretchFactor(0, 1);

    // Main splitter
    auto* mainSplitter = new QSplitter(Qt::Horizontal);
    mainSplitter->addWidget(leftSplitter);
    mainSplitter->addWidget(rightSplitter);
    mainSplitter->setStretchFactor(0, 0);
    mainSplitter->setStretchFactor(1, 1);
    mainSplitter->setSizes({300, 800});
    mainLayout->addWidget(mainSplitter);

    // Accept drops anywhere in the window, not just on the input box.
    setAcceptDrops(true);
}

// ── Window-wide drag & drop ────────────────────────────────────────

void MainWindow::dragEnterEvent(QDragEnterEvent* event) {
    ChatInputWidget* composer = activeComposer();
    if (composer && ChatInputWidget::canAcceptDrag(event->mimeData())) {
        composer->showDropCue(true);
        event->acceptProposedAction();
    } else {
        event->ignore();
    }
}

void MainWindow::dragMoveEvent(QDragMoveEvent* event) {
    ChatInputWidget* composer = activeComposer();
    if (composer && ChatInputWidget::canAcceptDrag(event->mimeData()))
        event->acceptProposedAction();
    else
        event->ignore();
}

void MainWindow::dragLeaveEvent(QDragLeaveEvent* event) {
    if (ChatInputWidget* composer = activeComposer()) composer->showDropCue(false);
    event->accept();
}

void MainWindow::dropEvent(QDropEvent* event) {
    ChatInputWidget* composer = activeComposer();
    if (composer) composer->showDropCue(false);
    if (composer && composer->handleDrop(event->mimeData()))
        event->acceptProposedAction();
    else
        event->ignore();
}

// ── Theme ─────────────────────────────────────────────────────────

void MainWindow::applyTheme() {
    Theme theme = makeTheme(m_config.themeMode, m_config.themeAccent);
    qApp->setFont(scaledSystemFont(m_runtimeUiScale));
    qApp->setStyleSheet(appStyleSheet(theme, m_runtimeUiScale));
    for (auto& session : m_openTabs)
        if (session.chatInput) session.chatInput->applyTheme(theme, m_runtimeUiScale);
    if (m_chatInput && m_openTabs.isEmpty()) m_chatInput->applyTheme(theme, m_runtimeUiScale);
    if (m_chatHistory) m_chatHistory->applyTheme(theme, m_runtimeUiScale);
    refreshAllTabDots();
    if (m_redactBtn) {
        m_redactBtn->setFixedHeight(scaledSize(32, m_runtimeUiScale));
        applyPengyIcon(m_redactBtn, "delete", theme, 16, "muted", "danger");
    }
    if (m_stopBtn) {
        m_stopBtn->setFixedHeight(scaledSize(32, m_runtimeUiScale));
        applyPengyIcon(m_stopBtn, "stop", theme, 16, "primary_fg", "primary_fg");
        m_stopBtn->setStyleSheet(QString(
            "QPushButton { background-color:%1; color:white; border:none; border-radius:8px; padding:4px 14px; font-weight:bold; font-size:11pt; }"
            "QPushButton:hover { background-color:%2; }").arg(theme["danger"], theme["danger_hover"]));
    }
    // Re-theme all open tab chat views
    const QPair<QString, QString> identity = configChatIdentity(m_config);
    for (auto& session : m_openTabs) {
        if (session.chatView) {
            session.chatView->applyTheme(theme, m_runtimeUiScale);
            session.chatView->applyIdentity(identity.first, identity.second);
        }
    }
    for (int i = 0; i < m_tabWidget->count(); ++i) {
        if (auto* button = qobject_cast<QToolButton*>(m_tabWidget->tabBar()->tabButton(i, QTabBar::RightSide))) {
            button->setFixedSize(scaledSize(22, m_runtimeUiScale), scaledSize(22, m_runtimeUiScale));
            applyPengyIcon(button, "close", theme, scaledSize(13, m_runtimeUiScale), "muted", "danger");
        }
    }
}

void MainWindow::onEffortChanged(const QString& effort) {
    TabSession* session = tabForChat(m_activeChatId);
    if (!session) return;
    if (effort == "global") session->chat.remove("reasoning_effort");
    else session->chat["reasoning_effort"] = effort;
    chatSave(session->chat);
    updateQuickSettingsFor(session);
}

void MainWindow::loadChatList() {
    m_chats = chatsLoadIndex();
    m_chatHistory->loadChats(m_chats);
}

void MainWindow::refreshModelCombo() {
    QStringList models = modelCacheForBaseUrl(m_config.baseUrl);
    m_cachedModels = models;  // modelForSession falls back to the first of these

    TabSession* session = tabForChat(m_activeChatId);
    QString current = session ? modelForSession(session) : m_config.model;
    m_chatHistory->setModels(models, current);
}

QString MainWindow::modelForSession(TabSession* session) const {
    if (session) {
        QString overrideModel = session->chat["model"].toString();
        if (!overrideModel.isEmpty())
            return overrideModel;
    }
    if (!m_config.model.isEmpty())
        return m_config.model;
    // Nothing is configured: the default model is deliberately empty because a
    // local endpoint ships no model of its own.  Use the first model it last
    // advertised rather than sending an empty name -- llmclient refuses that with
    // "pick a model" instructions, and the sidebar must not disagree with what a
    // send would do.  With no cache either, that message is the honest answer.
    return m_cachedModels.isEmpty() ? QString() : m_cachedModels.first();
}

void MainWindow::onModelChanged(const QString& model) {
    QString m = model.trimmed();
    TabSession* session = tabForChat(m_activeChatId);
    if (!session || m.isEmpty())
        return;
    if (session->chat["model"].toString() == m)
        return;
    session->chat["model"] = m;
    chatSave(session->chat);
    updateQuickSettingsFor(session);
}

// ── Tab management ────────────────────────────────────────────────

TabSession* MainWindow::addTab(const QJsonObject& chat, bool switchTo) {
    auto* chatView = new ChatView;

    TabSession session;
    session.chat     = chat;
    session.chatView = chatView;
    // Seed the cumulative token display from what's already on disk, so
    // reopening a chat shows its running total instead of resetting to 0.
    QJsonObject usage = chat["usage"].toObject();
    session.promptTokens = usage["prompt_tokens"].toInt();
    session.completionTokens = usage["completion_tokens"].toInt();

    // Apply theme FIRST so renderNow() uses the correct colours
    Theme theme = makeTheme(m_config.themeMode, m_config.themeAccent);
    chatView->applyTheme(theme, m_runtimeUiScale);
    // Labels come from this node's config, not from the chat.
    const QPair<QString, QString> identity = configChatIdentity(m_config);
    chatView->applyIdentity(identity.first, identity.second);

    // Render existing messages
    QJsonArray messages = chat["messages"].toArray();
    for (int i = 0; i < messages.size(); ++i)
        renderMessage(chatView, messages[i].toObject(), i);
    chatView->renderNow();

    QString chatId = chat["id"].toString();
    m_openTabs[chatId] = session;

    QString title = chat["title"].toString("New Chat").left(30);
    buildComposerFor(&m_openTabs[chatId]);
    int idx = m_tabWidget->addTab(chatView, title);
    installTabCloseButton(idx);
    refreshTabDot(&m_openTabs[chatId]);

    if (switchTo)
        m_tabWidget->setCurrentIndex(idx);

    saveOpenTabs();
    return &m_openTabs[chatId];
}

void MainWindow::installTabCloseButton(int index) {
    auto* button = new QToolButton(m_tabWidget->tabBar());
    button->setAutoRaise(true);
    button->setCursor(Qt::ArrowCursor);
    button->setToolTip("Close tab");
    button->setAccessibleName("Close tab");
    button->setFixedSize(scaledSize(22, m_runtimeUiScale), scaledSize(22, m_runtimeUiScale));
    Theme theme = makeTheme(m_config.themeMode, m_config.themeAccent);
    applyPengyIcon(button, "close", theme, scaledSize(13, m_runtimeUiScale), "muted", "danger");
    button->setStyleSheet(QString("QToolButton { background:transparent; border:none; border-radius:5px; padding:3px; } QToolButton:hover { background:%1; }").arg(theme["hover"]));
    connect(button, &QToolButton::clicked, this, [this, button]() {
        QTabBar* bar = m_tabWidget->tabBar();
        for (int i = 0; i < m_tabWidget->count(); ++i)
            if (bar->tabButton(i, QTabBar::RightSide) == button) { closeTab(i); return; }
    });
    m_tabWidget->tabBar()->setTabButton(index, QTabBar::RightSide, button);
}

void MainWindow::closeTab(int index) {
    if (index < 0) return;
    QWidget* w = m_tabWidget->widget(index);
    QString chatId;
    for (auto it = m_openTabs.begin(); it != m_openTabs.end(); ++it) {
        if (it->chatView == w) {
            chatId = it.key();
            break;
        }
    }

    if (chatId.isEmpty()) {
        m_tabWidget->removeTab(index);
        return;
    }

    TabSession& session = m_openTabs[chatId];
    abandonWorkerFor(&session);

    // Save or delete the chat
    bool isEmptyNew = (session.chat["title"].toString() == "New Chat"
                       && session.chat["messages"].toArray().isEmpty());
    if (isEmptyNew) {
        chatDelete(chatId);
        // addChat() put a row in the sidebar for this chat when it was
        // created; deleting it from disk without also dropping that row
        // left a phantom "New Chat" entry that a later createNewChat()
        // would never recognize as already gone (its dedup check only
        // looks at *open* tabs), so every close-then-reopen added another
        // ghost row -- endless "New Chat" entries piling up in the sidebar.
        m_chatHistory->removeChat(chatId);
    } else {
        chatSave(session.chat);
    }

    m_tabWidget->removeTab(index);
    destroyComposerFor(&m_openTabs[chatId]);
    m_openTabs.remove(chatId);

    saveOpenTabs();

    // Always give a fresh tab if the user closes the last one
    if (m_tabWidget->count() == 0)
        createNewChat();
}

void MainWindow::onTabChanged(int index) {
    if (index < 0) return;
    QWidget* w = m_tabWidget->widget(index);
    for (auto it = m_openTabs.begin(); it != m_openTabs.end(); ++it) {
        if (it->chatView == w) {
            m_activeChatId = it.key();
            m_chatHistory->selectChatById(it.key());
            if (it->chatInput)
                m_composerStack->setCurrentWidget(it->chatInput);
            updateQuickSettingsFor(&it.value());
            m_stopBtn->setVisible(it->thinking);
            refreshQueueUi(&it.value());
            return;
        }
    }
}

TabSession* MainWindow::tabForChat(const QString& chatId) {
    auto it = m_openTabs.find(chatId);
    return (it != m_openTabs.end()) ? &it.value() : nullptr;
}

ChatInputWidget* MainWindow::composerFor(TabSession* session) const {
    return session ? session->chatInput : nullptr;
}

ChatInputWidget* MainWindow::activeComposer() const {
    auto it = m_openTabs.constFind(m_activeChatId);
    return it == m_openTabs.cend() ? nullptr : it->chatInput;
}

void MainWindow::buildComposerFor(TabSession* session) {
    if (!session || !m_composerStack || session->chatInput) return;
    const QString chatId = session->chat["id"].toString();
    auto* composer = new ChatInputWidget;
    connect(composer, &ChatInputWidget::messageSent, this,
            [this, chatId](const QString& text, const QStringList& images) {
                if (m_activeChatId == chatId) sendMessage(text, images);
            });
    connect(composer, &ChatInputWidget::queueRecallRequested, this,
            [this, chatId](int direction) {
                if (TabSession* current = tabForChat(chatId)) recallQueued(current, direction);
            });
    connect(composer, &ChatInputWidget::emptySubmit, this, [this, chatId] {
        if (TabSession* current = tabForChat(chatId))
            if (!sessionBusy(current)) releaseQueued(current);
    });
    const qulonglong window = m_config.contextWindows.value(m_config.model)
                                  .toVariant().toULongLong();
    composer->setEmbedBudgetBytes(ChatInputWidget::embedBudgetForContext(
        window ? window : m_config.contextWindow));
    const Theme theme = makeTheme(m_config.themeMode, m_config.themeAccent);
    composer->applyTheme(theme, m_runtimeUiScale);
    composer->setQueueState(session->queue.previews(), session->queue.held(), sessionBusy(session));
    session->chatInput = composer;
    m_composerStack->addWidget(composer);
}

void MainWindow::destroyComposerFor(TabSession* session) {
    if (!session || !session->chatInput || !m_composerStack) return;
    ChatInputWidget* composer = session->chatInput;
    session->chatInput = nullptr;
    m_composerStack->removeWidget(composer);
    composer->deleteLater();
}

void MainWindow::saveOpenTabs() {
    QStringList ids;
    for (const auto& key : m_openTabs.keys())
        ids.append(key);
    m_config.openTabs = ids;
    configSave(m_config);
}

void MainWindow::updateTabTitle(TabSession* session) {
    const QString base = session->chat["title"].toString("New Chat").left(30);
    for (int i = 0; i < m_tabWidget->count(); ++i) {
        if (m_tabWidget->widget(i) == session->chatView) {
            m_tabWidget->setTabText(i, base);
            refreshTabDot(session);
            return;
        }
    }
}

QColor MainWindow::tabStatusColor(TabSession* session) const {
    const Theme theme = makeTheme(m_config.themeMode, m_config.themeAccent);
    if (session && session->toolRunning) return QColor(theme["running"]);
    if (session && session->thinking) return QColor(theme["danger"]);
    return QColor(theme["success_soft"]);
}

QString MainWindow::tabStatusTooltip(TabSession* session) const {
    const QString state = !session ? QStringLiteral("Idle")
        : session->toolRunning ? QStringLiteral("Running Tool…")
        : session->thinking ? QStringLiteral("Thinking…") : QStringLiteral("Idle");
    return QString("%1 — %2").arg(session ? session->chat["title"].toString("New Chat") : QStringLiteral("Chat"), state);
}

void MainWindow::refreshTabDot(TabSession* session) {
    if (!session) return;
    for (int i = 0; i < m_tabWidget->count(); ++i) {
        if (m_tabWidget->widget(i) != session->chatView) continue;
        const Theme theme = makeTheme(m_config.themeMode, m_config.themeAccent);
        const QPixmap pm = PengyStatusDot::render(scaledSize(13, m_runtimeUiScale),
            PengyStatusDot::devicePixelRatioFor(m_tabWidget), tabStatusColor(session),
            m_chatHistory->statusDotStyle(), theme["mode"]);
        m_tabWidget->setTabIcon(i, PengyStatusDot::fixedIcon(pm));
        m_tabWidget->setTabToolTip(i, tabStatusTooltip(session));
        return;
    }
}

void MainWindow::refreshAllTabDots() {
    for (auto it = m_openTabs.begin(); it != m_openTabs.end(); ++it) refreshTabDot(&it.value());
}

void MainWindow::loadIntoNewTab(const QString& chatId) {
    // If there's a single empty "New Chat" tab, replace it
    if (m_openTabs.size() == 1) {
        QString onlyId = m_openTabs.firstKey();
        TabSession& onlySession = m_openTabs.first();
        if (onlySession.chat["title"].toString() == "New Chat"
            && onlySession.chat["messages"].toArray().isEmpty()) {
            chatDelete(onlySession.chat["id"].toString());
            // Same ghost-row leak as closeTab() if the sidebar row (added by
            // createNewChat()'s addChat() call) isn't dropped too.
            m_chatHistory->removeChat(onlySession.chat["id"].toString());
            for (int i = 0; i < m_tabWidget->count(); ++i) {
                if (m_tabWidget->widget(i) == onlySession.chatView) {
                    m_tabWidget->removeTab(i);
                    break;
                }
            }
            destroyComposerFor(&m_openTabs[onlyId]);
            m_openTabs.remove(onlyId);
        }
    }

    QJsonObject chat = chatGet(chatId);
    if (chat.isEmpty()) return;

    addTab(chat, true);
    m_activeChatId = chatId;
    m_chatHistory->selectChatById(chatId);

    TabSession* session = tabForChat(chatId);
    if (session) updateQuickSettingsFor(session);
}

// ── Message rendering ─────────────────────────────────────────────

// Does an assistant message carry anything a reader can see? Narration, or
// just the thinking a tool-call round wrote: the model wrote no text that
// round, and the collapsed reasoning card is the whole of it (ChatView draws
// the card for a reasoning-only message; the model's reasoning must not be
// dropped the moment the live bubble is replaced by the persisted one).
static bool assistantVisible(const QJsonObject& msg) {
    if (!msg["content"].toString().trimmed().isEmpty()) return true;
    return !msg["reasoning_content"].toString().isEmpty()
        || !msg["reasoning"].toString().isEmpty();
}

// The ChatView display object for an assistant message, carrying whichever
// reasoning field the provider used.
QJsonObject MainWindow::assistantDisplayMessage(const QJsonObject& msg) {
    QJsonObject display;
    display["role"]    = "assistant";
    display["content"] = msg["content"].toString();
    if (msg.contains("reasoning_content"))
        display["reasoning_content"] = msg["reasoning_content"];
    else if (msg.contains("reasoning"))
        display["reasoning_content"] = msg["reasoning"];
    return display;
}

void MainWindow::renderMessage(ChatView* view, const QJsonObject& msg, int index) {
    QString role = msg["role"].toString();

    if (role == "user") {
        QString content = msg["content"].isString()
            ? msg["content"].toString()
            : QJsonDocument(msg["content"].toArray()).toJson(QJsonDocument::Compact);
        QJsonObject display;
        display["content"] = content;
        display["attachments"] = msg["attachments"];
        view->appendMessage("user", display, false, index);

    } else if (role == "assistant") {
        // Text first, tool cards after: the model wrote its narration *before*
        // deciding on the tool calls in the same message, and that is the order
        // the live run renders it in. A reasoning-only round still gets a card
        // for its reasoning.
        if (assistantVisible(msg))
            view->appendMessage("assistant", assistantDisplayMessage(msg), false, index);

        for (const QJsonValue& tc : msg["tool_calls"].toArray()) {
            QJsonObject tcObj = tc.toObject();
            QJsonObject fn    = tcObj["function"].toObject();
            QJsonObject argsObj = QJsonDocument::fromJson(
                fn["arguments"].toString().toUtf8()).object();
            QJsonObject req;
            req["tool_call_id"] = tcObj["id"];
            req["name"]         = fn["name"];
            req["args"]         = argsObj;
            view->appendMessage("tool_request", req, false);
        }
    } else if (role == "tool") {
        QJsonObject result;
        result["tool_call_id"] = msg["tool_call_id"];
        result["content"]      = msg["content"];
        result["declined"]     = false;
        view->appendMessage("tool_result", result, false);
    }
}

// ── Chat lifecycle ────────────────────────────────────────────────

void MainWindow::createNewChat() {
    // If any open tab is an empty "New Chat", just switch to it
    for (auto it = m_openTabs.begin(); it != m_openTabs.end(); ++it) {
        if (it->chat["title"].toString() == "New Chat"
            && it->chat["messages"].toArray().isEmpty()) {
            for (int i = 0; i < m_tabWidget->count(); ++i) {
                if (m_tabWidget->widget(i) == it->chatView) {
                    m_tabWidget->setCurrentIndex(i);
                    return;
                }
            }
        }
    }

    QJsonObject chat = chatCreate("New Chat");
    if (chat.isEmpty()) return;

    addTab(chat, true);
    m_activeChatId = chat["id"].toString();
    // A single insert, not a full loadChatList() rebuild: that rebuilds
    // every row in the sidebar (one QWidget with icon-bearing buttons per
    // *existing* chat) and was the dominant cost behind "New Chat feels
    // slow" once the sidebar has more than a handful of chats. The new
    // chat is always the newest, so it always belongs at the top.
    m_chatHistory->addChat(chat["id"].toString(), chat["title"].toString());
    m_chatHistory->selectChatById(m_activeChatId);

    TabSession* session = tabForChat(m_activeChatId);
    if (session) updateQuickSettingsFor(session);
}

void MainWindow::deleteChat(const QString& chatId) {
    QJsonObject chat = chatGet(chatId);
    QString title = chat["title"].toString("this chat");
    QMessageBox::StandardButton reply = QMessageBox::question(
        this, "Delete Chat",
        QString("Delete \"%1\"?\n\nThis cannot be undone.").arg(title),
        QMessageBox::Yes | QMessageBox::Cancel,
        QMessageBox::Cancel);
    if (reply != QMessageBox::Yes) return;

    // Close tab if open
    TabSession* session = tabForChat(chatId);
    if (session) {
        abandonWorkerFor(session);
        for (int i = 0; i < m_tabWidget->count(); ++i) {
            if (m_tabWidget->widget(i) == session->chatView) {
                m_tabWidget->removeTab(i);
                break;
            }
        }
        destroyComposerFor(&m_openTabs[chatId]);
        m_openTabs.remove(chatId);
    }

    chatDelete(chatId);
    loadChatList();

    if (m_tabWidget->count() == 0)
        createNewChat();

    saveOpenTabs();
}

void MainWindow::onSearchHitSelected(const QString& chatId, const QList<int>& sources,
                                     const QStringList& terms) {
    // A search result was clicked: open its chat and show the hits.
    loadChat(chatId);
    TabSession* session = tabForChat(chatId);
    if (session && !sources.isEmpty()) session->chatView->revealHits(sources, terms);
}

void MainWindow::loadChat(const QString& chatId) {
    // User clicked a chat in the sidebar
    TabSession* existing = tabForChat(chatId);
    if (existing) {
        // Already open — switch to its tab
        for (int i = 0; i < m_tabWidget->count(); ++i) {
            if (m_tabWidget->widget(i) == existing->chatView) {
                m_tabWidget->setCurrentIndex(i);
                return;
            }
        }
    } else {
        loadIntoNewTab(chatId);
    }
}

void MainWindow::openSettings() {
    SettingsDialog dlg(m_config, this);
    connect(&dlg, &SettingsDialog::bulkRenameRequested, this, [this, &dlg]() { bulkRenameChats(&dlg); });
    if (dlg.exec() == QDialog::Accepted) {
        m_config = dlg.config();
        configSave(m_config);
        if (m_chatHistory)
            m_chatHistory->setStatusDotStyle(m_config.statusDotStyle);
        applyTheme();
        Tools::setUserAgent(m_config.userAgent);
        Tools::setTimeout(m_config.toolTimeout);
        Tools::setToolOutputMaxChars(m_config.toolOutputMaxChars);
        Tools::setDownloadMaxMb(m_config.downloadMaxMb);
        Tools::setImageLimits(m_config.imageMaxDimension, m_config.imageMaxMb, m_config.imageQuality);
        loadChatList();
        refreshModelCombo();
        if (!m_activeChatId.isEmpty())
            m_chatHistory->selectChatById(m_activeChatId);
        TabSession* session = tabForChat(m_activeChatId);
        if (session) updateQuickSettingsFor(session);
    }
}

void MainWindow::editChat(const QString& chatId) {
    // An open tab's chat is the live copy (it may hold messages the disk
    // hasn't caught up with, and its next save would clobber a title written
    // only to disk), so edit that one when there is one.
    TabSession* session = tabForChat(chatId);
    QJsonObject chat = session ? session->chat : chatGet(chatId);
    if (chat.isEmpty()) return;

    EditChatDialog dlg(chat, m_config.model, makeTheme(m_config.themeMode, m_config.themeAccent), this);
    if (dlg.exec() != QDialog::Accepted) return;
    const QString title = dlg.title();
    const QString source = dlg.titleSource();
    if (title == chat["title"].toString() && source == chat["title_source"].toString()) return;

    QJsonObject& target = session ? session->chat : chat;
    target["title"] = title;
    if (source.isEmpty()) target.remove("title_source");
    else target["title_source"] = source;
    chatSave(target);
    m_chatHistory->updateChatTitle(chatId, title);
    if (session) updateTabTitle(session);
}

void MainWindow::bulkRenameChats(QWidget* parent) {
    // Settings → UI → Bulk Rename Chats, with the saved default model.
    std::optional<bool> redo = confirmBulkRename(parent, m_config.model, m_config.baseUrl);
    if (!redo) return;
    BulkRenameDialog dlg(ChatTitle::bulkTargets(*redo), *redo,
                         [this](const QString& id, const QString& title) { applyBulkTitle(id, title); },
                         parent);
    dlg.start();
    dlg.exec();
}

void MainWindow::applyBulkTitle(const QString& chatId, const QString& title) {
    // The title is already on disk. An open tab saves its own copy, and one of
    // those saves may have landed between the core's write and this call, so
    // put the title in the copy and write it again.
    if (TabSession* session = tabForChat(chatId)) {
        session->chat["title"] = title;
        session->chat["title_source"] = ChatTitle::kSourceModel;
        chatSave(session->chat);
        updateTabTitle(session);
    }
    m_chatHistory->updateChatTitle(chatId, title);
}

void MainWindow::openTasks() {
    Theme theme = makeTheme(m_config.themeMode, m_config.themeAccent);
    TasksDialog dlg(theme, this);
    connect(&dlg, &TasksDialog::taskPlayed, this, [this](const QString& prompt) {
        sendMessage(prompt, QStringList());
    });
    dlg.exec();
}

// ── Sending messages ──────────────────────────────────────────────

// Enter in the composer. A turn that is already in flight used to be abandoned
// from here (processResponse -> abandonWorkerFor cancels the worker), so typing a
// second thought while the agent worked silently threw the first one away. Now it
// is queued, shown above the composer, and sent when the turn ends.
void MainWindow::sendMessage(const QString& text, const QStringList& images) {
    TabSession* session = tabForChat(m_activeChatId);
    if (!session) return;
    if (sessionBusy(session)) {
        enqueueForTurn(session, text, images);
        return;
    }
    startTurn(session, text, images);
}

bool MainWindow::sessionBusy(TabSession* session) const {
    return session && (session->worker != nullptr || session->thinking);
}

void MainWindow::startTurn(TabSession* session, const QString& text, const QStringList& images) {
    if (!session || session->chat.isEmpty()) return;

    // Import images before persisting: history owns immutable bytes, never temp paths.
    QJsonArray attachmentRefs;
    for (const QString& image : images) {
        QJsonObject ref = attachmentImportImage(image, QFileInfo(image).fileName(),
            m_config.imageMaxDimension, m_config.imageMaxMb, m_config.imageQuality);
        if (!ref.isEmpty()) attachmentRefs.append(ref);
    }
    QStringList labels;
    for (const QJsonValue& ref : attachmentRefs) labels.append(attachmentLabel(ref.toObject()));
    if (!text.isEmpty()) labels.append(text);
    QString displayContent = labels.join("\n");

    // Persist text plus generic attachment refs; data URLs are request-only.
    QJsonObject userMsg;
    userMsg["role"]    = "user";
    userMsg["content"] = text;
    // Display-only metadata: recorded once, at creation; the provider view
    // renders it per the flag and the key never travels.
    userMsg["ts"] = nowTs();
    if (!attachmentRefs.isEmpty()) userMsg["attachments"] = attachmentRefs;
    QJsonArray messages = session->chat["messages"].toArray();
    messages.append(userMsg);
    session->chat["messages"] = messages;
    QJsonObject displayMsg;
    displayMsg["content"] = text;
    displayMsg["attachments"] = attachmentRefs;
    session->chatView->appendMessage("user", displayMsg, true, messages.size() - 1);

    // Update chat title from first message
    if (session->chat["title"].toString() == "New Chat") {
        QString src = text.isEmpty()
            ? (images.isEmpty() ? "" : images[0].section('/', -1))
            : text;
        QString title = src.left(50);
        if (src.length() > 50) title += "...";
        session->chat["title"] = title;
        m_chatHistory->updateChatTitle(session->chat["id"].toString(), title);
        updateTabTitle(session);  // tab label was "New Chat"
    }

    chatSave(session->chat);

    session->thinking = true;
    // A new turn makes the queue live again (a Stop parks it until the user
    // releases it) and the composer has to say that Enter now queues.
    session->queue.setHeld(false);
    updateTabTitle(session);
    updateQuickSettingsFor(session);
    if (session == tabForChat(m_activeChatId)) m_stopBtn->show();
    refreshQueueUi(session);

    // Build API message list
    QJsonArray apiMessages;

    if (!m_config.systemMessage.isEmpty()) {
        QJsonObject sysObj;
        sysObj["role"]    = "system";
        sysObj["content"] = configRenderSystemMessage(m_config.systemMessage);
        apiMessages.append(sysObj);
    }

    // Prior messages (all but last), cleaned + elided
    QJsonArray prior;
    for (int i = 0; i < messages.size() - 1; ++i)
        prior.append(messages[i]);
    QJsonArray cleaned = cleanDanglingToolCalls(messages);
    cleaned = elideOldToolResults(cleaned, m_config.contextKeepTurns);
    const QJsonArray providerMessages = messagesForProvider(
        cleaned, m_config.attachmentContextKeepTurns,
        m_config.imageMaxDimension, m_config.imageMaxMb, m_config.imageQuality,
        m_config.timestampsInProviderView);
    for (const QJsonValue& v : providerMessages)
        apiMessages.append(v);

    processResponse(session, apiMessages);
}

// ── Queued input (typed while a turn runs) ───────────────────────

void MainWindow::enqueueForTurn(TabSession* session, const QString& text,
                                const QStringList& images) {
    if (!session) return;
    session->queue.enqueue(text, images);
    refreshQueueUi(session);
}

void MainWindow::refreshQueueUi(TabSession* session) {
    if (!session || !session->chatInput) return;
    session->chatInput->setQueueState(session->queue.previews(), session->queue.held(),
                                      sessionBusy(session));
}

// Send the oldest queued message. Callers check that the tab is idle first: a
// running turn's own end is what releases the queue, and a Stop parks it.
void MainWindow::releaseQueued(TabSession* session) {
    if (!session || sessionBusy(session) || session->chat.isEmpty()) return;
    if (session->queue.isEmpty()) return;
    const QueuedMessage next = session->queue.takeHead();
    session->queue.setHeld(false);
    refreshQueueUi(session);
    startTurn(session, next.text, next.images);
}

// Up (-1) puts the newest queued message back in the composer to edit; Down (+1)
// the oldest. The entry leaves the queue while it is being edited, so pressing
// Enter re-queues it (while the turn runs) and nothing is ever sent twice.
void MainWindow::recallQueued(TabSession* session, int direction) {
    if (!session || session->queue.isEmpty() || !session->chatInput) return;
    ChatInputWidget* composer = session->chatInput;
    if (!composer->composerEmpty()) return;
    const QueuedMessage item = direction < 0 ? session->queue.takeNewest()
                                             : session->queue.takeOldest();
    if (item.text.isEmpty() && item.images.isEmpty()) return;
    composer->setComposerText(item.text);
    if (!item.images.isEmpty()) composer->attachPaths(item.images);
    refreshQueueUi(session);
}

void MainWindow::processResponse(TabSession* session, const QJsonArray& apiMessages) {
    abandonWorkerFor(session);

    QString toolConfirmation = m_config.toolConfirmation;
    auto* worker = new ChatWorker(this);
    worker->recoveryOptions = ContextRecovery::Options::configured(m_config, session->chat["id"].toString());
    m_workerToChat[worker] = session->chat["id"].toString();

    connect(worker, &ChatWorker::eventReceived, this, &MainWindow::onWorkerEvent,
            Qt::QueuedConnection);
    connect(worker, &ChatWorker::finished,      this, &MainWindow::onWorkerFinished,
            Qt::QueuedConnection);
    connect(worker, &ChatWorker::errorOccurred, this, &MainWindow::onWorkerError,
            Qt::QueuedConnection);

    worker->start(m_config.baseUrl, m_config.apiKey, modelForSession(session),
                  apiMessages, toolConfirmation,
                  session->chat["reasoning_effort"].isString()
                      ? session->chat["reasoning_effort"].toString() : m_config.reasoningEffort,
                  m_config.preserveReasoning, m_config.llmTimeout,
                  m_config.timestampsInProviderView, m_config.stream);

    session->worker = worker;
    m_confirmTimer->start();
}

// ── Worker signal handlers ────────────────────────────────────────

void MainWindow::onWorkerEvent(const QString& eventJson) {
    auto* worker = qobject_cast<ChatWorker*>(sender());
    if (!worker) return;

    QString chatId = m_workerToChat.value(worker);
    if (chatId.isEmpty()) return;

    TabSession* session = tabForChat(chatId);
    if (!session) return;

    QJsonObject event = QJsonDocument::fromJson(eventJson.toUtf8()).object();
    QString     type  = event["type"].toString();

    // Live streaming: coalesce deltas on a 120 ms timer (<= ~8 repaints/s) and
    // paint into the live bubble. Everything here is view state -- the live
    // bubble is never persisted; the finished message replaces it.
    if (type == "delta" || type == "reasoning_delta") {
        const QString text = event["text"].toString();
        if (text.isEmpty()) return;
        if (type == "reasoning_delta") session->streamReasoningPending += text;
        else session->streamPending += text;
        if (session->streamFlushScheduled) return;
        session->streamFlushScheduled = true;
        QTimer::singleShot(120, this, [this, chatId]() {
            if (TabSession* current = tabForChat(chatId)) flushStream(current);
        });
        return;
    }
    if (type == "stream_reset") {
        endStream(session);
        session->chatView->streamDiscard(false);
        const QString notice = event["message"].toString();
        session->chatView->appendMessageText("notice", notice.isEmpty()
            ? QString::fromUtf8("Connection dropped mid-reply — partial answer discarded, retrying once.")
            : notice);
        return;
    }

    // Tick the token count during the turn: intermediate events (tool_request /
    // question_request) carry the running turn usage, so the sidebar can
    // advance instead of jumping only when control returns to the user. The
    // persisted chat total is the base and is never written here, so repeated
    // events cannot double-count and a failed turn leaves no trace.
    if (event["usage"].isObject()) {
        const QJsonObject turn = event["usage"].toObject();
        const QJsonObject base = session->chat["usage"].toObject();
        session->promptTokens     = base["prompt_tokens"].toInt()     + turn["prompt_tokens"].toInt();
        session->completionTokens = base["completion_tokens"].toInt() + turn["completion_tokens"].toInt();
        if (session == tabForChat(m_activeChatId))
            m_chatHistory->updateTokenUsage(session->promptTokens, session->completionTokens);
    }

    if (type == "final_response") {
        handleFinalResponse(session, event);

    } else if (type == "error") {
        // A failed turn.  The text is Pengy's own (credential failures are
        // translated to /apikey instructions, because the endpoint's advice --
        // "provide your API key in an Authorization header" -- is not something
        // a Pengy user can act on) or the endpoint's, but never the model's.
        // So it is shown as an error and stored as nothing: this event used to
        // be a final_response, which meant a 401 was drawn in the assistant's
        // own block and written into the chat file as a message from the model.
        const bool credential = event["kind"].toString() == "credentials";
        showTurnError(session, credential
                                   ? QString::fromUtf8("\u274c ") + event["message"].toString()
                                   : QString("Error: ") + event["message"].toString());

    } else if (type == "context_compacted") {
        // A harness notice, not an assistant turn: render it in its own
        // highlighted card (ChatView's "notice" role) instead of the Assistant
        // bubble it used to be shown as. The tool-output compaction path emits
        // no message, so fall back to the same text as the Python edition --
        // otherwise that path's notice is silently missing entirely.
        QString notice = event["message"].toString();
        if (notice.isEmpty())
            notice = QString("Context recovery — full history retained.");
        session->chatView->appendMessage("notice", notice);
        if (session == tabForChat(m_activeChatId)) {
            m_chatHistory->setThinking(true);
        }

    } else if (type == "retrying") {
        // Backoff on a transient failure (overload, timeout, 5xx, dropped
        // route): surface the wait, don't hang.
        if (session == tabForChat(m_activeChatId)) {
            const QString reason = event["reason"].toString();
            const QString label = reason == QLatin1String("timeout") ? QStringLiteral("Timeout")
                : reason == QLatin1String("server") ? QStringLiteral("Server error")
                : reason == QLatin1String("unreachable") ? QStringLiteral("Unreachable")
                : reason == QLatin1String("empty") ? QStringLiteral("Empty response")
                : QStringLiteral("Overloaded");
            m_chatHistory->setRetrying(
                QString("%1 — retrying in %2s (%3/%4)")
                    .arg(label)
                    .arg(event["delay_secs"].toDouble(), 0, 'f', 1)
                    .arg(event["attempt"].toInt())
                    .arg(event["max_attempts"].toInt()));

        }

    } else if (type == "request_started") {
        // The announced backoff is over and the request is in flight again
        // (a retry, or a context-recovery summary call). Show the honest
        // in-flight state. No timer can race a later turn or a different tab.
        if (session == tabForChat(m_activeChatId) && session->thinking && !session->toolRunning)
            m_chatHistory->setThinking(true);

    } else if (type == "tool_request") {
        session->thinking    = true;
        session->toolRunning = true;
        updateTabTitle(session);
        // Refresh the status dot *before* unblocking the worker below —
        // setToolRunning() forces an immediate repaint so the orange state
        // is actually visible for auto-approved tools.
        if (session == tabForChat(m_activeChatId))
            updateQuickSettingsFor(session);
        session->chatView->appendMessage("tool_request", event);

        QString name = event["name"].toString();
        QString tc   = m_config.toolConfirmation;
        bool skipConfirm = (tc == "all") || session->toolsApprovedForSession ||
            (tc == "safe" && Tools::isReadOnly(name));

        if (skipConfirm) {
            worker->sendConfirmation(true, false);
        } else {
            handleToolConfirm(session, event);
        }

    } else if (type == "assistant_tool_calls") {
        endStream(session);
        session->chatView->streamDiscard(false);
        // The narration the model wrote alongside its tool calls is persisted
        // and shows on reload, so it has to render live too -- before the tool
        // cards, which is the order it was written in. A round that wrote no
        // narration still carries the thinking the live card was showing.
        const QJsonObject assistantMsg = event["message"].toObject();
        if (assistantVisible(assistantMsg))
            session->chatView->appendMessage("assistant", assistantDisplayMessage(assistantMsg), true,
                                             session->chat["messages"].toArray().size());
        QJsonArray messages = session->chat["messages"].toArray();
        messages.append(event["message"]);
        session->chat["messages"] = messages;
        chatSave(session->chat);

    } else if (type == "question_request") {
        session->thinking    = true;
        updateTabTitle(session);
        session->chatView->appendMessage("tool_request", event);
        handleQuestionRequest(session, event);

    } else if (type == "question_result") {
        session->thinking    = true;
        updateTabTitle(session);
        session->chatView->appendMessage("tool_result", event);
        // The LLM loop already has this on its own message list; persist it
        // too, or the assistant tool_calls message above is left dangling.
        QJsonObject answerMsg;
        answerMsg["role"]         = "tool";
        answerMsg["tool_call_id"] = event["tool_call_id"];
        answerMsg["content"]      = event["content"];
        // The event carries the creation-time ts; copy it so the persisted
        // stamp is the one the provider view renders.
        if (!event["ts"].toString().isEmpty()) answerMsg["ts"] = event["ts"];
        QJsonArray messages = session->chat["messages"].toArray();
        messages.append(answerMsg);
        session->chat["messages"] = messages;
        chatSave(session->chat);

    } else if (type == "tool_result") {
        session->toolRunning = false;
        session->thinking    = true;  // still thinking after tool result
        updateTabTitle(session);
        if (session == tabForChat(m_activeChatId))
            updateQuickSettingsFor(session);
        session->chatView->appendMessage("tool_result", event);
        QJsonObject toolMsg;
        toolMsg["role"]         = "tool";
        toolMsg["tool_call_id"] = event["tool_call_id"];
        toolMsg["content"]      = event["content"];
        // The event carries the creation-time ts; copy it so the persisted
        // stamp is the one the provider view renders.
        if (!event["ts"].toString().isEmpty()) toolMsg["ts"] = event["ts"];
        QJsonArray messages = session->chat["messages"].toArray();
        messages.append(toolMsg);
        session->chat["messages"] = messages;
        chatSave(session->chat);
    }
}

void MainWindow::endStream(TabSession* session) {
    session->streamPending.clear();
    session->streamReasoningPending.clear();
    session->streamFlushScheduled = false;
}

void MainWindow::flushStream(TabSession* session) {
    session->streamFlushScheduled = false;
    const QString reasoning = session->streamReasoningPending;
    const QString text = session->streamPending;
    session->streamReasoningPending.clear();
    session->streamPending.clear();
    if (!reasoning.isEmpty())
        session->chatView->streamAppendReasoning(reasoning, text.isEmpty());
    if (!text.isEmpty())
        session->chatView->streamAppend(text);
}

void MainWindow::handleFinalResponse(TabSession* session, const QJsonObject& response) {
    // The live bubble was view-only; the finished message below replaces it.
    endStream(session);
    QString content = response["content"].toString();
    session->chatView->streamDiscard(content.isEmpty());

    // Accumulate into chat["usage"] rather than overwrite: LlmClient reports
    // usage per turn only, and this label is more useful as "how much
    // context has this whole chat burned through" than "last turn only" --
    // the same signal that tells you when it's time to /compact or redact.
    // Stored on the chat object (not just session state) so it persists
    // across reloads. Done *before* the message-append save below so both
    // land in the same write instead of the usage total lagging a turn behind.
    session->chat = chatAddUsage(session->chat, response["usage"].toObject());
    if (response["tokens_per_second"].isDouble())
        session->chat["last_response_tokens_per_second"] = response["tokens_per_second"];
    else session->chat.remove("last_response_tokens_per_second");
    QJsonObject cumulative = session->chat["usage"].toObject();
    session->promptTokens     = cumulative["prompt_tokens"].toInt();
    session->completionTokens = cumulative["completion_tokens"].toInt();

    if (!content.isEmpty()) {
        QJsonObject asstMsg = response["message"].toObject();
        if (asstMsg.isEmpty()) {
            asstMsg["role"]    = "assistant";
            asstMsg["content"] = content;
        }
        QJsonArray messages = session->chat["messages"].toArray();
        messages.append(asstMsg);
        session->chat["messages"] = messages;

        QJsonObject display;
        display["role"] = "assistant";
        display["content"] = content;
        if (asstMsg.contains("reasoning_content")) {
            display["reasoning_content"] = asstMsg["reasoning_content"];
        } else if (asstMsg.contains("reasoning")) {
            display["reasoning_content"] = asstMsg["reasoning"];
        }
        session->chatView->appendMessage("assistant", display, true, messages.size() - 1);
    }
    // Persist metrics even when there is no visible text.
    chatSave(session->chat);

    if (session == tabForChat(m_activeChatId))
        updateQuickSettingsFor(session);
}

void MainWindow::handleToolConfirm(TabSession* session, const QJsonObject& req) {
    Theme theme = makeTheme(m_config.themeMode, m_config.themeAccent);

    // Captured before the modal dialog runs: exec() spins a nested event loop,
    // so the worker can be abandoned (Stop, a finished run) while the user is
    // deciding. The answer still belongs to the run that asked for it.
    ChatWorker* worker = session->worker;

    ToolConfirmResult result;
    QDialog* dlg = buildToolConfirmDialog(this, req["name"].toString(),
                                          req["args"].toObject(), theme,
                                          m_config.uiScale, &result);
    dlg->exec();
    delete dlg;

    // Approving "don't ask again" is remembered on the tab, not the run: the
    // old per-turn flag was cleared on every model round, so the next bash call
    // in the same chat prompted again. Held in memory only -- a tab closed and
    // reopened, or another tab, starts asking again.
    if (result.confirmed && result.approveSession)
        session->toolsApprovedForSession = true;

    if (worker)
        worker->sendConfirmation(result.confirmed, false);
}

void MainWindow::onWorkerError(const QString& msg) {
    auto* worker = qobject_cast<ChatWorker*>(sender());
    if (!worker) return;

    QString chatId = m_workerToChat.value(worker);
    TabSession* session = tabForChat(chatId);
    if (!session) return;

    showTurnError(session, "Error: " + msg);
}

// Show a failed turn and leave the chat consistent behind it.
//
// Display-only by design: the text is Pengy's or the endpoint's, never the
// model's, so it must not become an assistant message in session->chat -- which
// is exactly what happened while a failed request arrived as a final_response.
// Shares its body with onWorkerError (a worker-level failure) so the two cannot
// drift apart.
void MainWindow::showTurnError(TabSession* session, const QString& text) {
    // A partial streamed reply is salvageable on screen but it is NOT an
    // answer: keep the bubble, label it, persist nothing.
    {
        const QString pending = session->streamPending;
        const QString reasoning = session->streamReasoningPending;
        endStream(session);
        if (!reasoning.isEmpty()) session->chatView->streamAppendReasoning(reasoning, false);
        if (!pending.isEmpty()) session->chatView->streamAppend(pending, false);
        session->chatView->streamMarkIncomplete(
            QString::fromUtf8("Incomplete — the reply was cut off and was not saved."));
    }
    session->chatView->appendMessageText("error", text);
    // The run died mid-turn: the last assistant message may hold tool_calls
    // with no result behind them, which 400s on the next request.
    if (!session->chat.isEmpty()) {
        QJsonArray msgs = session->chat["messages"].toArray();
        session->chat["messages"] = cleanDanglingToolCalls(msgs);
        chatSave(session->chat);
    }
    session->thinking    = false;
    session->toolRunning = false;
    updateTabTitle(session);

    if (session == tabForChat(m_activeChatId)) {
        m_stopBtn->hide();
        updateQuickSettingsFor(session);
    }
    // The turn died mid-flight: hold what the user queued rather than spend it on
    // a chat that just failed. Enter releases the oldest.
    refreshQueueUi(session);
}

void MainWindow::onWorkerFinished() {
    auto* worker = qobject_cast<ChatWorker*>(sender());
    if (!worker) return;

    QString chatId = m_workerToChat.take(worker);
    TabSession* session = tabForChat(chatId);
    if (!session) {
        if (m_sudoDialogWorker == worker && m_sudoDialog)
            m_sudoDialog->reject();
        if (m_questionDialogWorker == worker && m_questionDialog)
            m_questionDialog->reject();
        worker->deleteLater();
        return;
    }

    if (m_sudoDialogWorker == worker && m_sudoDialog)
        m_sudoDialog->reject();
    if (m_questionDialogWorker == worker && m_questionDialog)
        m_questionDialog->reject();
    session->worker       = nullptr;
    session->thinking     = false;
    session->toolRunning  = false;
    updateTabTitle(session);

    if (session == tabForChat(m_activeChatId)) {
        m_stopBtn->hide();
        m_confirmTimer->stop();
        updateQuickSettingsFor(session);
    }

    // The turn ended on its own, so what was typed while it ran goes out now.
    // (A Stop parks the queue instead -- see stopWorker -- and a failed turn holds
    // it for the user to decide.)
    if (!session->queue.isEmpty() && !session->queue.held())
        releaseQueued(session);
    else
        refreshQueueUi(session);

    disconnect(worker, nullptr, this, nullptr);
    worker->deleteLater();
}

// ── Worker lifecycle ──────────────────────────────────────────────

void MainWindow::abandonWorkerFor(TabSession* session) {
    if (!session->worker) return;

    ChatWorker* worker = session->worker;
    m_workerToChat.remove(worker);
    worker->cancel();
    if (m_sudoDialogWorker == worker && m_sudoDialog)
        m_sudoDialog->reject();
    if (m_questionDialogWorker == worker && m_questionDialog)
        m_questionDialog->reject();

    // Stop listening for UI updates, but keep the worker alive and tracked so
    // closeEvent can wait for its thread before we (its parent) are destroyed.
    // Its thread still runs to completion; reap + delete it when it finishes.
    disconnect(worker, nullptr, this, nullptr);
    m_abandonedWorkers.append(worker);
    connect(worker, &ChatWorker::finished, this, [this, worker] {
        m_abandonedWorkers.removeOne(worker);
        worker->deleteLater();
    }, Qt::QueuedConnection);

    session->worker = nullptr;
    // A live streaming bubble belongs to the worker that was filling it.
    // Abandoned mid-stream (Stop, tab closed, worker replaced) it becomes a
    // labelled partial: never extended by a later turn, never persisted.
    if (session->chatView) {
        const QString pending = session->streamPending;
        const QString reasoning = session->streamReasoningPending;
        endStream(session);
        if (!reasoning.isEmpty()) session->chatView->streamAppendReasoning(reasoning, false);
        if (!pending.isEmpty()) session->chatView->streamAppend(pending, false);
        session->chatView->streamMarkIncomplete(
            QString::fromUtf8("Interrupted — partial reply, not saved."));
    }
}

void MainWindow::stopWorker() {
    TabSession* session = tabForChat(m_activeChatId);
    if (!session) return;

    abandonWorkerFor(session);

    m_stopBtn->hide();
    m_confirmTimer->stop();
    session->thinking    = false;
    session->toolRunning = false;
    updateTabTitle(session);
    updateQuickSettingsFor(session);

    // Stop means stop: the queue is parked, not spent, so the next thing that runs
    // is the user's decision. Enter in an empty composer releases it.
    if (!session->queue.isEmpty()) session->queue.setHeld(true);
    refreshQueueUi(session);

    if (!session->chat.isEmpty()) {
        QJsonArray msgs = session->chat["messages"].toArray();
        session->chat["messages"] = cleanDanglingToolCalls(msgs);
        session->chatView->appendMessageText("assistant", "⏹ *Stopped*");
        chatSave(session->chat);
    }
}

void MainWindow::redactLast() {
    // User pressed Redact -- drop the last raw message from the active
    // tab's chat and rebuild the view from what remains.
    //
    // Refused while a turn is in flight: popping messages out from under a
    // running worker (which holds its own snapshot for the whole run) would
    // race with the worker's own saves.
    TabSession* session = tabForChat(m_activeChatId);
    if (!session || session->chat.isEmpty()) return;
    if (session->worker) {
        QMessageBox::information(
            this, "Redact",
            "Cannot redact while a response is in progress. Press Stop first.");
        return;
    }
    QJsonArray messages = session->chat["messages"].toArray();
    if (messages.isEmpty()) return;

    session->chat["messages"] = messagesRedactLast(messages);
    chatSave(session->chat);

    session->chatView->clear();
    const QJsonArray remaining = session->chat["messages"].toArray();
    for (int i = 0; i < remaining.size(); ++i)
        renderMessage(session->chatView, remaining[i].toObject(), i);
    session->chatView->renderNow();
}

void MainWindow::pollToolConfirmation() {
    // Check active tab's worker for pending sudo
    TabSession* session = tabForChat(m_activeChatId);
    if (!session || !session->worker || m_sudoDialogOpen) return;
    if (!session->worker->isSudoPending()) return;

    m_sudoDialogOpen = true;
    ChatWorker* worker = session->worker;
    const QString chatId = m_activeChatId;
    const QString host = worker->sudoHost();
    QInputDialog dialog(this);
    dialog.setWindowTitle(host.isEmpty() ? QString("sudo Password")
                                         : QString("sudo Password — %1").arg(host));
    dialog.setLabelText(host.isEmpty() ? QString("Enter sudo password:")
                                       : QString("Enter sudo password for %1:").arg(host));
    dialog.setTextEchoMode(QLineEdit::Password);
    m_sudoDialog = &dialog;
    m_sudoDialogWorker = worker;
    const int result = dialog.exec();
    const QString password = dialog.textValue();
    m_sudoDialog = nullptr;
    m_sudoDialogWorker = nullptr;
    m_sudoDialogOpen = false;

    // The modal dialog's nested event loop can retire or replace the worker.
    TabSession* current = tabForChat(chatId);
    if (!current || current->worker != worker || !worker->isSudoPending()) return;
    if (result == QDialog::Accepted && !password.isEmpty())
        worker->sendSudoPassword(password);
    else
        worker->cancelSudo();
}

// ── Quick settings panel ──────────────────────────────────────────

void MainWindow::updateQuickSettingsFor(TabSession* session) {
    m_chatHistory->updateQuickSettings(modelForSession(session),
        session->chat["reasoning_effort"].isString()
            ? session->chat["reasoning_effort"].toString() : QString("global"));
    m_chatHistory->updateTokenUsage(session->promptTokens, session->completionTokens);
    m_chatHistory->updateResponseRate(session->chat["last_response_tokens_per_second"].toDouble(-1));

    // Drive the status dot + label from this tab's state
    if (session->toolRunning)
        m_chatHistory->setToolRunning(true);
    else if (session->thinking)
        m_chatHistory->setThinking(true);
    else
        m_chatHistory->setThinking(false);
}

// ── Clean shutdown ────────────────────────────────────────────────


void MainWindow::handleQuestionRequest(TabSession* session, const QJsonObject& event) {
    ChatWorker* worker = session->worker;
    if (!worker) return;
    const QString chatId = session->chat["id"].toString();

    QJsonArray questions = event["questions"].toArray();
    if (questions.isEmpty()) {
        worker->sendQuestionAnswers(QStringList());
        return;
    }

    // Show a simple dialog
    Theme theme = makeTheme(m_config.themeMode, m_config.themeAccent);
    QDialog dlg(this);
    dlg.setWindowTitle("Pengy — Questions");
    dlg.setModal(true);
    // No window size constraints here on purpose. A toplevel that advertises a
    // maximum width opens at its minimum *height* on COSMIC (cosmic-comp keeps
    // the requested width but substitutes minimumSizeHint().height()), which
    // collapsed the option list to a ~70px sliver. The width cap is applied to
    // the computed content size below instead.
    dlg.setStyleSheet(appStyleSheet(theme, m_config.uiScale));

    QVBoxLayout* layout = new QVBoxLayout(&dlg);
    QLabel* header = new QLabel("The assistant needs your input:");
    header->setStyleSheet(QString("color:%1; font-weight:bold; padding:4px;").arg(theme["fg"]));
    layout->addWidget(header);

    QVector<QButtonGroup*> groups;
    QVector<QuestionOtherChoice*> otherChoices;
    QScrollArea* scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    QWidget* scrollW = new QWidget;
    QVBoxLayout* scrollL = new QVBoxLayout(scrollW);
    scrollL->setSizeConstraint(QLayout::SetMinAndMaxSize);

    for (int qi = 0; qi < questions.size(); ++qi) {
        QJsonObject q = questions[qi].toObject();
        QGroupBox* gb = new QGroupBox(q["header"].toString());
        gb->setStyleSheet(QString("QGroupBox { color:%1; font-weight:bold; border:1px solid %2; border-radius:6px; margin-top:8px; padding:12px 8px 8px 8px; } QGroupBox::title { subcontrol-origin:margin; left:10px; padding:0 4px; }").arg(theme["primary"], theme["border_soft"]));
        QVBoxLayout* gl = new QVBoxLayout(gb);
        QLabel* qLabel = new QLabel(q["question"].toString());
        qLabel->setWordWrap(true);
        gl->addWidget(qLabel);
        QButtonGroup* bg = new QButtonGroup(&dlg);
        groups.append(bg);
        QJsonArray opts = q["options"].toArray();
        for (int oi = 0; oi < opts.size(); ++oi) {
            QJsonObject opt = opts[oi].toObject();
            // WrappingRadio, not QRadioButton: an option is a sentence, and a plain
            // radio button draws it on one line -- which widened the dialog to fit
            // the longest option instead of wrapping it.
            auto* rb = new WrappingRadio(optionText(opt["label"].toString(), opt["description"].toString()));
            bg->addButton(rb, oi);
            gl->addWidget(rb);
            if (oi == 0) rb->setChecked(true);
        }
        auto* other = new QuestionOtherChoice(opts.isEmpty());
        bg->addButton(other->radio(), opts.size());
        gl->addWidget(other);
        otherChoices.append(other);
        scrollL->addWidget(gb);
    }
    scrollL->addStretch();
    scroll->setWidget(scrollW);
    layout->addWidget(scroll, 1);

    QHBoxLayout* btnL = new QHBoxLayout;
    QPushButton* submit = new QPushButton("Submit Answers");
    submit->setStyleSheet(QString("QPushButton{background-color:%1;color:%2;border:none;border-radius:6px;padding:8px 24px;font-weight:bold;}").arg(theme["primary"], theme["primary_fg"]));
    QPushButton* cancel = new QPushButton("Cancel");
    cancel->setStyleSheet(QString("QPushButton{background-color:%1;color:white;border:none;border-radius:6px;padding:8px 24px;font-weight:bold;}").arg(theme["danger"]));
    btnL->addWidget(submit);
    btnL->addWidget(cancel);
    layout->addLayout(btnL);

    // Size dialog to fit content, with reasonable limits.
    //
    // resize() alone is only a suggestion on Wayland: COSMIC opens a new
    // toplevel at the minimum size it was told about, so the height we want has
    // to be published as the dialog's minimum. Without that the compositor
    // honours only the bare layout minimum (header + buttons, no choices) and
    // the question list is unreadable.
    scrollW->adjustSize();
    const QSize content = scrollW->sizeHint();
    const QRect avail = screen() ? screen()->availableGeometry() : QRect();
    const int maxW = avail.isValid() ? qMin(750, avail.width() - 60) : 750;
    const int maxH = avail.isValid() ? qMin(650, avail.height() - 60) : 650;
    const int idealW = qBound(qMin(480, maxW), content.width() + 40, maxW);
    const int idealH = qBound(qMin(280, maxH), content.height() + 140, maxH);
    // Keep whole options visible even if the dialog is resized down later.
    scroll->setMinimumHeight(qMax(120, idealH - 140));
    dlg.setMinimumSize(qMin(idealW, 560), idealH);
    dlg.resize(idealW, idealH);

    connect(submit, &QPushButton::clicked, &dlg, &QDialog::accept);
    connect(cancel, &QPushButton::clicked, &dlg, &QDialog::reject);

    m_questionDialog = &dlg;
    m_questionDialogWorker = worker;
    const int result = dlg.exec();
    m_questionDialog = nullptr;
    m_questionDialogWorker = nullptr;

    // exec() runs a nested event loop; Stop, tab replacement, or completion
    // can retire this worker before Submit/Cancel is clicked.
    TabSession* current = tabForChat(chatId);
    if (!current || current->worker != worker || !worker->isQuestionPending()) return;
    if (result == QDialog::Accepted) {
        QStringList answers;
        for (int qi = 0; qi < groups.size(); ++qi) {
            QButtonGroup* bg = groups[qi];
            QuestionOtherChoice* other =
                qi < otherChoices.size() ? otherChoices[qi] : nullptr;
            // Other is checked by its own radio/text field; its answer is the
            // field text, not the "Other" label. Typing in the field selects it.
            if (other && bg->checkedButton() == other->radio()) {
                answers.append(other->answerText());
            } else if (auto* wr = dynamic_cast<WrappingRadio*>(bg->checkedButton())) {
                // WrappingRadio knows the separator it was built with; anything
                // else in the group would not, so fall back to the whole text.
                answers.append(wr->answerText());
            } else if (QAbstractButton* checked = bg->checkedButton()) {
                answers.append(checked->text());
            } else {
                answers.append("");
            }
        }
        bool anyAnswer = false;
        for (const QString& answer : answers)
            if (!answer.trimmed().isEmpty()) { anyAnswer = true; break; }
        // An empty "Other" with nothing typed is not an answer (web parity).
        worker->sendQuestionAnswers(anyAnswer ? answers : QStringList());
    } else {
        worker->sendQuestionAnswers(QStringList());
    }
}

void MainWindow::closeEvent(QCloseEvent* event) {
    saveOpenTabs();
    for (auto& session : m_openTabs) {
        if (!session.chat.isEmpty())
            chatSave(session.chat);
    }

    if (m_questionDialog) m_questionDialog->reject();
    if (m_sudoDialog) m_sudoDialog->reject();

    // Cancel every live worker (open tabs + already-abandoned ones) and wait
    // for its thread to stop.  Workers are parented to this window, so letting
    // one run past our destruction would use-after-free `this` in its thread.
    QVector<ChatWorker*> workers;
    for (auto& session : m_openTabs) {
        if (session.worker) workers.append(session.worker);
    }
    workers += m_abandonedWorkers;

    for (ChatWorker* w : workers) {
        if (w) w->cancel();
    }
    for (ChatWorker* w : workers) {
        if (w) w->wait(3000);
    }

    QMainWindow::closeEvent(event);
}
