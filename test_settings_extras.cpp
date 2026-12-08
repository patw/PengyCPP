// Extras is setup-only: exercise the real dialog against temporary folders.
#include <QtTest>
#include <QTemporaryDir>
#include <QTabWidget>
#include <QDialogButtonBox>
#include <QDesktopServices>
#include <QFile>
#include "settingsdialog.h"
#include "skillshelper.h"

#ifdef PENGY_RUST_EDITION
#include <cstdlib>
#include <cstring>
// The dialog's unrelated metadata/cache APIs are stubbed; no Rust runtime,
// user config, model or network connection is needed for these UI tests.
extern "C" {
char* pengy_models_cached_for(const char*) {
    auto* p = static_cast<char*>(std::malloc(3));
    std::memcpy(p, "[]", 3); return p;
}
char* pengy_about_json() {
    auto* p = static_cast<char*>(std::malloc(3));
    std::memcpy(p, "{}", 3); return p;
}
bool pengy_models_cache_save(const char*, const char*) { return true; }
void pengy_free(char* p) { std::free(p); }
}
#endif

class TestSettingsExtras : public QObject {
    Q_OBJECT
    QUrl openedUrl;
    QTemporaryDir configDir;

    static auto config(const QString& root, QJsonObject extra = {}) {
        QJsonObject json{{"skills_dir", root}, {"system_message", "You are Pengy."},
                         {"model", "test-model"}};
        for (auto it = extra.begin(); it != extra.end(); ++it) json.insert(it.key(), it.value());
#ifdef PENGY_RUST_EDITION
        return json;
#else
        return Config::fromJson(json);
#endif
    }
    static QPushButton* button(SettingsDialog& dialog, const QString& text) {
        for (auto* b : dialog.findChildren<QPushButton*>())
            if (b->text() == text) return b;
        return nullptr;
    }
    static QString message(const SettingsDialog& dialog) {
#ifdef PENGY_RUST_EDITION
        return dialog.config()["system_message"].toString();
#else
        return dialog.config().systemMessage;
#endif
    }
public slots:
    void captureUrl(const QUrl& url) { openedUrl = url; }

private slots:
    void initTestCase() {
        QVERIFY(configDir.isValid());
#ifndef PENGY_RUST_EDITION
        setConfigDir(configDir.path());
#endif
    }
    void cleanupTestCase() {
#ifndef PENGY_RUST_EDITION
        setConfigDir(QString());
#endif
    }

    void setupHasNoChatAction() {
        QTemporaryDir tmp;
        SettingsDialog dialog(config(tmp.filePath("skills")));
        QVERIFY(button(dialog, "Install Skills"));
        QVERIFY(button(dialog, "Open Folder"));
        QVERIFY(button(dialog, "Browse BotSkills"));
        QVERIFY(!button(dialog, "Fill In My Profile"));
        QCOMPARE(dialog.metaObject()->indexOfSignal("promptRequested(QString)"), -1);
        QCOMPARE(dialog.metaObject()->indexOfSlot("startProfileInterview()"), -1);
        auto* tabs = dialog.findChild<QTabWidget*>();
        QVERIFY(tabs);
        QCOMPARE(tabs->tabText(3), QString("Extras"));
    }

    void installStaysInSettingsAndOkSavesPointer() {
        QTemporaryDir tmp;
        const QString root = tmp.filePath("skills");
        SettingsDialog dialog(config(root));
        button(dialog, "Install Skills")->click();
        QVERIFY(Skills::scan(root).installed());
        QVERIFY(QFileInfo(root + "/user_profile/profile.md").isFile());
        QCOMPARE(dialog.result(), int(QDialog::Rejected)); // install never accepts/sends
        QVERIFY(dialog.findChild<QTextEdit*>()->toPlainText().contains("skill_index.md"));
        QVERIFY(!message(dialog).contains("skill_index.md")); // still a draft
        QVERIFY(!button(dialog, "Skills Installed")->isEnabled());
        QVERIFY(button(dialog, "Open Folder")->isEnabled());
        dialog.findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
        QCOMPARE(dialog.result(), int(QDialog::Accepted));
        QVERIFY(message(dialog).contains(root + "/skill_index.md"));
    }

