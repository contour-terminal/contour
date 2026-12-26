// SPDX-License-Identifier: Apache-2.0
//
// Picking a console's foreground process from a process-table snapshot -- the job leader below the shells --
// the decision Process makes on Windows, tested on every platform; and the program-name comparison it uses.

#include <vtpty/ForegroundProcess.hpp>
#include <vtpty/ProgramName.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using vtpty::foregroundProcessOf;
using vtpty::ProcessEntry;

TEST_CASE("foregroundProcessOf.an_idle_shell_is_in_front", "[vtpty][foreground]")
{
    auto const processes = std::vector<ProcessEntry> {
        { .pid = 4, .parentPid = 0, .creationTime = 1, .name = "System" },
        { .pid = 100, .parentPid = 50, .creationTime = 10, .name = "pwsh.exe" },
    };
    CHECK(foregroundProcessOf(processes, 100) == "pwsh.exe");
}

TEST_CASE("foregroundProcessOf.the_command_a_shell_runs", "[vtpty][foreground]")
{
    // pwsh runs cmd, which runs ping; a background job older than cmd is not in front.
    auto const processes = std::vector<ProcessEntry> {
        { .pid = 300, .parentPid = 200, .creationTime = 30, .name = "PING.EXE" },
        { .pid = 100, .parentPid = 50, .creationTime = 10, .name = "pwsh.exe" },
        { .pid = 150, .parentPid = 100, .creationTime = 15, .name = "job.exe" },
        { .pid = 200, .parentPid = 100, .creationTime = 20, .name = "cmd.exe" },
    };
    CHECK(foregroundProcessOf(processes, 100) == "PING.EXE");
}

TEST_CASE("foregroundProcessOf.a_relay_is_named_not_what_it_runs", "[vtpty][foreground]")
{
    // ssh with a ProxyCommand: the proxy is ssh's child, and ssh -- a relay -- leads the job, as on POSIX.
    auto const processes = std::vector<ProcessEntry> {
        { .pid = 100, .parentPid = 50, .creationTime = 10, .name = "pwsh.exe" },
        { .pid = 200, .parentPid = 100, .creationTime = 20, .name = "ssh.exe" },
        { .pid = 300, .parentPid = 200, .creationTime = 30, .name = "nc.exe" },
    };
    CHECK(foregroundProcessOf(processes, 100) == "ssh.exe");
}

TEST_CASE("foregroundProcessOf.through_nested_shells", "[vtpty][foreground]")
{
    auto const processes = std::vector<ProcessEntry> {
        { .pid = 100, .parentPid = 50, .creationTime = 10, .name = "cmd.exe" },
        { .pid = 200, .parentPid = 100, .creationTime = 20, .name = "PowerShell.EXE" },
        { .pid = 300, .parentPid = 200, .creationTime = 30, .name = "ssh.exe" },
        { .pid = 400, .parentPid = 300, .creationTime = 40, .name = "ssh.exe" },
    };
    CHECK(foregroundProcessOf(processes, 100) == "ssh.exe");
    // Without the command, the inner shell is in front.
    CHECK(foregroundProcessOf(std::span { processes }.first(2), 100) == "PowerShell.EXE");
}

TEST_CASE("foregroundProcessOf.a_batch_wrapper_names_what_it_runs", "[vtpty][foreground]")
{
    // `npm` is npm.cmd, which cmd runs: cmd is a shell, so the walk names the node it starts. POSIX names
    // the leader `npm`; the pane header says `node.exe` here.
    auto const processes = std::vector<ProcessEntry> {
        { .pid = 100, .parentPid = 50, .creationTime = 10, .name = "pwsh.exe" },
        { .pid = 200, .parentPid = 100, .creationTime = 20, .name = "cmd.exe" },
        { .pid = 300, .parentPid = 200, .creationTime = 30, .name = "node.exe" },
    };
    CHECK(foregroundProcessOf(processes, 100) == "node.exe");
}

TEST_CASE("foregroundProcessOf.a_session_that_runs_no_shell", "[vtpty][foreground]")
{
    // A profile that runs a program directly: it leads, whatever it starts.
    auto const processes = std::vector<ProcessEntry> {
        { .pid = 100, .parentPid = 50, .creationTime = 10, .name = "claude.exe" },
        { .pid = 200, .parentPid = 100, .creationTime = 20, .name = "bash.exe" },
    };
    CHECK(foregroundProcessOf(processes, 100) == "claude.exe");
}

