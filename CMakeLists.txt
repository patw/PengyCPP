cmake_minimum_required(VERSION 3.16)
project(Pengy VERSION 1.18.2 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

# Generate version.h from template
configure_file(
    ${CMAKE_SOURCE_DIR}/version.h.in
    ${CMAKE_BINARY_DIR}/version.h
    @ONLY
)

find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets Network Svg)

# ── CLI ─────────────────────────────────────────────────────────────
add_executable(pengy-cli
    cli/main.cpp
    config.cpp
    chatmanager.cpp
    taskmanager.cpp
    tools.cpp
    llmclient.cpp
    streammarkdown.cpp
    titlegen.cpp
    chatsearch.cpp
    image_utils.cpp
    attachments.cpp
    provider_messages.cpp
    context_recovery.cpp
    context_pressure.cpp
    context_windows.cpp
)
# Qt6::Gui (not Widgets) for QImage — read_image decodes and rescales in tools.cpp.
target_link_libraries(pengy-cli PRIVATE Qt6::Core Qt6::Gui Qt6::Network)
if(UNIX AND NOT WIN32)
    target_link_libraries(pengy-cli PRIVATE readline)
    # macOS links libedit's readline emulation, which has neither
    # rl_catch_signals nor rl_getc_func_t.  Its header does define
    # RL_READLINE_VERSION, so check the symbol itself rather than a macro.
    include(CheckSymbolExists)
    set(CMAKE_REQUIRED_LIBRARIES readline)
    check_symbol_exists(rl_catch_signals "readline/readline.h" PENGY_HAVE_RL_CATCH_SIGNALS)
    unset(CMAKE_REQUIRED_LIBRARIES)
    if(PENGY_HAVE_RL_CATCH_SIGNALS)
        target_compile_definitions(pengy-cli PRIVATE PENGY_GNU_READLINE=1)
    endif()
endif()
target_include_directories(pengy-cli PRIVATE ${CMAKE_BINARY_DIR})

# ── Web UI ───────────────────────────────────────────────────────────
add_executable(pengy-web
    web/main.cpp
    web/webserver.cpp
    web/webchatworker.cpp
    web/web_resources.qrc
    config.cpp
    chatmanager.cpp
    taskmanager.cpp
    tools.cpp
    llmclient.cpp
    streammarkdown.cpp
    titlegen.cpp
    chatsearch.cpp
    image_utils.cpp
    attachments.cpp
    provider_messages.cpp
    context_recovery.cpp
    context_pressure.cpp
    context_windows.cpp
)
target_link_libraries(pengy-web PRIVATE Qt6::Core Qt6::Gui Qt6::Network)
target_include_directories(pengy-web PRIVATE ${CMAKE_BINARY_DIR})

# ── Desktop GUI ──────────────────────────────────────────────────────
# WIN32 builds a GUI-subsystem exe on Windows (no console window alongside the
# app; Qt6::Core links the WinMain entry point for it). Ignored elsewhere.
add_executable(pengy WIN32
    main.cpp
    config.cpp
    chatmanager.cpp
    taskmanager.cpp
    tools.cpp
    llmclient.cpp
    streammarkdown.cpp
    titlegen.cpp
    chatsearch.cpp
    image_utils.cpp
    attachments.cpp
    provider_messages.cpp
    context_recovery.cpp
    context_pressure.cpp
    context_windows.cpp
    chatworker.cpp
    mainwindow.cpp
    toolconfirmdialog.cpp
    chathistory.cpp
    tasksdialog.cpp
    chatview.cpp
    chatinput.cpp
    settingsdialog.cpp
    editchatdialog.cpp
    bulkrename.cpp
    chattitle.cpp
    resources.qrc
)

if(WIN32)
    enable_language(RC)
    target_sources(pengy PRIVATE pengy.rc)
endif()

target_link_libraries(pengy PRIVATE
    Qt6::Core
    Qt6::Widgets
    Qt6::Network
    Qt6::Svg
)

target_include_directories(pengy PRIVATE ${CMAKE_BINARY_DIR})

if(NOT APPLE AND NOT WIN32)
    set_target_properties(pengy PROPERTIES
        INSTALL_RPATH "$ORIGIN/../lib"
    )
endif()