    void partialFolderCanBeRepairedWithoutInterview() {
        QTemporaryDir tmp;
        const QString root = tmp.filePath("skills");
        Skills::install(root);
        QVERIFY(QFile::remove(root + "/skill_index.md"));
        SettingsDialog dialog(config(root));
        QVERIFY(!button(dialog, "Fill In My Profile"));
        QVERIFY(button(dialog, "Install Skills")->isEnabled());
        button(dialog, "Install Skills")->click();
        QVERIFY(Skills::scan(root).installed());
        QCOMPARE(dialog.result(), int(QDialog::Rejected));
        dialog.reject();
        QVERIFY(!message(dialog).contains("skill_index.md"));
    }

    void folderAndRegistryUseOsUrlHandlers() {
        QTemporaryDir tmp;
        const QString root = tmp.filePath("skills");
        Skills::install(root);
        SettingsDialog dialog(config(root));
        QDesktopServices::setUrlHandler("file", this, "captureUrl");
        QDesktopServices::setUrlHandler("https", this, "captureUrl");
        button(dialog, "Open Folder")->click();
        const QUrl folder = openedUrl;
        button(dialog, "Browse BotSkills")->click();
        const QUrl registry = openedUrl;
        QDesktopServices::unsetUrlHandler("file");
        QDesktopServices::unsetUrlHandler("https");
        QCOMPARE(folder, QUrl::fromLocalFile(root));
        QCOMPARE(registry, QUrl("https://skills.catbee.ca"));
        QCOMPARE(dialog.result(), int(QDialog::Rejected));
    }

    // Chat labels: the boxes open showing the full default string, so the shape is
    // visible and editable in place, and saving that default back stores empty
    // rather than pinning today's default into the config file. The expected strings
    // are literals here, not calls into the implementation -- the point is the text
    // a person sees.
    void labelFieldsOpenPrefilledWithTheDefault() {
        QTemporaryDir tmp;
        const QString defaultUser = QStringLiteral("You ") + QString::fromUtf8("\xf0\x9f\xa7\x91");
        const QString defaultAssistant = QStringLiteral("Pengy{hostname} ") + QString::fromUtf8("\xf0\x9f\xa4\x96");
        SettingsDialog dialog(config(tmp.filePath("skills")));
        auto* user = dialog.findChild<QLineEdit*>("userLabel");
        auto* assistant = dialog.findChild<QLineEdit*>("assistantLabel");
        QVERIFY(user);
        QVERIFY(assistant);
        QCOMPARE(user->text(), defaultUser);
        QCOMPARE(assistant->text(), defaultAssistant);

        // Saving the prefilled defaults stores empty.
        QTest::mouseClick(button(dialog, "OK"), Qt::LeftButton);
#ifdef PENGY_RUST_EDITION
        QCOMPARE(dialog.config()["user_label"].toString(), QString());
        QCOMPARE(dialog.config()["assistant_label"].toString(), QString());
#else
        QCOMPARE(dialog.config().userLabel, QString());
        QCOMPARE(dialog.config().assistantLabel, QString());
#endif

        // An edited label is stored verbatim.
        SettingsDialog edited(config(tmp.filePath("skills")));
        edited.findChild<QLineEdit*>("userLabel")->setText("Pat");
        edited.findChild<QLineEdit*>("assistantLabel")->setText("Pengy");
        QTest::mouseClick(button(edited, "OK"), Qt::LeftButton);
#ifdef PENGY_RUST_EDITION
        QCOMPARE(edited.config()["user_label"].toString(), QStringLiteral("Pat"));
        QCOMPARE(edited.config()["assistant_label"].toString(), QStringLiteral("Pengy"));
#else
        QCOMPARE(edited.config().userLabel, QStringLiteral("Pat"));
        QCOMPARE(edited.config().assistantLabel, QStringLiteral("Pengy"));
#endif
    }

