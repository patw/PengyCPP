# PengyCPP — Application Specification

## Overview

PengyCPP is a pure C++17/Qt6 port of [Pengy](https://github.com/patw/pengy) — a local-first AI agent application that connects to any OpenAI-compatible LLM API and gives the model a set of tools to operate on the user's machine. Three frontends: Qt6 desktop GUI, CLI, and Web UI.

> PengyCPP shares `~/.config/pengy/` with the Python Pengy and PengyR. Settings and chat history are fully interoperable between all three applications.

> **Canonical contracts live in the Python Pengy spec.** This document describes how *this*
> edition is built. The cross-edition rules every Pengy must satisfy — on-disk formats, tool
> contracts, and especially the **LLM Loop Contract** (message-ordering invariants, dangling
> tool-call repair, context elision, context-overflow recovery, retry/backoff) — are specified once in `Pengy/spec.md` and
> are not repeated here. Read that first if you are porting Pengy to a new language.

---

## Technology Stack

- **Language:** C++17 (single CMake project, no external runtimes)
- **GUI Framework:** Qt6 Widgets
- **HTTP:** `QNetworkAccessManager` + local `QEventLoop` (synchronous-style calls on worker threads)
- **JSON:** `QJsonDocument` / `QJsonObject` / `QJsonArray`
- **Threading:** `QThread::create()` lambda + `QMutex` / `QWaitCondition` for tool confirmation
- **Web Server:** `QTcpServer` (raw HTTP parsing + SSE, no external web framework)
- **Markdown Rendering:** `QTextBrowser` with custom regex pipeline (GUI); simple regex converter (Web)
- **CLI:** `QTextStream` on stdio; ANSI color codes
- **Storage:** JSON files in `~/.config/pengy/` (shared with Python Pengy and PengyR)

---

## Architecture

```
┌──────────────────────────────────────────────────────────────────────┐
│  Frontends (three binaries from one CMake project)                   │
│                                                                      │
│  ┌─ Qt6 GUI (pengy) ─────────────┐  ┌─ CLI (pengy-cli) ──────────┐ │
│  │ ChatHistory / ChatView /       │  │ Interactive REPL           │ │
│  │ ChatInput / SettingsDialog     │  │ Single-shot mode           │ │
│  │ ChatWorker (QThread)           │  │ Slash commands             │ │
│  └────────────┬───────────────────┘  └────────────┬──────────────┘ │
│               │                                   │                 │
│               │  LlmClient::run()                  │  LlmClient::run()│
│               │  (on QThread)                      │  (main thread)  │
│               │                                   │                 │
│  ┌─ Web UI (pengy-web) ──────────┐                │                 │
│  │ Bootstrap 5 + SSE streaming    │                │                 │
│  │ WebChatWorker (QThread)        │                │                 │
│  │ WebServer (QTcpServer)         │                │                 │
│  └────────────┬───────────────────┘                │                 │
│               │  LlmClient::run()                  │                 │
│               │  (on QThread)                      │                 │
├───────────────┴────────────────────────────────────┴─────────────────┤
│  C++17 Core (shared by all three binaries)                           │
│  ┌──────────┐ ┌──────────────┐ ┌──────────────┐                    │
│  │  Config  │ │  ChatManager │ │    Tools     │                    │
│  │ config.* │ │chatmanager.* │ │   tools.*    │                    │
│  └──────────┘ └──────────────┘ └──────────────┘                    │
│  ┌────────────────────────────────────────────────┐                 │
│  │ LlmClient (blocking chat loop, QNetworkAccess)  │                 │
│  └────────────────────────────────────────────────┘                 │
└──────────────────────────────────────────────────────────────────────┘
```

### Source Layout

```
PengyCPP/
├── CMakeLists.txt          # Single CMake project — pengy, pengy-cli, pengy-web, test binaries
├── main.cpp                # Desktop GUI entry point — QApplication setup
├── config.cpp/h            # Settings load/save + system message rendering
├── chatmanager.cpp/h       # Per-chat files + index, title_source, cleaning, elision, redact
├── chatsearch.cpp          # Chat search core (chatsearchcore.h: internals for web/CLI/tests)
├── titlegen.cpp/h          # Edit Chat / Bulk Rename title generation
├── taskmanager.cpp/h       # Prompt-template Tasks CRUD (~/.config/pengy/tasks.json)
├── tools.cpp/h             # 16 OpenAI function-calling tools (17 on Windows)
├── llmclient.cpp/h         # Blocking LLM chat loop (QNetworkAccessManager + QEventLoop)
├── provider_messages.cpp/h # Provider request shaping (attachments, reasoning fields)
├── attachments.cpp/h, image_utils.cpp/h, image_capabilities.h   # Durable image attachments
├── context_pressure.cpp/h, context_recovery.cpp/h, context_windows.cpp/h  # Context management
├── chatworker.cpp/h        # QThread worker — runs LlmClient + confirmation QWaitCondition
├── mainwindow.cpp/h        # Tabbed main window, tool confirmation, search jumps
├── chathistory.cpp/h       # Left sidebar — search, chat list, quick settings   ┐
├── chatsearch.h            # ChatSearch interface (run() native here)          │ shared
├── editchatdialog.cpp/h    # Edit Chat: rename, Generate, Export               │ verbatim
├── bulkrename.cpp/h        # Settings → UI → Bulk Rename Chats                 │ with PengyR's
├── chattitle.h             # ChatTitle interface (chattitle.cpp: native here)   ┘ gui/
├── chatview.cpp/h          # Right-top — QTextBrowser markdown, tool blocks, revealHits
├── chatinput.cpp/h         # Right-bottom — message input (QPlainTextEdit)
├── settingsdialog.cpp/h    # Settings dialog (tabs) + Fetch Models
├── toolconfirmdialog.cpp/h # Tool confirmation dialog
├── tasksdialog.cpp/h       # Tasks manager/player dialog
├── themehelper.h, iconhelper.h, skillshelper.h  # Theme, themed SVG icons, skills folder
├── cli/main.cpp            # Interactive REPL + single-shot mode + slash commands + SigWatch
├── web/
│   ├── main.cpp            # Web server entry point (default port 5000)
│   ├── webserver.cpp/h     # QTcpServer HTTP + SSE server + routing
│   ├── webchatworker.cpp/h # QThread worker for web (mirrors ChatWorker pattern)
│   ├── web_resources.qrc   # Embeds the templates into the binary
│   └── templates/
│       ├── chat.html, settings.html, about.html  # Bootstrap 5 pages
│       └── theme-head.html, chat-search.js, search-hits.js  # Shared verbatim with PengyR
├── tests.cpp               # Qt Test suite: core, web routes, CLI subprocess (300+ tests)
├── test_*.cpp              # Standalone Qt widget tests (sidebar, chat view, dialogs, …)
├── appimage/
│   ├── build.sh            # Bundles Pengy-x86_64.AppImage
│   └── pengy.desktop       # Linux desktop entry
├── build_linux.sh          # Linux native build
├── build_macos.sh          # macOS build + Pengy.app + DMG
├── build_windows.bat       # Windows build (MSVC Qt6)
└── build_deb.sh            # Debian/Ubuntu .deb package
```

---

## Core Modules

All three binaries share these modules — no code duplication, no FFI:

| Module | Files | Responsibility |
|--------|-------|---------------|
| `Config` | `config.cpp/h` | Load/save `~/.config/pengy/settings.json` with default merging; `configRenderSystemMessage()` fills `{date}`, `{username}`, `{hostname}`, `{osinfo}` at send time |
| `ChatManager` | `chatmanager.cpp/h` | Per-chat CRUD under `~/.config/pengy/chats/`, derived history index, legacy import, dangling-call repair, and context elision |
| `Tools` | `tools.cpp/h` | 16 OpenAI function-calling tool schemas and execution via Qt APIs; `isReadOnly()` classification; sudo password provider callback |
| `LlmClient` | `llmclient.cpp/h` | Blocking chat loop via `QNetworkAccessManager` + local `QEventLoop`; emits events via `std::function` callbacks |
| `ChatSearch` | `chatsearch.cpp`, `chatsearch.h`, `chatsearchcore.h` | Chat search: `run(query, limit, onEvent)` streams the same events as Python's `search_chats()`; positions in code points (rules: Pengy's spec, "Chat Search") |
| `TitleGen` | `titlegen.cpp/h` | One tool-free completion that titles a chat (Edit Chat, `/title`, Bulk Rename) |
| `TaskManager` | `taskmanager.cpp/h` | Tasks — prompt templates with `%placeholder%` substitution |