TEST_CASE("foregroundProcessOf.a_reused_parent_id_is_no_child", "[vtpty][foreground]")
{
    // Process 100's id was its parent's too, before that one ended: it is older than the shell, so no child.
    auto const processes = std::vector<ProcessEntry> {
        { .pid = 7, .parentPid = 100, .creationTime = 5, .name = "orphan.exe" },
        { .pid = 100, .parentPid = 50, .creationTime = 10, .name = "pwsh.exe" },
    };
    CHECK(foregroundProcessOf(processes, 100) == "pwsh.exe");
}

TEST_CASE("foregroundProcessOf.a_child_of_unknown_age_is_not_followed", "[vtpty][foreground]")
{
    auto const processes = std::vector<ProcessEntry> {
        { .pid = 100, .parentPid = 50, .creationTime = 10, .name = "pwsh.exe" },
        { .pid = 200, .parentPid = 100, .creationTime = 0, .name = "protected.exe" },
    };
    CHECK(foregroundProcessOf(processes, 100) == "pwsh.exe");
}

TEST_CASE("foregroundProcessOf.a_cycle_of_equal_times_ends", "[vtpty][foreground]")
{
    // Snapshots are not atomic: whatever they say, the walk ends.
    auto const processes = std::vector<ProcessEntry> {
        { .pid = 100, .parentPid = 200, .creationTime = 10, .name = "sh" },
        { .pid = 200, .parentPid = 100, .creationTime = 10, .name = "bash" },
        { .pid = 300, .parentPid = 300, .creationTime = 20, .name = "zsh" },
    };
    CHECK(foregroundProcessOf(processes, 100) == "sh");
    CHECK(foregroundProcessOf(processes, 300) == "zsh");
}

TEST_CASE("foregroundProcessOf.an_ended_shell_names_nothing", "[vtpty][foreground]")
{
    auto const processes = std::vector<ProcessEntry> {
        { .pid = 4, .parentPid = 0, .creationTime = 1, .name = "System" },
    };
    CHECK_FALSE(foregroundProcessOf(processes, 100).has_value());
    CHECK_FALSE(foregroundProcessOf({}, 100).has_value());
}

TEST_CASE("foregroundActivityOf.an_idle_shell_is_the_one_the_terminal_started", "[vtpty][foreground]")
{
    using vtpty::ForegroundActivity;
    using vtpty::foregroundActivityOf;
    using vtpty::ForegroundLeader;
    using vtpty::ForegroundState;

    auto const idle = ForegroundActivity { .state = ForegroundState::Idle, .program = {} };
    auto const running = [](std::string program) {
        return ForegroundActivity { .state = ForegroundState::Running, .program = std::move(program) };
    };

    CHECK(foregroundActivityOf(ForegroundLeader::Spawned, "zsh", "/bin/zsh") == idle);
    CHECK(foregroundActivityOf(ForegroundLeader::Spawned, "-bash", "") == idle);
    CHECK(foregroundActivityOf(ForegroundLeader::Spawned, std::nullopt, "/bin/zsh") == idle);
    // A login shell this build does not list.
    CHECK(foregroundActivityOf(ForegroundLeader::Spawned, "oil", "/usr/local/bin/oil") == idle);
    CHECK(foregroundActivityOf(ForegroundLeader::Spawned, "oil", "") == running("oil"));

    // `contour vim`: the terminal's own process, and no shell.
    CHECK(foregroundActivityOf(ForegroundLeader::Spawned, "vim", "/bin/zsh") == running("vim"));
    CHECK(foregroundActivityOf(ForegroundLeader::Other, "ssh", "/bin/zsh") == running("ssh"));
    // A script is named by its interpreter, the very shell that runs it.
    CHECK(foregroundActivityOf(ForegroundLeader::Other, "zsh", "/bin/zsh") == running("zsh"));
    CHECK(foregroundActivityOf(ForegroundLeader::Other, std::nullopt, "/bin/zsh") == running(""));

    // What runs behind a relay cannot be told from here.
    CHECK(foregroundActivityOf(ForegroundLeader::Spawned, "flatpak-spawn", "") == ForegroundActivity {});
    CHECK(foregroundActivityOf(ForegroundLeader::Spawned, "wsl.exe", "") == ForegroundActivity {});
    CHECK(foregroundActivityOf(ForegroundLeader::Unknown, "zsh", "/bin/zsh") == ForegroundActivity {});
}

