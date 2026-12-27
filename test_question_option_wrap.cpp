// The modal question dialog's options wrap, and still behave like options.
//
// Ported from kodekrash's question-option-wrap branch (github.com/kodekrash/PengyR);
// same cases as PengyR's gui/tests/test_question_option_wrap.cpp, in this repo's
// plain main()+check() style.
//
// An option is a sentence ("Wipe the target and rebuild it  —  This destroys
// every partition..."). A plain QRadioButton draws its text on one line, so the
// dialog grew to the width of the longest option and put the rest behind a
// horizontal scrollbar. The fix is a QLabel inside the button, and the label is
// the part that can go subtly wrong:
//
//   * a sibling label beside the button is not clickable, so clicking an option
//     silently does nothing -- the row has to be the button
//   * a label with a default minimum width reports its longest word as its
//     minimum, which one long path or URL pushes past the dialog
//   * the button's own text is still what the caller reads back as the answer,
//     so it must not be cleared to make the drawing work
#include <QApplication>
#include <QDialog>
#include <QGroupBox>
#include <QLabel>
#include <QRadioButton>
#include <QButtonGroup>
#include <QStyle>
#include <QVBoxLayout>
#include <QFontMetrics>
#include <QTest>
#include <iostream>
#include "wrappingradio.h"
#include "questionotherchoice.h"

static int g_checks = 0;

static void check(bool ok, const QString& label) {
    ++g_checks;
    if (!ok) {
        std::cerr << "FAIL: " << label.toStdString() << std::endl;
        std::exit(1);
    }
}

// One option long enough to need wrapping at any sane dialog width, and one with
// an unbreakable run in it -- the two things that break a naive label.
static const QString kLongOption =
    optionText(QStringLiteral("Wipe the target and rebuild it"),
               QStringLiteral("This destroys every partition, including the recovery "
                              "partition, and re-runs kickstart from the LAN mirror. "
                              "Not reversible."));
static const QString kPathOption =
    optionText(QStringLiteral("Restore a snapshot"),
               QStringLiteral("from /srv/backups/kraken/2026-12-04T031500Z/rootfs-images/"
                              "kraken-root-20261204.tar.zst"));

// dynamic_cast, not qobject_cast: WrappingRadio deliberately has no Q_OBJECT.
static QList<QLabel*> optionLabels(QDialog* dlg) {
    QList<QLabel*> out;
    for (QRadioButton* r : dlg->findChildren<QRadioButton*>()) {
        if (auto* w = dynamic_cast<WrappingRadio*>(r)) out.append(w->textLabel());
    }
    return out;
}

static QList<QRadioButton*> options(QDialog* dlg) {
    QList<QRadioButton*> out;
    for (QRadioButton* r : dlg->findChildren<QRadioButton*>())
        if (dynamic_cast<WrappingRadio*>(r)) out.append(r);
    return out;
}

// The same option row MainWindow builds, at a width the user would actually get.
static QDialog* buildDialog(const QStringList& texts) {
    auto* dlg = new QDialog;
    auto* group = new QGroupBox("Rebuild");
    auto* gl = new QVBoxLayout(group);
    for (const QString& t : texts) gl->addWidget(new WrappingRadio(t));
    auto* outer = new QVBoxLayout(dlg);
    outer->addWidget(group);
    return dlg;
}

