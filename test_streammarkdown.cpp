// Standalone regression test for the settled-block streaming rule
// (streammarkdown.cpp) -- the same cases as the Python and Rust editions.
#include "streammarkdown.h"
#include <iostream>
#include <cstdlib>

static void check(bool ok, const char* label) {
    if (!ok) { std::cerr << "FAIL: " << label << std::endl; std::exit(1); }
}

int main() {
    {
        const QString text = QStringLiteral("First **para**.\n\nNext **half");
        check(streamMarkdownPrefix(text) == QStringLiteral("First **para**.\n\n").size(),
              "blank line settles a paragraph");
    }
    {
        const QString open = QStringLiteral("```python\nprint(1)\n");
        check(streamMarkdownPrefix(open) == 0, "open fence holds");
        const QString closed = QStringLiteral("```python\nprint(1)\n```\n");
        check(streamMarkdownPrefix(closed) == closed.size(), "closed fence settles");
    }
    {
        const QString text = QStringLiteral("para\n\n```\na\n\nb");
        check(streamMarkdownPrefix(text) == QStringLiteral("para\n\n").size(),
              "blank line inside fence does not settle");
    }
    {
        const QString text = QStringLiteral("# Title\nstill typing **half");
        check(streamMarkdownPrefix(text) == QStringLiteral("# Title\n").size(),
              "heading settles on its own line");
    }
    check(streamMarkdownPrefix(QStringLiteral("# Title")) == 0, "partial heading never settles");
    check(streamMarkdownPrefix(QStringLiteral("para\n")) == 0, "partial line never settles");
    std::cout << "streammarkdown ok" << std::endl;
    return 0;
}
