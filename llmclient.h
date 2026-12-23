#pragma once
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QUrl>
#include <functional>
#include <atomic>
#include <utility>
#include <optional>
#include "context_recovery.h"

namespace Tools { class ToolContext; }

struct LlmParams {
    QString   baseUrl;
    QString   apiKey;
    QString   model;
    QJsonArray messages;
    QString   toolConfirmation; // "all" | "safe" | "none"
    QString   reasoningEffort;  // empty = provider default / omit
    bool      preserveReasoning = false;
    // Stream the completion (SSE) and emit `delta` / `reasoning_delta` view
    // events while it arrives. The assembled body is the ordinary completion
    // shape, so everything downstream is unchanged. Frontends pass config.stream.
    bool      stream            = false;
    int       llmTimeout        = 300;
    // Headless run (no TTY to ask with): a declined tool is reported to the
    // model as "no user available", not as a user refusal.
    bool      noUserAvailable   = false;
    Tools::ToolContext* toolContext = nullptr;  // per-run sudo/subprocess scope
    ContextRecovery::Options recovery;
    // "off" | "tools" | "tools+user" — the timestampsInProviderView setting:
    // render [YYYY-MM-DD HH:MM:SS] from stored `ts` onto tool (and optionally
    // user) messages in the wire view. Default "off" (conservative for
    // embedded callers and tests); every shipped frontend passes the config.
    QString timestampsInProviderView = "off";
};

// Final API response only; includes latency/prefill, excludes tools/retries.
std::optional<double> responseTokensPerSecond(const QJsonObject& body, double seconds);

struct LlmResponse {
    int         httpStatus = 200;
    double      requestSeconds = 0; // per-attempt wall time, not whole turn
    QByteArray  body;
    QString     retryAfterHeader;  // "retry-after" or "retry-after-ms" value
    // The transfer never completed: Qt's own deadline (setTransferTimeout,
    // i.e. the configured LLM timeout) expired with no answer at all.  Kept
    // separate from httpStatus == 0, which also covers connection refused --
    // only a timeout is worth re-sending on its own budget.
    bool        transportTimeout = false;
    // Any transport failure at all (refused, DNS, TLS, timeout).  Retried only
    // once this endpoint has answered in this session: mid-task that means a
    // dropped route, first contact means the endpoint is not there.
    bool        transportFailure = false;
    // A streaming request reached a 2xx status (headers arrived) -- even if the
    // body then broke.  The endpoint has answered, so a later transport failure
    // is a dropped route worth the unreachable budget (the Python edition sets
    // _endpoint_answered in _stream_request; Rust calls
    // mark_endpoint_answered on status.is_success()).
    bool        streamStarted = false;
    // Streaming: the stream broke mid-reply after a delta was shown (`streamEmitted`
    // is gone -- a streamInterrupted result always means deltas were shown, and
    // a pre-delta break is an ordinary transportFailure with httpStatus 0). The
    // caller sends one `stream_reset` notice, retries once, then reports the
    // stream_interrupted error.
    bool        streamInterrupted = false;
};

// ── Failed turns ─────────────────────────────────────────────────────
//
// A request that fails is reported as an "error" event, never as a
// "final_response".  Every frontend treats a final_response's content as the
// model's answer: it is drawn inside the assistant's own block and appended to
// the chat history.  So an endpoint error used to become a permanent assistant
// turn in the chat file -- read back by /show, /export, the GUI and the Web UI
// as something the model had said.  An "error" event carries:
//   {type: "error", kind: "credentials"|"error", message: <user-facing text>}

/// Does this failed request look like a credentials problem?
///
/// The status code leads (401/403 is unambiguous), then the endpoint's own
/// wording, because several compatible servers answer 400 with "api key is
/// required" instead of a 401.
bool looksLikeCredentialProblem(int httpStatus, const QString& detail);

/// The instructions a user actually needs when credentials are missing.
///
/// The endpoint's own text is not actionable here: OpenAI answers a fresh
/// install with "provide your API key in an Authorization header using Bearer
/// auth", and the Python SDK's client-side error told users to set
/// OPENAI_API_KEY -- an environment variable no edition of Pengy reads.
/// Wording is shared with the Python and Rust editions.
QString credentialHelp(const QString& baseUrl);

/// Does `baseUrl` point at a server on this machine?
bool isLocalEndpoint(const QString& baseUrl);

/// The instructions a user needs when no model is selected.
///
/// A local endpoint ships no model of its own (a fresh Ollama has an empty model
/// list), so the useful answer is how to choose one -- not the endpoint's
/// complaint about an empty model field.  Wording is shared with the Python and
/// Rust editions.
QString noModelHelp(const QString& baseUrl);

/// What to say when the endpoint did not answer at all.
///
/// With a local default this is the likeliest first-run failure, and Qt's own
/// error text ("Connection refused") does not tell a new user that the fix is to
/// start their own server.  Wording is shared with the Python and Rust editions.
QString unreachableHelp(const QString& baseUrl, const QString& detail);

/// One plain POST to an OpenAI-compatible endpoint (bearer + api-key headers),
/// blocking the calling thread for at most `timeoutMs`.  No retries; for
/// one-off requests outside a turn, e.g. chat title generation.
LlmResponse llmPostOnce(const QUrl& url, const QByteArray& body,
                        const QString& apiKey, int timeoutMs);

class LlmClient {
public:
    using EventFn   = std::function<void(const QJsonObject&)>;
    using CancelFn  = std::function<bool()>;
    // Returns {confirmed, yoloTurn}
    using ConfirmFn  = std::function<std::pair<bool,bool>()>;
    using QuestionFn = std::function<QStringList(const QJsonArray&)>;

    // onQuestion's reply when no user can answer; identical to NO_USER_ANSWER
    // in the Python and Rust editions.
    static QStringList noUserAvailable() { return {QStringLiteral("\x01pengy:no-user")}; }
    static constexpr const char* kNoUserAnswer =
        "No user is available to answer (non-interactive run). If what you found makes one "
        "option clearly the most reasonable, take it and state that assumption in your reply. "
        "If it would be a pure guess, leave that part undone and say what you need.";

    // Blocks the calling thread until the conversation ends or is cancelled.
    //
    // *onQuestion* is required, not defaulted: ask_user_question always pauses
    // for the user, so a frontend that omits it would call a null std::function
    // (std::bad_function_call → terminate) the first time the model asks
    // anything.  An empty list is reported to the model as a cancelled
    // question; noUserAvailable() (a headless CLI run, nobody to ask) as
    // kNoUserAnswer, so the model decides and states its assumption.
    void run(const LlmParams& params,
             EventFn   onEvent,
             ConfirmFn onConfirm,
             CancelFn  isCancelled,
             QuestionFn onQuestion);
};

#ifdef PENGY_UNIT_TEST
// Deterministic clock injection for the retry-admission boundary tests.
bool retryChainOpenForTest(qint64& started, qint64 now);
#endif
