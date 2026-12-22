#include "streammarkdown.h"
#include <QStringList>

int streamMarkdownPrefix(const QString& text) {
    const QStringList lines = text.split('\n', Qt::KeepEmptyParts);
    int pos = 0;
    int committed = 0;
    QChar fenceChar;
    int fenceLen = 0;
    for (int li = 0; li < lines.size(); ++li) {
        QString line = lines.at(li);
        const bool hasNewline = li < lines.size() - 1;
        if (line.endsWith('\r')) line.chop(1);
        int indent = 0;
        while (indent < line.size() && line.at(indent) == ' ') ++indent;
        const QString stripped = line.mid(indent);
        const bool complete = hasNewline;
        if (!fenceChar.isNull()) {
            int run = 0;
            while (run < stripped.size() && stripped.at(run) == fenceChar) ++run;
            if (indent <= 3 && complete && !stripped.isEmpty() && run >= fenceLen
                && stripped.mid(run).trimmed().isEmpty()) {
                committed = pos + line.size() + (hasNewline ? 1 : 0);
                fenceChar = QChar();
                fenceLen = 0;
            }
        } else if (indent <= 3 && (stripped.startsWith("```") || stripped.startsWith("~~~"))) {
            fenceChar = stripped.at(0);
            fenceLen = 0;
            while (fenceLen < stripped.size() && stripped.at(fenceLen) == fenceChar) ++fenceLen;
        } else if (complete && stripped.trimmed().isEmpty()) {
            committed = pos + line.size() + 1;
        } else if (complete && stripped.startsWith('#')) {
            int hashes = 0;
            while (hashes < stripped.size() && stripped.at(hashes) == '#') ++hashes;
            if (hashes >= 1 && hashes <= 6) {
                const QChar after = hashes < stripped.size() ? stripped.at(hashes) : QChar();
                if (after.isNull() || after == ' ' || after == '\t')
                    committed = pos + line.size() + 1;
            }
        }
        pos += line.size() + (hasNewline ? 1 : 0);
    }
    return committed;
}
