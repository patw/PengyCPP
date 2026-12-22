#pragma once
#include <QString>
#include <QJsonObject>
#include <utility>

struct Config {
    // A local server, not a hosted API: Pengy's audience runs Ollama or llama.cpp
    // on their own machine, so the default endpoint is Ollama's OpenAI-compatible
    // port, which needs no API key.
    QString baseUrl          = "http://127.0.0.1:11434/v1";
    QString apiKey;
    // Deliberately empty: a local server ships no model of its own (a fresh
    // `ollama list` is empty), so naming one would be a lie that fails on the
    // user's first message.  An empty model produces Pengy's own "pick a model"
    // instructions instead -- see noModelHelp() in llmclient.h.
    QString model            = "";
    QString systemMessage    =
        "You are a helpful assistant named Pengy. "
        "The current date is {date} and the user is {username} on host {hostname} which is {osinfo}.";
    QString toolConfirmation = "none";
    // "off" | "tools" | "tools+user" — render `[YYYY-MM-DD HH:MM:SS] ` from
    // each message's stored `ts` into the provider view so the model can
    // reason about elapsed time between tool calls. Recording `ts` is
    // unconditional; this gates rendering only. The stamp is a pure function
    // of the stored `ts` (design doc §2 I2), so the rendered history is
    // byte-stable and cache-prefix-safe.
    QString timestampsInProviderView = "tools";
    QString reasoningEffort;
    bool preserveReasoning   = false;
    // Stream replies as they arrive (GUI, CLI, Web). Default on; false restores
    // the classic all-at-once render. The persisted message is identical either way.
    bool stream              = true;
    int  contextKeepTurns    = 0;
    bool autoContextRecovery = true;
    int recoveryKeepTurns = 3;
    int outputTokenLimit = 0;
    QString outputTokenParameter = "max_tokens";
    quint64 contextWindow = 0;
    QJsonObject contextWindows;
    QJsonObject contextWindowModes;
    bool contextWindowAuto = false;
    int compactAtPercent = 75;
    QString emptyReplyThinkingOff;
    QJsonObject emptyReplyThinkingOffModels;
    int  attachmentContextKeepTurns = 4;
    int  uiScale             = 100;
    QString themeMode        = "system"; // "system" | "light" | "dark"
    QString themeAccent      = "default"; // default | blue | teal | green | orange | red | pink | purple
    // How the sidebar status dot is drawn: "circle" (flat) or "gel" (translucent bead).
    QString statusDotStyle   = "circle";
    QString userAgent        = "PengyAgent/1.0";
    int  llmTimeout          = 300;
    int  toolTimeout         = 300;
    int  toolOutputMaxChars  = 50000;
    int  downloadMaxMb       = 100;
    // Where skills live. Empty means the documented default (~/skills); the
    // Settings → Extras tab shows and edits this, and an explicit ~/skills is
    // normalised back to empty so it never pins a future default.
    QString skillsDir;
    // Chat role labels. The label is the whole string the renderer draws: no
    // glyph is appended by the view, so the emoji lives in the string and removing
    // it is a settings edit. {username} and {hostname} expand the way they do in
    // the system-message template. {username} is the login name, so there is no
    // separate display name: a name is written into the label itself, which keeps
    // this at two fields, one per role. showNodeInLabel decides whether {hostname}
    // expands to ' (host)' or to nothing -- it matters because the same chats are
    // opened on several machines. Labels are derived at render time and never
    // written into a chat file; a blank field restores the shipped default.
    QString userLabel;
    QString assistantLabel;
    bool showNodeInLabel = true;
    int  imageMaxDimension   = 4096;
    double imageMaxMb        = 4.5;
    int  imageQuality        = 85;

    QStringList openTabs;   // persisted list of open chat IDs

    QJsonObject extraSettings; // Preserve keys owned by newer/other editions.

    QJsonObject toJson() const;
    static Config fromJson(const QJsonObject& obj);
};

Config  configLoad();
bool    configSave(const Config& cfg);
QString configRenderSystemMessage(const QString& tmpl);

/// (human label, assistant label) for the chat role labels, derived from this
/// node's config. Display-only: nothing is stored in the chat file.
QPair<QString, QString> configChatIdentity(const Config& cfg);

/// The shipped default for each label field. Settings shows these in the fields so
/// the default shape is visible, and saving one back stores empty rather than
/// pinning today's default into the config file.
QString configDefaultUserLabel();
QString configDefaultAssistantLabel();
void    setConfigDir(const QString& path);
QString pengyConfigDirPath();

// ── Persistent model-list cache (shared with the Python/Rust editions) ──────
// Stored in <config>/models_cache.json, keyed by base URL. Returns an empty
// list when there is no cache or the endpoint does not match.
QStringList modelCacheForBaseUrl(const QString& baseUrl);
bool        modelCacheSave(const QString& baseUrl, const QStringList& models);

std::pair<QString,quint64> compactionPolicy(const Config& config,const QString& model);
bool setCompactionPolicy(Config& config,const QString& model,const QString& mode,quint64 window,int percent,QString& error);
