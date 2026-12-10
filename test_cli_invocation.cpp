// The pengy-cli invocation contract: where the prompt comes from, and which
// conversation the run is allowed to touch.
//
// P1 and P2 of ~/Personal/Research/pengy-cli-fixes.md (both decided 2026-12-08).
// The Python edition is the reference (tests/test_cli_invocation.py drives the
// same table end-to-end); PengyR pins it in cli/src/main.rs (plan_invocation),
// and this test pins the C++ copy in cli/invocation.h. Same table, same answers.
//
// The decision is pure by construction, so every row is checked here without a
// terminal, a pipe or a model. The IO around it (classification and the read) is
// two thin functions in cli/main.cpp.
#include <iostream>
#include <QString>
#include <QStringList>
#include "cli/invocation.h"

static int g_checks = 0;

static void check(bool ok, const QString& label) {
    ++g_checks;
    if (!ok) {
        std::cerr << "FAIL: " << label.toStdString() << std::endl;
        std::exit(1);
    }
}

static InvocationPlan planOf(const QStringList& args, bool newFlag, bool cont,
                             bool interactive, bool noSave, StdinKind kind,
                             const QString& piped) {
    InvocationPlan plan;
    QString error;
    const bool ok = planInvocation(args, newFlag, cont, interactive, noSave, kind,
                                   piped, &plan, &error);
    check(ok, QString("plan should succeed, got error: %1").arg(error));
    return plan;
}

static QString errorOf(const QStringList& args, bool newFlag, bool cont,
                       bool interactive, bool noSave, StdinKind kind,
                       const QString& piped) {
    InvocationPlan plan;
    QString error;
    const bool ok = planInvocation(args, newFlag, cont, interactive, noSave, kind,
                                   piped, &plan, &error);
    check(!ok, QString("plan should have failed, got prompt '%1'").arg(plan.prompt));
    return error;
}

int main() {
    // ── A terminal with no prompt is the REPL ──────────────────────
    {
        const InvocationPlan p = planOf({}, false, false, false, false, StdinKind::Terminal, {});
        check(!p.singleShot, "terminal + no prompt is the REPL");
        check(p.prompt.isEmpty(), "no prompt");
        check(!p.piped && !p.noSave && !p.fresh && !p.resume, "nothing explicit");
    }

    // ── A piped prompt is one ephemeral turn ───────────────────────
    {
        const InvocationPlan p = planOf({}, false, false, false, false, StdinKind::Prompt, "a\nb\nc");
        check(p.singleShot, "pipe is single-shot");
        check(p.prompt == "a\nb\nc", "the whole pipe is the prompt, not a line at a time");
        check(p.piped, "the prompt came from stdin");
        check(p.noSave, "ephemeral by default: nothing loaded, nothing saved");
    }

    // ── Nothing on stdin is an error, never a REPL ─────────────────
    check(errorOf({}, false, false, false, false, StdinKind::Prompt, {}) ==
              "no prompt given on argv or stdin",
          "an empty pipe is an error");
    check(errorOf({}, false, false, false, false, StdinKind::Nothing, {}) ==
              "no prompt given on argv or stdin",
          "devnull is an error, not a REPL (the cron case)");
    check(errorOf({}, true, true, false, false, StdinKind::Nothing, {}) ==
              "--new and --continue cannot be combined",
          "--new with --continue is a usage error");

    // ── An argv prompt is not a pipe: cron keeps its history ───────
    {
        const InvocationPlan p = planOf({"hello"}, false, false, false, false, StdinKind::Nothing, {});
        check(p.singleShot, "argv prompt under /dev/null is single-shot");
        check(p.prompt == "hello", "the argv prompt");
        check(!p.piped, "nothing came from stdin");
        check(!p.noSave, "an argv prompt still records history");
    }
    {
        const InvocationPlan p = planOf({"hello"}, false, false, false, false, StdinKind::Prompt, "ignored");
        check(p.prompt == "hello", "argv wins over the pipe");
        check(!p.piped && !p.noSave, "a pipe that is not the prompt changes nothing");
    }

    // ── State flags: an explicit instruction beats the piped default ──
    {
        const InvocationPlan p = planOf({}, false, true, false, false, StdinKind::Prompt, "and then?");
        check(p.resume, "-c resumes");
        check(p.piped, "the prompt still came from stdin");
        check(!p.noSave, "-c beats the piped default and saves");
    }
    {
        const InvocationPlan p = planOf({}, false, true, false, true, StdinKind::Prompt, "and then?");
        check(p.resume && p.noSave, "-c --no-save reads without writing");
    }
    {
        const InvocationPlan p = planOf({}, true, false, false, false, StdinKind::Prompt, "hello");
        check(p.fresh && !p.noSave, "--new persists");
    }
    {
        const InvocationPlan p = planOf({}, false, false, false, true, StdinKind::Terminal, {});
        check(!p.singleShot, "--no-save on a terminal is still the REPL");
        check(p.noSave && !p.resume, "--no-save loads nothing unless --continue asks");
    }

    // ── The escape hatch ───────────────────────────────────────────
    {
        const InvocationPlan p = planOf({}, false, false, true, false, StdinKind::Prompt, "ignored");
        check(!p.singleShot, "-i forces the REPL on a pipe");
        check(p.prompt.isEmpty(), "nothing was taken from stdin");
        check(!p.piped && !p.noSave, "an unread pipe does not make the run ephemeral");
    }
    {
        const InvocationPlan p = planOf({"hello"}, false, false, true, false, StdinKind::Nothing, {});
        check(!p.singleShot, "-i with an argv prompt is the REPL");
        check(p.prompt == "hello", "and the prompt runs as its first line");
    }

    std::cout << "cli invocation: " << g_checks << " checks passed" << std::endl;
    return 0;
}
