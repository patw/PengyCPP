#pragma once
#include <QString>
#include <QStringList>

// Invocation: where the prompt comes from, and which conversation the run may
// touch.
//
// spec.md owns the table; this is its implementation, kept free of IO so every
// row is testable (test_cli_invocation.cpp). PengyR's cli/src/main.rs carries
// the same decision as plan_invocation(), and the Python edition
// (pengy/cli/main.py) is the reference the contract was written from.
//
// Two rules carry the table, and both are easy to get wrong in a fix:
//
//   1. Ephemeral keys on the prompt's *source*, not on "stdin is not a TTY". A
//      cron entry, a systemd unit and `< /dev/null` all run without a terminal,
//      and a caller that passes its prompt as argv must keep recording history
//      there. A prompt that arrived on stdin, and only that, makes the run
//      ephemeral.
//   2. An explicit state flag beats the piped default. `printf ... | pengy-cli
//      -c` resumes and saves, and `-n` persists, because the caller asked.

enum class StdinKind {
    Terminal,  // a terminal: no prompt on stdin, and reading it would block
    Prompt,    // a pipe or a redirected file: it carries the prompt
    Nothing,   // /dev/null, a closed descriptor, a service manager -- the cron case
};

/// The decision itself: mode, prompt text, and which conversation the run may
/// load and save.
struct InvocationPlan {
    bool    singleShot = false;
    QString prompt;
    bool    piped   = false;  // the prompt arrived on stdin
    bool    fresh   = false;  // --new
    bool    resume  = false;  // --continue
    bool    noSave  = false;  // effective: --no-save, or the piped default
};

/// Decide the run from the flags and what stdin is.
///
/// Returns false and fills *error on a usage error. *pipedText is what the
/// caller read from stdin, already trimmed; it is ignored unless stdin is a pipe
/// or redirect and no prompt came from argv.
inline bool planInvocation(const QStringList& promptArgs,
                           bool newFlag,
                           bool contFlag,
                           bool interactive,
                           bool noSave,
                           StdinKind kind,
                           const QString& pipedText,
                           InvocationPlan* plan,
                           QString* error) {
    if (newFlag && contFlag) {
        *error = QStringLiteral("--new and --continue cannot be combined");
        return false;
    }

    bool have = !promptArgs.isEmpty();
    QString prompt = have ? promptArgs.join(' ') : QString();
    bool piped = false;
    if (!have && !interactive) {
        if (kind == StdinKind::Prompt) {
            piped = true;
            if (!pipedText.isEmpty()) {
                prompt = pipedText;
                have = true;
            }
        }
        if (!have && kind != StdinKind::Terminal) {
            *error = QStringLiteral("no prompt given on argv or stdin");
            return false;
        }
    }

    plan->prompt  = prompt;
    plan->piped   = piped;
    plan->fresh   = newFlag;
    plan->resume  = contFlag;
    // A piped prompt is a harmless one-shot: ephemeral unless the caller named a
    // state explicitly, because an explicit flag is an instruction and the piped
    // default is only a default.
    plan->noSave  = noSave || (piped && !(contFlag || newFlag));
    plan->singleShot = !interactive && have;
    return true;
}
