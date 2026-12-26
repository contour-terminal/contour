// SPDX-License-Identifier: Apache-2.0
//
// The one question every way of closing asks (`confirm_close: running`), at the controller and the manager.
// Headless: sessions run over MockPty, whose foreground program each test names.

#include <contour/config/Actions.hpp>
#include <contour/config/Config.hpp>
#include <contour/config/ConfirmClose.hpp>
#include <contour/platform/QuitGate.hpp>
#include <contour/session/TerminalSession.hpp>
#include <contour/session/TerminalSessionManager.hpp>
#include <contour/test/AppFixture.hpp>
#include <contour/test/GuiTestFixtures.hpp>
#include <contour/window/ClosePolicy.hpp>
#include <contour/window/WindowController.hpp>

#include <vtpty/MockPty.hpp>

#include <QtCore/QVariant>

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <QtTest/QSignalSpy>
#include <vtworkspace/SessionModel.hpp>

namespace
{

using contour::config::ConfirmClose;
using contour::session::TerminalSession;
using contour::window::CloseConfirmation;
using contour::window::PaneActivity;
using contour::window::WindowController;

/// A window with three tabs over mock PTYs, all at an idle shell.
struct CloseFixture
{
    contour::test::MockPtySessionFactory* factory = nullptr;
    std::unique_ptr<contour::test::TestApp> app;
    std::unique_ptr<contour::test::ScopedController> window;
    contour::test::SessionTabs tabs;
    std::unique_ptr<QSignalSpy> asked;

    explicit CloseFixture(ConfirmClose policy = ConfirmClose::Running):
        app(makeApp(factory)), window(std::make_unique<contour::test::ScopedController>(app->manager()))
    {
        app->app().config().confirmClose = policy;
        tabs = contour::test::createSessionTabs(app->manager(), **window, 3);
        REQUIRE(factory->createdPtys.size() == 3);
        for (auto* const pty: factory->createdPtys)
            pty->setForegroundProcessName("zsh");
        asked = std::make_unique<QSignalSpy>(&controller(), &WindowController::closeQuestionRequested);
    }

    [[nodiscard]] WindowController& controller() const { return **window; }

    /// Names the program in front of tab @p tab.
    void run(size_t tab, std::optional<std::string> program) const
    {
        factory->createdPtys[tab]->setForegroundProcessName(std::move(program));
    }

    [[nodiscard]] bool isClosed(size_t tab) const { return factory->createdPtys[tab]->isClosed(); }

    [[nodiscard]] TerminalSession& session(size_t tab) const
    {
        auto* const found = app->manager().sessionForId(tabs.sessions[tab]);
        REQUIRE(found != nullptr);
        return *found;
    }

    /// @return The part @p key of the last question.
    [[nodiscard]] std::string said(char const* key) const
    {
        REQUIRE_FALSE(asked->isEmpty());
        return asked->last().at(0).toMap().value(QString::fromLatin1(key)).toString().toStdString();
    }

  private:
    static std::unique_ptr<contour::test::TestApp> makeApp(contour::test::MockPtySessionFactory*& observed)
    {
        auto owned = std::make_unique<contour::test::MockPtySessionFactory>();
        observed = owned.get();
        return std::make_unique<contour::test::TestApp>(std::move(owned));
    }
};

} // namespace

TEST_CASE("CloseQuestion.a tab with an idle shell closes at once, a busy one asks",
          "[windowcontroller][close]")
{
    auto const f = CloseFixture {};
    f.controller().closeTabAtIndex(0);
    CHECK(f.asked->isEmpty());
    CHECK(f.isClosed(0));

    f.run(2, "vim");
    f.controller().closeTabAtIndex(f.controller().activeTabIndex());
    REQUIRE(f.asked->count() == 1);
    CHECK(f.said("message").contains("“vim” is still running."));
    CHECK_FALSE(f.isClosed(2));

    f.controller().confirmRequestedClose();
    CHECK(f.isClosed(2));
    CHECK_FALSE(f.isClosed(1));
}

