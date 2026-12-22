#pragma once
#include <QString>

// Length of the longest prefix of `text` that is settled markdown -- the same
// rule as the Python edition's pengy/core/stream_markdown.py and PengyR's
// src/stream_markdown.rs: a block settles at a blank line outside a fenced
// code block, at a closing fence line, or at the end of an ATX heading line.
// Everything after the last settled block is still growing and renders as
// plain text, so a half-typed construct is never shown formatted.
int streamMarkdownPrefix(const QString& text);
