#include "config.h"
#include <QFile>
#include <QDir>
#include <QJsonDocument>
#include <QJsonArray>
#include <QDateTime>
#include <QSysInfo>
#include <cmath>
#include <limits>

/* Resolve the pengy config directory.
 *
 * Resolution order (highest priority first), matching the Python and Rust
 * editions so all three share the same settings/chats/tasks:
 *   1. setConfigDir()      -- --config-dir, test fixtures
 *   2. PENGY_CONFIG_DIR    -- CI, test harnesses, throw-away runs
 *   3. $XDG_CONFIG_HOME/pengy, else $HOME/.config/pengy
 *
 * PENGY_CONFIG_DIR is what anything driving a *built binary* should set:
 * without it the only lever was $HOME/$XDG_CONFIG_HOME, so a harness that
 * forgot silently used the real settings -- and the real API key. */
static QString& configDirOverride() {
    static QString override;
    return override;
}

void setConfigDir(const QString& path) {
    configDirOverride() = path;
}

// Expand a leading "~" so PENGY_CONFIG_DIR=~/scratch behaves as a shell user
// expects (the Python edition's expanduser()).
static QString expandHome(const QString& path) {
    if (path == "~")
        return QDir::homePath();
    if (path.startsWith("~/"))
        return QDir::homePath() + path.mid(1);
    return path;
}

QString pengyConfigDirPath() {
    QString& override = configDirOverride();
    if (!override.isEmpty())
        return override;
    const QString envDir = qEnvironmentVariable("PENGY_CONFIG_DIR");
    if (!envDir.isEmpty())
        return expandHome(envDir);
    QString base = qEnvironmentVariable("XDG_CONFIG_HOME");
    if (base.isEmpty())
        base = QDir::homePath() + "/.config";
    return base + "/pengy";
}

static QString configFilePath() {
    return pengyConfigDirPath() + "/settings.json";
}

static void backupCorruptFile(const QString& path) {
    QString ts = QString::number(QDateTime::currentSecsSinceEpoch());
    QFileInfo fi(path);
    // Full filename + suffix, matching the Python/Rust editions' quarantine
    // naming (e.g. "settings.json.corrupt-1712345678").
    QString backup = fi.dir().filePath(fi.fileName() + ".corrupt-" + ts);
    QFile::rename(path, backup);
}

QJsonObject Config::toJson() const {
    QJsonObject o = extraSettings;
    o["base_url"]           = baseUrl;
    o["api_key"]            = apiKey;
    o["model"]              = model;
    o["system_message"]     = systemMessage;
    o["tool_confirmation"]  = toolConfirmation;
    o["timestamps_in_provider_view"] = timestampsInProviderView;
    o["reasoning_effort"]   = reasoningEffort;
    o["preserve_reasoning"] = preserveReasoning;
    o["stream"]             = stream;
    o["context_keep_turns"] = contextKeepTurns;
    o["auto_context_recovery"] = autoContextRecovery;
    o["recovery_keep_turns"] = recoveryKeepTurns;
    o["output_token_limit"] = outputTokenLimit;
    o["output_token_parameter"] = outputTokenParameter;
    o["context_window"] = qint64(contextWindow);
    o["context_windows"] = contextWindows;
    o["context_window_modes"] = contextWindowModes;
    o["context_window_auto"] = contextWindowAuto;
    o["compact_at_percent"] = compactAtPercent;
    o["empty_reply_thinking_off"] = emptyReplyThinkingOff;
    o["empty_reply_thinking_off_models"] = emptyReplyThinkingOffModels;
    o["attachment_context_keep_turns"] = attachmentContextKeepTurns;
    o["ui_scale"]           = uiScale;
    o["theme_mode"]         = themeMode;
    o["theme_accent"]       = themeAccent;
    o["status_dot_style"]   = statusDotStyle;
    o["user_agent"]         = userAgent;
    o["llm_timeout"]        = llmTimeout;
    o["tool_timeout"]       = toolTimeout;
    o["tool_output_max_chars"] = toolOutputMaxChars;
    o["download_max_mb"]       = downloadMaxMb;
    o["skills_dir"]            = skillsDir;
    o["user_label"]            = userLabel;
    o["assistant_label"]       = assistantLabel;
    o["show_node_in_label"]    = showNodeInLabel;
    o["image_max_dimension"] = imageMaxDimension;
    o["image_max_mb"]        = imageMaxMb;
    o["image_quality"]       = imageQuality;
    QJsonArray tabs;
    for (const QString& t : openTabs) tabs.append(t);
    o["open_tabs"] = tabs;
    return o;
}