TEST_CASE("CloseQuestion.a pane whose program cannot be known asks", "[windowcontroller][close]")
{
    auto const f = CloseFixture {};
    f.run(0, std::nullopt);
    f.controller().closeTabAtIndex(0);
    REQUIRE(f.asked->count() == 1);
    CHECK(f.said("message").contains("A program may still be running."));
}

TEST_CASE("CloseQuestion.shell integration tells where the device cannot", "[windowcontroller][close]")
{
    auto const f = CloseFixture {};
    f.run(0, std::nullopt);
    auto& session = f.session(0);
    REQUIRE(session.paneProgram().activity == PaneActivity::Unknown);

    session.terminal().writeToScreen("\033]133;A\033\\$ ");
    CHECK(session.paneProgram().activity == PaneActivity::Idle);
    session.terminal().writeToScreen("\033]133;B\033\\sleep 9\r\n\033]133;C\033\\");
    CHECK(session.paneProgram().activity == PaneActivity::Running);
}

TEST_CASE("CloseQuestion.a command the shell runs itself is not idle", "[windowcontroller][close]")
{
    // A function or a builtin: the device sees the shell alone in front, and the shell says what it does.
    auto const f = CloseFixture {};
    auto& session = f.session(0);
    REQUIRE(session.paneProgram().activity == PaneActivity::Idle);

    session.terminal().writeToScreen("\033]133;A\033\\$ \033]133;B\033\\deploy all\r\n\033]133;C\033\\");
    CHECK(session.paneProgram().activity == PaneActivity::Running);
    f.controller().closeTabAtIndex(0);
    CHECK(f.asked->count() == 1);

    session.terminal().writeToScreen("\033]133;D;0\033\\\033]133;A\033\\$ ");
    CHECK(session.paneProgram().activity == PaneActivity::Idle);
}

TEST_CASE("CloseQuestion.closing several tabs asks once, naming each program", "[windowcontroller][close]")
{
    auto const f = CloseFixture {};
    f.run(1, "vim");
    f.run(2, "ssh");

    f.controller().closeOtherTabs(0);
    REQUIRE(f.asked->count() == 1);
    CHECK(f.said("heading") == "Close the other tabs?");
    CHECK(f.said("message").contains("“vim” and “ssh” are still running."));
    CHECK_FALSE(f.isClosed(1));

    // Asked again another way: the newer question takes the older one's place.
    f.controller().closeTabsToRight(1);
    REQUIRE(f.asked->count() == 2);
    CHECK(f.said("message").contains("“ssh” is still running."));
    f.controller().confirmRequestedClose();
    CHECK(f.isClosed(2));
    CHECK_FALSE(f.isClosed(0));
    CHECK_FALSE(f.isClosed(1));

    // Answered: a second answer closes nothing more.
    f.controller().confirmRequestedClose();
    CHECK_FALSE(f.isClosed(1));
}

TEST_CASE("CloseQuestion.the CloseTab and ClosePane actions ask", "[windowcontroller][close]")
{
    auto const f = CloseFixture {};
    f.run(2, "make");
    auto& session = f.session(2);

    session.executeAction(contour::actions::Action { contour::actions::CloseTab {} });
    REQUIRE(f.asked->count() == 1);
    CHECK_FALSE(f.isClosed(2));

    session.executeAction(contour::actions::Action { contour::actions::ClosePane {} });
    REQUIRE(f.asked->count() == 2);
    CHECK(f.said("acceptText") == "Close Pane");
    CHECK_FALSE(f.isClosed(2));
    f.controller().confirmRequestedClose();
    CHECK(f.controller().count() == 2);
}

TEST_CASE("CloseQuestion.the tab asked about going withdraws the question", "[windowcontroller][close]")
{
    auto const f = CloseFixture {};
    auto withdrawn = QSignalSpy { &f.controller(), &WindowController::closeQuestionWithdrawn };
    f.run(1, "vim");
    f.controller().closeTabAtIndex(1);
    REQUIRE(f.asked->count() == 1);

    auto& model = f.app->manager().model();
    model.closeTab(f.controller().displayedWorkspace(), f.tabs.tabs[0]);
    CHECK(withdrawn.isEmpty());
    model.closeTab(f.controller().displayedWorkspace(), f.tabs.tabs[1]);
    CHECK(withdrawn.count() == 1);

    // A late answer reaches no other tab.
    f.controller().confirmRequestedClose();
    CHECK_FALSE(f.isClosed(2));
}

