#include "../streammarkdown.h"
#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QNetworkReply>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QDateTime>
#include <QUuid>
#include <QTextStream>
#include <QRegularExpression>
#include <QSet>
#include <QStringDecoder>
#include <atomic>
#include <chrono>
#include <iostream>
#include <iterator>
#include <mutex>
#include <thread>
#include <cstdio>
#include <functional>
#ifdef Q_OS_WIN
#  include <io.h>
#endif

#ifdef Q_OS_UNIX
#  include <readline/readline.h>
#  include <readline/history.h>
#  include <termios.h>
#  include <unistd.h>
#  include <sys/ioctl.h>
#  include <sys/stat.h>
#  include <csignal>
#  include <fcntl.h>
#  include <poll.h>
#endif

#include "../config.h"
#include "../chatmanager.h"
#include "../llmclient.h"
#include "invocation.h"
#include "../taskmanager.h"
#include "../tools.h"
#include "../attachments.h"
#include "../provider_messages.h"
#include "../about.h"
#include "../titlegen.h"
#include "../chatsearchcore.h"
#include "inputqueue.h"
#include "version.h"

// ── Terminal colors ──────────────────────────────────────────────────

#ifdef Q_OS_UNIX
static bool g_color = false;
#else
static bool g_color = false;
#endif

static inline QString clr(const char* code, const QString& s) {
    return g_color ? (QLatin1String(code) + s + QLatin1String("\033[0m")) : s;
}
static inline QString bold(const QString& s)   { return clr("\033[1m",  s); }
static inline QString dim(const QString& s)    { return clr("\033[2m",  s); }
static inline QString green(const QString& s)  { return clr("\033[32m", s); }
static inline QString cyan(const QString& s)   { return clr("\033[36m", s); }
static inline QString blue(const QString& s)   { return clr("\033[34m", s); }
static inline QString red(const QString& s)    { return clr("\033[31m", s); }
static inline QString yellow(const QString& s) { return clr("\033[33m", s); }

static void out(const QString& s) {
    fputs(s.toUtf8().constData(), stdout);
    fflush(stdout);
}
static void outln(const QString& s = {}) { out(s + '\n'); }

// Write a failed turn to stderr.
//
// The text is Pengy's own (credential failures are translated to /apikey
// instructions) or the endpoint's, but never the model's -- so it must not go to
// stdout, where scripts and `--output json` are reading, and it must not be
// appended to the chat history the way an assistant message is (see the
// "error" branch in PengyCliApp::onEvent).  Colour only for a terminal, so a
// cron log or a captured stream stays readable.
static bool stdinIsTerminal() {
#ifdef Q_OS_UNIX
    return isatty(STDIN_FILENO);
#else
    return _isatty(_fileno(stdin));
#endif
}

static bool stdoutIsTerminal() {
#ifdef Q_OS_UNIX
    return isatty(STDOUT_FILENO);
#else
    return _isatty(_fileno(stdout));
#endif
}

static bool stderrIsTerminal() {
#ifdef Q_OS_UNIX
    return isatty(STDERR_FILENO);
#else
    return _isatty(_fileno(stderr));
#endif
}

static void err(const QString& s) {
    const QByteArray text = s.toUtf8();
#ifdef Q_OS_UNIX
    const bool stderrIsTerminal = isatty(STDERR_FILENO);
#else
    // Windows builds deliberately keep stderr uncoloured. The CLI's colour
    // escape sequences are optional display polish, never a dependency on
    // POSIX isatty()/STDERR_FILENO being available.
    const bool stderrIsTerminal = false;
#endif
    if (stderrIsTerminal)
        fputs((QByteArray("\033[31m") + text + QByteArray("\033[0m")).constData(), stderr);
    else
        fputs(text.constData(), stderr);
    fputc('\n', stderr);
    fflush(stderr);
}
static void prompt(const QString& p) { out(bold(p)); }

// sanitizeDisplay() lives in ../sanitize.h so CLI + tests share one definition.
#include "../sanitize.h"

// ── Markdown-to-terminal renderer ────────────────────────────────────

static QString renderInline(const QString& text) {
    QString result = text;

    {
        QRegularExpression re("`([^`\\n]+)`");
        result.replace(re, g_color ? "\033[2;36m\\1\033[0m" : "\\1");
    }
    {
        QRegularExpression re("\\*\\*([^*\\n]+)\\*\\*");
        result.replace(re, g_color ? "\033[1m\\1\033[0m" : "\\1");
    }
    {
        QRegularExpression re("\\*([^*\\n]+)\\*");
        result.replace(re, g_color ? "\033[3m\\1\033[0m" : "\\1");
    }
    {
        QRegularExpression re("\\[([^\\]]+)\\]\\(([^)]+)\\)");
        result.replace(re, g_color ? "\033[36m\\1\033[0m (\\2)" : "\\1 (\\2)");
    }

    return result;
}

static void renderMarkdownToTerminal(const QString& text) {
    const QStringList lines = text.split('\n');
    bool inCodeBlock = false;
    bool inList = false;
    int listNum = 0;

    for (int i = 0; i < lines.size(); i++) {
        const QString& line = lines[i];
        const QString trimmed = line.trimmed();

        if (trimmed.startsWith("```")) {
            if (inCodeBlock) {
                inCodeBlock = false;
                outln(dim(""));
            } else {
                if (inList) { outln(""); inList = false; }
                inCodeBlock = true;
            }
            continue;
        }

        if (inCodeBlock) {
            outln(dim(line));
            continue;
        }

        if (trimmed.isEmpty()) {
            if (inList) { outln(""); inList = false; }
            if (i + 1 < lines.size() && !lines[i + 1].trimmed().isEmpty())
                outln();
            continue;
        }

        if (trimmed == "---" || trimmed == "***" || trimmed == "___") {
            if (inList) { outln(""); inList = false; }
            QString rule = QString("─").repeated(60);
            outln(dim(rule));
            continue;
        }

        if (trimmed.startsWith("### ")) {
            if (inList) { outln(""); inList = false; }
            outln(bold(renderInline(trimmed.mid(4))));
            outln();
            continue;
        }
        if (trimmed.startsWith("## ")) {
            if (inList) { outln(""); inList = false; }
            outln(bold(renderInline(trimmed.mid(3))));
            outln();
            continue;
        }
        if (trimmed.startsWith("# ")) {
            if (inList) { outln(""); inList = false; }
            outln(bold(renderInline(trimmed.mid(2))));
            outln();
            continue;
        }

        if (trimmed.startsWith("> ")) {
            if (inList) { outln(""); inList = false; }
            outln("  " + dim("│") + " " + renderInline(trimmed.mid(2)));
            continue;
        }
        if (trimmed == ">") {
            if (inList) { outln(""); inList = false; }
            outln("  " + dim("│"));
            continue;
        }

        if (trimmed.startsWith("- ") || trimmed.startsWith("* ")) {
            if (!inList) inList = true;
            outln("  " + cyan("•") + " " + renderInline(trimmed.mid(2)));
            continue;
        }

        {
            QRegularExpression re("^(\\d+)\\. (.+)");
            auto m = re.match(trimmed);
            if (m.hasMatch()) {
                if (!inList) { inList = true; listNum = 0; }
                listNum++;
                outln("  " + cyan(QString::number(listNum) + ".") + " " + renderInline(m.captured(2)));
                continue;
            }
        }

        if (inList) { outln(""); inList = false; }
        outln(renderInline(trimmed));
    }

    if (inCodeBlock) outln(dim(""));
    if (inList) outln();
}

// ── Secure password input ────────────────────────────────────────────

// ── Type-ahead captured while a turn runs ────────────────────────────
//
// Nothing reads stdin during a turn: the REPL is inside the turn, so the only
// thing holding what the user types is the terminal's line discipline. That was
// lossy and unsafe -- a prompt raised mid-turn (tool confirmation, question,
// sudo) read that buffered text as its answer, and because a blank line meant
// "1 = Execute", pressing Enter twice while waiting ran the next write tool.
//
// So during a turn this namespace owns stdin: a thread polls fd 0, completes
// lines, and the turn's 100 ms cancel poll announces them and queues them. Every
// prompt calls suspend() first, which stops the thread and flushes a half-typed
// line, so a prompt only ever sees what was typed at that prompt.
namespace TypeAhead {

#ifdef Q_OS_UNIX

static std::mutex          g_mutex;
static InputQueue          g_queue;    // accepted, waiting to be sent
static QStringList         g_pending;  // captured, not yet announced
static std::atomic<bool>   g_active{false};
static std::atomic<bool>   g_stop{false};
static std::atomic<bool>   g_held{false};  // parked by Ctrl-C
static std::thread         g_thread;       // valid only while g_active

static bool isTty() { return ::isatty(STDIN_FILENO) == 1; }

static void captureLoop() {
    char buf[4096];
    QString partial;
    while (!g_stop.load()) {
        pollfd pfd{STDIN_FILENO, POLLIN, 0};
        const int rc = ::poll(&pfd, 1, 100);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (rc == 0) continue;  // timeout: re-check the stop flag
        const ssize_t n = ::read(STDIN_FILENO, buf, sizeof buf);
        if (n <= 0) break;      // EOF or read error
        partial += QString::fromUtf8(buf, int(n));
        int nl;
        while ((nl = partial.indexOf('\n')) >= 0) {
            QString line = partial.left(nl);
            partial.remove(0, nl + 1);
            if (line.endsWith('\r')) line.chop(1);
            if (line.trimmed().isEmpty()) continue;  // a stray Enter queues nothing
            std::lock_guard<std::mutex> lock(g_mutex);
            g_pending.append(line);
        }
    }
}

static void start() {
    if (!isTty() || g_active.exchange(true)) return;
    g_stop.store(false);
    g_thread = std::thread(captureLoop);
}

/// Stop capturing and return whatever arrived but was not yet collected.
static QStringList stop() {
    if (!g_active.exchange(false)) return {};
    g_stop.store(true);
    if (g_thread.joinable()) g_thread.join();
    std::lock_guard<std::mutex> lock(g_mutex);
    QStringList out = g_pending;
    g_pending.clear();
    return out;
}

static void enqueue(const QString& line) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_queue.enqueue(line);  // blank input ignored; also un-parks
    g_held.store(false);
}

/// Stop capturing for a blocking prompt and drop a half-typed line: it is not an
/// answer to the question about to be asked. Returns whether capture was active.
static bool suspend() {
    if (!g_active.load()) return false;
    const QStringList leftovers = stop();
    for (const QString& line : leftovers) enqueue(line);
    ::tcflush(STDIN_FILENO, TCIFLUSH);
    return true;
}

static void resume(bool wasActive) { if (wasActive) start(); }

/// RAII guard for a blocking prompt: suspends capture on construction and resumes
/// on destruction, so an early return cannot leave the turn deaf to type-ahead.
struct PromptGuard {
    const bool wasActive;
    PromptGuard() : wasActive(suspend()) {}
    ~PromptGuard() { resume(wasActive); }
    PromptGuard(const PromptGuard&) = delete;
    PromptGuard& operator=(const PromptGuard&) = delete;
};

/// Drain captured lines so the caller can announce and enqueue them. Does not
/// queue them itself: the caller announces, and doing both would double-queue.
static QStringList collect() {
    std::lock_guard<std::mutex> lock(g_mutex);
    QStringList out = g_pending;
    g_pending.clear();
    return out;
}

static int len() { std::lock_guard<std::mutex> lock(g_mutex); return g_queue.len(); }
static bool isHeld() { return g_held.load(); }
static void setHeld(bool held) { g_held.store(held); }

