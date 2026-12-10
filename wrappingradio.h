#pragma once
#include <QHBoxLayout>
#include <QLabel>
#include <QRadioButton>
#include <QStyle>
#include <QStyleOptionButton>
#include <QStylePainter>

// A radio button whose label wraps.
//
// Ported from kodekrash's question-option-wrap branch (github.com/kodekrash/PengyR);
// the design, the three details below and the test that proves them are his.
//
// Qt draws a QRadioButton's text as a single line, so a question option that is
// a sentence long runs off the side: the dialog grows to the width of the longest
// option, the width cap it computes is overridden by the content's own minimum,
// and the remaining options sit behind a horizontal scrollbar. The wrap has to
// come from a QLabel -- Qt's buttons do not wrap text -- and that label has to
// live *inside* the button, because a QRadioButton only reacts to a click within
// its indicator plus its own label rect, and a sibling label is neither: clicking
// the text of a row that merely sits next to a radio button does nothing at all.
//
// So the option text stays on the button, where the caller reads it back for the
// answer, and the visible copy is drawn by the child label instead of by the
// style. No Q_OBJECT: this adds no signals, and a class AUTOMOC does not need is
// a class that cannot break the build.

/// What separates an option's label from its description: "Label  —  Detail".
///
/// Here rather than at the call site because two places depend on it agreeing:
/// the dialog builds the text with it, and the dialog splits the chosen text back
/// into an answer with it. A separator that drifted would make every answer the
/// whole sentence instead of the label.
inline constexpr auto kOptionSeparator = "  —  ";

/// The text of one option.
inline QString optionText(const QString& label, const QString& description) {
    return QString("%1%2%3").arg(label, QString::fromUtf8(kOptionSeparator), description);
}

class WrappingRadio : public QRadioButton {
public:
    explicit WrappingRadio(const QString& text, QWidget* parent = nullptr)
        : QRadioButton(text, parent) {
        auto* row = new QHBoxLayout(this);
        // Leave room for the indicator and its gap, both read from the style
        // rather than hardcoded, so a stylesheet that resizes the indicator
        // still leaves the text clear of it. The dialog sets its stylesheet
        // before it builds any option, so this reads the right one.
        const int indicator = style()->pixelMetric(QStyle::PM_ExclusiveIndicatorWidth);
        const int gap = style()->pixelMetric(QStyle::PM_RadioButtonLabelSpacing);
        row->setContentsMargins(indicator + gap, 0, 0, 0);

        m_label = new QLabel(text, this);
        m_label->setWordWrap(true);
        // Without this the label's minimum is its longest unbreakable run, which
        // one long path or URL pushes past the width of the dialog.
        m_label->setMinimumWidth(1);
        row->addWidget(m_label);
    }

    /// The wrapped copy of the text. Exposed so a caller can restyle it -- the
    /// stylesheet rule that reaches it is `QLabel`, not `QRadioButton`.
    QLabel* textLabel() const { return m_label; }

    /// The label half of the option -- what is sent back as the answer, with the
    /// description dropped.
    QString answerText() const {
        const int dash = text().indexOf(QString::fromUtf8(kOptionSeparator));
        return dash > 0 ? text().left(dash) : text();
    }

    /// The button's own text is one unwrapped line, so its hint is the width of
    /// the whole option -- exactly the width that made the dialog too wide. The
    /// wrapped label's hint is the one the caller has to lay out.
    QSize sizeHint() const override {
        return layout() ? layout()->totalSizeHint() : QRadioButton::sizeHint();
    }

protected:
    /// The style would draw the text a second time, over the label.
    void paintEvent(QPaintEvent*) override {
        QStylePainter painter(this);
        QStyleOptionButton opt;
        initStyleOption(&opt);
        opt.text.clear();
        // The indicator is centred in whatever rect it is given, so a two-line
        // option would float it between the lines. Give it the first line, but
        // never less than the indicator itself -- a stylesheet is free to make
        // that bigger than a line of text.
        const int firstLine = qMax(fontMetrics().height(),
                                   style()->pixelMetric(QStyle::PM_ExclusiveIndicatorHeight, &opt, this));
        opt.rect.setHeight(qMin(opt.rect.height(), firstLine));
        painter.drawControl(QStyle::CE_RadioButton, opt);
    }

    /// The whole row is the click target: the visible text is the label now, and
    /// a click on it has to select the option exactly as a click on the button
    /// would. The default hitButton() accepts only the text rect the style
    /// computes, which the label has taken over.
    bool hitButton(const QPoint& pos) const override { return rect().contains(pos); }

private:
    QLabel* m_label = nullptr;
};