---

## Desktop UI Layout

```
┌────────────────────┬────────────────────────────────────────────────────┐
│ [+ New Chat][⚙][☰] │                                                    │
│ [🔍 Search chats ] │           Chat View (Markdown)                     │
│                    │                                                    │
│  ─────────────     │  🧑 You                                            │
│  Chat 1  ✎ 🗑      │  Can you list files in /tmp?                       │
│  Chat 2  ✎ 🗑      │                                                    │
│  Chat 3  ✎ 🗑      │  ┌─ Tool block (collapsed) ──────────────────┐    │
│                    │  │ ▶ Tool: run_bash [command='ls /tmp']       │    │
│  ─────────────     │  └────────────────────────────────────────────┘   │
│  Status ● Idle     │                                                    │
│  Model: llama3.2   │  🤖 Assistant                                      │
│  Effort: Global    │  Here are the files in /tmp: ...                   │
│  Tokens: — in/out  │                                                    │
│                    │  ──────────────────────────────────────────────    │
│                    │  [Type a message...                  ] [⏹ Stop]   │
└────────────────────┴────────────────────────────────────────────────────┘
```

### Left Pane (Sidebar)
- **+ New Chat button** — Creates a new chat session. Inserts one row into the chat list (`ChatHistoryWidget::addChat`) rather than reloading the whole list, so the cost doesn't scale with total chat count.
- **⚙ Settings and Tasks** — square icon buttons beside New Chat (tooltip + accessible name carry the label)
- **Search box** — Ctrl+K / Ctrl+Shift+F; typing filters rows by title, Enter runs a message search on a worker thread (`ChatSearch::run`) and shows results in place of the list; clicking one opens the chat and calls `ChatView::revealHits()`. Esc returns to the list. Rules: Pengy's spec, "Chat Search"
- **Chat history list** — Scrollable, sorted newest first; click to load
- **Per-row buttons** — ✎ Edit Chat (`EditChatDialog`: rename, Generate a title with the model, Export as Markdown) and 🗑 (delete chat)
- **Quick settings panel** — Status dot, per-tab model and Effort selectors, cumulative chat token totals, and last-final-response tok/s. Tool confirmation remains in Settings.

### Per-chat Effort and last-response throughput (v1.11.0)

The desktop sidebar replaces the Tool Confirm display with an **Effort** dropdown; the
confirmation policy remains global and accessible in Settings. **Global setting** follows
`config.reasoning_effort`; **Provider default** explicitly omits the request hint. The offered
levels are `none`, `low`, `medium`, `high`, `xhigh`, and `max`, subject to provider support.
`minimal` is not offered in GUI/web Settings or the sidebar; legacy raw values remain readable.
Changes are saved immediately and apply to the next message, not an already-running worker.

The optional per-chat `reasoning_effort` string is an override: missing/null means use the
global setting, while `""` explicitly means omit the provider option. The optional numeric
`last_response_tokens_per_second` stores only the last final API response's throughput.
Both fields survive chat save/reload and cumulative-usage updates across editions; neither
is a provider message field. New chats omit both. Switching tabs refreshes effort and metrics,
including clearing token labels for an empty/unmeasured chat.

The core final-response event adds optional `tokens_per_second`: API-reported
`usage.completion_tokens` for that final response divided by monotonic wall time for its
successful HTTP request through complete body consumption. Do not divide accumulated turn
usage or time the whole tool loop. The rate includes latency, prompt processing, and reasoning;
it excludes preceding API calls, tool execution, human confirmation waits, and retry backoff.
No provider-specific generation-duration heuristic is used. Missing usage or invalid duration
means no rate (`—`); zero output tokens is a valid zero rate. The GUI saves the metric even
when final text is empty. Existing cumulative `chat.usage` remains separate.

### Right-Top Pane (Chat View)
- Markdown-rendered chat messages via `QTextBrowser`
- **User messages:** bold dark-blue `🧑 You` label, plain body text
- **Assistant messages:** bold dark-green `🤖 Assistant` label, markdown-converted body
- **Tool blocks:** collapsed by default (`▶ Tool: name [args…]`); click to expand and show args + result
- Syntax-highlighted code blocks via custom CSS
- Image rendering: pasted images and downloaded images display inline
- **Reasoning cards** (collapsible) above an assistant message that returned reasoning, including a reasoning-only message (a tool-call round writes no narration — the card is the whole of that message); **notice / error cards** for harness messages
- Follows new output by default and stays on the last line as it arrives. Scrolling back (wheel, keyboard, scrollbar) holds the reading position, and coming back to the bottom resumes following. Intent comes from real input events only — a re-render must never flip the mode — and the held position is a document position, not a pixel offset, so output growing below it (or an image finishing its load above it) does not drag the view. A scrollbar drag defers re-rendering until the thumb is released. Every render settles on the **laid-out** end of the document (`documentLayout()->documentSize()`, computed before returning), never on the scrollbar's own maximum: `setHtml()` resets the bar and reports a guessed range until Qt's lazy layout finishes, so settling on it painted the window at the wrong place and again a tick later — the streaming flash. `revealHits()` (a search jump) marks the search words in the hit messages, anchors the first and holds position until the next send — so every user/assistant `appendMessage` passes its `chat["messages"]` index as `source`

### Right-Bottom Pane (Chat Input)
- **📎 Attach button** — Opens file picker; accepts text files and images
- **Image paste from clipboard** — Pasted images are imported as durable attachments (see "Chat and attachment storage") and sent as image content parts
- **File chips** — Selected files shown as removable badges above the input
- **Text input** — Multi-line QPlainTextEdit; Enter to send, Shift+Enter for newline
- **Redact button** — Deletes the last raw message from the active chat (`messagesRedactLast`), repeatable all the way to an empty chat. Refused while a turn is in flight. A context-pruning "undo" for when the model goes down a wrong path; wrecks prompt caching for that chat.
- **⏹ Stop button** — Cancels the running LLM conversation; visible only during generation

---

## ChatView Rendering

`ChatView` (`QTextBrowser`) renders messages as HTML with inline CSS.

| Message type | Appearance |
|---|---|
| User | Bold dark-blue `🧑 You` label, plain HTML-escaped body |
| Assistant | Bold dark-green `🤖 Assistant` label, markdown-converted body |
| Tool block (collapsed) | `▶ Tool: name [args…]` — clickable toggle |
| Tool block (expanded) | `▼ Tool: name` + **Arguments:** `<pre>` + **Result:** `<pre>` |

### Markdown Pipeline (`markdownToHtml`)