static QString takeOldest() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_queue.takeOldest();
}
static QString takeNewest() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_queue.takeNewest();
}
static void clear() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_queue.clear();
    g_held.store(false);
}
static QStringList previews(int maxChars) {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_queue.previews(maxChars);
}

#else  // no tty capture on Windows: every call is a no-op

static bool isTty() { return false; }
static void start() {}
static QStringList stop() { return {}; }
static void enqueue(const QString&) {}
static bool suspend() { return false; }
static void resume(bool) {}
static QStringList collect() { return {}; }
static int len() { return 0; }
static bool isHeld() { return false; }
static void setHeld(bool) {}
static QString takeOldest() { return {}; }
static QString takeNewest() { return {}; }
static void clear() {}
static QStringList previews(int) { return {}; }

/// Windows has no capture to suspend, so a prompt has nothing to guard. Kept as
/// the same name/RAII shape so the call sites (#ifdef Q_OS_UNIX or not) compile
/// unchanged -- MSVC caught this missing the first time.
struct PromptGuard {
    PromptGuard() = default;
    PromptGuard(const PromptGuard&) = delete;
    PromptGuard& operator=(const PromptGuard&) = delete;
};

#endif

} // namespace TypeAhead

static QString readPassword(const QString& promptStr) {
    out(promptStr);
#ifdef Q_OS_UNIX
    // A password prompt must not read type-ahead either: a queued message would
    // otherwise be submitted as the sudo password.
    TypeAhead::PromptGuard promptGuard;
    termios old{}, noecho{};
    tcgetattr(STDIN_FILENO, &old);
    noecho = old;
    noecho.c_lflag &= ~(tcflag_t)ECHO;
    tcsetattr(STDIN_FILENO, TCSANOW, &noecho);
    QTextStream in(stdin);
    QString pw = in.readLine();
    tcsetattr(STDIN_FILENO, TCSANOW, &old);
    outln();
    return pw;
#else
    QTextStream in(stdin);
    return in.readLine();
#endif
}

// ── File attachment expansion ────────────────────────────────────────

static QString expandAttachments(const QString& input) {
    static const QString term = QStringLiteral(",;:.!?)]}'\"");
    QString result;
    bool first = true;
    for (const QString& word : input.split(' ', Qt::SkipEmptyParts)) {
        if (!first) result += ' ';
        first = false;
        if (word.startsWith('@') && word.size() > 1) {
            QString path = word.mid(1);
            while (!path.isEmpty() && term.contains(path.back())) path.chop(1);
            if (path.startsWith('~')) path = QDir::homePath() + path.mid(1);
            QFile f(path);
            if (f.open(QIODevice::ReadOnly)) {
                result += QString("\n[File: %1]\n```\n%2\n```\n")
                    .arg(QFileInfo(path).fileName(), QString::fromUtf8(f.readAll()));
                continue;
            }
        }
        result += word;
    }
    return result.trimmed();
}

// ── Model list fetch ─────────────────────────────────────────────────

static QStringList fetchModels(const Config& cfg) {
    QNetworkAccessManager mgr;
    QNetworkRequest req(QUrl(cfg.baseUrl + "/models"));
    req.setRawHeader("Authorization", ("Bearer " + cfg.apiKey).toUtf8());
    req.setRawHeader("User-Agent",    cfg.userAgent.toUtf8());
    QEventLoop loop;
    auto* reply = mgr.get(req);
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    loop.exec();
    QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
    reply->deleteLater();
    QStringList models;
    for (const QJsonValue& v : doc["data"].toArray())
        models << v.toObject()["id"].toString();
    models.sort();
    return models;
}

static QString truncate(const QString& text, int maxLen = 72) {
    QString preview = text.simplified();
    if (preview.length() <= maxLen) return preview;
    return preview.left(maxLen - 1) + QStringLiteral("…");
}

static int terminalWidth() {
#ifdef Q_OS_UNIX
    winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) return ws.ws_col;
#endif
    bool ok = false;
    const int columns = qEnvironmentVariable("COLUMNS").toInt(&ok);
    return ok && columns > 0 ? columns : 120;
}

static QStringList lastMessageLines(const QString& content, int maxLines = 10) {
    QString text = content.trimmed();
    if (text.isEmpty()) return {};
    const int width = qMax(20, terminalWidth() - 2);
    QStringList result;
    for (const QString& source : text.split('\n')) {
        QString line = source;
        while (line.size() > width) {
            result << line.left(width);
            line = line.mid(width);
        }
        result << line;
        if (result.size() >= maxLines) break;
    }
    if (result.size() > maxLines) result = result.mid(0, maxLines);
    if (text.split('\n').size() > maxLines || result.last().size() == width)
        result.last() = truncate(result.last(), width - 1) + QStringLiteral("…");
    return result;
}

// ── Signals during a turn ────────────────────────────────────────────
//
// pengy-cli is mostly run by other programs as a one-shot subagent, and a
// parent that gives up on it sends SIGTERM (or SIGINT/SIGHUP).  With the
// default actions the process died on the spot: the running tool's process
// group (its own session, so the signal never reached it) kept running, a sudo
// askpass password file stayed in the temp directory, and the dangling
// tool_calls repair never ran.  Ctrl-C in the REPL killed the CLI too.
//
// While a turn runs, SigWatch::TurnGuard routes those signals here instead:
//  - the handler only records the signal and writes a byte to a pipe;
//  - a watcher thread then kills the tool's process group (which also unblocks
//    the main thread, waiting on that tool), removes askpass files, and -- when
//    the signal ends the process -- re-raises it if the main thread has not
//    finished within kGraceMs (it can be blocked in a sudo prompt or a
//    network-only tool);
//  - LlmClient polls the cancel callback, readline gives up (turnGetc), and
//    runLlm repairs and saves the chat, then prints "Interrupted." (interactive
//    Ctrl-C) or calls die().
// die() re-raises the signal with its default action, so the parent sees
// exactly what it saw before this existed (killed by SIGTERM, status 143).  A
// second signal while the first is handled ends the process at once.  Keep
// identical in the Python and Rust editions.

namespace SigWatch {

static std::atomic<int>  g_pending{0};
static std::atomic<bool> g_sigintTerminates{false};

static int pending() { return g_pending.load(); }

#ifdef Q_OS_UNIX

static constexpr int kSignals[] = {SIGINT, SIGTERM, SIGHUP};
static constexpr int kGraceMs   = 1000;
static int            g_pipeWr  = -1;
static std::once_flag g_watcherOnce;
// The terminal as the turn found it.  Dying from the watcher while a sudo
// prompt has echo off must not leave the user's shell that way.
static termios           g_savedTermios{};
static std::atomic<bool> g_haveTermios{false};

static bool terminates(int sig) { return sig != SIGINT || g_sigintTerminates.load(); }

static QString name(int sig) {
    switch (sig) {
    case SIGINT:  return "SIGINT";
    case SIGTERM: return "SIGTERM";
    case SIGHUP:  return "SIGHUP";
    default:      return QString("signal %1").arg(sig);
    }
}

[[noreturn]] static void die(int sig) {
    Tools::cleanupAskpassHelpers();
    if (g_haveTermios.load()) tcsetattr(STDIN_FILENO, TCSANOW, &g_savedTermios);
    fflush(stdout);
    fflush(stderr);
    ::signal(sig, SIG_DFL);
    ::raise(sig);
    _exit(128 + sig);
}

static void onSignal(int sig) {
    // Async-signal-safe only: an atomic, write(2), signal(2), raise(3).
    int expected = 0;
    if (!g_pending.compare_exchange_strong(expected, sig)) {
        ::signal(sig, SIG_DFL);
        ::raise(sig);
        return;
    }
    if (g_pipeWr >= 0) {
        const unsigned char byte = static_cast<unsigned char>(sig);
        const ssize_t n = ::write(g_pipeWr, &byte, 1);
        (void)n;
    }
}

static void startWatcher() {
    std::call_once(g_watcherOnce, [] {
        int fds[2];
        if (::pipe(fds) != 0) return;
        for (int fd : fds) ::fcntl(fd, F_SETFD, FD_CLOEXEC);  // not into tool children
        g_pipeWr = fds[1];
        std::thread([rd = fds[0]] {
            for (;;) {
                unsigned char byte = 0;
                const ssize_t n = ::read(rd, &byte, 1);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) return;
                const int sig = g_pending.load();
                if (!sig) continue;
                Tools::killActiveProcesses();
                Tools::cleanupAskpassHelpers();
                if (terminates(sig)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(kGraceMs));
                    die(sig);
                }
            }
        }).detach();
    });
}

// readline's input function while a turn runs: end of input once a signal is
// pending, so a confirmation or question prompt returns instead of waiting for
// Enter.  Polls rather than relying on EINTR, which only reaches the main
// thread if the kernel happens to deliver the signal there.
//
// These two hooks (`rl_getc_function`, `rl_catch_signals`) exist only in GNU
// readline.  macOS links libedit's readline emulation, which has neither, so
// there readline keeps its own handlers and a Ctrl-C at a prompt is its to
// handle; SIGTERM/SIGHUP still reach the watcher.
#ifdef PENGY_GNU_READLINE
static int turnGetc(FILE* stream) {
    const int fd = fileno(stream);
    for (;;) {
        if (g_pending.load()) return EOF;
        pollfd pfd{fd, POLLIN, 0};
        const int ready = ::poll(&pfd, 1, 100);
        if (ready < 0 && errno != EINTR) return EOF;
        if (ready <= 0) continue;
        unsigned char c = 0;
        const ssize_t n = ::read(fd, &c, 1);
        if (n == 1) return c;
        if (n == 0 || errno != EINTR) return EOF;
    }
}
#endif

// Installs the turn's signal handlers; the destructor restores the previous ones.
class TurnGuard {
public:
    explicit TurnGuard(bool singleShot) {
        startWatcher();
        g_sigintTerminates = singleShot;
        g_pending = 0;
        g_haveTermios = isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &g_savedTermios) == 0;
        struct sigaction action{};
        action.sa_handler = onSignal;
        action.sa_flags   = SA_RESTART;
        sigemptyset(&action.sa_mask);
        for (int i = 0; i < 3; ++i) sigaction(kSignals[i], &action, &m_old[i]);
#ifdef PENGY_GNU_READLINE
        // readline would otherwise install its own handlers over ours for the
        // length of each prompt.
        m_oldCatch     = rl_catch_signals;
        m_oldGetc      = rl_getc_function;
        rl_catch_signals = 0;
        rl_getc_function = turnGetc;
#endif
    }
    ~TurnGuard() {
#ifdef PENGY_GNU_READLINE
        rl_getc_function = m_oldGetc;
        rl_catch_signals = m_oldCatch;
#endif
        for (int i = 0; i < 3; ++i) sigaction(kSignals[i], &m_old[i], nullptr);
        // Back at the REPL: readline_qstring must not read a later line as
        // interrupted.
        g_pending = 0;
    }
    TurnGuard(const TurnGuard&) = delete;
    TurnGuard& operator=(const TurnGuard&) = delete;

private:
    struct sigaction m_old[3]{};
#ifdef PENGY_GNU_READLINE
    int              m_oldCatch = 1;
    rl_getc_func_t*  m_oldGetc  = nullptr;
#endif
};

#else

static bool terminates(int) { return true; }
static QString name(int sig) { return QString("signal %1").arg(sig); }
[[noreturn]] static void die(int sig) {
    Tools::cleanupAskpassHelpers();
    fflush(stdout);
    fflush(stderr);
    _exit(128 + sig);
}
class TurnGuard {
public:
    explicit TurnGuard(bool) {}
};