Config Config::fromJson(const QJsonObject& o) {
    Config c;
    const QJsonObject known = c.toJson();
    for (auto it = o.begin(); it != o.end(); ++it) {
        if (!known.contains(it.key())) c.extraSettings.insert(it.key(), it.value());
    }
    if (o.contains("base_url"))           c.baseUrl           = o["base_url"].toString(c.baseUrl);
    if (o.contains("api_key"))            c.apiKey            = o["api_key"].toString();
    if (o.contains("model"))              c.model             = o["model"].toString(c.model);
    if (o.contains("system_message"))     c.systemMessage     = o["system_message"].toString(c.systemMessage);
    if (o.contains("tool_confirmation"))  c.toolConfirmation  = o["tool_confirmation"].toString(c.toolConfirmation);
    if (o.contains("timestamps_in_provider_view")) c.timestampsInProviderView = o["timestamps_in_provider_view"].toString("tools");
    if (o.contains("reasoning_effort"))   c.reasoningEffort   = o["reasoning_effort"].toString(c.reasoningEffort);
    if (o.contains("preserve_reasoning")) c.preserveReasoning = o["preserve_reasoning"].toBool(false);
    if (o.contains("stream"))             c.stream             = o["stream"].toBool(true);
    if (o.contains("auto_context_recovery")) c.autoContextRecovery = o["auto_context_recovery"].toBool(true);
    if (o.contains("recovery_keep_turns")) c.recoveryKeepTurns = qMax(0, o["recovery_keep_turns"].toInt(3));
    if (o.contains("output_token_limit")) c.outputTokenLimit = qMax(0, o["output_token_limit"].toInt(0));
    if (o.contains("output_token_parameter")) c.outputTokenParameter = o["output_token_parameter"].toString("max_tokens");
    const double window = o["context_window"].toDouble(-1);
    if (o["context_window"].isDouble() && std::isfinite(window) && window >= 0
        && std::floor(window) == window && window < double(std::numeric_limits<quint64>::max()))
        c.contextWindow = quint64(window);
    if (o.contains("context_windows")) c.contextWindows = o["context_windows"].toObject();
    if (o.contains("context_window_modes")) c.contextWindowModes = o["context_window_modes"].toObject();
    if (o.contains("context_window_auto")) c.contextWindowAuto = o["context_window_auto"].toBool(false);
    if (o.contains("compact_at_percent")) c.compactAtPercent = o["compact_at_percent"].toInt(75);
    if (o.contains("empty_reply_thinking_off")) c.emptyReplyThinkingOff = o["empty_reply_thinking_off"].toString();
    if (o.contains("empty_reply_thinking_off_models")) c.emptyReplyThinkingOffModels = o["empty_reply_thinking_off_models"].toObject();
    if (o.contains("context_keep_turns")) c.contextKeepTurns  = qMax(0, o["context_keep_turns"].toInt(0));
    if (o.contains("attachment_context_keep_turns")) c.attachmentContextKeepTurns = qMax(0, o["attachment_context_keep_turns"].toInt(4));
    if (o.contains("ui_scale"))           c.uiScale           = o["ui_scale"].toInt(100);
    if (o.contains("theme_mode"))         c.themeMode         = o["theme_mode"].toString(c.themeMode);
    if (o.contains("theme_accent"))       c.themeAccent       = o["theme_accent"].toString(c.themeAccent);
    if (o.contains("status_dot_style"))   c.statusDotStyle    = o["status_dot_style"].toString(c.statusDotStyle);
    if (o.contains("user_agent"))         c.userAgent         = o["user_agent"].toString(c.userAgent);
    if (o.contains("llm_timeout"))        c.llmTimeout        = o["llm_timeout"].toInt(300);
    if (o.contains("tool_timeout"))       c.toolTimeout       = o["tool_timeout"].toInt(300);
    if (o.contains("tool_output_max_chars")) c.toolOutputMaxChars = o["tool_output_max_chars"].toInt(250000);
    if (o.contains("download_max_mb"))       c.downloadMaxMb       = o["download_max_mb"].toInt(100);
    if (o.contains("skills_dir"))            c.skillsDir           = o["skills_dir"].toString();
    if (o.contains("user_label"))            c.userLabel           = o["user_label"].toString();
    if (o.contains("assistant_label"))       c.assistantLabel      = o["assistant_label"].toString();
    if (o.contains("show_node_in_label"))    c.showNodeInLabel     = o["show_node_in_label"].toBool(true);
    if (o.contains("image_max_dimension")) c.imageMaxDimension = o["image_max_dimension"].toInt(4096);
    if (o.contains("image_max_mb"))        c.imageMaxMb        = o["image_max_mb"].toDouble(4.5);
    if (o.contains("image_quality"))       c.imageQuality      = o["image_quality"].toInt(85);
    if (o.contains("open_tabs")) {
        for (const auto& v : o["open_tabs"].toArray())
            c.openTabs.append(v.toString());
    }
    return c;
}

