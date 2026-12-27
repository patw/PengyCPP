#pragma once
#include <QLineEdit>
#include <QVBoxLayout>
#include <QWidget>
#include "wrappingradio.h"

// The free-text "Other" row for ask_user_question.
//
// The web UIs always add an "Other" radio plus a text field after the model's
// options; this is the Qt counterpart. The radio joins the question's
// QButtonGroup, and typing in the field selects it (same as the web field's
// oninput handler). Header-only like WrappingRadio, so the question dialog and
// its widget test can both use it without a CMake source-entry change.
class QuestionOtherChoice : public QWidget {
public:
    explicit QuestionOtherChoice(bool checkedByDefault = false, QWidget* parent = nullptr)
        : QWidget(parent) {
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(4);

        m_radio = new WrappingRadio(QStringLiteral("Other"));
        m_input = new QLineEdit(this);
        m_input->setPlaceholderText(QStringLiteral("Your own answer…"));
        layout->addWidget(m_radio);
        layout->addWidget(m_input);

        // Match the web field: any typing or clearing in the field selects
        // Other, so the answer never comes from a half-changed radio state.
        connect(m_input, &QLineEdit::textChanged, this, [this]() {
            m_radio->setChecked(true);
        });
        if (checkedByDefault) m_radio->setChecked(true);
    }

    WrappingRadio* radio() const { return m_radio; }
    QLineEdit* input() const { return m_input; }
    QString answerText() const { return m_input->text().trimmed(); }

private:
    WrappingRadio* m_radio = nullptr;
    QLineEdit* m_input = nullptr;
};