#endif

} // namespace SigWatch

// ── Readline history ─────────────────────────────────────────────────

static QString g_histPath;

#ifdef Q_OS_UNIX

#ifdef PENGY_GNU_READLINE
// ── Queue recall on an empty line ────────────────────────────────────
//
// Up/Down on an *empty* line pull a message queued during the turn back for
// editing; on a non-empty line they fall through to readline, so cursor keys and
// history behave exactly as before. GNU readline only (libedit has no
// rl_bind_keyseq) -- elsewhere /queue is the way in.
static int recallFallback(const char* name, int count, int key) {
    rl_command_func_t* fn = rl_named_function(name);
    return fn ? fn(count, key) : 0;
}

static int recallNewest(int count, int key) {
    if (rl_line_buffer[0] != '\0') return recallFallback("previous-history", count, key);
    const QString text = TypeAhead::takeNewest();
    if (text.isNull()) return recallFallback("previous-history", count, key);
    const QByteArray utf8 = text.toUtf8();
    rl_insert_text(utf8.constData());
    rl_redisplay();
    return 0;
}

static int recallOldest(int count, int key) {
    if (rl_line_buffer[0] != '\0') return recallFallback("next-history", count, key);
    const QString text = TypeAhead::takeOldest();
    if (text.isNull()) return recallFallback("next-history", count, key);
    const QByteArray utf8 = text.toUtf8();
    rl_insert_text(utf8.constData());
    rl_redisplay();
    return 0;
}
#endif

static void initReadline() {
    QString dataDir = QDir::homePath() + "/.local/state/pengy";
    QDir().mkpath(dataDir);
    g_histPath = dataDir + "/cli_history";
    rl_attempted_completion_function = nullptr;
#ifdef PENGY_GNU_READLINE
    rl_bind_keyseq("\\e[A", recallNewest);
    rl_bind_keyseq("\\e[B", recallOldest);
#endif
    read_history(g_histPath.toUtf8().constData());
    stifle_history(1000);
}

static void saveReadlineHistory() {
    write_history(g_histPath.toUtf8().constData());
}

// *eof (optional) reports Ctrl-D apart from an empty line: both return "".
static QString readline_qstring(const char* prompt_str, bool* eof = nullptr) {
    if (eof) *eof = false;
    char* raw = readline(prompt_str);
    if (raw && SigWatch::pending()) {
        // A signal mid-prompt (turnGetc ended the input): whatever was typed
        // is not an answer -- "1" must not run the tool.
        free(raw);
        raw = nullptr;
    }
    if (!raw) { // EOF
        if (eof) *eof = true;
        return {};
    }
    QString line = QString::fromUtf8(raw);
    QString trimmed = line.trimmed();
    if (!trimmed.isEmpty()) {
        add_history(trimmed.toUtf8().constData());
    }
    free(raw);
    return line;
}

#else
// Windows fallback: simple stdin input without readline history

static void initReadline() {}

static void saveReadlineHistory() {}

static QString readline_qstring(const char* prompt_str, bool* eof = nullptr) {
    if (eof) *eof = false;
    QTextStream out(stdout);
    out << prompt_str;
    out.flush();
    QTextStream in(stdin);
    QString line = in.readLine();
    if (line.isNull()) { // EOF
        if (eof) *eof = true;
        return {};
    }
    return line;
}
#endif


// ── CLI application ──────────────────────────────────────────────────

class PengyCliApp {
public:
    Config      cfg;
    QJsonObject chat;
    QStringList searchTerms;  // the last /search's words, marked by /load <n> <msg#>
    bool        m_firstEventDone = false;
    bool        m_noSave = false;
    /// This run may not inherit a conversation: --new, or --no-save without an
    /// explicit --continue (which is what -c --no-save is for).
    bool        m_fresh = false;
    /// --continue: resume the newest chat. The only way a non-interactive run
    /// inherits one.
    bool        m_resume = false;
    /// Report a failed mid-turn save once, not per write.
    bool        m_saveWarned = false;
    /// Report the headless-confirmation notice once, not per tool call.
    bool        m_noUserNotice = false;
    /// Set by "[4] Abort run" (or Ctrl-D) at a confirmation; LlmClient polls it.
    bool        m_abortRun = false;
    /// One-shot run: any SIGINT/SIGTERM/SIGHUP ends the process, never just the turn.
    bool        m_singleShot = false;
    QString     m_outputMode = "pretty";
    // Live streaming state (pretty TTY only; see m_streamEnabled).
    bool        m_streamEnabled = false;
    QString     m_streamText;
    QString     m_streamReasoning;
    bool        m_streamLive = false;
    bool        m_truncationFailed = false;

    void exec(bool singleShot, const QString& singleShotMsg,
              bool noSave = false,
              const QString& modelOverride = {},
              const QString& systemOverride = {},
              bool fresh = false,
              bool resume = false,
              const QString& firstLine = {}) {
        cfg = configLoad();
        // Set before the chat is chosen below: newChatRecord() and the chat
        // selection both depend on them.
        m_noSave = noSave;
        m_fresh  = fresh;
        m_resume = resume;

        if (!modelOverride.isEmpty())
            cfg.model = modelOverride;
        if (!systemOverride.isEmpty())
            cfg.systemMessage = systemOverride;
        Tools::setUserAgent(cfg.userAgent);
        Tools::setTimeout(cfg.toolTimeout);
        Tools::setToolOutputMaxChars(cfg.toolOutputMaxChars);
        Tools::setDownloadMaxMb(cfg.downloadMaxMb);
        Tools::setImageLimits(cfg.imageMaxDimension, cfg.imageMaxMb, cfg.imageQuality);

        // Which conversation this run may touch. A single-shot run starts a new
        // chat -- it must never inherit one just because a session happens to
        // exist -- so the only way in is an explicit --continue. An ephemeral run
        // must not even write the empty "New Chat" record, or there would be
        // something for the next run to resume. --no-save loads nothing *unless*
        // --continue asked for the last session: that is what `-c --no-save` is.
        if (singleShot && m_resume) {
            chat = newestChat();
            if (chat.isEmpty()) {
                err("Nothing to continue; starting a new chat.");
                chat = newChatRecord("New Chat");
            }
        } else if (singleShot || m_fresh || (m_noSave && !m_resume)) {
            chat = newChatRecord("New Chat");
        } else {
            chat = newestChat();
            if (chat.isEmpty()) chat = newChatRecord("New Chat");
        }

        if (singleShot) {
            m_singleShot = true;
            runLlm(singleShotMsg, noSave);
            return;
        }

        outln(bold("Pengy") + " — type " + cyan("/help") + " for commands, Ctrl-D to quit");

        // Startup summary
        {
            QJsonArray msgs = chat["messages"].toArray();
            int msgCount = msgs.size();
            QString title = chat["title"].toString();
            outln(dim("Chat: " + title + " (" + QString::number(msgCount) + " messages)" +
                      (m_noSave ? "  (not saved)" : "")));

            // Show last user message as context
            for (int i = msgs.size() - 1; i >= 0; --i) {
                if (msgs[i].toObject()["role"].toString() == "user") {
                    QString last = msgs[i].toObject()["content"].toString();
                    const QStringList preview = lastMessageLines(last);
                    if (!preview.isEmpty()) {
                        outln(dim("Last:"));
                        for (const QString& line : preview) outln("  " + line);
                    }
                    break;
                }
            }
        }
        outln(dim("Model: " + cfg.model + "  Tool Confirm: " + cfg.toolConfirmation));
        outln();

        initReadline();
        // A prompt alongside --interactive runs as the session's first line, so a
        // scripted /command session and a one-line question share one entry point.
        if (!firstLine.isEmpty()) dispatch(firstLine);
        for (;;) {
            // A message typed while the last turn ran goes out before we ask for
            // anything: that is the whole point of queueing it. A queue parked by
            // Ctrl-C stays put until the user releases it.
            if (TypeAhead::len() > 0 && !TypeAhead::isHeld()) {
                const QString queued = TypeAhead::takeOldest();
                err(dim("→ sending queued message: " + truncate(queued, 60)));
                dispatch(queued);
                continue;
            }
            QString title = truncate(chat["title"].toString(), 30);
            QString queueNote;
            if (TypeAhead::len() > 0)
                queueNote = QString(" (%1 queued%2)")
                                .arg(TypeAhead::len())
                                .arg(TypeAhead::isHeld() ? ", held" : "");
            QString promptLine = title + " › You" + queueNote + "> ";
            QString line = readline_qstring(promptLine.toUtf8().constData());
            if (line.isNull()) break;
            line = line.trimmed();
            if (line.isEmpty()) {
                // Enter on an empty line releases the oldest queued message instead
                // of doing nothing -- how a queue parked by Ctrl-C gets going again.
                if (TypeAhead::len() > 0) {
                    TypeAhead::setHeld(false);
                    dispatch(TypeAhead::takeOldest());
                }
                continue;
            }
            dispatch(line);
        }
        saveReadlineHistory();
        outln();
    }

private:
    /// One REPL line: a slash command or a message. Capturing runs for the
    /// duration, so what is typed while the turn is in flight is queued rather
    /// than dropped, and never lands in a prompt (prompts suspend it themselves).
    void dispatch(const QString& line) {
        TypeAhead::start();
        if (!handleCommand(line)) runLlm(line);
        announceQueued(TypeAhead::stop());
    }

    /// Add captured lines to the queue and say so (stderr: stdout is the answer).
    void announceQueued(const QStringList& lines) {
        for (const QString& line : lines) {
            TypeAhead::enqueue(line);
            err(dim(QString("  ⇢ queued %1: %2")
                        .arg(TypeAhead::len())
                        .arg(truncate(line, 60))));
        }
    }

    /// Called from the turn's 100 ms cancel poll: the only place a turn can notice
    /// type-ahead while the model is still thinking.
    void pumpTypeAhead() {
        const QStringList lines = TypeAhead::collect();
        if (lines.isEmpty()) return;
        if (m_outputMode == "pretty") out("\r\033[K");
        announceQueued(lines);
        if (m_outputMode == "pretty") out(dim("Thinking..."));
    }
    // ── LLM run ─────────────────────────────────────────────────────