1. HTML-escape entire input (`toHtmlEscaped()`)
2. Fenced code blocks → `<pre><code>`
3. Markdown tables → `<table>`
4. Inline code → `<code>`
5. Bold / italic → `<b>` / `<i>`
6. Qt table fix → `<table cellspacing="0">` (Qt doesn't support `border-collapse: collapse`)
7. Paragraphize — `\n\n` → `<p>`, single `\n` → `<br>`, block elements left intact

### Tool Block Toggling

Tool calls are stored as unified `tool_block` messages (request + result combined). A `QSet<QString>` tracks which blocks are expanded. Clicking the `▶/▼` toggle link triggers `anchorClicked` which flips the set and rebuilds the full HTML.

### Image Rendering

`QTextBrowser::loadResource` is overridden to fetch and cache HTTP images referenced in markdown. Pasted clipboard images are saved to temp files and referenced as local `file://` URLs.

---

## CLI Interface

The CLI binary (`pengy-cli`) provides an interactive REPL and single-shot mode. It uses the core modules directly — no threading.

### Entry Points

```bash
# Interactive REPL
pengy-cli

# Single-shot
pengy-cli "What is the capital of France?"

# Single-shot without saving
pengy-cli --no-save "quick question"
```

Flags (shared with the Python and Rust CLIs): `--no-save`, `-n/--new`, `-c/--continue`, `-i/--interactive`, `--model NAME`, `--system MSG`, `--output pretty|raw|json|silent`, `--config-dir PATH`, `-v/--version`. `--model` and `--system` are in-memory overrides — they never modify `settings.json`.

### Invocation: where the prompt comes from

*Conformance: required. The Python edition is the reference; its
`tests/test_cli_invocation.py` drives this table end to end, and the pure
decision in `cli/invocation.h` (`planInvocation`) is what
`test_cli_invocation.cpp` checks row by row.*

A prompt is read from argv, or from stdin when stdin is a pipe or a redirected
file. Nothing is inferred from the *absence* of a prompt alone: a non-terminal
stdin with nothing on it is an error, never a REPL nobody can see or answer.

| stdin | prompt source | behaviour |
|:--|:--|:--|
| pipe or redirect, with content | stdin, as **one turn** | single-shot, **ephemeral** (fresh in-memory chat, nothing written) |
| pipe or redirect, empty | — | **exit 2**, `error: no prompt given on argv or stdin` |
| `/dev/null`, a closed descriptor, no stdin | — | **exit 2** — the cron/systemd case |
| a terminal, no prompt | — | REPL, resuming the newest chat |
| argv (`pengy-cli "q"`, `… -- "q"`) | argv | single-shot; history kept unless `--no-save` |
| `-i` / `--interactive` | argv prompt runs as the session's first line | REPL (the escape hatch for scripted `/command` sessions) |

Two rules carry the table, and both are easy to get wrong in a fix:

1. **Ephemeral keys on the prompt's *source*, not on "stdin is not a TTY".** A
   cron entry, a systemd unit and `< /dev/null` all run without a terminal, and a
   caller that passes its prompt as argv must keep recording history there. A
   prompt that arrived on stdin, and only that, makes the run ephemeral.
2. **An explicit state flag beats the piped default.** `printf … | pengy-cli -c`
   resumes and saves, and `-n` persists, because the caller asked.

The whole pipe is one turn. The REPL reads a line at a time, so a three-line
prompt used to become three API calls, each re-sending everything before it.

### Chat state: `--no-save`, `--new`, `--continue`

State is explicit in both directions. `--no-save` used to govern only the *write*
side, so a script could avoid persisting a chat and still inherit a 400k-token
conversation it never asked for; it now means "load nothing and save nothing",
including the empty record `chatCreate()` used to leave behind.

| invocation | loads | saves |
|:--|:--|:--|
| `pengy-cli` (terminal, no flags) | newest chat | yes |
| `pengy-cli --new` | nothing | yes |
| `pengy-cli --no-save` | **nothing** | **no** |
| `pengy-cli --continue` | newest chat | yes |
| `pengy-cli -c --no-save` | newest chat | no (read the last session, dirty nothing) |
| `printf … \| pengy-cli` | nothing (piped default) | **no** (piped default) |
| `printf … \| pengy-cli -c` | newest chat | yes (explicit beats the default) |

In an ephemeral session nothing at all reaches the store — not the turn, not the
mid-turn progress saves, not a `/rename`, `/redact`, `/compact` or `/new`. The
chat lives in memory and is gone when the process exits.

### Interactive Mode

On startup:
1. Loads the most recent per-chat record from `chats/` (or creates a new one if none exist)
2. Shows a welcome banner with model name and tool confirmation status
3. Enters the REPL loop: prompt → send → LlmClient::run() → loop

The `PengyCliApp` class drives `LlmClient::run()` on the main thread. Tool confirmation blocks on `QTextStream` input with a 3-choice menu: Execute / Yes to all this turn / Decline.

### Single-Shot Mode

1. Creates a throw-away chat (persisted unless `--no-save` is passed, or unless the prompt came from stdin)
2. Sends the prompt, drives the conversation to completion, and exits
3. Useful for scripting: `pengy-cli "summarize this file" && pengy-cli "translate to French"`
4. Resumes a conversation only with `--continue` — a single-shot run never inherits one just because a session exists

### Slash Commands

| Command | Description |
|---------|-------------|
| `/help` | Show the command reference table |
| `/new` | Start a new chat session |
| `/show [n]` | Show the full conversation (optional: last n messages) |
| `/tail [n]` | Show the last n messages (default 5) |
| `/rename <title>` | Rename the current chat (marks the title `"user"`) |
| `/title` | Generate a title with the configured model (marks it `"model"`) |
| `/clear` | Clear the terminal screen |
| `/export [path]` | Export the current chat as Markdown |
| `/yolo [all\|safe\|none]` | Set tool confirmation: all (YOLO), safe (read-only), none — cycles if no arg |
| `/config` | Show current configuration (base URL, model, timeout, etc.) |
| `/model <name>` | Switch models (e.g. `/model llama3.2`) |
| `/models` | Fetch available models from the endpoint's `GET /v1/models` |
| `/baseurl <url>` | Change the API base URL |
| `/apikey <key>` | Set the API key |
| `/timeout <sec>` | Set tool execution timeout |
| `/agent <string>` | Set the user agent string |
| `/context-keep <n>` | Set context elision keep-turns (0 = keep all) |
| `/system [message]` | Show or set the system message template |
| `/list` | List recent chats with index, title, message count, and creation date |
| `/load <index> [msg#]` | Load a chat by its `/list` index; with `msg#` (as `/search` and `/show` number messages), print that message with the last search's words marked instead of the last 3 |
| `/search <words>` | Search titles and user/assistant messages (Pengy's spec, "Chat Search"); results numbered with their `/list` index, snippets with `#msg` |
| `/delete <index>` | Delete a chat by its `/list` index |
| `/compact` | Elide old tool results to free context window space |
| `/auto-compact [off\|auto\|<tokens>] [percent]` | Show/set proactive compaction for the selected model |
| `/llm-timeout <sec>` / `/download-max <mb>` | Set LLM request timeout / default download cap |
| `/redact [n]` | Delete the last n messages (default 1) — repeatable up to the top |
| `/tasks` | List saved prompt-template Tasks |
| `/task <n>` | Run a Task by its `/tasks` index, prompting for any `%placeholders%` |
| `/attach` | Attachment help (use `@path` inline in your prompt) |
| `/attachments` | Show durable attachment-storage usage (read-only) |
| `/about` | Show edition, version and links |
| `/quit`, `/exit`, `/q` | Exit the CLI |

### File Attachments

The `@path/to/file` syntax anywhere in a message reads the file's contents and injects it as a fenced code block before the user's prompt.

---

## Web Interface

The Web binary (`pengy-web [port]`) runs a `QTcpServer` HTTP server (default port 5000) with a Bootstrap 5 UI. Intended for single-user personal use; SSL and authentication are expected to be handled by a reverse proxy (nginx).

### Entry Points

```bash
pengy-web                            # localhost:5000
pengy-web --port 8080                # custom port (a bare `8080` is still accepted)
pengy-web --port 8080 --host 0.0.0.0 # expose beyond localhost (no auth — trusted networks only)
pengy-web --trusted-host pengy.example.com   # public hostname when reverse-proxying
pengy-web --config-dir PATH          # custom config directory
pengy-web -h                         # help
```

The server prints its URL on startup; it does not auto-open a browser.

### Layout

```
┌──navbar: 🐧 PengyCPP  [model] [Confirm badge]  [⚙]──────────┐
│                                                               │
│  ┌─sidebar (260px)─┐  ┌─chat area──────────────────────┐    │
│  │  [+ New Chat]   │  │  message history (scrollable)  │    │
│  │  [🔍 Search   ] │  │                                │    │
│  │  💬 Chat 1 [×] │  │  User bubble (right-aligned)   │    │
│  │  💬 Chat 2 [×] │  │  🔧 tool card (collapsed)       │    │
│  │  💬 Chat 3 [×] │  │  Assistant bubble (markdown)   │    │
│  └─────────────────┘  │                                │    │
│   (offcanvas on mob.) │  ┌──input + [Send]────────────┐│    │
│                        │  └────────────────────────────┘│    │
│                        └────────────────────────────────┘    │
└───────────────────────────────────────────────────────────────┘
```

- **Sidebar** — Fixed column on md+ screens; offcanvas drawer on mobile. "New Chat", then the search box (Ctrl+K; `templates/chat-search.js`, shared with the other editions), then every chat with a delete button. Each row's chat bubble is the Edit Chat button (a pencil on hover): rename, Generate (`POST /chat/:id/title/generate`, which only suggests), Export.
- **Chat area** — The server inlines the chat's messages (`{{MESSAGES_JSON}}`) and the page renders them in JavaScript (`renderInitMessages`, giving user/assistant messages `id="msg-<index>"`); SSE appends new content live during generation. `renderMd()` sets code aside before the other markdown rules and keeps only safe link schemes (`http`, `https`, `mailto`, `file`, scheme-less).
- **Search jumps** — results link to `/chat/:id#hits=<i>,<j>&terms=<JSON>`; `templates/search-hits.js` marks the words in those messages and scrolls to the first instead of the bottom.
- **Theme** — every page's `<html>` carries `{{BS_THEME}}`/`{{THEME_MODE}}` from the shared `theme_mode` and its head `{{THEME_HEAD}}` (`templates/theme-head.html`, shared with PengyR: resolves `system` before the stylesheets, defines the `--pengy-*` colour tokens). Settings has a Theme select.
- **Input** — Auto-expanding textarea; Enter to send, Shift+Enter for newline; 📎 attach button (files sent base64, injected as fenced blocks); `/` commands handled via `POST /chat/:id/command`.
- **Navbar** — Shows current model, tool confirmation mode badge and token count; Tasks, Export (⬇) and Redact buttons; double-click the brand to Edit Chat; gear icon links to settings.

### Routes

| Method | Path | Description |
|--------|------|-------------|
| GET | `/` | Redirect to most recent chat (or create new) |
| POST | `/chat/new` | Create a new chat session |
| GET | `/chat/:id` | Render chat page (server-side history) |
| POST | `/chat/:id/send` | Append user message, start WebChatWorker |
| GET | `/chat/:id/stream` | SSE endpoint — streams events until final response |
| POST | `/chat/:id/confirm` | Unblock tool confirmation (confirmed/declined/yolo) |
| POST | `/chat/:id/sudo` | Provide sudo password to blocked worker |
| POST | `/chat/:id/delete` | Delete chat and redirect to index |
| GET | `/chat/:id/export` | Download the chat as a Markdown file |
| GET | `/chat/:id/export/:format` | Export bundle (with attachments) |
| POST | `/chat/:id/rename` | Rename a chat (marks the title `"user"`) |
| POST | `/chat/:id/title/generate` | Suggest a model-generated title (Edit Chat; worker thread via `sendJsonAsync`); saves nothing |
| POST | `/chat/:id/answer` | Answer an `ask_user_question` card |
| POST | `/chat/:id/redact` | Delete the last N raw messages (default 1); 409 while a turn is in flight |
| POST | `/chat/:id/command` | Web slash commands (`/new /yolo /model /rename /title /export /help`) typed in the chat input |
| GET | `/search?q=<words>` | Chat search: `{results: [...], truncated}` (worker thread via `sendJsonAsync`) |
| GET | `/tasks` | List saved prompt-template Tasks with their placeholders |
| POST | `/tasks/render` | Render a Task's template with the given placeholder values |
| GET | `/models` | Fetch available models from the endpoint (settings page Fetch button) |
| GET/POST | `/settings` | View/update all config fields |
| POST | `/chat/:id/stop` | Cancel running generation for a chat |
| GET | `/files?path=` | Serve a local file the model linked |
| GET | `/attachments/:digest/:derivative` | Serve a durable attachment's display derivative |
| GET | `/about` | About page |

### SSE Event Types

| Type | Payload | Browser action |
|------|---------|---------------|
| `assistant_tool_calls` | `message` | Render the narration written alongside tool calls (with its collapsible reasoning card when the message carries reasoning) |
| `delta` | `text` | Append to the live assistant bubble: settled markdown blocks re-render, the growing tail stays plain text |
| `reasoning_delta` | `text` | Append live thinking to the live reasoning card; hidden once answer text starts |
| `stream_reset` | `message` | Discard the live bubble (mid-reply drop before the one retry); show a notice |
| `tool_request` | `name`, `args`, `auto_approved` | Append tool card; if not auto-approved, show confirmation modal |
| `question_request` / `question_result` | questions / answers | `ask_user_question` card |
| `request_started` / `retrying` / `context_compacted` / `notice` | status fields / message | Status line during backoff; notice card |
| `tool_result` | `content`, `declined` | Update tool card body and badge |
| `final_response` | `html`, `usage`, `cumulative_usage` | Replace any live bubble with the assistant bubble (collapsible reasoning card when the message carries reasoning); `cumulative_usage` (running total across the chat, via `chatAddUsage()`) updates the navbar token badge |
| `sudo_request` | `host` (string, or null for local) | Show sudo password modal naming the host |
| `error` | `message` | Append error alert, re-enable input |
| `keepalive` | — | SSE comment (`: keepalive`); browser ignores |

### Tool Confirmation Flow (Web)

```
SSE sends tool_request (auto_approved=false)
       │
       ▼
Browser shows Bootstrap modal (tool name + args JSON)
       │
       ├── Execute              → POST /confirm {confirmed: true}
       ├── Yes to all this turn → POST /confirm {confirmed: true, yolo_turn: true}
       └── Decline              → POST /confirm {confirmed: false}
              │
              ▼
       WebChatWorker QWaitCondition wakes → LlmClient resumes
```

### WebChatWorker

`WebChatWorker` mirrors `ChatWorker`'s pattern. It runs `LlmClient::run()` on a `QThread` and emits events via Qt signals (`eventReady`, `sudoRequired`). It enriches `tool_request` events with `auto_approved` by replicating LlmClient's skip-confirm logic. Events are appended to `WebServer::m_eventQueue` (an append-only log per chat) **before** broadcast to any connected SSE sockets. Each SSE data event carries a monotonic `id:` so a reconnecting browser can resume from `Last-Event-ID` without losing or duplicating messages. Retain the event log independently of live clients: a fast turn may complete before the browser creates its first EventSource, and a fresh page for a completed chat replays only the terminal event because its persisted history already renders the earlier state.

The templates (`chat.html`, `settings.html`, `about.html`, plus the shared `theme-head.html`, `chat-search.js` and `search-hits.js`, inlined by `withSharedParts()` before any chat data is substituted) are embedded in the binary via `web/web_resources.qrc` — no external files needed at runtime.

---

## LLM Client

`LlmClient::run()` is a synchronous blocking call designed to be called from **any thread** (not just the main thread). It drives the full conversation loop:

1. POST messages to `/v1/chat/completions` via `syncPost()` — uses a stack-local `QNetworkAccessManager` + `QEventLoop` (safe on any thread)
2. Parse `choices[0]` — if `tool_calls` present, enter tool loop; otherwise emit `final_response`
3. For each tool call: check `tool_confirmation`, optionally block for user approval, call `Tools::execute()`
4. Append assistant + tool result messages and repeat from step 1

Events are reported via `std::function<void(const QJsonObject&)>` callbacks:

| Event type | Payload fields |
|---|---|
| `assistant_tool_calls` | `tool_calls` array |
| `tool_request` | `tool_name`, `tool_args`, `tool_call_id` |
| `tool_result` | `name`, `args`, `tool_call_id`, `content`, `declined` |
| `context_compacted` | `attempt`, `max_attempts`, `chars_removed` (provider-only overflow recovery) |
| `retrying` | `attempt`, `max_attempts`, `delay_secs`, `status_code`, `message`, `reason` (`"timeout"` 408/504/own deadline, `"server"` 500/502/503, `"unreachable"` dropped route, `"empty"` 200 with no choices; absent for 429/529) |
| `notice` | `message` (a harness notice: history not being saved, a prompt nobody is answering — shown, never an answer, run continues) |
| `error` | `kind` (`"credentials"` \| `"config"` \| `"truncated"` \| `"empty"` \| `"error"`), `message` (never persisted as a model reply) |
| `final_response` | `content`, `usage` (prompt/completion tokens) |

**Caller responsibilities:** Callers must accumulate message history from events:
- `assistant_tool_calls` → append the full assistant message object to history
- `tool_result` → append `{"role":"tool","tool_call_id":...,"content":...}`
- `final_response` → append `{"role":"assistant","content":...}`

---

## Message Flow

```
User types message → Enter
       │
       ▼
User message appended to chat view and message history
       │
       ▼
System message rendered (templates filled) and prepended
       │
       ▼
cleanDanglingToolCalls() removes orphaned tool_calls from history
       │
       ▼
elideOldToolResults() replaces old tool content with [tool output from earlier turn elided] (if context_keep_turns > 0)
       │
       ▼
LLM API call (streamed by default; stream: false = one full response)
       │
       ├── No tool calls → render final response → save chat
       │
       └── Tool call(s) → confirm/execute loop → final response → save chat
```

**Note:** The system message is **not** stored in `chat["messages"]` — it is prepended at request time so templates are always fresh.

---

## Tool Confirmation Flow

```
LLM responds with tool_calls
       │
       ├─ tool_confirmation = "all" ──► auto-approve → execute → loop
       │
       ├─ tool_confirmation = "safe" & tool is read-only ──► auto-approve → loop
       │
       └─ Otherwise
              │
              ▼
        Modal dialog (tool name + full JSON args)
              │
              ├── Execute              → execute → feed result → loop
              ├── Yes to All This Turn → execute + yolo for rest of turn → loop
              └── Decline              → "Tool execution was declined by user." → loop
```

`ChatWorker` blocks on `QWaitCondition::wait()` (zero CPU usage) while the dialog is shown. The main thread calls `sendConfirmation(confirmed, yoloTurn)` which sets the result fields and calls `m_confirmWait.wakeAll()`.

### Sudo Password Flow

When `run_bash` detects `sudo` in the command:

```
Tool execution reaches run_bash
       │
       ├─ No "sudo" in command ──► execute normally
       │
       └─ "sudo" detected
              │
              ├─ Password cached? ──► use cached password
              │
              └─ No cache
                     │
                     ▼
              Tools calls sudo_password_provider callback
                     │
                     ▼
              ChatWorker blocks on sudo QWaitCondition
                     │
                     ▼
              MainWindow::pollToolConfirmation() (100ms QTimer)
                     │
                     ▼
              QInputDialog::getText (password mode)
                     │
                     ├── OK with password → ChatWorker::sendSudoPassword()
                     └── Cancel → ChatWorker::cancelSudo()
```

The password is:
1. Cached per host (empty = local) for the duration of the LLM run; a failed sudo authentication evicts that host's entry
2. Supplied via `SUDO_ASKPASS` after rewriting every `sudo` → `sudo -A`
3. Cleared when the LLM run completes

`run_bash` writes the password to a 0600 file in a private 0700 temp dir and
points `SUDO_ASKPASS` at a 0700 script beside it that `cat`s the file. It is
deliberately *not* passed in an environment variable, which every child of the
command could print. The directory is removed when the command finishes, or by
the CLI's signal handling if the process is killed mid-command.

Askpass replaced an earlier approach that piped the password to the shell's
stdin and rewrote only the *first* `sudo` to `sudo -S`. That broke whenever
anything else in the command touched stdin — a pipeline (`echo x | sudo tee f`),
a redirect (`sudo cmd < /dev/null`), an earlier command that reads stdin, or a
second `sudo` after the single piped password had been consumed. The command's
stdin is now `/dev/null` in all cases.

**Windows tool surface (`run_powershell`):** Ported from Python Pengy (see its spec for the full rationale). `toolDefinitions()` is `platformTools(baseToolDefinitions(), isWindowsHost(), …)`: POSIX gets the base list unchanged; Windows gets `run_powershell` inserted before a remote-only `run_bash` (`host` required, and a local call is rejected by `windowsLocalRunBashError`); no other description names a shell, so nothing else changes. PowerShell is resolved once (`powershellPath()`): `pwsh` on PATH, else `powershell`, else `%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe`; never `cmd.exe`. The description states the version (5.1 gets a list of syntax differences) and the elevation state (`IsUserAnAdmin` from shell32); there is no Windows elevation flow. The script is written to a `pengy-XXXXXX.ps1` `QTemporaryFile` (closed before the run, since .NET's `ReadAllText` can't share a file with an open write handle) and run as `<ps> -NoLogo -NoProfile -NonInteractive -Command <kPowershellPrelude>`; the prelude (byte-identical with the other editions, no double quotes) reads the file as UTF-8, compiles it with `[ScriptBlock]::Create`, turns off progress output and pwsh's ANSI rendering, sets UTF-8 output, exits 1 on a parse error, and otherwise exits with `$LASTEXITCODE` (1 if the script throws). From a GUI parent `QProcess` already creates console children with `CREATE_NO_WINDOW`, so no console flashes. `runPowershellLive` in `tests.cpp` drives the real prelude when `pwsh` is on PATH (it runs on Linux too).

**Remote sudo (`run_bash` `host`):** Ported from Python Pengy (see its spec, "Remote sudo", for the full rationale). With `host` set, the command runs over `ssh -T -o BatchMode=yes -o ConnectTimeout=15 -o ServerAliveInterval=15 -- <host> sh -s`, and the remote wrapper script (`REMOTE_WRAPPER` / `kRemoteWrapper`, byte-identical across editions — a test pins its SHA-256) is written to ssh's stdin with the password, command and cwd substituted as POSIX single-quoted literals in a single pass. Nothing sensitive is on any argv; the wrapper recreates the askpass helper on the remote side and removes it on exit. Pengy never infers a host from `ssh …` text; hosts must match `[A-Za-z0-9._@:%-]+` without a leading `-`. The elevation rules and `sudo -A` rewrite are unchanged. The sudo provider receives the host (a `QString`, empty = local; `ChatWorker::sudoHost()` / `WebChatWorker::sudoRequired(host)`) so every frontend's prompt names the machine; passwords are cached per host and a failed sudo authentication (classic sudo or sudo-rs wording, local or remote) evicts that host's entry. Stop: ssh runs in its own session (setsid) registered with the `ToolContext`, with output redirected to temp files, and `run_bash` waits on the ssh process rather than on output EOF. The script is written to the `QProcess` stdin pipe (flushed by the `waitFor*` calls, so a large command cannot deadlock) and the write channel is closed only after ssh exits, which is what closes the remote channel and fires the wrapper's watcher. Exit 255 with ssh's own error text gets a key-auth/known_hosts hint appended.

### Process-Group Kill

On timeout, cancel or a CLI signal, `terminateProcessGroup()` calls `kill(2)` directly — `::kill(-pgid, SIGKILL)`, never for a pgid ≤ 0 — killing the tool's entire process group before `QProcess::kill()`; on Windows it runs `taskkill /PID <pid> /T /F` (absolute System32 path) to kill the process tree. Never spawn a `kill -9 -<pgid>` command instead: procps-ng 4.0.x's `kill` misreads that argument and signals `-(its first digit)`, which for a group starting with 1 is `kill(-1, SIGKILL)` — every process the user owns (PengyR shipped that bug until 1.15.0). This prevents orphaned child processes from surviving after a timeout.

---

## Settings Dialog (Desktop)

Five tabs (same layout in all three editions):

| Tab | Fields |
|-----|--------|
| **UI** | UI Scale (75–200%, takes effect on relaunch); Theme mode (System / Light / Dark); Accent color; **Bulk Rename Chats** (warning with a "rename all again" checkbox, then a progress dialog; resumable via `title_source`) |
| **LLM** | Base URL; API Key (masked, stored in settings.json); Model (editable combo, **Fetch** calls `GET /v1/models`); System Message; Reasoning effort; Preserve reasoning; LLM timeout; Proactive compaction (mode and window for the selected model, threshold for all) |
| **Tools** | Tool Confirmation (YOLO / Safe / None); Keep tool results; Tool timeout (-1 = none); Max tool output; Max download; User Agent |
| **Extras** | Skills folder, Install Skills, Add to System Message, Open Folder, Browse BotSkills — local operations only |
| **About** | Edition, version, links, license |

---

## Data Storage

Shared with Python Pengy and PengyR at `~/.config/pengy/`.

### Settings File: `~/.config/pengy/settings.json`

```json
{
  "base_url": "http://127.0.0.1:11434/v1",
  "api_key": "",
  "model": "",
  "system_message": "You are a helpful assistant named Pengy. The current date is {date} and the user is {username} on host {hostname} which is {osinfo}.",
  "tool_confirmation": "none",
  "reasoning_effort": "",
  "preserve_reasoning": false,
  "context_keep_turns": 0,
  "attachment_context_keep_turns": 4,
  "ui_scale": 100,
  "theme_mode": "system",
  "theme_accent": "default",
  "user_agent": "PengyAgent/1.0",
  "llm_timeout": 300,
  "tool_timeout": 300,
  "tool_output_max_chars": 250000,
  "download_max_mb": 100,
  "image_max_dimension": 4096,
  "image_max_mb": 4.5,
  "image_quality": 85
}
```

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `base_url` | string | `http://127.0.0.1:11434/v1` | OpenAI-compatible API endpoint — a local Ollama server by default |
| `api_key` | string | (empty) | API key; a local server needs none |
| `model` | string | (empty) | Model name. No default on purpose: a local server ships no model, so an unset model makes Pengy print "pick a model" instructions (`/models`, `/model <name>`) instead of sending `model: ""` |
| `system_message` | string | (see above) | Template; `{date}`, `{username}`, `{hostname}`, `{osinfo}` filled at send time |
| `tool_confirmation` | string | `"none"` | `"all"` (YOLO), `"safe"` (read-only auto), `"none"` (prompt all) |
| `reasoning_effort` | string | `""` | Passed as `reasoning_effort` on API calls when set (`none`…`max`; `""` = provider default) |
| `preserve_reasoning` | bool | `false` | Keep reasoning fields on assistant messages sent back to the API |
| `stream` | bool | `true` | Stream replies as they arrive (GUI, CLI, Web). `false` restores the classic all-at-once render; the persisted message is identical either way |
| `context_keep_turns` | int | `0` | Recent turns whose tool results are kept; older ones elided. 0 = keep all |
| `attachment_context_keep_turns` | int | `4` | Recent turns whose durable image attachments are resolved into provider requests; `0` sends no historical attachments |
| `ui_scale` | int | `100` | Sets `QT_SCALE_FACTOR` on next launch (75/100/110/125/135/150/175/200); CLI ignores it |
| `theme_mode` | string | `"system"` | Theme for the desktop app and the web UI: `"system"`, `"light"`, or `"dark"` |
| `theme_accent` | string | `"default"` | Desktop accent color (`default`/`blue`/`teal`/`green`/`orange`/`red`/`pink`/`purple`) |
| `user_agent` | string | `PengyAgent/1.0` | User-Agent header for HTTP requests |
| `llm_timeout` | int | `300` | HTTP timeout in seconds for each LLM API request: total wall clock per attempt for a batch request, the longest silence between chunks for a streamed one (Qt `setTransferTimeout` inactivity) |
| `tool_timeout` | int | `300` | Timeout in seconds for tool execution (-1 = no timeout) |
| `tool_output_max_chars` | int | `250000` | Tool output longer than this is snipped head+tail. 0 = no limit |
| `download_max_mb` | int | `100` | Default maximum download size for `download_file` in MB. Per-call `max_size_mb` overrides it; `0` = no limit |
| `image_max_dimension` | int | `4096` | Attached images are downscaled so neither side exceeds this (px) |
| `image_max_mb` | float | `4.5` | Attached images are re-encoded until under this size (MB) |
| `image_quality` | int | `85` | JPEG quality (0–100) used when re-encoding attached images |

Also persisted, with the same names and meanings as in `Pengy/spec.md` ("Settings File"): `auto_context_recovery`, `recovery_keep_turns`, `output_token_limit`, `output_token_parameter`, `context_window`, `context_windows`, `context_window_modes`, `context_window_auto`, `compact_at_percent`, `empty_reply_thinking_off`, `empty_reply_thinking_off_models`, `skills_dir`.

### System Message Templating

`configRenderSystemMessage()` is called at send time (not at save time), so `{date}` always reflects today. Variables:

| Placeholder | Source |
|------------|--------|
| `{date}` | `QDate::currentDate().toString("MMMM dd, yyyy")` |
| `{username}` | `qgetenv("USER")` |
| `{hostname}` | `QSysInfo::machineHostName()` |
| `{osinfo}` | `QSysInfo::prettyProductName()` |

### Chat and attachment storage

**Conformance: required.** The current shared layout is defined in the canonical Python spec's
**Data Storage** section and is not the old single `chats.json` layout: authoritative chats live
one-per-file at `~/.config/pengy/chats/<uuid>.json`; `chats/index.json` is a rebuildable summary
cache. Legacy `~/.config/pengy/chats.json` is imported as a compatibility seed only, and deletion
must also remove its old entry so it cannot resurrect. Chat messages retain `user`, `assistant`
(including `tool_calls`), and `tool` roles; optional `chat.usage` is cumulative token usage.
Optional `chat.reasoning_effort` and `chat.last_response_tokens_per_second` follow the per-chat
control contract above and are preserved by chat storage and usage accumulation. Optional `chat.model` (per-tab
override) and `chat.title_source` (`"model"`, `"user"`, or absent — see Pengy's spec) round-trip
the same way; index entries always carry `title_source` (null = absent).

Image attachments are durable content-addressed references in `message.attachments`, with source
objects and display/thumbnail derivatives under `~/.config/pengy/attachments/`. Never persist
base64 image payloads in chat JSON. Preserve unknown reference fields, validate `sha256:<digest>`
paths before loading/serving, and resolve only bounded recent image turns into provider content
parts. See the canonical attachment schema and path contract in `Pengy/spec.md`.

---

## Tools

All 16 tools implemented in `tools.cpp` using Qt APIs:

| Tool | Read-only | Implementation |
|------|:---:|---|
| `read_file` | ✅ | `QFile` |
| `read_image` | ✅ | Reads and downscales an image (PNG/JPEG/GIF/WebP/BMP/TIFF) for the model to see directly; added to the conversation, not returned as tool text |
| `read_multiple_files` | ✅ | `QFile` × N (20 file max; per-file budget follows `tool_output_max_chars`, with a 5× total batch budget) |
| `write_file` | ❌ | `QFile` + `QDir::mkpath` |
| `replace_in_file` | ❌ | Read→exact-match→replace→write (single-match enforcement) |
| `apply_changes` | ❌ | Transactional multi-file exact-text edits; validated in memory, all-or-nothing |
| `run_bash` | ❌ | `QProcess` with optional `cwd` and optional `host` (runs over ssh); sudo via `SUDO_ASKPASS` with passwords cached per host; process-group kill on timeout. On Windows remote-only: `host` is required |
| `run_powershell` | ❌ | Windows only. Run a PowerShell script locally (optional `cwd`); see "Windows tool surface" |
| `run_python` | ❌ | Write to temp + `QProcess python3`, with optional `cwd` |
| `web_search` | ✅ | DuckDuckGo HTML scrape via `QNetworkAccessManager` + `QRegularExpression` |
| `download_file` | ❌ | Streaming `QNetworkAccessManager` download to configurable directory with size/stall limits |
| `fetch_url` | ✅ | `QNetworkAccessManager` + HTML tag-strip; global output limit with optional `max_chars` |
| `directory_tree` | ✅ | `QDirIterator` with Unicode box-drawing (500 entry cap) |
| `search_content` | ✅ | `QDirIterator` + literal matching by default (regex opt-in), with context lines and region grouping |
| `glob` | ✅ | `QDirIterator` with name-filter; pattern matching via `QRegularExpression`; skips `.git`, `node_modules`, `venv`, `build`, etc. |
| `todowrite` | ✅ | Validates task list (pending/in_progress/completed), enforces single-active-task rule, echoes back formatted list |
| `ask_user_question` | — | Harness-handled tool; returns fixed message if it ever reaches `execute_tool` directly |

`Tools::isReadOnly(name)` is used by the tool confirmation logic to auto-approve in `"safe"` mode. Read-only: `read_file`, `read_image`, `read_multiple_files`, `directory_tree`, `search_content`, `web_search`, `fetch_url`, `glob`, `todowrite`. Mutating: everything else.

**Binary output guard:** `snipMiddle()` — the shared truncation point for `run_bash`, `run_python`, `directory_tree`, `search_content`, and `glob` — runs a `looksBinary()` heuristic first (a NUL byte anywhere in the first 4KB, or a non-printable/control-character ratio over ~25%) and blocks the output outright with a short diagnostic instead of loading a binary blob into context. `readAndRemove()`'s `QString::fromUtf8()` already decodes leniently (U+FFFD for invalid sequences), so this guard exists for the case that never raised in the first place: bytes that happen to form valid text (a UTF-16 file decoded as UTF-8, a core dump) but aren't meaningful for the model to read.

**Argument validation, safe writes, line endings, search coverage:** shared with the other editions and specified in `Pengy/spec.md` ("Tools"). `ask_user_question` is checked against its schema by `Tools::validateQuestionArguments` before the user is asked; a CLI with no TTY answers it with `LlmClient::kNoUserAnswer` (see `Pengy/spec.md`, `ask_user_question`). `Tools::normalizeArguments()` (called first in `Tools::execute`) coerces unambiguous slips and rejects unknown/misplaced/missing keys before any handler runs; `LlmClient` keeps malformed tool-call JSON as `{"_raw_arguments": …}` (`Tools::parseRawArguments`) so the model is told instead of the tool running with `{}`. `StagedWrite` backs `write_file`/`replace_in_file`/`apply_changes` (temp file + rename, mode/owner kept, symlinks followed, read-only targets refused); `apply_changes` stages every file before renaming any and returns a difflib-format unified diff (`unifiedDiff`). `matchNewlines` keeps CRLF files CRLF. `download_file` streams to a temp file renamed into place only on success. `search_content` sniffs content (NUL in the first 8 KB, >10 MB) instead of an extension allowlist, searches hidden directories but prunes the noise list (never the root), and matches `file_glob` against the relative path when it contains `/`. `glob` matches the whole relative path (`globToRegex`). Regression tests: the `hardening*` cases in `tests.cpp`.

---

## App Identity

- **Application name:** "Pengy" (set via `QApplication::setApplicationName("Pengy")`)
- **Icon:** `pengy.png` (256×256) — loaded at startup via `QApplication::setWindowIcon`
- The desktop app shows in taskbar, alt-tab, and window decorations on X11/XWayland. On native Wayland, the provided `pengy.desktop` file may be needed for taskbar icon.
- The CLI uses no icon but displays the penguin emoji (🐧) in its welcome banner.
- The Web UI title bar shows "🐧 PengyCPP".

---

## Build & Packaging

### Linux

```bash
sudo apt install build-essential cmake qt6-base-dev libgl-dev
./build_linux.sh
# → build/pengy  (~8 MB, Qt6 linked dynamically)
# → build/pengy-cli
# → build/pengy-web
```

### Linux AppImage (GUI only)

```bash
# Download linuxdeploy tools (one time):
wget -P appimage/tools https://github.com/linuxdeploy/linuxdeploy/releases/download/continuous/linuxdeploy-x86_64.AppImage
wget -P appimage/tools https://github.com/linuxdeploy/linuxdeploy-plugin-qt/releases/download/continuous/linuxdeploy-plugin-qt-x86_64.AppImage
chmod +x appimage/tools/*.AppImage

cd appimage && ./build.sh
# → Pengy-x86_64.AppImage
```

### Linux .deb

```bash
./build_deb.sh
# → pengy_<version>_amd64.deb
sudo dpkg -i pengy_<version>_amd64.deb
```

### macOS

```bash
brew install qt@6 cmake
./build_macos.sh [arm64|x86_64]
# → Pengy.app  (macdeployqt bundles Qt frameworks)
# → Pengy-macOS-<arch>.dmg
```

### Windows

```
REM From a VS 2022 Developer Command Prompt:
build_windows.bat
REM → Pengy-Windows\pengy.exe  (windeployqt bundles Qt DLLs)
REM → Pengy-Windows.zip
```

---

## Design Decisions

**Pure C++17 + Qt6 — no Rust, no Python, no FFI:** Eliminates all external toolchain dependencies. All logic (config, chat manager, tools, LLM client) lives in one CMake project, debuggable with standard C++ tools. Three binaries share source files directly (no library boundary).

**Blocking HTTP via local QEventLoop:** `QNetworkAccessManager` is inherently async, but creating a stack-local `QEventLoop` and connecting `QNetworkReply::finished` makes it synchronous from the caller's perspective. This works correctly on any thread without a persistent event loop.

**QWaitCondition for tool confirmation:** The worker thread calls `m_confirmWait.wait(&m_mutex)` and suspends with zero CPU usage. The main thread shows the dialog, collects user input, sets result fields, and calls `m_confirmWait.wakeAll()`. No polling, no spin loop. This is an improvement over PengyR's 5ms spin approach.

**Schema compatibility:** Chat messages use the same JSON format as Python Pengy, so chats created in any version load in any other.

**Streaming by default, batch as fallback (v1.18.0):** `LlmParams.stream` (from the `stream` setting,
default `true`) sends `stream: true` + `stream_options: {include_usage: true}` (a 400 on
`stream_options` is retried once without it) and `syncPostStream` reads the SSE body into the
ordinary completion JSON — content, reasoning fields, tool-call fragments keyed by index,
finish_reason, usage — so every downstream check, the tool loop, retries and persistence run the
batch code path unchanged. Deltas are view events only (`delta` / `reasoning_delta` /
`stream_reset`, coalesced 64 chars / 0.05 s; a post-delta drop emits one `stream_reset` and
retries once, then a second drop reports the `stream_interrupted` error with nothing partial
saved; a pre-delta drop is an ordinary transport failure on the timeout/unreachable ladder, no
reset). `llm_timeout` follows the Python spec's rule per transport: total wall clock per
attempt for batch, the longest silence between chunks when streaming (`setTransferTimeout` — a
stream has no one-shot total deadline). `streammarkdown.cpp` holds the shared
settled-block rule (`streamMarkdownPrefix`). Same contract as the Python and Rust editions.
`stream: false` restores batch requests exactly.

**Sudo via `SUDO_ASKPASS` with QWaitCondition:** Same approach as Python Pengy — detect `sudo` in bash commands, prompt for password via `QInputDialog`, then rewrite every `sudo` to `sudo -A` and point `SUDO_ASKPASS` at a 0700 script in a private temp directory that `cat`s a 0600 password file beside it — never an environment variable, which every child of the command could print (see Sudo Password Flow above for why this replaced `sudo -S` on stdin). Password cached per LLM run. The main thread polls with a 100ms `QTimer` and shows the password dialog.

**Process-group kill:** On timeout or cancel, the tool's whole process group is killed with `kill(2)` before `QProcess::kill()`, preventing orphaned child processes (see "Process-Group Kill").

**Context elision and overflow recovery:** `elideOldToolResults()` runs after `cleanDanglingToolCalls()` while constructing a new turn, controlled by `context_keep_turns` (0 = keep all). During a turn, `context_recovery.cpp` recovers from a provider context-limit error by summarising older turns into a checkpoint in the provider-request copy (never rerunning tools or mutating displayed/persisted messages), and `context_pressure.cpp` / `context_windows.cpp` compact proactively once a request reaches `compact_at_percent` of the selected model's window. CLI, GUI, and web show `context_compacted` progress. `Pengy/spec.md` owns the policy.

**QTcpServer for Web UI:** Instead of pulling in an HTTP library, the web UI uses Qt's built-in `QTcpServer` with manual HTTP parsing and SSE handling. This keeps dependencies at zero beyond Qt6. HTML templates are embedded in the binary via Qt Resources.

**Chat export to Markdown:** The Edit Chat dialog (the sidebar pencil) exports any chat to a `.md` file via `QFileDialog::getSaveFileName`, pre-filled with the chat title, next to rename and Generate. All three Pengy editions share this feature; the dialog code is shared verbatim with PengyR.

**Single CMake project:** All three binaries (`pengy`, `pengy-cli`, `pengy-web`) and tests (`pengy_tests`) are built from one `CMakeLists.txt`. Source files are shared directly — no library, no FFI, no subprojects. CLI and Web link `Qt6::Core`, `Qt6::Gui` (QImage for `read_image`) and `Qt6::Network` — the CLI also links readline on Linux/macOS; the GUI adds `Qt6::Widgets` and `Qt6::Svg`.

---

## Feature Parity

| Feature | Pengy (Python) | PengyR (Rust) | PengyCPP |
|---------|:---:|:---:|:---:|
| OpenAI-compatible LLM API | ✅ | ✅ | ✅ |
| 16 tools (bash, python, files, web, etc.) | ✅ | ✅ | ✅ |
| Three-pane Qt6 desktop GUI | ✅ | ✅ | ✅ |
| Markdown rendering + syntax highlighting | ✅ | ✅ | ✅ |
| Collapsible tool call blocks | ✅ | ✅ | ✅ |
| Chat history sidebar (CRUD) | ✅ | ✅ | ✅ |
| Chat export to Markdown (Edit Chat dialog) | ✅ | ✅ | ✅ |
| Edit Chat + Bulk Rename (`title_source`) | ✅ | ✅ | ✅ |
| Chat search + jump to message | ✅ | ✅ | ✅ |
| Web dark mode (`theme_mode`) | ✅ | ✅ | ✅ |
| Settings dialog + Fetch Models | ✅ | ✅ | ✅ |
| Tool confirmation (YOLO / Safe / None) | ✅ | ✅ | ✅ |
| Sudo password support | ✅ | ✅ | ✅ |
| Process-group kill on timeout / stop | ✅ | ✅ | ✅ |
| File attachments (GUI) | ✅ | ✅ | ✅ |
| Image paste from clipboard | ✅ | ✅ | ✅ |
| Image download rendering | ✅ | ✅ | ✅ |
| CLI (interactive REPL + single-shot) | ✅ | ✅ | ✅ |
| Web UI (SSE streaming) | ✅ | ✅ | ✅ |
| Web slash commands (`/command` route) | ✅ | ✅ | ✅ |
| Web file attachments | ✅ | ✅ | ✅ |
| Web chat export + rename | ✅ | ✅ | ✅ |
| Web Fetch Models (`/models` route) | ✅ | ✅ | ✅ |
| Tasks (prompt templates, all three frontends) | ✅ | ✅ | ✅ |
| Theme system (mode + accent) | ✅ | ✅ | ✅ |
| Reasoning effort / preservation | ✅ | ✅ | ✅ |
| Context elision | ✅ | ✅ | ✅ |
| Skills system | ✅ | ✅ | ✅ |
| Binary output guard | ✅ | ✅ | ✅ |
| Redact last message (all three frontends) | ✅ | ✅ | ✅ |
| Cumulative token usage (all three frontends) | ✅ | ✅ | ✅ |

---

## Dependencies

| Dependency | Purpose |
|---|---|
| Qt6::Core | Foundation: `QFile`, `QDir`, `QJson*`, `QProcess`, `QRegularExpression` |
| Qt6::Widgets | GUI: `QMainWindow`, `QListWidget`, `QTextBrowser`, `QSplitter`, dialogs |
| Qt6::Network | HTTP: `QNetworkAccessManager`, `QNetworkReply` |
| Qt6::Gui, Qt6::Svg | `QImage` (attachments, `read_image`), themed SVG icons |
| readline | CLI line editing (Linux/macOS; libedit on macOS) |
| C++17 compiler | `std::function`, `std::pair`, `std::atomic`, structured bindings |
| CMake ≥ 3.16 | Build system |

**No Rust, no Python, no third-party C++ libraries.** Everything is Qt6 + C++17 STL, plus the system readline for the CLI.

---

## Design Differences from PengyR

| Aspect | PengyR | PengyCPP |
|--------|--------|----------|
| Language | Rust core + C++ GUI via FFI | Pure C++17, no FFI |
| HTTP client | `reqwest` (Rust) | `QNetworkAccessManager` (Qt) |
| Tool confirmation sync | Shared struct + 5ms spin | `QWaitCondition` + `QMutex` (zero CPU) |
| Sudo prompt | `rpassword` (Rust) / shared struct spin | `QWaitCondition` + 100ms QTimer poll |
| Process cleanup | `libc::kill(-pgid, SIGKILL)` | `::kill(-pgid, SIGKILL)` + `QProcess::kill()` |
| Web server | Axum (Rust) | `QTcpServer` (Qt) |
| Markdown in web | regex-based (Rust) | regex-based (C++) |
| Chat search core | `chat_search.rs` over FFI (`pengy_search_chats`) | `chatsearch.cpp`, native |
| Binary size (GUI) | ~13 MB (Rust statically linked) | ~8 MB (pure C++, Qt dynamic) |
| Rust toolchain required | Yes | No |

---

## License

MIT