int main(int argc, char** argv) {
    QApplication app(argc, argv);

    // ── A long option wraps instead of widening the dialog ─────────
    {
        QDialog* dlg = buildDialog({kLongOption});
        dlg->resize(520, 400);
        dlg->show();
        check(QTest::qWaitForWindowExposed(dlg), "the dialog is exposed");

        const QList<QLabel*> labels = optionLabels(dlg);
        check(labels.size() == 1, "one option label in the dialog");
        QLabel* label = labels.first();
        check(label->wordWrap(), "the option label wraps");

        const int lines = label->height() / qMax(1, label->fontMetrics().height());
        check(lines >= 3, QString("expected several lines, got %1 (%2px tall, %3px per line)")
                              .arg(lines).arg(label->height())
                              .arg(label->fontMetrics().height()));

        // And the point of wrapping: the dialog fits without a horizontal bar.
        check(dlg->minimumSizeHint().width() <= 520,
              QString("dialog min width %1 should fit 520").arg(dlg->minimumSizeHint().width()));
        delete dlg;
    }

    // ── An unbreakable run does not set the minimum width ──────────
    // A plain QRadioButton reports its longest unbreakable run as the minimum,
    // which is exactly what one long path does.
    {
        QDialog* dlg = buildDialog({kPathOption});
        const int wrappedMinWidth = dlg->minimumSizeHint().width();
        check(wrappedMinWidth < 400,
              QString("minimum width is %1 -- the path is driving it")
                  .arg(wrappedMinWidth));
        delete dlg;

        QDialog plainDlg;
        auto* group = new QGroupBox("Rebuild");
        auto* gl = new QVBoxLayout(group);
        gl->addWidget(new QRadioButton(kPathOption));
        auto* outer = new QVBoxLayout(&plainDlg);
        outer->addWidget(group);
        check(plainDlg.minimumSizeHint().width() > wrappedMinWidth,
              QString("control: the plain radio button really does drive the minimum wider") +
                  QString(" (plain %1 vs wrapping %2)")
                      .arg(plainDlg.minimumSizeHint().width()).arg(wrappedMinWidth));
    }

    // ── Clicking the visible text selects the option ───────────────
    {
        QDialog* dlg = buildDialog({kLongOption, kPathOption});
        dlg->resize(520, 400);
        dlg->show();
        check(QTest::qWaitForWindowExposed(dlg), "the dialog is exposed");

        const QList<QRadioButton*> radios = options(dlg);
        check(radios.size() == 2, "two options in the dialog");
        check(!radios.at(1)->isChecked(), "nothing is checked until it is clicked");

        QLabel* second = optionLabels(dlg).at(1);
        QTest::mouseClick(second, Qt::LeftButton, Qt::NoModifier, second->rect().center());
        check(radios.at(1)->isChecked(), "clicking the option's text selected it");
        check(!radios.at(0)->isChecked(), "and deselected the other one");

        // The indicator itself still works, and a click on the far edge of the
        // row -- past the end of the text -- does too.
        radios.at(0)->setChecked(true);
        QTest::mouseClick(second, Qt::LeftButton, Qt::NoModifier,
                          QPoint(second->width() - 2, 2));
        check(radios.at(1)->isChecked(), "a click in the row's empty tail selects it too");
        delete dlg;
    }

    // ── The button keeps its text for the answer ───────────────────
    {
        auto* rb = new WrappingRadio(kLongOption);
        check(rb->text() == kLongOption, "the button keeps the whole option as its text");
        check(rb->textLabel()->text() == kLongOption, "the label draws the whole option");
        check(rb->answerText() == QString("Wipe the target and rebuild it"),
              "the answer is the label half, not the whole sentence");
        check(optionText(QStringLiteral("Keep"), QStringLiteral("the data partition")) ==
                  QString::fromUtf8("Keep  —  the data partition"),
              "optionText puts the separator between label and description");
        delete rb;
    }

    // ── The size hint is the wrapped one ───────────────────────────
    {
        auto* rb = new WrappingRadio(kLongOption);
        QRadioButton plain(kLongOption);
        check(rb->sizeHint().width() < plain.sizeHint().width(),
              QString("wrapping radio %1 vs plain %2")
                  .arg(rb->sizeHint().width()).arg(plain.sizeHint().width()));
        delete rb;
    }

    // ── A larger indicator still clears the text ───────────────────
    // The margin comes from the style, not from a constant.
    {
        QDialog* dlg = buildDialog({kLongOption});
        dlg->setStyleSheet("QRadioButton::indicator { width:40px; height:40px; }");
        dlg->resize(520, 400);
        dlg->show();
        check(QTest::qWaitForWindowExposed(dlg), "the dialog is exposed");

        auto* rb = dynamic_cast<WrappingRadio*>(options(dlg).first());
        check(rb != nullptr, "the dialog's option is a WrappingRadio");
        const int indicator = rb->style()->pixelMetric(QStyle::PM_ExclusiveIndicatorWidth);
        const int gap = rb->style()->pixelMetric(QStyle::PM_RadioButtonLabelSpacing);
        check(rb->textLabel()->x() >= indicator + gap,
              QString("label starts at %1, indicator+gap is %2")
                  .arg(rb->textLabel()->x()).arg(indicator + gap));
        delete dlg;
    }

    // ── Free-text "Other" choice ─────────────────────────────────
    {
        QuestionOtherChoice other;
        check(!other.radio()->isChecked(), "Other starts unchecked by default");
        check(other.radio()->text() == QString("Other"), "Other radio is labelled Other");
        check(!other.input()->placeholderText().isEmpty(), "Other has a text field placeholder");

        other.input()->setText("  custom answer  ");
        check(other.radio()->isChecked(), "typing in the field selects Other");
        check(other.answerText() == QString("custom answer"),
              "Other answer is the trimmed field text");

        QuestionOtherChoice noOptions(true);
        check(noOptions.radio()->isChecked(),
              "Other is checked when there are no options");

        QDialog* dlg = new QDialog;
        auto* group = new QGroupBox("Pick");
        auto* gl = new QVBoxLayout(group);
        auto* first = new WrappingRadio("First");
        auto* choice = new QuestionOtherChoice;
        auto* bg = new QButtonGroup(dlg);
        bg->addButton(first, 0);
        bg->addButton(choice->radio(), 1);
        first->setChecked(true);
        gl->addWidget(first);
        gl->addWidget(choice);
        auto* outer = new QVBoxLayout(dlg);
        outer->addWidget(group);
        dlg->show();
        check(QTest::qWaitForWindowExposed(dlg), "the dialog is exposed");
        check(bg->checkedButton() == first, "model option is selected first");
        choice->input()->setText("typed");
        check(bg->checkedButton() == choice->radio(),
              "typing selects Other inside the question's button group");
        delete dlg;
    }

    std::cout << "question option wrap: " << g_checks << " checks passed" << std::endl;
    return 0;
}