    void runLlm(const QString& rawInput, bool noSave = false) {
        m_truncationFailed = false;
        QString input = rawInput;
        QJsonArray attachmentRefs;
        QRegularExpression imageToken(R"(@(\\S+))");
        auto it = imageToken.globalMatch(rawInput);
        while (it.hasNext()) {
            auto match = it.next();
            QString token = match.captured(1).trimmed();
            while (!token.isEmpty() && QStringLiteral(",;:.!?)]}'\"").contains(token.back())) token.chop(1);
            QString path = token.startsWith('~') ? QDir::homePath() + token.mid(1) : token;
            if (QFileInfo::exists(path) && QFileInfo(path).isFile() &&
                QFileInfo(path).suffix().toLower() != "txt") {
                QJsonObject ref = attachmentImportImage(path, QFileInfo(path).fileName(), cfg.imageMaxDimension, cfg.imageMaxMb, cfg.imageQuality);
                if (!ref.isEmpty()) {
                    attachmentRefs.append(ref);
                    input.replace(match.captured(0), "");
                }
            }
        }
        input = expandAttachments(input);
        if (input.isEmpty() && attachmentRefs.isEmpty()) return;

        m_noSave = noSave;

        QJsonArray hist = chat["messages"].toArray();
        // One clock read: the request-side copy and the persisted copy below
        // carry the same ts (design doc §3.3).
        const QString userTs = nowTs();
        QJsonObject userMessage{{"role","user"},{"content",input},{"ts",userTs}};
        if (!attachmentRefs.isEmpty()) userMessage["attachments"] = attachmentRefs;
        hist.append(userMessage);
        hist = cleanDanglingToolCalls(hist);
        if (cfg.contextKeepTurns > 0)
            hist = elideOldToolResults(hist, cfg.contextKeepTurns);

        QJsonArray sendMsgs;
        if (!cfg.systemMessage.isEmpty())
            sendMsgs.append(QJsonObject{
                {"role","system"},
                {"content", configRenderSystemMessage(cfg.systemMessage)}
            });
        const QJsonArray providerMessages = messagesForProvider(
            hist, cfg.attachmentContextKeepTurns,
            cfg.imageMaxDimension, cfg.imageMaxMb, cfg.imageQuality,
            cfg.timestampsInProviderView);
        for (const QJsonValue& v : providerMessages)
            sendMsgs.append(v);

        m_firstEventDone = false;

        // Persist the user message (and the derived title) before the run, so
        // the turn's tool calls have something to extend as they land.  Nothing
        // about the turn waits on the turn finishing to reach disk.
        {
            QJsonArray msgs = chat["messages"].toArray();
            QJsonObject persistedUser{{"role","user"},{"content",input},{"ts",userTs}};
            if (!attachmentRefs.isEmpty()) persistedUser["attachments"] = attachmentRefs;
            msgs.append(persistedUser);
            chat["messages"] = msgs;
            if (chat["title"].toString() == "New Chat" && msgs.size() <= 2)
                chat["title"] = input.left(60).replace('\n', ' ');
            saveProgress();
        }

        Tools::setSudoPasswordProvider([](const QString& host) {
            // A remote run (run_bash host=) needs that machine's password.
            return readPassword(host.isEmpty()
                ? QString("Sudo password: ")
                : QString("Sudo password for %1: ").arg(sanitizeDisplay(host)));
        });

        // Raw/JSON/silent output is consumed by programs. Keep progress
        // controls out of it so a model response containing emoji (or any
        // other Unicode) is the complete, intact payload with no leading ANSI.
        if (m_outputMode == "pretty")
            out(dim("Thinking..."));

        LlmClient client;
        // Streaming is a pretty-terminal feature; machine-readable modes and
        // piped runs stay batched.
        m_streamEnabled = cfg.stream && m_outputMode == "pretty" && stdoutIsTerminal();
        LlmParams params;
        params.baseUrl = cfg.baseUrl;
        params.apiKey = cfg.apiKey;
        params.model = cfg.model;
        params.messages = sendMsgs;
        params.toolConfirmation = cfg.toolConfirmation;
        params.reasoningEffort = cfg.reasoningEffort;
        params.preserveReasoning = cfg.preserveReasoning;
        params.llmTimeout = cfg.llmTimeout;
        params.stream = m_streamEnabled;
        // Headless run: the core tells the model "no user available" rather than
        // "declined by user" when a tool needs confirming and there is no TTY.
        params.noUserAvailable = !stdinIsTerminal();
        params.timestampsInProviderView = cfg.timestampsInProviderView;
        params.recovery = ContextRecovery::Options::configured(cfg, m_noSave ? QString() : chat["id"].toString());
        m_abortRun = false;
        SigWatch::TurnGuard signalGuard(m_singleShot);
        client.run(
            params,
            [this](const QJsonObject& ev) { onEvent(ev); },
            [this]() -> std::pair<bool,bool> { return onConfirm(); },
            [this]() -> bool { pumpTypeAhead(); return m_abortRun || SigWatch::pending() != 0; },
            [this](const QJsonArray& questions) -> QStringList { return onQuestion(questions); }
        );
        const int interrupted = SigWatch::pending();

        Tools::clearSudoPasswordProvider();

        // An abort or an error ends the run mid-turn, where the last assistant
        // message can hold tool_calls with no result behind them (the API 400s
        // on that next request) -- repair before the final write.
        chat["messages"] = cleanDanglingToolCalls(chat["messages"].toArray());
        saveProgress();

        if (interrupted) {
            if (m_outputMode == "pretty" && !m_firstEventDone) out("\r\033[K");
            if (SigWatch::terminates(interrupted)) {
                // Die by the signal rather than exiting 0: a caller that
                // stopped us must not read the run as a success.
                const QString message = "Interrupted by " + SigWatch::name(interrupted) + ".";
                if (m_outputMode == "json")
                    outln(QJsonDocument(QJsonObject{{"error", QJsonObject{
                        {"type", "interrupted"}, {"message", message}}}}).toJson(QJsonDocument::Compact));
                err("\n" + message);
                SigWatch::die(interrupted);
            }
            outln(dim("Interrupted."));
            // Ctrl-C means stop: park what was typed while this turn ran rather
            // than spending it on the next one. Enter releases it, Up edits it.
            TypeAhead::setHeld(true);
        }
    }

    // Persist mid-run, so a crash can't take the turn's tool calls with it.
    // One small per-chat file write; the whole store is not touched.  A failed
    // write is reported once and the turn continues: the model's answer and the
    // tool results are already real, and losing them to a full disk is the
    // worse outcome.
    void saveProgress() {
        if (m_noSave) return;
        if (!chatSave(chat) && !m_saveWarned) {
            m_saveWarned = true;
            err("Chat history is not being saved (disk full, or the chat "
                "directory is not writable). Continuing; the answer will still be shown.");
        }
    }

    /// A chat to work in: on disk normally, in memory when ephemeral.
    ///
    /// --no-save must leave the store untouched -- including the empty "New
    /// Chat" record chatCreate() writes on the way in, which used to survive a
    /// no-save run and be resumed by the next one.
    QJsonObject newChatRecord(const QString& title) {
        if (!m_noSave) return chatCreate(title);
        return QJsonObject{
            {"id",         QUuid::createUuid().toString(QUuid::WithoutBraces)},
            {"title",      title},
            {"messages",   QJsonArray()},
            {"created_at", QDateTime::currentDateTime().toString("yyyy-MM-ddTHH:mm:ss")}
        };
    }

    /// The most recent saved chat, or an empty object (the index can outlive its
    /// chat file, e.g. killed mid-write).
    QJsonObject newestChat() {
        QJsonArray chats = chatsLoadIndex();
        if (chats.isEmpty()) return QJsonObject();
        return chatGet(chats.first().toObject()["id"].toString());
    }

    // Append a message to the live chat and persist it immediately.
    void appendAndSave(const QJsonObject& msg) {
        QJsonArray msgs = chat["messages"].toArray();
        msgs.append(msg);
        chat["messages"] = msgs;
        saveProgress();
    }

    // ── live streaming region (pretty TTY only) ──────────────────
    // The cursor is saved once at the start of the reply region; each redraw
    // restores it and clears to the end of the screen, so the region can grow
    // without line accounting (and without touching what scrolled above it).
    // Settled markdown blocks render through the terminal markdown renderer;
    // the growing tail prints as plain text.
    void paintStream() {
        if (!m_streamLive) { out(QStringLiteral("\x1b[s")); m_streamLive = true; }
        out(QStringLiteral("\x1b[u\x1b[J"));
        if (!m_streamReasoning.isEmpty() && m_streamText.isEmpty())
            outln(dim(m_streamReasoning));
        if (!m_streamText.isEmpty()) {
            const int cut = streamMarkdownPrefix(m_streamText);
            if (cut > 0) {
                renderMarkdownToTerminal(m_streamText.left(cut));
                if (!m_streamText.left(cut).endsWith('\n')) outln();
            }
            out(m_streamText.mid(cut));
        }
    }
    void finishStream() {
        if (m_streamLive) { out(QStringLiteral("\x1b[u\x1b[J")); m_streamLive = false; }
        m_streamText.clear();
        m_streamReasoning.clear();
    }