Config configLoad() {
    QString path = configFilePath();
    QFile f(path);
    if (f.open(QIODevice::ReadOnly)) {
        QByteArray data = f.readAll();
        f.close();
        QJsonParseError err;
        QJsonDocument doc = QJsonDocument::fromJson(data, &err);
        if (err.error == QJsonParseError::NoError && doc.isObject()) {
            return Config::fromJson(doc.object());
        }
        backupCorruptFile(path);
    }
    Config def;
    configSave(def);
    return def;
}

bool configSave(const Config& cfg) {
    QString path = configFilePath();
    QFileInfo fi(path);
    QDir().mkpath(fi.dir().absolutePath());

    QByteArray json = QJsonDocument(cfg.toJson()).toJson(QJsonDocument::Indented);
    QString tmp = path + ".tmp";
    QFile f(tmp);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    f.write(json);
    f.close();
    QFile::remove(path);
    return QFile::rename(tmp, path);
}

// ── Persistent model-list cache ──────────────────────────────────

static QString modelCachePath() {
    return pengyConfigDirPath() + "/models_cache.json";
}

static QString normalizeBaseUrl(QString url) {
    url = url.trimmed();
    while (url.endsWith('/')) url.chop(1);
    return url.toLower();
}

QStringList modelCacheForBaseUrl(const QString& baseUrl) {
    static const int MAX_MODELS = 500;

    QFile f(modelCachePath());
    if (!f.open(QIODevice::ReadOnly)) return {};
    QJsonParseError err;
    QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
    f.close();

    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        backupCorruptFile(modelCachePath());
        return {};
    }

    QJsonObject o = doc.object();
    if (normalizeBaseUrl(o["url"].toString()) != normalizeBaseUrl(baseUrl))
        return {};

    QStringList models;
    for (const QJsonValue& v : o["models"].toArray()) {
        QString m = v.toString();
        if (!m.isEmpty()) models << m;
    }
    models.sort();
    models.removeDuplicates();
    if (models.size() > MAX_MODELS) models = models.mid(0, MAX_MODELS);
    return models;
}

bool modelCacheSave(const QString& baseUrl, const QStringList& models) {
    static const int MAX_MODELS = 500;

    QString path = modelCachePath();
    QFileInfo fi(path);
    QDir().mkpath(fi.dir().absolutePath());

    QStringList sorted = models;
    sorted.removeAll(QString());
    sorted.sort();
    sorted.removeDuplicates();
    if (sorted.size() > MAX_MODELS) sorted = sorted.mid(0, MAX_MODELS);

    QJsonObject o;
    QString url = baseUrl.trimmed();
    while (url.endsWith('/')) url.chop(1);
    o["url"] = url;
    o["fetched_at"] = (double)QDateTime::currentSecsSinceEpoch();
    QJsonArray arr;
    for (const QString& m : sorted) arr.append(m);
    o["models"] = arr;

    QByteArray json = QJsonDocument(o).toJson(QJsonDocument::Compact);
    QString tmp = path + ".tmp";
    QFile f(tmp);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    f.write(json);
    f.close();
    QFile::remove(path);
    return QFile::rename(tmp, path);
}

