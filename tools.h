#pragma once
#include <QString>
#include <QJsonObject>
#include <QJsonArray>
#include <QSet>
#include <QHash>
#include <QMutex>
#include <atomic>
#include <functional>

namespace Tools {

/// Blocking callback that prompts the user for a sudo password.
/// Called with the target host (empty for the local machine) so the prompt
/// can name it.  Returns the password, or an empty string if the user cancels.
using SudoPasswordFn = std::function<QString(const QString& host)>;

/// Per-run tool state: sudo provider, cached sudo passwords (keyed by host,
/// empty = local), and the set of active subprocess groups.  Each concurrent
/// run (e.g. one per GUI tab) gets its own context so a sudo prompt is routed
/// to the right run and pressing Stop on one run kills only that run's
/// subprocesses — never another tab's.  A password is never offered to a host
/// it wasn't entered for.  Callers that don't supply a context (CLI, Web) use
/// the default context.
class ToolContext {
public:
    void           setSudoProvider(SudoPasswordFn fn);
    SudoPasswordFn sudoProvider();
    /// Cached password for *host* (empty host = local); empty if none.
    QString        cachedSudoPassword(const QString& host = {});
    bool           hasCachedSudoPassword(const QString& host = {});
    void           setCachedSudoPassword(const QString& pw, const QString& host = {});
    /// Discard *host*'s cached password (after a failed sudo authentication).
    void           forgetSudoPassword(const QString& host = {});
    void           clearSudo();

    /// Queue an image for attachment to the conversation.
    ///
    /// execute() returns a QString and OpenAI-compatible APIs only accept
    /// string content in a role:"tool" message, so read_image can't hand the
    /// picture back through its return value.  It parks the encoded image here
    /// and the LLM loop drains the queue once every tool result is in place.
    void addPendingImage(const QString& path, const QString& mime,
                         const QByteArray& b64);
    /// Return queued images and clear the queue.
    QJsonArray takePendingImages();

    void registerProcess(qint64 pid);
    void unregisterProcess(qint64 pid);
    void killAll();                 // kill every subprocess in this context

private:
    QMutex         m_mutex;
    SudoPasswordFn m_sudoProvider;
    QHash<QString, QString> m_cachedSudoPasswords;
    QSet<qint64>   m_procs;
    QJsonArray     m_pendingImages;
};

/// The tool list the model sees on this platform (platformTools applied).
const QJsonArray& toolDefinitions();

// Windows tool surface (run_powershell), exposed for tests.
/// The POSIX tool list.
const QJsonArray& baseToolDefinitions();
/// *base* as seen on this machine: run_powershell instead of run_bash on Windows,
/// and run_python flagged when there is no interpreter (pythonAvailable false).
QJsonArray platformTools(const QJsonArray& base, bool windows,
                         const QString& powershellLabel, bool isAdmin,
                         bool pythonAvailable = true);
/// "PowerShell 7" for pwsh, else "Windows PowerShell 5.1".
QString    powershellLabel(const QString& path);
/// The fixed run_powershell prelude with *scriptPath* filled in.
QString    powershellPrelude(const QString& scriptPath);
/// Strip ANSI escape sequences (CSI colours, OSC hyperlinks) from captured
/// output: pwsh colours error records even into a pipe and only honours
/// OutputRendering=PlainText from 7.5 on.
QString    stripAnsi(const QString& text);
/// Error for a local run_bash on Windows (remote-only there); empty if allowed.
QString    windowsLocalRunBashError(bool windows, const QString& host);
/// run_powershell against an explicit executable (empty = not found).
QString    runPowershellWith(const QString& exe, const QJsonObject& args,
                             std::atomic<bool>* cancel = nullptr,
                             ToolContext* ctx = nullptr);
bool       isReadOnly(const QString& name);
void       setUserAgent(const QString& ua);
void       setTimeout(int secs);
void       setToolOutputMaxChars(int chars);
void       setDownloadMaxMb(int mb);
void       setImageLimits(int maxDimension, double maxMb, int quality);
/// Drain images queued by read_image for *ctx* (default context when null).
QJsonArray takePendingImages(ToolContext* ctx = nullptr);
/// Test hook for the download-filename sanitiser (the tool itself needs network).
QString    safeDownloadNameForTest(const QString& raw);
/// Test hook for the tail-biased command-output snipper.
QString    snipMiddleForTest(const QString& text);
/// Validate and coerce tool-call arguments against the tool's JSON schema
/// (*parameters*; null = unknown tool, passed through).  Returns the error
/// text for the model, or an empty string with the coerced arguments in *out*.
/// See pengy/core/tool_args.py.
QString    normalizeArguments(const QString& name, const QJsonObject& args,
                              const QJsonObject* parameters, QJsonObject& out);
/// Schema-check ask_user_question, which the harness handles instead of
/// execute(), so a malformed call reaches the model as an error rather than
/// reaching the user as an empty or broken prompt.  Same contract as
/// normalizeArguments().
QString    validateQuestionArguments(const QJsonObject& args, QJsonObject& out);
/// Parse a tool call's raw JSON argument string: "" is {}, one level of
/// double encoding is unwrapped, and anything else that isn't a JSON object
/// becomes {"_raw_arguments": raw} so normalizeArguments() reports it.
QJsonObject parseRawArguments(const QString& raw);
QString    execute(const QString& name, const QJsonObject& args,
                   std::atomic<bool>* cancel = nullptr,
                   ToolContext* ctx = nullptr);

// Operates on the default context (CLI/Web).  The tabbed GUI uses a per-run
// ToolContext instead.
void       killActiveProcesses();
/// Remove every askpass helper still on disk (the CLI's signal path, before
/// it re-raises the signal and skips the helpers' destructors).
void       cleanupAskpassHelpers();
void setSudoPasswordProvider(SudoPasswordFn fn);
void clearSudoPasswordProvider();

/// Rewrite every `sudo` in *command* to `sudo -A` (askpass). Exposed for tests.
QString rewriteSudoForAskpass(QString command);

// run_bash host= helpers, exposed for tests.
/// Error message if *host* is not a safe ssh destination; empty if it is.
QString validateHost(const QString& host);
/// POSIX single-quote *s* (same rules as Python's shlex.quote).
QString shellQuote(const QString& s);
/// Fill the remote wrapper's placeholders; *useSudo* selects the askpass path.
QString buildRemoteScript(const QString& command, bool useSudo,
                          const QString& password, const QString& cwd);
/// The remote wrapper template (byte-identical across editions).
QString remoteWrapper();

} // namespace Tools