    void onEvent(const QJsonObject& ev) {
        const QString type = ev["type"].toString();

        if (!m_firstEventDone) {
            m_firstEventDone = true;
            // Only clear a visible pretty-mode spinner. In raw/JSON/silent
            // modes this escape sequence would corrupt machine-readable output.
            if (m_outputMode == "pretty")
                out("\r\033[K");
        }

        if (type == "reasoning_delta" || type == "delta") {
            if (m_streamEnabled) {
                if (type == "reasoning_delta") m_streamReasoning += ev["text"].toString();
                else m_streamText += ev["text"].toString();
                paintStream();
            }
            return;
        }
        if (type == "stream_reset") {
            if (m_streamEnabled) {
                finishStream();
                err(ev["message"].toString());
            }
            return;
        }
        if (type == "assistant_tool_calls") {
            finishStream();
            renderAssistantPreamble(ev["message"].toObject());
            appendAndSave(ev["message"].toObject());

        } else if (type == "context_compacted") {
            if (!ev["message"].toString().isEmpty()) {
                err(ev["message"].toString());
                if (m_outputMode == "pretty") out(dim("Thinking..."));
                return;
            }
            outln(yellow(QString("Context limit — retrying with %1 fewer tool-output characters (%2/%3)")
                .arg(ev["chars_removed"].toInt())
                .arg(ev["attempt"].toInt())
                .arg(ev["max_attempts"].toInt())));
            // The reduction is followed by a full request in flight: show the
            // in-flight indicator again, as the Python and Rust CLIs do.
            if (m_outputMode == "pretty")
                out(dim("Thinking..."));

        } else if (type == "retrying") {
            // Backoff on a transient failure — overload, provider timeout, 5xx,
            // or a route that dropped mid-task.  A transport failure carries no
            // HTTP status, so the label stands alone there.
            const QString reason = ev["reason"].toString();
            const int status = ev["status_code"].toVariant().toInt();
            const QString label = reason == QLatin1String("timeout") ? QStringLiteral("Timeout")
                : reason == QLatin1String("server") ? QStringLiteral("Server error")
                : reason == QLatin1String("unreachable") ? QStringLiteral("Unreachable")
                : reason == QLatin1String("empty") ? QStringLiteral("Empty response")
                : QStringLiteral("Overloaded");
            const QString head = (status == 0)
                ? label : QString("%1 (HTTP %2)").arg(label).arg(status);
            outln(yellow(QString("%1 — retrying in %2s (%3/%4)")
                .arg(head)
                .arg(ev["delay_secs"].toDouble(), 0, 'f', 1)
                .arg(ev["attempt"].toInt())
                .arg(ev["max_attempts"].toInt())));
        } else if (type == "request_started") {
            if (m_outputMode == "pretty")
                out(dim(ev["stage"].toString() == "summary"
                    ? "Summarizing context..." : "Thinking..."));

        } else if (type == "tool_request") {
            if (m_outputMode == "json" || m_outputMode == "silent") return;
            outln();
            // Lead with a remote target so it is visible before the argument dump.
            QString target;
            if (ev["name"].toString() == "run_bash" && !ev["args"].toObject()["host"].toString().isEmpty())
                target = " on " + sanitizeDisplay(ev["args"].toObject()["host"].toString());
            outln(cyan(bold("--- Tool: " + sanitizeDisplay(ev["name"].toString()) + target + " ---")));
            QString argsText = QJsonDocument(ev["args"].toObject())
                        .toJson(QJsonDocument::Indented).trimmed();
            if (argsText.size() > 4000) argsText = argsText.left(4000) + "\n… [truncated]";
            outln(dim(sanitizeDisplay(argsText)));

        } else if (type == "question_result") {
            // The LLM loop already has this on its own message list; persist it
            // too, or the assistant tool_calls message above is left dangling.
            appendAndSave(QJsonObject{
                {"role",         "tool"},
                {"tool_call_id", ev["tool_call_id"].toString()},
                {"content",      ev["content"].toString()},
                // The event carries the creation-time ts; copy it so the
                // persisted stamp is the one the provider view renders.
                {"ts",           ev["ts"].toString()}
            });
            if (m_outputMode == "json" || m_outputMode == "silent") return;
            outln(dim(ev["content"].toString()));

        } else if (type == "tool_result") {
            appendAndSave(QJsonObject{
                {"role",         "tool"},
                {"tool_call_id", ev["tool_call_id"].toString()},
                {"content",      ev["content"].toString()},
                // The event carries the creation-time ts; copy it so the
                // persisted stamp is the one the provider view renders.
                {"ts",           ev["ts"].toString()}
            });
            if (m_outputMode == "json" || m_outputMode == "silent") return;
            if (ev["declined"].toBool()) {
                outln(dim("  (declined)"));
            } else {
                QString result = ev["content"].toString();
                if (result.size() > 2000) result = result.left(2000) + "\n… [truncated]";
                outln(dim("--- Output ---"));
                outln(dim(sanitizeDisplay(result)));
            }
            // The next model round is already in flight after a tool result:
            // show the in-flight indicator again, as the Python and Rust CLIs do.
            if (m_outputMode == "pretty")
                out(dim("Thinking..."));

        } else if (type == "error") {
            // The turn failed. This event replaced what used to be a
            // final_response carrying the endpoint's text: every frontend draws
            // a final_response inside the assistant's own block AND stores it in
            // the chat, so a 401 became a permanent "message from the model" in
            // chats.json, readable later by /show, /export, the GUI and the Web
            // UI. Report it on stderr instead, and store nothing.
            const bool credential = ev["kind"].toString() == "credentials";
            const QString text = ev["message"].toString();
            if (ev["kind"].toString() == "truncated") {
                m_truncationFailed = true;
                if (m_outputMode == "json")
                    outln(QJsonDocument(QJsonObject{{"error", QJsonObject{
                        {"type", "truncated"}, {"message", text}}}}).toJson(QJsonDocument::Compact));
            }
            err(credential ? QString::fromUtf8("\u274c ") + text
                           : QString("Error: ") + text);

        } else if (type == "final_response") {
            finishStream();
            const QString content = ev["content"].toString();
            if (!content.isEmpty())
                appendAndSave(QJsonObject{{"role","assistant"},{"content",content}});

            // Accumulate into chat["usage"] rather than overwrite: LlmClient
            // reports usage per turn only, and the running total across the
            // chat is a more useful "how much context has this chat burned
            // through" signal than the last turn alone -- the same pressure
            // /compact and /redact exist to relieve.
            chat = chatAddUsage(chat, ev["usage"].toObject());
            saveProgress();
            const QJsonObject totals = chat["usage"].toObject();

            if (m_outputMode == "silent") {
                // No output
            } else if (m_outputMode == "json") {
                QJsonObject result;
                result["content"] = content;
                result["usage"] = ev["usage"].toObject();
                result["cumulative_usage"] = totals;
                outln(QJsonDocument(result).toJson(QJsonDocument::Indented));
            } else if (m_outputMode == "raw") {
                if (!content.trimmed().isEmpty())
                    outln(content);
            } else {
                outln();
                outln(green(bold("--- Pengy ---")));
                if (content.trimmed().isEmpty()) {
                    outln(dim("(empty response)"));
                } else {
                    renderMarkdownToTerminal(content);
                }
                const QJsonObject usage = ev["usage"].toObject();
                if (usage["total_tokens"].toInt() > 0) {
                    outln(dim(QString("(%1 in / %2 out tokens this turn, %3 total this chat)")
                        .arg(usage["prompt_tokens"].toInt())
                        .arg(usage["completion_tokens"].toInt())
                        .arg(totals["total_tokens"].toInt())));
                }
                outln();
            }
        }
    }

    // Show the narration the model wrote alongside its tool calls.  It is
    // persisted with the turn and shows up on a later /show, so a live run that
    // skipped it looked like the model went straight to the tools with nothing
    // to say.  json mode stays silent: its output is a single object built from
    // the final response.
    void renderAssistantPreamble(const QJsonObject& message) {
        const QString content = message["content"].toString().trimmed();
        if (content.isEmpty() || m_outputMode == "silent" || m_outputMode == "json")
            return;

        if (m_outputMode == "raw") {
            outln(content);
            return;
        }

        outln();
        outln(green(bold("--- Pengy ---")));
        renderMarkdownToTerminal(content);
    }

    // ask_user_question always pauses for the user, whatever the confirmation
    // mode.  An empty return means "cancelled" to the harness.
    QStringList onQuestion(const QJsonArray& questions) {
        if (questions.isEmpty()) return QStringList();
        // Headless (piped/scripted) run: nobody can answer, so the model is
        // told to decide -- not handed a blank line read as "option 1".
        if (!stdinIsTerminal()) return LlmClient::noUserAvailable();

        outln();
        outln(cyan(bold("--- The assistant needs your input ---")));

        // The whole form is a prompt: nothing typed during the turn may be read as
        // an answer to any of it.
        TypeAhead::PromptGuard promptGuard;
        QStringList answers;
        for (int qi = 0; qi < questions.size(); ++qi) {
            const QJsonObject q = questions[qi].toObject();
            const QString header = q["header"].toString(QString("Question %1").arg(qi + 1));
            const QJsonArray options = q["options"].toArray();

            outln();
            outln(bold(header));
            outln(dim(q["question"].toString()));
            outln();
            for (int oi = 0; oi < options.size(); ++oi) {
                const QJsonObject opt = options[oi].toObject();
                outln(QString("  [%1] %2  %3")
                          .arg(oi + 1)
                          .arg(opt["label"].toString(),
                               dim("— " + opt["description"].toString())));
            }
            outln(dim("  (1-%1, 'c' = cancel, or type your own answer)")
                      .arg(options.size()));

            for (;;) {
                const QByteArray prompt =
                    QString("  Choose [1-%1]: ").arg(options.size()).toUtf8();
                const QString c = readline_qstring(prompt.constData()).trimmed();
                if (c.compare("c", Qt::CaseInsensitive) == 0) {
                    outln(red("Question cancelled."));
                    return QStringList();
                }
                if (c.isEmpty()) {
                    // Enter alone is not an answer: it used to pick option 1, which
                    // is how a stray keystroke answered a question the model asked.
                    outln(dim(QString("  Choose 1-%1.").arg(options.size())));
                    continue;
                }
                bool isNumber = false;
                const int idx = c.toInt(&isNumber) - 1;
                if (isNumber) {
                    if (idx >= 0 && idx < options.size()) {
                        answers.append(options[idx].toObject()["label"].toString());
                        break;
                    }
                    outln(red(QString("Please enter a number between 1 and %1.").arg(options.size())));
                    continue;
                }
                // Anything else is a free-text answer, like the GUI's "Other".
                answers.append(c);
                break;
            }
        }

        outln(green("Answers recorded."));
        return answers;
    }

    std::pair<bool,bool> onConfirm() {
        if (!stdinIsTerminal()) {
            // Headless (cron, script, CI): there is nobody to ask.  This used to
            // fall through the empty readline result to "Execute" -- an
            // unattended run silently approving write tools it never showed
            // anyone.  Decline, tell the model why, and let the run carry on.
            if (!m_noUserNotice) {
                m_noUserNotice = true;
                err("No terminal to confirm tool calls (non-interactive run). The "
                    "model is being told; set tool_confirmation to all|safe to run "
                    "tools unattended.");
            }
            return {false, false};
        }
        outln();
        outln("  " + bold("[1]") + " Execute   " +
              bold("[2]") + " Yes to all this turn   " +
              bold("[3]") + " Decline   " +
              bold("[4]") + " Abort run");
        // A prompt never consumes type-ahead: capture is suspended (and a
        // half-typed line dropped) for as long as the question is on screen.
        TypeAhead::PromptGuard promptGuard;
        for (;;) {
            bool eof = false;
            QString c = readline_qstring("Choice [1]: ", &eof).trimmed();
            // Ctrl-D aborts, as in the Python edition.  It used to read as an
            // empty line, i.e. "Execute" -- running the tool the user was
            // trying to get away from.
            if (eof || c == "4") {
                outln(red("Run aborted by user."));
                // Decline this tool, then end the run: LlmClient checks the
                // cancel callback right after a decline.  (This used to return
                // only the decline, so the run carried on after "aborted".)
                m_abortRun = true;
                return {false, false};
            }
            if (c == "1") return {true, false};
            if (c == "2") return {true, true};
            if (c == "3") return {false, false};
            // Enter alone must never mean "run the tool": hammering Enter while
            // waiting used to approve the next write.  Ask again instead.
            outln(c.isEmpty()
                      ? dim("Press 1 to execute, 3 to decline.")
                      : red("Please enter 1, 2, 3, or 4."));
        }
    }

    // ── Slash commands ───────────────────────────────────────────────