TEST_CASE("foregroundActivityIn.a_shell_without_a_child_is_idle_however_deep", "[vtpty][foreground]")
{
    using vtpty::ForegroundActivity;
    using vtpty::foregroundActivityIn;
    using vtpty::ForegroundState;

    // Git for Windows: its bash.exe starts another one.
    auto processes = std::vector<ProcessEntry> {
        { .pid = 100, .parentPid = 1, .creationTime = 10, .name = "bash.exe" },
        { .pid = 200, .parentPid = 100, .creationTime = 20, .name = "bash.exe" },
    };
    CHECK(foregroundActivityIn(processes, 100).state == ForegroundState::Idle);

    processes.push_back({ .pid = 300, .parentPid = 200, .creationTime = 30, .name = "vim.exe" });
    CHECK(foregroundActivityIn(processes, 100)
          == ForegroundActivity { .state = ForegroundState::Running, .program = "vim.exe" });

    // wsl typed at a prompt is a program; as the terminal's own process it hides what runs behind it.
    processes.back().name = "wsl.exe";
    CHECK(foregroundActivityIn(processes, 100).state == ForegroundState::Running);
    CHECK(foregroundActivityIn(processes, 300).state == ForegroundState::Unknown);

    CHECK(foregroundActivityIn(processes, 7).state == ForegroundState::Unknown);
}

TEST_CASE("shellUseOf.a_command_or_a_script_leaves_no_prompt", "[vtpty][foreground]")
{
    using vtpty::ShellUse;
    using vtpty::shellUseOf;

    struct Row
    {
        std::vector<std::string> arguments;
        ShellUse use;
    };
    auto const rows = std::vector<Row> {
        { .arguments = {}, .use = ShellUse::Prompt },
        { .arguments = { "-zsh" }, .use = ShellUse::Prompt },
        { .arguments = { "/bin/bash", "--login", "-i" }, .use = ShellUse::Prompt },
        { .arguments = { "bash", "--rcfile", "/etc/contour.rc" }, .use = ShellUse::Prompt },
        { .arguments = { "bash", "-norc", "-O", "extglob", "+o", "history" }, .use = ShellUse::Prompt },
        { .arguments = { "zsh", "-oemacs", "-o", "autocd" }, .use = ShellUse::Prompt },
        { .arguments = { "bash", "-s", "first", "second" }, .use = ShellUse::Prompt },
        { .arguments = { "fish", "-C", "set x 1" }, .use = ShellUse::Prompt },
        { .arguments = { "fish", "--init-command=set x 1" }, .use = ShellUse::Prompt },
        { .arguments = { "nu", "-e", "ls", "--config", "/etc/nu" }, .use = ShellUse::Prompt },
        { .arguments = { "elvish", "-rc", "/etc/rc.elv" }, .use = ShellUse::Prompt },

        { .arguments = { "bash", "-c", "make; ./deploy" }, .use = ShellUse::Command },
        { .arguments = { "-bash", "-lc", "make" }, .use = ShellUse::Command },
        { .arguments = { "bash", "-e", "./build.sh" }, .use = ShellUse::Command },
        { .arguments = { "bash", "-eo", "pipefail", "./build.sh" }, .use = ShellUse::Command },
        { .arguments = { "bash", "--", "-odd-name.sh" }, .use = ShellUse::Command },
        { .arguments = { "/bin/sh", "./build.sh", "-s" }, .use = ShellUse::Command },
        { .arguments = { "fish", "--command=make" }, .use = ShellUse::Command },
        { .arguments = { "nu", "--commands", "ls" }, .use = ShellUse::Command },

        { .arguments = { "cmd.exe" }, .use = ShellUse::Prompt },
        { .arguments = { "cmd.exe", "/K", "vcvars64.bat" }, .use = ShellUse::Prompt },
        { .arguments = { "cmd.exe", "/d", "/C", "build.bat" }, .use = ShellUse::Command },
        { .arguments = { "pwsh.exe", "-NoLogo", "-ExecutionPolicy", "Bypass" }, .use = ShellUse::Prompt },
        { .arguments = { "pwsh.exe", "-NoExit", "-Command", "ls" }, .use = ShellUse::Prompt },
        { .arguments = { "pwsh.exe", "-Command", "ls", "-NoExit" }, .use = ShellUse::Prompt },
        { .arguments = { "pwsh.exe", "-NoE", "-Command", "ls" }, .use = ShellUse::Prompt },
        { .arguments = { "powershell.exe", "-NoEx", "-Command", "ls" }, .use = ShellUse::Prompt },
        { .arguments = { "pwsh.exe", "-NoP", "-Command", "ls" }, .use = ShellUse::Command },
        { .arguments = { "PowerShell.EXE", "-File", "build.ps1" }, .use = ShellUse::Command },
    };
    for (auto const& row: rows)
    {
        for (auto const& argument: row.arguments)
            UNSCOPED_INFO(argument);
        CHECK(shellUseOf(row.arguments) == row.use);
    }
}

