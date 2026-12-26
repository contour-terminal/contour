// SPDX-License-Identifier: Apache-2.0
#include <vtpty/ForegroundProcess.hpp>

#include <vtpty/ProgramName.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace vtpty
{

namespace
{
    /// The interactive shells, by programStem(): a shell waits for the command it runs, so the walk goes on
    /// below one. Not `wsl` (nor `wslhost`): it runs another system's programs, a relay rather than a shell,
    /// and is named as such.
    constexpr auto Shells = std::array<std::string_view, 14> {
        "bash", "cmd",        "csh",  "dash", "elvish", "fish",  "ksh",
        "nu",   "powershell", "pwsh", "sh",   "tcsh",   "xonsh", "zsh",
    };

    [[nodiscard]] bool isShell(std::string_view name) noexcept
    {
        return std::ranges::any_of(Shells,
                                   [name](std::string_view shell) { return isSameProgram(name, shell); });
    }

    /// Programs a terminal is started with that only relay a shell running elsewhere (on a Flatpak's host,
    /// in a WSL distribution), where its foreground cannot be asked for.
    constexpr auto Relays = std::array<std::string_view, 3> { "flatpak-spawn", "wsl", "wslhost" };

    [[nodiscard]] bool isRelay(std::string_view name) noexcept
    {
        return std::ranges::any_of(Relays,
                                   [name](std::string_view relay) { return isSameProgram(name, relay); });
    }

    /// What an option of a shell's command line does to its use.
    enum class OptionMeaning : uint8_t
    {
        Flag = 0,    ///< Nothing.
        TakesValue,  ///< The next argument is its value, and no script.
        RunsCommand, ///< The shell carries out a command and ends.
        KeepsPrompt, ///< The shell prompts, whatever else it was given.
        ReadsInput,  ///< The shell reads its commands from the terminal: what follows are their parameters.
    };

    /// An option written as a word, `--word` or, as some shells take it, `-word`.
    struct WordOption
    {
        std::string_view word;
        OptionMeaning meaning = OptionMeaning::Flag;
    };

    /// The words that mean something here, and those a single dash could make look like letters.
    constexpr auto WordOptions = std::array {
        WordOption { .word = "command", .meaning = OptionMeaning::RunsCommand },
        WordOption { .word = "commands", .meaning = OptionMeaning::RunsCommand },
        WordOption { .word = "config", .meaning = OptionMeaning::TakesValue },
        WordOption { .word = "env-config", .meaning = OptionMeaning::TakesValue },
        WordOption { .word = "execute", .meaning = OptionMeaning::TakesValue },
        WordOption { .word = "init-command", .meaning = OptionMeaning::TakesValue },
        WordOption { .word = "init-file", .meaning = OptionMeaning::TakesValue },
        WordOption { .word = "rc", .meaning = OptionMeaning::TakesValue },
        WordOption { .word = "rcfile", .meaning = OptionMeaning::TakesValue },
        WordOption { .word = "login", .meaning = OptionMeaning::Flag },
        WordOption { .word = "noediting", .meaning = OptionMeaning::Flag },
        WordOption { .word = "noprofile", .meaning = OptionMeaning::Flag },
        WordOption { .word = "norc", .meaning = OptionMeaning::Flag },
        WordOption { .word = "posix", .meaning = OptionMeaning::Flag },
        WordOption { .word = "restricted", .meaning = OptionMeaning::Flag },
    };

    /// An option written as a letter, which may stand with others behind one dash (`-lc`).
    struct LetterOption
    {
        std::string_view shell; ///< The shell that has it; empty for all.
        char letter = '\0';
        OptionMeaning meaning = OptionMeaning::Flag;
    };

    constexpr auto LetterOptions = std::array {
        LetterOption { .shell = "", .letter = 'c', .meaning = OptionMeaning::RunsCommand },
        LetterOption { .shell = "", .letter = 's', .meaning = OptionMeaning::ReadsInput },
        LetterOption { .shell = "", .letter = 'o', .meaning = OptionMeaning::TakesValue },
        LetterOption { .shell = "", .letter = 'O', .meaning = OptionMeaning::TakesValue },
        LetterOption { .shell = "fish", .letter = 'C', .meaning = OptionMeaning::TakesValue },
        LetterOption { .shell = "nu", .letter = 'e', .meaning = OptionMeaning::TakesValue },
    };

    /// An option of a shell that writes them in its own way, by how it starts, in lower case. The first row
    /// that matches counts.
    struct PrefixOption
    {
        std::string_view shell;
        std::string_view prefix;
        OptionMeaning meaning = OptionMeaning::Flag;
    };

    /// The shortest start of PowerShell's -NoExit that is not one of -NoLogo or -NoProfile too.
    constexpr auto NoExitPrefix = std::string_view { "-noexit" }.substr(0, 4);

    /// PowerShell takes any unambiguous start of a parameter's name; a script may also be named alone, which
    /// is not looked for, as the value of a parameter unknown here would be taken for one.
    constexpr auto PrefixOptions = std::array {
        PrefixOption { .shell = "cmd", .prefix = "/k", .meaning = OptionMeaning::KeepsPrompt },
        PrefixOption { .shell = "cmd", .prefix = "/c", .meaning = OptionMeaning::RunsCommand },
        PrefixOption { .shell = "cmd", .prefix = "/r", .meaning = OptionMeaning::RunsCommand },
        PrefixOption { .shell = "pwsh", .prefix = NoExitPrefix, .meaning = OptionMeaning::KeepsPrompt },
        PrefixOption { .shell = "pwsh", .prefix = "-config", .meaning = OptionMeaning::Flag },
        PrefixOption { .shell = "pwsh", .prefix = "-c", .meaning = OptionMeaning::RunsCommand },
        PrefixOption { .shell = "pwsh", .prefix = "-f", .meaning = OptionMeaning::RunsCommand },
        PrefixOption { .shell = "pwsh", .prefix = "-ec", .meaning = OptionMeaning::RunsCommand },
        PrefixOption { .shell = "pwsh", .prefix = "-en", .meaning = OptionMeaning::RunsCommand },
        PrefixOption { .shell = "powershell", .prefix = NoExitPrefix, .meaning = OptionMeaning::KeepsPrompt },
        PrefixOption { .shell = "powershell", .prefix = "-config", .meaning = OptionMeaning::Flag },
        PrefixOption { .shell = "powershell", .prefix = "-c", .meaning = OptionMeaning::RunsCommand },
        PrefixOption { .shell = "powershell", .prefix = "-f", .meaning = OptionMeaning::RunsCommand },
        PrefixOption { .shell = "powershell", .prefix = "-ec", .meaning = OptionMeaning::RunsCommand },
        PrefixOption { .shell = "powershell", .prefix = "-en", .meaning = OptionMeaning::RunsCommand },
    };

    [[nodiscard]] constexpr char lowered(char c) noexcept
    {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    }

    /// @return Whether @p argument starts with @p prefix, which is in lower case.
    [[nodiscard]] bool startsWithIgnoringCase(std::string_view argument, std::string_view prefix) noexcept
    {
        // Not std::ranges::starts_with, which libstdc++ 14 lacks.
        return argument.size() >= prefix.size()
               && std::ranges::equal(argument.substr(0, prefix.size()), prefix, {}, lowered);
    }

    /// shellUseOf() for a shell of PrefixOptions.
    /// @param shell The shell's name.
    /// @param options Its arguments, without its name.
    [[nodiscard]] ShellUse prefixShellUse(std::string_view shell, std::span<std::string const> options)
    {
        auto use = ShellUse::Prompt;
        for (auto const& option: options)
        {
            auto const row = std::ranges::find_if(PrefixOptions, [&](PrefixOption const& candidate) {
                return isSameProgram(shell, candidate.shell)
                       && startsWithIgnoringCase(option, candidate.prefix);
            });
            if (row == PrefixOptions.end())
                continue;
            if (row->meaning == OptionMeaning::KeepsPrompt)
                return ShellUse::Prompt;
            if (row->meaning == OptionMeaning::RunsCommand)
                use = ShellUse::Command;
        }
        return use;
    }

    /// @return What the letters @p letters, written behind one dash, mean to @p shell together.
    [[nodiscard]] OptionMeaning meaningOfLetters(std::string_view shell, std::string_view letters)
    {
        auto meaning = OptionMeaning::Flag;
        while (!letters.empty())
        {
            auto const letter = letters.front();
            letters.remove_prefix(1);
            auto const row = std::ranges::find_if(LetterOptions, [&](LetterOption const& candidate) {
                return candidate.letter == letter
                       && (candidate.shell.empty() || isSameProgram(shell, candidate.shell));
            });
            if (row == LetterOptions.end())
                continue;
            if (row->meaning == OptionMeaning::RunsCommand)
                return row->meaning;
            // A value may follow its letter at once (`-oemacs`), and then none of it is a letter.
            if (row->meaning == OptionMeaning::TakesValue)
                return letters.empty() ? row->meaning : meaning;
            meaning = row->meaning;
        }
        return meaning;
    }

    /// @return What @p option, which starts with a dash or a plus, means to @p shell.
    [[nodiscard]] OptionMeaning meaningOf(std::string_view shell, std::string_view option)
    {
        auto const isLong = option.starts_with("--");
        auto const word = option.substr(isLong ? 2 : 1);
        auto const equals = word.find('=');
        auto const row = std::ranges::find(WordOptions, word.substr(0, equals), &WordOption::word);
        if (row != WordOptions.end())
            // `--config=file` has its value with it.
            return row->meaning == OptionMeaning::TakesValue && equals != std::string_view::npos
                       ? OptionMeaning::Flag
                       : row->meaning;
        return isLong ? OptionMeaning::Flag : meaningOfLetters(shell, word);
    }

    /// @return The number whose bytes, the least significant first, @p image has at @p offset; nullopt past
    ///         its end.
    [[nodiscard]] std::optional<std::size_t> littleEndianAt(std::string_view image,
                                                            std::size_t offset,
                                                            std::size_t width) noexcept
    {
        if (offset > image.size() || image.size() - offset < width)
            return std::nullopt;
        auto value = std::size_t { 0 };
        for (auto const byte: image.substr(offset, width) | std::views::reverse)
            value = (value << 8U) | static_cast<uint8_t>(byte);
        return value;
    }

    /// @return The process foregroundProcessOf() names; nullptr when @p rootPid is not in @p processes.
    [[nodiscard]] ProcessEntry const* frontOf(std::span<ProcessEntry const> processes, uint32_t rootPid)
    {
        auto const root = std::ranges::find(processes, rootPid, &ProcessEntry::pid);
        if (root == processes.end())
            return nullptr;

        auto const* current = &*root;
        // Each step goes to a strictly newer process, so the walk ends; the bound guards a snapshot whose
        // times are all equal.
        for ([[maybe_unused]] auto const step: std::views::iota(size_t { 0 }, processes.size()))
        {
            if (!isShell(current->name))
                break;
            auto const isChild = [current](ProcessEntry const& entry) {
                return entry.parentPid == current->pid && entry.pid != current->pid && entry.creationTime != 0
                       && entry.creationTime > current->creationTime && entry.console == ConsoleUse::Attached;
            };
            auto children = processes | std::views::filter(isChild);
            auto const newest = std::ranges::max_element(children, {}, &ProcessEntry::creationTime);
            if (newest == children.end())
                break;
            current = &*newest;
        }
        return current;
    }
} // namespace

ShellUse shellUseOf(std::span<std::string const> arguments)
{
    if (arguments.empty())
        return ShellUse::Prompt;
    // A login shell's name starts with a dash.
    auto const named = std::string_view { arguments.front() };
    auto const shell = named.substr(named.starts_with('-') ? 1 : 0);
    auto const options = arguments.subspan(1);
    if (std::ranges::any_of(PrefixOptions,
                            [&](PrefixOption const& row) { return isSameProgram(shell, row.shell); }))
        return prefixShellUse(shell, options);

    auto operand = ShellUse::Command; // what an argument that is no option says: it is a script
    auto skipsValue = false;
    auto endsOptions = false;
    for (auto const& argument: options)
    {
        if (std::exchange(skipsValue, false))
            continue;
        auto const isOption = !endsOptions && (argument.starts_with('-') || argument.starts_with('+'));
        if (!isOption)
            return operand;
        if (argument == "-" || argument == "--")
        {
            endsOptions = true;
            continue;
        }
        switch (meaningOf(shell, argument))
        {
            case OptionMeaning::Flag:
            case OptionMeaning::KeepsPrompt: break;
            case OptionMeaning::TakesValue: skipsValue = true; break;
            case OptionMeaning::RunsCommand: return ShellUse::Command;
            case OptionMeaning::ReadsInput: operand = ShellUse::Prompt; break;
        }
    }
    return ShellUse::Prompt;
}

ConsoleUse consoleUseOf(std::string_view image) noexcept
{
    // The DOS header says where the PE signature is; the COFF file header follows it, then the optional
    // header, whose subsystem is at the same place in a 32-bit image and a 64-bit one.
    constexpr auto SignatureOffsetAt = std::size_t { 0x3C };
    constexpr auto Signature = std::string_view { "PE\0\0", 4 };
    constexpr auto FileHeaderSize = std::size_t { 20 };
    constexpr auto SubsystemAt = std::size_t { 68 };
    constexpr auto WindowsGraphical = std::size_t { 2 };

    if (!image.starts_with("MZ"))
        return ConsoleUse::Attached;
    auto const signatureAt = littleEndianAt(image, SignatureOffsetAt, 4);
    if (!signatureAt || *signatureAt > image.size() || !image.substr(*signatureAt).starts_with(Signature))
        return ConsoleUse::Attached;
    auto const subsystem =
        littleEndianAt(image, *signatureAt + Signature.size() + FileHeaderSize + SubsystemAt, 2);
    return subsystem == WindowsGraphical ? ConsoleUse::Graphical : ConsoleUse::Attached;
}

ForegroundActivity foregroundActivityOf(ForegroundLeader leader,
                                        std::optional<std::string> name,
                                        std::string_view loginShell,
                                        ShellUse use)
{
    switch (leader)
    {
        case ForegroundLeader::Unknown: break;
        case ForegroundLeader::Other:
            return { .state = ForegroundState::Running, .program = std::move(name).value_or(std::string {}) };
        case ForegroundLeader::Spawned: {
            // A platform that names no process still tells the terminal's own one: nearly always its shell.
            if (!name)
                return { .state = ForegroundState::Idle, .program = {} };
            if (isRelay(*name))
                break;
            // A login shell's argv[0] starts with a dash, which some systems report as the name.
            auto const shown = std::string_view { *name }.substr(name->starts_with('-') ? 1 : 0);
            auto const isPromptingShell =
                use == ShellUse::Prompt && (isShell(shown) || isSameProgram(shown, loginShell));
            if (isPromptingShell)
                return { .state = ForegroundState::Idle, .program = {} };
            return { .state = ForegroundState::Running, .program = *std::move(name) };
        }
    }
    return {};
}

std::optional<std::string> foregroundProcessOf(std::span<ProcessEntry const> processes, uint32_t rootPid)
{
    auto const* const front = frontOf(processes, rootPid);
    if (front == nullptr)
        return std::nullopt;
    return front->name;
}

ForegroundActivity foregroundActivityIn(std::span<ProcessEntry const> processes,
                                        uint32_t rootPid,
                                        ShellUse use)
{
    auto const* const front = frontOf(processes, rootPid);
    if (front == nullptr)
        return {};
    auto const leader =
        front->pid == rootPid || isShell(front->name) ? ForegroundLeader::Spawned : ForegroundLeader::Other;
    return foregroundActivityOf(leader, front->name, {}, use);
}

} // namespace vtpty