    bool handleCommand(const QString& line) {
        if (!line.startsWith('/')) return false;
        const QStringList parts = line.split(' ', Qt::SkipEmptyParts);
        const QString cmd = parts.value(0).toLower();
        const QString arg = parts.size() > 1 ? parts.mid(1).join(' ') : QString();

        if (cmd == "/quit" || cmd == "/exit" || cmd == "/q") {
            saveReadlineHistory();
            outln("Goodbye!");
            exit(0);

        } else if (cmd == "/help") {
            printHelp();

        } else if (cmd == "/new") {
            chat = newChatRecord("New Chat");
            outln(green("✓ New chat created."));

        } else if (cmd == "/show") {
            cmdShow(arg);

        } else if (cmd == "/tail") {
            cmdTail(arg);

        } else if (cmd == "/rename") {
            cmdRename(arg);
        } else if (cmd == "/title") {
            cmdTitle();

        } else if (cmd == "/clear") {
            out("\033[2J\033[H");
            outln(dim("Screen cleared. Use /show to see conversation."));

        } else if (cmd == "/export") {
            cmdExport(arg);

        } else if (cmd == "/config") {
            outln(bold("Configuration:"));
            outln("  base_url:         " + cfg.baseUrl);
            outln("  model:            " + cfg.model);
            outln("  tool_confirm:     " + cfg.toolConfirmation);
            outln("  timestamps:       " + (cfg.timestampsInProviderView.isEmpty()
                                               ? QStringLiteral("tools") : cfg.timestampsInProviderView));
            outln("  context_keep:     " + QString::number(cfg.contextKeepTurns));
            outln("  image_context:    " + QString::number(cfg.attachmentContextKeepTurns));
            outln("  llm_timeout:     " + QString::number(cfg.llmTimeout) + "s");
            outln("  tool_timeout:     " + QString::number(cfg.toolTimeout) + "s");
            outln("  download_max_mb:  " + QString::number(cfg.downloadMaxMb) + " MB");
            outln("  api_key:          " + (cfg.apiKey.isEmpty() ? dim("(not set)") : dim("***")));
            outln("  system_message:   " + (cfg.systemMessage.isEmpty()
                                           ? dim("(not set)") : cfg.systemMessage.left(60)));

        } else if (cmd == "/model") {
            if (arg.isEmpty()) outln("Current model: " + bold(cfg.model));
            else { cfg.model = arg; configSave(cfg); outln(dim("Model → " + cfg.model)); }

        } else if (cmd == "/models") {
            outln(dim("Fetching models…"));
            const QStringList models = fetchModels(cfg);
            if (models.isEmpty()) outln(red("Failed to fetch models."));
            else for (const QString& m : models) outln("  " + m);

        } else if (cmd == "/baseurl") {
            if (arg.isEmpty()) outln("base_url: " + cfg.baseUrl);
            else { cfg.baseUrl = arg; configSave(cfg); outln(dim("Base URL updated.")); }

        } else if (cmd == "/apikey") {
            if (arg.isEmpty()) outln("api_key: " + (cfg.apiKey.isEmpty() ? dim("(not set)") : dim("***")));
            else { cfg.apiKey = arg; configSave(cfg); outln(dim("API key updated.")); }

        } else if (cmd == "/llm-timeout") {
            bool ok; int n = arg.toInt(&ok);
            if (!ok || n <= 0) outln("Usage: /llm-timeout <seconds>");
            else { cfg.llmTimeout = n; configSave(cfg);
                   outln(dim("LLM timeout → " + QString::number(n) + "s")); }

        } else if (cmd == "/timeout") {
            bool ok; int n = arg.toInt(&ok);
            if (!ok || n <= 0) outln("Usage: /timeout <seconds>");
            else { cfg.toolTimeout = n; Tools::setTimeout(n); configSave(cfg);
                   outln(dim("Timeout → " + QString::number(n) + "s")); }

        } else if (cmd == "/download-max") {
            bool ok; int n = arg.toInt(&ok);
            if (!ok || n < 0) outln("Usage: /download-max <mb> (0 = no limit)");
            else { cfg.downloadMaxMb = n; Tools::setDownloadMaxMb(n); configSave(cfg);
                   outln(dim("Download max → " + QString::number(n) + " MB")); }

        } else if (cmd == "/agent") {
            if (arg.isEmpty()) outln("user_agent: " + cfg.userAgent);
            else { cfg.userAgent = arg; Tools::setUserAgent(arg); configSave(cfg);
                   outln(dim("User agent updated.")); }

        } else if (cmd == "/auto-compact") {
            const QString selectedModel=chat["model"].toString().isEmpty()?cfg.model:chat["model"].toString();
            if(!arg.isEmpty()){
                auto parts=arg.split(' ',Qt::SkipEmptyParts);bool valid=true;
                QString mode=parts[0]=="off"||parts[0]=="auto"?parts[0]:"explicit";
                quint64 window=mode=="explicit"?parts[0].toULongLong(&valid):0;
                int percent=cfg.compactAtPercent;
                if(parts.size()>2){outln("Usage: /auto-compact [off|auto|tokens] [percent]");return true;}
                if(parts.size()==2){bool ok;percent=parts[1].toInt(&ok);valid=valid&&ok;}
                QString error;
                if(!valid||!setCompactionPolicy(cfg,selectedModel,mode,window,percent,error)){outln(error.isEmpty()?"Invalid window or threshold":error);return true;}
                configSave(cfg);
            }
            auto policy=compactionPolicy(cfg,selectedModel);
            QString label=policy.first=="explicit"?QString("explicit %1 tokens").arg(policy.second):policy.first;
            outln(QString("Proactive compaction for %1: %2; threshold %3%. Reactive recovery unchanged.").arg(selectedModel.isEmpty()?"(no model selected)":selectedModel,label).arg(cfg.compactAtPercent));

        } else if (cmd == "/context-keep") {
            bool ok; int n = arg.toInt(&ok);
            if (!ok || n < 0) outln("Usage: /context-keep <n>  (0 = keep all)");
            else { cfg.contextKeepTurns = n; configSave(cfg);
                   outln(dim("context_keep_turns → " + QString::number(n))); }

        } else if (cmd == "/yolo") {
            static const QStringList modes = {"none","safe","all"};
            if (arg.isEmpty()) {
                int i = (modes.indexOf(cfg.toolConfirmation) + 1) % modes.size();
                cfg.toolConfirmation = modes[i];
            } else if (modes.contains(arg)) {
                cfg.toolConfirmation = arg;
            } else {
                outln("Usage: /yolo [none|safe|all]"); return true;
            }
            configSave(cfg);
            outln(dim("tool_confirmation → " + cfg.toolConfirmation));

        } else if (cmd == "/timestamps") {
            // What the model sees of its own history timing. Stamps are recorded
            // unconditionally; this gates rendering only.
            static const QStringList modes = {"off", "tools", "tools+user"};
            QString value = arg.toLower();
            if (value == "none") value = "off";
            else if (value == "tool") value = "tools";
            else if (value == "user" || value == "tool+user" || value == "all") value = "tools+user";
            QString current = cfg.timestampsInProviderView;
            if (!modes.contains(current)) current = "tools";
            if (value.isEmpty()) {
                int i = (modes.indexOf(current) + 1) % modes.size();
                cfg.timestampsInProviderView = modes[i];
            } else if (modes.contains(value)) {
                cfg.timestampsInProviderView = value;
            } else {
                outln("Usage: /timestamps [off|tools|tools+user]  (no argument cycles)");
                return true;
            }
            configSave(cfg);
            outln(dim("timestamps_in_provider_view → " + cfg.timestampsInProviderView));

        } else if (cmd == "/system") {
            if (arg.isEmpty()) {
                QString rendered = cfg.systemMessage.isEmpty()
                    ? dim("(not set)")
                    : configRenderSystemMessage(cfg.systemMessage);
                outln(bold("Template: ") + cfg.systemMessage);
                outln(bold("Rendered: ") + rendered);
            } else { cfg.systemMessage = arg; configSave(cfg);
                outln(green("System message updated."));
                outln(bold("Rendered: ") + configRenderSystemMessage(arg));
            }

        } else if (cmd == "/compact") {
            int turns = cfg.contextKeepTurns > 0 ? cfg.contextKeepTurns : 3;
            int oldCount = chat["messages"].toArray().size();
            QJsonArray msgs = elideOldToolResults(chat["messages"].toArray(), turns);
            chat["messages"] = msgs;
            int newCount = msgs.size();
            saveProgress();
            outln(green("Compacted: ") + "elided tool results older than " +
                  QString::number(turns) + " turns. (" +
                  QString::number(oldCount) + " -> " + QString::number(newCount) + " messages)");

        } else if (cmd == "/redact") {
            cmdRedact(arg);

        } else if (cmd == "/tasks") {
            cmdTasks();

        } else if (cmd == "/queue") {
            cmdQueue(arg);

        } else if (cmd == "/task") {
            cmdTask(arg);

        } else if (cmd == "/list") {
            listChats();

        } else if (cmd == "/load") {
            const QStringList parts = arg.split(' ', Qt::SkipEmptyParts);
            bool ok = !parts.isEmpty();
            const int n = ok ? parts[0].toInt(&ok) : 0;
            int msgNo = -1;
            if (ok && parts.size() > 1) {
                QString m = parts[1];
                if (m.startsWith('#')) m.remove(0, 1);
                msgNo = m.toInt(&ok);
            }
            if (!ok || n < 1) outln("Usage: /load <n> [msg#]  (see /list)");
            else loadChat(n - 1, msgNo);

        } else if (cmd == "/search") {
            cmdSearch(arg);

        } else if (cmd == "/delete") {
            bool ok; int n = arg.toInt(&ok);
            if (!ok || n < 1) outln("Usage: /delete <n>  (see /list)");
            else deleteChat(n - 1);

        } else if (cmd == "/attachments") {
            outln(QJsonDocument(attachmentStorageReport(chatsLoad())).toJson(QJsonDocument::Indented));

        } else if (cmd == "/attach") {
            outln(bold("File attachment:"));
            outln("  Use " + cyan("@path/to/file") + " anywhere in your message to attach a text file.");
            outln("  Example: " + dim("Look at @src/main.cpp and fix the bug"));

        } else if (cmd == "/about") {
            outln(bold(pengyEditionLine("C++")));
            outln(kPengyGithubUrl);
            outln(kPengyWebsiteUrl);
            outln("");
            outln(kPengyDescription);
            outln("");
            outln(kCatbeeBlurb + " " + kCatbeeUrl);
            outln("");
            outln(pengyCopyrightLine());
            outln(kPengyLicenseName + ": " + kPengyLicenseUrl);

        } else {
            outln(red("Unknown command: " + cmd + "  — type /help"));
        }
        return true;
    }

    // ── New command implementations ──────────────────────────────────

    void cmdShow(const QString& arg) {
        QJsonArray msgs = chat["messages"].toArray();
        int total = msgs.size();
        if (total == 0) {
            outln(dim("No messages in this chat."));
            return;
        }

        int limit = 0;
        if (!arg.isEmpty()) {
            bool ok; limit = arg.toInt(&ok);
            if (!ok || limit <= 0) {
                outln("Usage: /show [N]  — show last N messages");
                return;
            }
        }

        int start = limit > 0 ? qMax(0, total - limit) : 0;
        int showing = total - start;

        outln();
        outln(bold("Conversation: ") + bold(chat["title"].toString()) +
              dim(" (" + QString::number(total) + " messages total" +
                  (limit > 0 ? ", showing last " + QString::number(showing) : "") + ")"));
        outln(dim(QString("─").repeated(60)));

        for (int i = start; i < total; i++) {
            QJsonObject msg = msgs[i].toObject();
            QString role = msg["role"].toString();
            QString content = msg["content"].toString();
            int num = i + 1;

            if (role == "user") {
                outln(blue(bold("#" + QString::number(num) + " You:")) + " " + truncate(content, 200));
            } else if (role == "assistant") {
                QJsonArray toolCalls = msg["tool_calls"].toArray();
                QString suffix;
                if (!toolCalls.isEmpty()) {
                    QStringList tcNames;
                    for (const QJsonValue& tc : toolCalls)
                        tcNames << tc.toObject()["function"].toObject()["name"].toString();
                    suffix = dim(" (tool calls: " + tcNames.join(", ") + ")");
                }
                outln(green(bold("#" + QString::number(num) + " Assistant:")) + suffix);
                if (!content.isEmpty()) {
                    outln(dim("  " + truncate(content, 100)));
                }
            } else if (role == "tool") {
                QString tcId = msg["tool_call_id"].toString().left(8);
                outln(dim("#" + QString::number(num) + " Tool [" + tcId + "]: " + truncate(content, 80)));
            } else if (role == "system") {
                outln(dim("#" + QString::number(num) + " System: " + truncate(content, 100)));
            }
        }
        outln(dim(QString("─").repeated(60)));
    }

    void cmdTail(const QString& arg) {
        int n = 5;
        if (!arg.isEmpty()) {
            bool ok; int parsed = arg.toInt(&ok);
            if (ok && parsed > 0) n = parsed;
        }
        cmdShow(QString::number(n));
    }

    void cmdRename(const QString& arg) {
        if (arg.isEmpty()) {
            outln(dim("Usage: /rename <new title>"));
            return;
        }
        QString oldTitle = chat["title"].toString();
        chat["title"] = arg;
        chat["title_source"] = kTitleSourceUser;
        saveProgress();
        outln(green("✓ Renamed: ") + bold(oldTitle) + " → " + bold(arg));
    }

    // Ask the configured model for a title and rename the current chat to it.
    void cmdTitle() {
        outln(dim("Generating title…"));
        const TitleResult r = generateTitle(cfg, chat);
        if (!r.ok()) {
            outln(red("Couldn't generate a title: ") + sanitizeDisplay(r.error));
            return;
        }
        QString oldTitle = chat["title"].toString();
        chat["title"] = r.title;
        chat["title_source"] = kTitleSourceModel;
        saveProgress();
        outln(green("✓ Renamed: ") + bold(sanitizeDisplay(oldTitle)) + " → " + bold(r.title));
    }