    // The provider-view timestamps setting shipped in v1.17.0 with three values
    // but no control anywhere in the UI, so "tools+user" and "off" were only
    // reachable by hand-editing settings.json (found by the operator testing the
    // macOS build). These assertions pin the control and its round-trip.
    void timestampsControlOffersAllThreeModesAndRoundTrips() {
        QTemporaryDir tmp;
        const QString root = tmp.filePath("skills");

        // Unset key -> the shipped default, not item 0 ("off").
        SettingsDialog dialog(config(root));
        auto* combo = dialog.findChild<QComboBox*>("timestampsView");
        QVERIFY(combo);
        QCOMPARE(combo->count(), 3);
        QCOMPARE(combo->itemData(0).toString(), QString("off"));
        QCOMPARE(combo->itemData(1).toString(), QString("tools"));
        QCOMPARE(combo->itemData(2).toString(), QString("tools+user"));
        QCOMPARE(combo->currentData().toString(), QString("tools"));

        QTest::mouseClick(button(dialog, "OK"), Qt::LeftButton);
#ifdef PENGY_RUST_EDITION
        QCOMPARE(dialog.config()["timestamps_in_provider_view"].toString(), QString("tools"));
#else
        QCOMPARE(dialog.config().timestampsInProviderView, QString("tools"));
#endif

        // A saved value preselects and survives a save untouched.
        SettingsDialog saved(config(root, QJsonObject{{"timestamps_in_provider_view", "tools+user"}}));
        auto* combo2 = saved.findChild<QComboBox*>("timestampsView");
        QCOMPARE(combo2->currentData().toString(), QString("tools+user"));
        QTest::mouseClick(button(saved, "OK"), Qt::LeftButton);
#ifdef PENGY_RUST_EDITION
        QCOMPARE(saved.config()["timestamps_in_provider_view"].toString(), QString("tools+user"));
#else
        QCOMPARE(saved.config().timestampsInProviderView, QString("tools+user"));
#endif

        // And "off", so the control is not one-way.
        SettingsDialog off(config(root, QJsonObject{{"timestamps_in_provider_view", "off"}}));
        QCOMPARE(off.findChild<QComboBox*>("timestampsView")->currentData().toString(), QString("off"));

        // An unknown value (typo, or a newer edition's mode) must land on the
        // default rather than item 0, or the next Save silently writes "off".
        SettingsDialog unknown(config(root, QJsonObject{{"timestamps_in_provider_view", "sometimes"}}));
        QCOMPARE(unknown.findChild<QComboBox*>("timestampsView")->currentData().toString(), QString("tools"));
    }

#ifndef PENGY_RUST_EDITION
    // A UTF-8 BOM in settings.json cost the user their configuration: PowerShell
    // 5.1's `Set-Content -Encoding utf8` always writes one. Qt's JSON parser skips
    // a BOM and this pins that the *file* path does too (PengyR covers the same
    // case in src/config.rs, Python in tests/test_config_bom.py).
    void settingsFileWithBomLoadsInsteadOfResetting() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QFile f(dir.filePath("settings.json"));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("\xEF\xBB\xBF{\"model\": \"from-bom\", \"timestamps_in_provider_view\": \"tools+user\"}");
        f.close();

        setConfigDir(dir.path());
        const Config loaded = configLoad();
        setConfigDir(QString());

        QCOMPARE(loaded.model, QString("from-bom"));
        QCOMPARE(loaded.timestampsInProviderView, QString("tools+user"));
    }
#endif
};
QTEST_MAIN(TestSettingsExtras)
#include "test_settings_extras.moc"