# ── Tests ──────────────────────────────────────────────────────────
find_package(Qt6 COMPONENTS Test QUIET)
if(Qt6Test_FOUND)
    enable_testing()

    add_executable(pengy_appicon_test test_appicon.cpp resources.qrc)
    target_include_directories(pengy_appicon_test PRIVATE ${CMAKE_SOURCE_DIR})
    target_link_libraries(pengy_appicon_test PRIVATE Qt6::Core Qt6::Widgets)
    add_test(NAME PengyAppIconTest COMMAND pengy_appicon_test)

    # Starter-skills logic behind Settings → Extras. Needs resources.qrc compiled
    # in, because install() copies the bundled tree out of the Qt resource system.
    add_executable(pengy_skills_test test_skillshelper.cpp resources.qrc)
    target_link_libraries(pengy_skills_test PRIVATE Qt6::Core Qt6::Widgets Qt6::Test)
    add_test(NAME PengySkillsTest COMMAND pengy_skills_test)

    add_executable(pengy_settings_extras_test
        test_settings_extras.cpp settingsdialog.cpp config.cpp resources.qrc)
    target_include_directories(pengy_settings_extras_test PRIVATE ${CMAKE_BINARY_DIR})
    target_link_libraries(pengy_settings_extras_test PRIVATE
        Qt6::Core Qt6::Widgets Qt6::Network Qt6::Svg Qt6::Test)
    add_test(NAME PengySettingsExtrasTest COMMAND pengy_settings_extras_test)

    add_executable(pengy_compaction_settings_test test_compactionsettings.cpp)
    target_link_libraries(pengy_compaction_settings_test PRIVATE Qt6::Core Qt6::Widgets Qt6::Test)
    add_test(NAME PengyCompactionSettingsTest COMMAND pengy_compaction_settings_test)

    # ChatView render-cache + auto-scroll regression tests (standalone binary,
    # mirrors PengyR's gui/tests/test_chatview_markdown.cpp).
    add_executable(pengy_chatview_test
        test_chatview_scroll.cpp
        chatview.cpp
        streammarkdown.cpp
        attachments.cpp
        config.cpp
        image_utils.cpp
    )
    target_compile_definitions(pengy_chatview_test PRIVATE PENGY_UNIT_TEST)
    target_link_libraries(pengy_chatview_test PRIVATE Qt6::Core Qt6::Widgets Qt6::Network Qt6::Svg)
    target_include_directories(pengy_chatview_test PRIVATE ${CMAKE_BINARY_DIR})
    add_test(NAME PengyChatViewTest COMMAND pengy_chatview_test)

    add_executable(pengy_chatinput_test test_chatinput_drop.cpp chatinput.cpp)
    target_compile_definitions(pengy_chatinput_test PRIVATE PENGY_UNIT_TEST)
    target_link_libraries(pengy_chatinput_test PRIVATE Qt6::Core Qt6::Widgets Qt6::Svg)
    add_test(NAME PengyChatInputTest COMMAND pengy_chatinput_test)

    # Queued composer input: the queue state machine (pure logic, no widgets).
    add_executable(pengy_messagequeue_test test_messagequeue.cpp)
    target_link_libraries(pengy_messagequeue_test PRIVATE Qt6::Core)
    add_test(NAME PengyMessageQueueTest COMMAND pengy_messagequeue_test)

    # The streaming settled-block rule (shared contract with Python/Rust).
    add_executable(pengy_streammarkdown_test test_streammarkdown.cpp streammarkdown.cpp)
    target_link_libraries(pengy_streammarkdown_test PRIVATE Qt6::Core)
    add_test(NAME PengyStreamMarkdownTest COMMAND pengy_streammarkdown_test)

    # The composer's queue strip and the Enter/Up/Down keys that drive it.
    add_executable(pengy_chatinput_queue_test test_chatinput_queue.cpp chatinput.cpp)
    target_compile_definitions(pengy_chatinput_queue_test PRIVATE PENGY_UNIT_TEST)
    target_link_libraries(pengy_chatinput_queue_test PRIVATE Qt6::Core Qt6::Widgets Qt6::Svg)
    add_test(NAME PengyChatInputQueueTest COMMAND pengy_chatinput_queue_test)

    # Tool-confirmation dialog: geometry (it used to open too small to read) and
    # the meaning of each button, including the tab-scoped "don't ask again".
    add_executable(pengy_toolconfirm_test test_toolconfirm_dialog.cpp toolconfirmdialog.cpp)
    target_compile_definitions(pengy_toolconfirm_test PRIVATE PENGY_UNIT_TEST)
    target_link_libraries(pengy_toolconfirm_test PRIVATE Qt6::Core Qt6::Widgets Qt6::Svg)
    add_test(NAME PengyToolConfirmTest COMMAND pengy_toolconfirm_test)

    # Edit Chat + Bulk Rename dialogs against a canned ChatTitle (no core, no
    # endpoint). Same test file as PengyR's gui/tests/test_editchat.cpp.
    add_executable(pengy_editchat_test
        test_editchat.cpp stub_chattitle.cpp editchatdialog.cpp bulkrename.cpp resources.qrc)
    target_compile_definitions(pengy_editchat_test PRIVATE PENGY_UNIT_TEST)
    target_link_libraries(pengy_editchat_test PRIVATE Qt6::Core Qt6::Widgets Qt6::Svg)
    add_test(NAME PengyEditChatTest COMMAND pengy_editchat_test)

    # Sidebar addChat()/removeChat() + model-hint-gap regression tests
    # (standalone binary, mirrors PengyR's gui/tests/test_chathistory.cpp).
    add_executable(pengy_chathistory_test
        test_chathistory.cpp
        chathistory.cpp
        chatsearch.cpp
        chatmanager.cpp
        config.cpp
    )
    target_compile_definitions(pengy_chathistory_test PRIVATE PENGY_UNIT_TEST)
    target_link_libraries(pengy_chathistory_test PRIVATE Qt6::Core Qt6::Widgets Qt6::Network Qt6::Svg)
    target_include_directories(pengy_chathistory_test PRIVATE ${CMAKE_BINARY_DIR})
    add_test(NAME PengyChatHistoryTest COMMAND pengy_chathistory_test)

    # The question dialog's options wrap: QRadioButton draws its text on one
    # line, so a sentence-length option widened the dialog and pushed the rest
    # behind a horizontal scrollbar. Same cases as PengyR's
    # gui/tests/test_question_option_wrap.cpp.
    add_executable(pengy_question_option_wrap_test test_question_option_wrap.cpp)
    target_compile_definitions(pengy_question_option_wrap_test PRIVATE PENGY_UNIT_TEST)
    target_include_directories(pengy_question_option_wrap_test PRIVATE ${CMAKE_SOURCE_DIR})
    target_link_libraries(pengy_question_option_wrap_test PRIVATE Qt6::Core Qt6::Widgets Qt6::Test)
    add_test(NAME PengyQuestionOptionWrapTest COMMAND pengy_question_option_wrap_test)

    # The pengy-cli invocation contract: where the prompt comes from (argv, a
    # pipe, or nothing) and which conversation a run may load and save. Pure
    # decision, no terminal or model needed; same table as PengyR's
    # cli/src/main.rs and the Python edition's tests/test_cli_invocation.py.
    add_executable(pengy_cli_invocation_test test_cli_invocation.cpp)
    target_include_directories(pengy_cli_invocation_test PRIVATE ${CMAKE_SOURCE_DIR})
    target_link_libraries(pengy_cli_invocation_test PRIVATE Qt6::Core)
    add_test(NAME PengyCliInvocationTest COMMAND pengy_cli_invocation_test)

    add_executable(pengy_tests
        tests.cpp
        config.cpp
        chatmanager.cpp
        taskmanager.cpp
        tools.cpp
        llmclient.cpp
    streammarkdown.cpp
        titlegen.cpp
        chatsearch.cpp
        chattitle.cpp
        image_utils.cpp
        attachments.cpp
        provider_messages.cpp
        context_recovery.cpp
        context_pressure.cpp
        context_windows.cpp
        chatworker.cpp
        web/webserver.cpp
        web/webchatworker.cpp
        web/web_resources.qrc
    )
    target_link_libraries(pengy_tests PRIVATE
        Qt6::Core Qt6::Widgets Qt6::Network Qt6::Svg Qt6::Test
    )
    target_include_directories(pengy_tests PRIVATE ${CMAKE_BINARY_DIR})
    target_compile_definitions(pengy_tests PRIVATE PENGY_UNIT_TEST PENGY_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    # Ensure CLI and web binaries exist before tests run (subprocess tests)
    add_dependencies(pengy_tests pengy-cli pengy-web)
    add_test(NAME PengyTests COMMAND pengy_tests)
endif()