    void cmdExport(const QString& arg) {
        QJsonArray msgs = chat["messages"].toArray();

        QString outPath = arg;
        if (outPath.isEmpty()) {
            QString safe = chat["title"].toString();
            safe.replace(QRegularExpression("[^a-zA-Z0-9 _-]"), "");
            safe = safe.trimmed().left(50);
            if (safe.isEmpty()) safe = "chat";
            outPath = QDir::homePath() + "/Downloads/" + safe + ".md";
        }

        QStringList lines;
        lines << "# " + chat["title"].toString();
        lines << "*Exported " + QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm:ss") + "*";
        lines << "";

        for (const QJsonValue& v : msgs) {
            QJsonObject msg = v.toObject();
            QString role = msg["role"].toString();
            QString content = msg["content"].toString();

            if (role == "user") {
                lines << "### 🧑 You";
                for (const QJsonValue& av : msg["attachments"].toArray())
                    lines << attachmentLabel(av.toObject());
                lines << content;
                lines << "";
            } else if (role == "assistant") {
                QJsonArray toolCalls = msg["tool_calls"].toArray();
                if (!toolCalls.isEmpty()) {
                    lines << "### 🤖 Assistant (tool calls)";
                    for (const QJsonValue& tc : toolCalls) {
                        QJsonObject fn = tc.toObject()["function"].toObject();
                        lines << "- **" + fn["name"].toString() + "**";
                        lines << "  ```json\n  " + fn["arguments"].toString() + "\n  ```";
                    }
                    lines << "";
                }
                if (!content.isEmpty()) {
                    lines << "### 🤖 Assistant";
                    lines << content;
                    lines << "";
                }
            } else if (role == "tool") {
                QString tcId = msg["tool_call_id"].toString();
                lines << "#### 🔧 Tool result (`" + tcId + "`)";
                lines << "```";
                lines << content;
                lines << "```";
                lines << "";
            } else if (role == "system") {
                lines << "*System: " + truncate(content, 200) + "*";
                lines << "";
            }
        }

        QFileInfo fi(outPath);
        QDir().mkpath(fi.dir().absolutePath());
        QFile f(outPath);
        if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            f.write(lines.join('\n').toUtf8());
            f.close();
            outln(green("✓ Exported to: ") + bold(outPath));
        } else {
            outln(red("Error exporting: ") + sanitizeDisplay(f.errorString()));
        }
    }

    // Delete the last N raw messages (default 1) from the current chat.
    //
    // This is the "undo the model's last step" button: repeatable all the
    // way to an empty chat. It edits chats.json directly, so it wrecks
    // prompt caching on most backends -- that's the expected trade-off for
    // pruning a wrong path out of context.
    void cmdRedact(const QString& arg) {
        QJsonArray msgs = chat["messages"].toArray();
        if (msgs.isEmpty()) {
            outln(dim("Chat is already empty."));
            return;
        }

        int n = 1;
        if (!arg.isEmpty()) {
            bool ok; n = arg.toInt(&ok);
            if (!ok || n < 1) {
                outln("Usage: /redact [n]  — delete the last n messages (default 1)");
                return;
            }
        }

        int before = msgs.size();
        for (int i = 0; i < n && !msgs.isEmpty(); ++i)
            msgs = messagesRedactLast(msgs);
        chat["messages"] = msgs;
        saveProgress();

        int removed = before - msgs.size();
        outln(green(QString("✓ Redacted %1 message(s).").arg(removed)) +
              QString(" (%1 -> %2)").arg(before).arg(msgs.size()));
        if (!msgs.isEmpty()) cmdShow("3");
    }

    // List saved prompt-template Tasks (shared with the GUI's Tasks dialog).
    /// `/queue [clear]` -- what was typed while the last turn ran.
    void cmdQueue(const QString& arg) {
        if (arg.trimmed().compare("clear", Qt::CaseInsensitive) == 0) {
            const int n = TypeAhead::len();
            TypeAhead::clear();
            outln(dim(QString("Cleared %1 queued message(s).").arg(n)));
            return;
        }
        if (TypeAhead::len() == 0) {
            outln(dim("No queued messages. Type while a turn runs and Enter queues it; "
                      "Up on an empty line pulls the newest back for editing."));
            return;
        }
        outln();
        outln(bold("Queued messages") + " " + dim("(oldest first)") +
              (TypeAhead::isHeld() ? " " + yellow("held after Ctrl-C") : QString()));
        const QStringList previews = TypeAhead::previews(72);
        for (int i = 0; i < previews.size(); ++i)
            outln(QString("  %1%2.%3 %4").arg(dim(QString()), QString::number(i + 1),
                                              QString(), previews[i]));
        outln(dim("Enter on an empty line sends the oldest · Up edits the newest · "
                  "Down the oldest · /queue clear drops them all"));
    }

    void cmdTasks() {
        QJsonArray tasks = tasksLoad();
        if (tasks.isEmpty()) {
            outln(dim("No tasks defined yet. Create one in the GUI's Tasks dialog "
                      "(or add one to tasks.json), then run it here with /task <n>."));
            return;
        }
        outln(bold("Tasks:"));
        for (int i = 0; i < tasks.size(); ++i) {
            QJsonObject task = tasks[i].toObject();
            QString preview = task["template"].toString().replace('\n', ' ');
            if (preview.size() > 60) preview = preview.left(57) + "...";
            outln(QString("  %1  %2  %3")
                .arg(QString::number(i + 1) + ".", -4)
                .arg(task["title"].toString(), -24)
                .arg(preview));
        }
        outln(dim("Run one with /task <n>"));
    }

    // Run a Task: fill in its %placeholders%, then send it like a normal message.
    void cmdTask(const QString& arg) {
        if (arg.isEmpty()) { cmdTasks(); return; }

        QJsonArray tasks = tasksLoad();
        bool ok; int n = arg.toInt(&ok);
        if (!ok || n < 1 || n > tasks.size()) {
            outln("Usage: /task <n>  (use /tasks to see indices)");
            return;
        }

        QJsonObject task = tasks[n - 1].toObject();
        const QString templ = task["template"].toString();
        const QStringList placeholders = extractPlaceholders(templ);
        QMap<QString, QString> values;
        for (const QString& name : placeholders) {
            const QByteArray prompt = ("  " + name + ": ").toUtf8();
            out(prompt);
            values[name] = readline_qstring("");
        }

        const QString rendered = renderTaskTemplate(templ, values).trimmed();
        if (rendered.isEmpty()) {
            outln(dim("This task produced an empty prompt."));
            return;
        }
        runLlm(rendered);
    }

    // ── Updated existing commands ────────────────────────────────────

    void printHelp() {
        struct Cmd { const char* c; const char* d; };
        static const Cmd cmds[] = {
            {"/help",                "Show this help"},
            {"/new",                 "Start a new chat"},
            {"/show [N]",            "Show full conversation (optional: last N messages)"},
            {"/tail [N]",            "Show the last N messages (default 5)"},
            {"/rename <title>",      "Rename the current chat"},
            {"/title",               "Generate a title for the current chat with the model"},
            {"/clear",               "Clear the terminal screen"},
            {"/export [path]",       "Export current chat as Markdown"},
            {"/config",              "Show current configuration"},
            {"/model [name]",        "Show or set model"},
            {"/models",              "Fetch available models from endpoint"},
            {"/baseurl [url]",       "Show or set API base URL"},
            {"/apikey [key]",        "Show or set API key"},
            {"/system [msg]",        "Show or set system message template"},
            {"/yolo [none|safe|all]","Cycle or set tool confirmation mode"},
            {"/timestamps [off|tools|tools+user]","What the model sees of its own history timing"},
            {"/context-keep <n>",    "Keep last N turns full (0 = keep all)"},
            {"/llm-timeout <n>",      "Set LLM API request timeout in seconds"},
            {"/timeout <n>",         "Set tool execution timeout in seconds"},
            {"/download-max <mb>",    "Set default download size limit in MB (0 = no limit)"},
            {"/agent [str]",         "Show or set user agent string"},
            {"/auto-compact [off|auto|tokens] [percent]", "Show/set selected-model proactive compaction; percent is shared"},
            {"/compact",             "Elide old tool results in current chat"},
            {"/redact [n]",          "Delete the last n messages (default 1) — repeatable up to the top"},
            {"/tasks",               "List saved prompt-template Tasks"},
            {"/queue [clear]",       "Show (or clear) messages queued while a turn ran"},
            {"/task <n>",            "Run a Task by its /tasks index, prompting for any %placeholders%"},
            {"/list",                "List all chats"},
            {"/load <n> [msg#]",     "Load chat by number; msg# (from /search) prints that message"},
            {"/search <words>",      "Search chat titles and messages (any order; \"quote\" a phrase)"},
            {"/delete <n>",          "Delete chat by number"},
            {"/attach",              "Show file attachment help (use @path)"},
            {"/attachments",         "Show durable attachment storage usage (read-only)"},
            {"/about",               "Show version, repo link, and license info"},
            {"/quit",                "Exit"},
        };
        outln(bold("Commands:"));
        for (const auto& cmd : cmds)
            outln(QString("  %1%2").arg(QString(cmd.c).leftJustified(28), cmd.d));
        outln();
        outln(dim("  @/path/to/file  — attach file content to your message"));
        outln(dim("  {date} {username} {hostname} {osinfo}  — system message variables"));
    }

    void listChats() {
        const QJsonArray chats = chatsLoadIndex();
        if (chats.isEmpty()) { outln(dim("No chats.")); return; }
        outln(bold("Chats:"));
        outln(dim(QString("  %1  %2  %3  %4")
            .arg("#", -4)
            .arg("Title", -30)
            .arg("Msgs", 6)
            .arg("Preview")));

        QString currentId = chat["id"].toString();
        for (int i = 0; i < chats.size(); i++) {
            const QJsonObject c = chats[i].toObject();
            const bool cur = c["id"].toString() == currentId;
            const int msgCount = c["msg_count"].toInt();
            const QString preview = truncate(c["preview"].toString(), 30);

            outln(QString("  %1 %2 %3  %4")
                .arg((cur ? green("→") + QString::number(i + 1) : " " + QString::number(i + 1)), -4)
                .arg(truncate(c["title"].toString(), 28), -30)
                .arg(msgCount, 5)
                .arg(preview));
        }
    }

    // Mark every case-insensitive occurrence of `terms` in `text` (left
    // unmarked if lowercasing changes the text's length).
    static QString highlightTerms(const QString& text, const QStringList& terms) {
        const QString lower = text.toLower();
        if (terms.isEmpty() || lower.size() != text.size()) return text;
        QList<bool> marked(text.size(), false);
        for (const QString& t : terms) {
            for (int i = lower.indexOf(t); i >= 0 && !t.isEmpty(); i = lower.indexOf(t, i + t.size()))
                for (int j = i; j < i + t.size(); ++j) marked[j] = true;
        }
        QString out;
        for (int i = 0; i < text.size();) {
            int j = i;
            while (j < text.size() && marked[j] == marked[i]) ++j;
            const QString run = text.mid(i, j - i);
            out += marked[i] ? bold(yellow(run)) : run;
            i = j;
        }
        return out;
    }

    void cmdSearch(const QString& arg) {
        const QStringList terms = ChatSearch::parseQuery(arg);
        if (terms.isEmpty()) {
            outln(dim("Usage: /search <words>  (any order; \"quote\" a phrase)"));
            return;
        }
        // Number results the way /list does, so /load <n> opens one directly.
        QHash<QString, int> position;
        const QJsonArray index = chatsLoadIndex();
        for (int i = 0; i < index.size(); ++i) position.insert(index[i].toObject()["id"].toString(), i + 1);
        const bool progress = stderrIsTerminal();
        QList<QJsonObject> results;
        bool truncated = false;
        ChatSearch::run(arg, ChatSearch::kMaxResults, [&](const QJsonObject& e) {
            const QString type = e["type"].toString();
            if (type == "result") results << e;
            else if (type == "done") truncated = e["truncated"].toBool();
            else if (type == "progress" && progress)
                fprintf(stderr, "\rSearching… %d/%d", e["scanned"].toInt(), e["total"].toInt());
            return true;
        });
        if (progress) fputs("\r\033[2K", stderr);
        if (results.isEmpty()) { outln(dim("No chats match.")); return; }
        for (const QJsonObject& r : results) {
            QString title = r["title"].toString();
            if (title.isEmpty()) title = "Untitled";
            const int n = position.value(r["id"].toString());
            outln(dim(QString("%1").arg(n ? QString::number(n) : QString("?"), 4)) + "  "
                  + bold(highlightTerms(sanitizeDisplay(title), terms)) + "  "
                  + dim(r["created_at"].toString().left(10)));
            for (const QJsonValue& v : r["hits"].toArray()) {
                const QJsonObject hit = v.toObject();
                // #N is the message number /show uses and /load <n> <N> prints.
                const QString who = hit["role"].toString() == "user" ? "You:" : "AI: ";
                outln(dim(QString("      #%1 %2").arg(hit["index"].toInt() + 1, -4).arg(who)) + " "
                      + highlightTerms(sanitizeDisplay(hit["snippet"].toString()), terms));
            }
        }
        const int n = results.size();
        const QString note = truncated
            ? QString("First %1 chats shown; add words to narrow the search.").arg(n)
            : QString("%1 chat%2 found.").arg(n).arg(n == 1 ? "" : "s");
        outln(dim(note + " /load <n> to open one, /load <n> <msg#> to read a match."));
        searchTerms = terms;
    }

    // Print message #n (1-based, as /show numbers it) in full, with the last
    // /search's words marked.
    void showMessage(int n) {
        const QJsonArray msgs = chat["messages"].toArray();
        if (n < 1 || n > msgs.size()) {
            outln(red(QString("No message #%1; this chat has %2.").arg(n).arg(msgs.size())));
            return;
        }
        const QJsonObject msg = msgs[n - 1].toObject();
        const QString role = msg["role"].toString();
        QString text = ChatSearch::textOf(msg["content"]);
        if (text.isEmpty()) text = "(no text)";
        QString label = role == "user" ? "You" : role == "assistant" ? "Assistant"
                      : role.left(1).toUpper() + role.mid(1);
        const QString header = QString("── #%1 %2 ").arg(n).arg(label) + QString(40, QChar(0x2500));
        outln(bold(role == "user" ? blue(header) : green(header)));
        outln(highlightTerms(sanitizeDisplay(text), searchTerms));
        outln(dim(QString("── /show %1 to read on from here").arg(msgs.size() - n + 1)));
    }

    void loadChat(int idx, int msgNo = -1) {
        const QJsonArray chats = chatsLoadIndex();
        if (idx < 0 || idx >= chats.size()) { outln(red("No chat at that index.")); return; }
        const QJsonObject loaded = chatGet(chats[idx].toObject()["id"].toString());
        if (loaded.isEmpty()) { outln(red("Chat could not be loaded.")); return; }
        chat = loaded;
        int msgCount = chat["messages"].toArray().size();
        outln(dim("Loaded: " + chat["title"].toString() + " (" + QString::number(msgCount) + " messages)"));
        if (msgNo >= 0) {
            showMessage(msgNo);
            return;
        }
        // Show tail for context
        cmdTail("3");
    }

    void deleteChat(int idx) {
        const QJsonArray chats = chatsLoadIndex();
        if (idx < 0 || idx >= chats.size()) { outln(red("No chat at that index.")); return; }
        const QString id    = chats[idx].toObject()["id"].toString();
        const QString title = chats[idx].toObject()["title"].toString();

        // Deletion is immediate and unrecoverable; ask first.
        out(QString("Delete \"%1\"? This cannot be undone. [y/N] ").arg(title));
        QTextStream in(stdin);
        QString answer = in.readLine().trimmed();
        if (answer.toLower() != "y" && answer.toLower() != "yes") {
            outln(dim("Cancelled."));
            return;
        }

        chatDelete(id);
        outln(dim("Deleted: " + title));
        if (id == chat["id"].toString()) {
            chat = newChatRecord("New Chat");
            outln(dim("Started new chat."));
        }
    }
};