TEST_CASE("CloseQuestion.Close Pane closes the pane it asked about, whichever is active by then",
          "[windowcontroller][close]")
{
    auto const f = CloseFixture {};
    auto withdrawn = QSignalSpy { &f.controller(), &WindowController::closeQuestionWithdrawn };
    auto& manager = f.app->manager();
    // The third tab, split: the new pane is the active one.
    manager.splitActivePane(true, &f.session(2));
    REQUIRE(f.factory->createdPtys.size() == 4);
    f.run(3, "vim");
    auto* const split = f.controller().activeSession();
    REQUIRE(split != nullptr);
    REQUIRE(split != &f.session(2));

    split->executeAction(contour::actions::Action { contour::actions::ClosePane {} });
    REQUIRE(f.asked->count() == 1);

    auto& model = manager.model();
    auto const [workspace, tab, other] = model.findSessionLeaf(f.tabs.sessions[2]);
    REQUIRE(other != nullptr);

    SECTION("another pane became active")
    {
        model.setActivePane(tab->id(), other->id());
        f.controller().confirmRequestedClose();
        CHECK(f.isClosed(3));
        CHECK_FALSE(f.isClosed(2));
        CHECK(withdrawn.isEmpty());
    }

    SECTION("the pane ended by itself")
    {
        auto const [hostWorkspace, hostTab, asked] = model.findSessionLeaf(split->modelSessionId());
        REQUIRE(asked != nullptr);
        model.closePane(hostWorkspace->id(), hostTab->id(), asked->id());
        CHECK(withdrawn.count() == 1);
        f.controller().confirmRequestedClose();
        CHECK_FALSE(f.isClosed(2));
    }
}

TEST_CASE("CloseQuestion.a window asks for all its tabs, unless the app quits", "[windowcontroller][close]")
{
    using Consent = contour::session::TerminalSessionManager::QuitConsent;
    auto const f = CloseFixture {};
    CHECK_FALSE(f.controller().askBeforeClosingWindow());

    f.run(0, "vim");
    CHECK(f.controller().askBeforeClosingWindow());
    CHECK(f.said("heading") == "Close this window?");

    f.app->manager().setQuitConsent(Consent::Given);
    CHECK_FALSE(f.controller().askBeforeClosingWindow());
    f.app->manager().setQuitConsent(Consent::None);
    CHECK(f.controller().askBeforeClosingWindow());
}

TEST_CASE("CloseQuestion.quitting asks once, and quits when told to", "[windowcontroller][close]")
{
    auto const f = CloseFixture {};
    auto quits = 0;
    auto const quit = [&quits] {
        ++quits;
    };
    CHECK(f.app->manager().askBeforeQuitting(quit) == CloseConfirmation::None);
    CHECK(quits == 0);

    f.run(0, "vim");
    CHECK(f.app->manager().askBeforeQuitting(quit) == CloseConfirmation::Ask);
    CHECK(f.asked->count() == 1);
    CHECK(f.said("acceptText") == "Quit");
    CHECK(quits == 0);
    f.controller().confirmRequestedClose();
    CHECK(quits == 1);
}