TEST_CASE("foregroundActivityOf.a_shell_carrying_out_a_command_is_not_idle", "[vtpty][foreground]")
{
    using vtpty::ForegroundActivity;
    using vtpty::foregroundActivityIn;
    using vtpty::foregroundActivityOf;
    using vtpty::ForegroundLeader;
    using vtpty::ForegroundState;
    using vtpty::ShellUse;

    // `bash -c 'make; ./deploy'` has no job control, so the terminal's own process stays in front.
    auto const running = ForegroundActivity { .state = ForegroundState::Running, .program = "bash" };
    CHECK(foregroundActivityOf(ForegroundLeader::Spawned, "bash", "/bin/bash", ShellUse::Command) == running);

    // Git's bash.exe starts the bash.exe that carries the command out.
    auto const processes = std::vector<ProcessEntry> {
        { .pid = 100, .parentPid = 1, .creationTime = 10, .name = "bash" },
        { .pid = 200, .parentPid = 100, .creationTime = 20, .name = "bash" },
    };
    CHECK(foregroundActivityIn(processes, 100, ShellUse::Command) == running);
}

TEST_CASE("foregroundActivityIn.a_graphical_program_leaves_the_shell_idle", "[vtpty][foreground]")
{
    using vtpty::ConsoleUse;
    using vtpty::foregroundActivityIn;
    using vtpty::ForegroundState;

    // `notepad` typed at a prompt: it stays the shell's child, but the prompt is back at once.
    auto processes = std::vector<ProcessEntry> {
        { .pid = 100, .parentPid = 1, .creationTime = 10, .name = "cmd.exe" },
        { .pid = 200,
          .parentPid = 100,
          .creationTime = 20,
          .name = "notepad.exe",
          .console = ConsoleUse::Graphical },
    };
    CHECK(foregroundActivityIn(processes, 100).state == ForegroundState::Idle);

    // An older console program is still in front, whatever was opened after it.
    processes.push_back({ .pid = 300, .parentPid = 100, .creationTime = 15, .name = "ping.exe" });
    CHECK(foregroundActivityIn(processes, 100).program == "ping.exe");
}

TEST_CASE("consoleUseOf.reads_the_subsystem", "[vtpty][foreground]")
{
    using vtpty::ConsoleUse;
    using vtpty::consoleUseOf;

    auto const imageOf = [](char subsystem) {
        constexpr auto SignatureAt = std::size_t { 0x80 };
        auto image = std::string(512, '\0');
        image.replace(0, 2, "MZ");
        image[0x3C] = static_cast<char>(SignatureAt);
        image.replace(SignatureAt, 2, "PE");
        image[SignatureAt + 4 + 20 + 68] = subsystem;
        return image;
    };
    CHECK(consoleUseOf(imageOf('\2')) == ConsoleUse::Graphical);
    CHECK(consoleUseOf(imageOf('\3')) == ConsoleUse::Attached);

    // Cut short, or no image at all.
    CHECK(consoleUseOf(std::string_view { imageOf('\2') }.substr(0, 0x90)) == ConsoleUse::Attached);
    CHECK(consoleUseOf("MZ") == ConsoleUse::Attached);
    CHECK(consoleUseOf("#!/bin/sh") == ConsoleUse::Attached);
    CHECK(consoleUseOf("") == ConsoleUse::Attached);
}

TEST_CASE("ProgramName.isSameProgram", "[vtpty][foreground]")
{
    using vtpty::isSameProgram;
    using vtpty::programStem;
    CHECK(programStem("C:\\Windows\\System32\\OpenSSH\\ssh.exe") == "ssh");
    CHECK(programStem("/usr/bin/ssh") == "ssh");
    CHECK(programStem("PING.EXE") == "PING");
    CHECK(programStem(".exe").empty());
    CHECK(isSameProgram("pwsh", "pwsh.exe"));
    CHECK(isSameProgram("PING.EXE", "ping"));
    CHECK(isSameProgram("C:/Program Files/PuTTY/plink.exe", "plink"));
    CHECK(isSameProgram("zsh", "zsh"));
    CHECK_FALSE(isSameProgram("zsh", "bash"));
    CHECK_FALSE(isSameProgram("ssh", "ssh.exe.bak"));
    CHECK_FALSE(isSameProgram("", ".exe"));
    CHECK_FALSE(isSameProgram("", ""));
}