// ── Entry point ───────────────────────────────────────────────────────

static const QStringList kOutputModes = {"pretty", "raw", "json", "silent"};

/// Report a command-line usage error and exit 2, matching the other frontends.
[[noreturn]] static void argError(const QString& msg) {
    QTextStream(stderr) << "error: " << msg << "\n"
                        << "Try 'pengy-cli --help' for more information.\n";
    std::exit(2);
}

/// Consume the value following a flag, or fail if it is missing.
static QString requireValue(const QStringList& args, int& i, const QString& flag) {
    if (i + 1 >= args.size())
        argError(QString("option '%1' requires a value").arg(flag));
    return args[++i];
}

// ── stdin: what it is, and all of it as one prompt ───────────────────
//
// The decision they feed lives in invocation.h (pure and tested); these two only
// do the IO. A character device is never a prompt: /dev/null, a closed
// descriptor and a service manager handing over nothing all land there.
static StdinKind stdinKindForCli() {
#ifdef Q_OS_UNIX
    if (isatty(STDIN_FILENO)) return StdinKind::Terminal;
    struct stat st = {};
    if (fstat(STDIN_FILENO, &st) != 0) return StdinKind::Nothing;
    return S_ISCHR(st.st_mode) ? StdinKind::Nothing : StdinKind::Prompt;
#else
    // Windows has no /dev/null to stat; NUL reads as an empty pipe, which the
    // empty-prompt check turns into the same exit 2.
    return stdinIsTerminal() ? StdinKind::Terminal : StdinKind::Prompt;
#endif
}

/// Read all of stdin as one single-shot prompt. Returns false after reporting a
/// read/decode error (the caller exits 2).
static bool readPipedPrompt(QString* out) {
    std::string data((std::istreambuf_iterator<char>(std::cin)),
                      std::istreambuf_iterator<char>());
    QByteArray bytes = QByteArray::fromStdString(data);
    QStringDecoder decoder(QStringDecoder::Utf8);
    const QString text = decoder(bytes);
    if (decoder.hasError()) {
        err("error: the prompt on stdin is not valid UTF-8");
        return false;
    }
    QString trimmed = text;
    while (trimmed.endsWith('\n')) trimmed.chop(1);
    *out = trimmed;
    return true;
}

int main(int argc, char* argv[]) {
    QCoreApplication app(argc, argv);

#ifdef Q_OS_UNIX
    g_color = isatty(STDOUT_FILENO);
#endif

    const QStringList args = app.arguments().mid(1);
    bool noSave = false;
    QString outputMode = "pretty";
    QString configDir;
    QString modelOverride;
    QString systemOverride;
    QStringList promptArgs;
    bool newFlag = false;
    bool continueFlag = false;
    bool interactiveFlag = false;
    for (int i = 0; i < args.size(); i++) {
        const QString& a = args[i];
        if (a == "--no-save") {
            noSave = true;
        } else if (a == "-n" || a == "--new") {
            newFlag = true;
        } else if (a == "-c" || a == "--continue") {
            continueFlag = true;
        } else if (a == "-i" || a == "--interactive") {
            interactiveFlag = true;
        } else if (a == "-v" || a == "--version") {
            outln(QString("Pengy v") + PENGY_VERSION);
            return 0;
        } else if (a == "-h" || a == "--help") {
            outln("Usage: pengy-cli [prompt...] [OPTIONS]");
            outln();
            outln("Arguments:");
            outln("  prompt      Optional prompt for single-shot mode. If omitted, a prompt is read");
            outln("              from stdin when stdin is not a terminal; otherwise the REPL starts.");
            outln();
            outln("Options:");
            outln("  --no-save        Load nothing and save nothing: an empty, ephemeral chat.");
            outln("  -n, --new        Start an empty chat and persist it normally.");
            outln("  -c, --continue   Continue the most recent chat. The only way a");
            outln("                   non-interactive run resumes one.");
            outln("  -i, --interactive  Force the REPL even when stdin is not a terminal;");
            outln("                   a prompt on argv runs as the session's first line.");
            outln("  --model NAME     Set the model to use (overrides config).");
            outln("  --system MSG     Set the system message (overrides config).");
            outln("  --output FORMAT  Output format: pretty, raw, json, silent (default: pretty).");
            outln("  --config-dir PATH  Use a custom config directory.");
            outln("  --               Treat all remaining arguments as prompt text.");
            outln("  -v, --version    Show version information and exit.");
            outln("  -h, --help       Show this help message and exit.");
            return 0;
        } else if (a == "--model") {
            modelOverride = requireValue(args, i, "--model");
        } else if (a == "--system") {
            systemOverride = requireValue(args, i, "--system");
        } else if (a == "--output") {
            outputMode = requireValue(args, i, "--output");
            if (!kOutputModes.contains(outputMode))
                argError(QString("invalid --output value '%1' (expected: %2)")
                             .arg(outputMode, kOutputModes.join(", ")));
        } else if (a == "--config-dir") {
            configDir = requireValue(args, i, "--config-dir");
        } else if (a == "--") {
            // Everything after -- is prompt text, even if it looks like a flag.
            for (int j = i + 1; j < args.size(); j++)
                promptArgs.append(args[j]);
            break;
        } else if (a.startsWith('-')) {
            // Unrecognised flags used to be appended to the prompt, so a typo
            // was silently sent to the model as part of the question.
            argError(QString("unknown option '%1'").arg(a));
        } else {
            promptArgs.append(a);
        }
    }
    // ── Which mode, and which conversation ─────────────────────────────
    // argv, the pipe and the state flags all decide this, and none of them used
    // to be announced: a prompt on stdin makes the run a filter (one single-shot
    // turn that owns no history), and a non-terminal stdin with nothing on it is
    // an error, never a REPL nobody can answer.
    const StdinKind stdinKind = stdinKindForCli();
    QString pipedText;
    if (promptArgs.isEmpty() && !interactiveFlag && stdinKind == StdinKind::Prompt) {
        if (!readPipedPrompt(&pipedText)) return 2;
    }

    InvocationPlan plan;
    QString planError;
    if (!planInvocation(promptArgs, newFlag, continueFlag, interactiveFlag, noSave,
                        stdinKind, pipedText, &plan, &planError)) {
        err("error: " + planError);
        return 2;
    }

    if (!configDir.isEmpty())
        setConfigDir(configDir);

    PengyCliApp cli;
    cli.m_outputMode = outputMode;
    cli.exec(plan.singleShot, plan.prompt, plan.noSave, modelOverride, systemOverride,
             plan.fresh, plan.resume, plan.singleShot ? QString() : plan.prompt);
    return plan.singleShot && cli.m_truncationFailed ? 1 : 0;
}