TEST_CASE("CloseQuestion.with only the quick terminal left, it asks whether to quit",
          "[windowcontroller][close]")
{
    using contour::platform::QuitOrigin;
    using contour::platform::QuitVerdict;
    auto owned = std::make_unique<contour::test::MockPtySessionFactory>();
    auto* const factory = owned.get();
    auto app = contour::test::TestApp { std::move(owned) };
    app.app().config().confirmClose = ConfirmClose::Running;
    auto& manager = app.manager();
    manager.stageWindowRole(contour::window::WindowRole::QuickTerminal);
    auto const quick = contour::test::ScopedController { manager };
    std::ignore = contour::test::createSessionTabs(manager, *quick, 1);
    REQUIRE(factory->createdPtys.size() == 1);
    REQUIRE(manager.applicationController() == nullptr);

    auto asked = QSignalSpy { &*quick, &WindowController::closeQuestionRequested };
    auto needed = QSignalSpy { &manager, &contour::session::TerminalSessionManager::panelNeeded };
    auto const quitFromMenu = [&app] {
        app.app().runMenuBarAction(contour::actions::Action { contour::actions::Quit {} },
                                   contour::command::ActionScope::Application);
    };

    SECTION("an idle shell is no reason to ask")
    {
        factory->createdPtys[0]->setForegroundProcessName("zsh");
        CHECK(app.app().decideQuit(QuitOrigin::User) == QuitVerdict::Proceed);
        quitFromMenu();
        CHECK(asked.isEmpty());
        CHECK(app.exitCodes() == std::vector<int> { 0 });
    }

    SECTION("a program is, and the quick terminal is shown to ask")
    {
        factory->createdPtys[0]->setForegroundProcessName("vim");
        CHECK_FALSE(manager.holdsQuitQuestion());
        CHECK(app.app().decideQuit(QuitOrigin::User) == QuitVerdict::Hold);
        CHECK(asked.count() == 1);
        CHECK(needed.count() == 1);
        // Nobody answered yes: going off the screen does not ask again, unless nothing runs any more.
        CHECK(manager.holdsQuitQuestion());
        factory->createdPtys[0]->setForegroundProcessName("zsh");
        CHECK_FALSE(manager.holdsQuitQuestion());

        factory->createdPtys[0]->setForegroundProcessName("vim");
        quitFromMenu();
        CHECK(asked.count() == 2);
        CHECK(app.exitCodes().empty());
        quick->confirmRequestedClose();
        CHECK(app.exitCodes() == std::vector<int> { 0 });
    }

    SECTION("the system is never kept waiting")
    {
        factory->createdPtys[0]->setForegroundProcessName("vim");
        CHECK(app.app().decideQuit(QuitOrigin::System) == QuitVerdict::Proceed);
        CHECK(asked.isEmpty());
        // The windows close next, and none asks.
        CHECK_FALSE(quick->askBeforeClosingWindow());
    }
}

TEST_CASE("CloseQuestion.what a daemon hosts lives on: closing its window and quitting ask nothing",
          "[windowcontroller][close]")
{
    auto owned = std::make_unique<contour::test::MockPtySessionFactory>();
    auto* const factory = owned.get();
    factory->reportedHosting = contour::session::SessionHosting::Remote;
    auto app = contour::test::TestApp { std::move(owned) };
    app.app().config().confirmClose = ConfirmClose::Running;
    auto const window = contour::test::ScopedController { app.manager() };
    auto const made = contour::test::createSessionTabs(app.manager(), *window, 1);
    REQUIRE(factory->createdPtys.size() == 1);
    factory->createdPtys[0]->setForegroundProcessName("vim");
    auto* const session = app.manager().sessionForId(made.sessions[0]);
    REQUIRE(session != nullptr);
    REQUIRE_FALSE(session->endsWithThisProcess());

    CHECK_FALSE(window->askBeforeClosingWindow());
    CHECK(app.manager().askBeforeQuitting([] {}) == CloseConfirmation::None);

    // Its tab does end there.
    auto asked = QSignalSpy { &*window, &WindowController::closeQuestionRequested };
    window->closeTabAtIndex(0);
    CHECK(asked.count() == 1);
}

TEST_CASE("CloseQuestion.never and sidebar close a busy tab unasked", "[windowcontroller][close]")
{
    for (auto const policy: { ConfirmClose::Never, ConfirmClose::Sidebar })
    {
        auto const f = CloseFixture { policy };
        f.run(1, "vim");
        CHECK_FALSE(f.controller().askBeforeClosingWindow());
        f.controller().closeTabAtIndex(1);
        CHECK(f.asked->isEmpty());
        CHECK(f.isClosed(1));
    }
}