QString configRenderSystemMessage(const QString& tmpl) {
    QString date     = QDate::currentDate().toString("MMMM dd, yyyy");
    QString username = qEnvironmentVariable("USER", qEnvironmentVariable("USERNAME", "unknown"));
    QString hostname;
    {
        QFile f("/etc/hostname");
        if (f.open(QIODevice::ReadOnly))
            hostname = QString::fromUtf8(f.readAll()).trimmed();
        if (hostname.isEmpty())
            hostname = "unknown";
    }
    QString osinfo = QSysInfo::productType() + " " + QSysInfo::currentCpuArchitecture();

    QString result = tmpl;
    result.replace("{date}",     date);
    result.replace("{username}", username);
    result.replace("{hostname}", hostname);
    result.replace("{osinfo}",   osinfo);
    return result;
}

QString configDefaultUserLabel() {
    // "You" is a literal here, not {username}: the label field is the whole string,
    // and the login name is reached by writing {username} into it.
    return QStringLiteral("You ") + QString::fromUtf8("\xf0\x9f\xa7\x91");
}

QString configDefaultAssistantLabel() {
    return QStringLiteral("Pengy{hostname} ") + QString::fromUtf8("\xf0\x9f\xa4\x96");
}

QPair<QString, QString> configChatIdentity(const Config& cfg) {
    // Shipped defaults: the glyphs live here, not in the view, so deleting one
    // is a settings edit. A blank (or whitespace-only) field restores these.
    const QString defaultUser = configDefaultUserLabel();
    const QString defaultAssistant = configDefaultAssistantLabel();

    // {username} is the login name, the same value the system prompt uses. There is
    // no separate display name: it would only ever fill a placeholder in the very
    // label field next to it, so a name is written into the label itself.
    QString human = qEnvironmentVariable("USER", qEnvironmentVariable("USERNAME", "You"));
    if (human.trimmed().isEmpty()) human = "You";

    // {hostname} expands to ' (host)' only when asked; a template that leaves the
    // token out never names the machine -- no hidden appending.
    QString hostSlot;
    if (cfg.showNodeInLabel) {
        QString hostname;
        QFile f("/etc/hostname");
        if (f.open(QIODevice::ReadOnly)) hostname = QString::fromUtf8(f.readAll()).trimmed();
        if (hostname.isEmpty()) hostname = QSysInfo::machineHostName();
        if (!hostname.isEmpty()) hostSlot = QStringLiteral(" (%1)").arg(hostname);
    }

    const auto expand = [&](const QString& tmpl, const QString& fallback) {
        QString use = tmpl.trimmed().isEmpty() ? fallback : tmpl;
        use.replace("{username}", human).replace("{hostname}", hostSlot);
        return use.trimmed();
    };
    // A label that expands to nothing (say, "{hostname}" with the host hidden)
    // must not render a label-less chat, so the shipped default fills in.
    QString user = expand(cfg.userLabel, defaultUser);
    QString assistant = expand(cfg.assistantLabel, defaultAssistant);
    if (user.isEmpty()) user = defaultUser;
    if (assistant.isEmpty()) assistant = defaultAssistant;
    return {user, assistant};
}

std::pair<QString,quint64> compactionPolicy(const Config& c,const QString& model) {
    auto window=c.contextWindows.contains(model)?quint64(c.contextWindows[model].toDouble()):c.contextWindow;
    QString mode=c.contextWindowModes[model].toString();
    if(mode!="off"&&mode!="auto"&&mode!="explicit")mode=window?"explicit":(c.contextWindows.contains(model)||!c.contextWindowAuto?"off":"auto");
    return {mode,window};
}
bool setCompactionPolicy(Config& c,const QString& model,const QString& mode,quint64 window,int percent,QString& error){
    if(model.trimmed().isEmpty()){error="Select a model before changing proactive compaction";return false;}
    if(mode!="off"&&mode!="auto"&&mode!="explicit"){error="Mode must be off, auto, or explicit";return false;}
    if(mode=="explicit"&&(window==0||window>2147483647)){error="Explicit window must be 1–2147483647 tokens";return false;}
    if(percent<1||percent>100){error="Threshold must be 1–100 percent";return false;}
    c.contextWindowModes[model]=mode;if(mode=="explicit")c.contextWindows[model]=qint64(window);c.compactAtPercent=percent;return true;
}
