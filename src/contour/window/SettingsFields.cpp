// SPDX-License-Identifier: Apache-2.0
#include <contour/command/Shortcut.hpp>
#include <contour/config/FileOpenerTemplate.hpp>
#include <contour/config/GlobalOverrides.hpp>
#include <contour/config/HotkeyChord.hpp>
#include <contour/config/ProfileEnvironment.hpp>
#include <contour/platform/QtPath.hpp>
#include <contour/window/SettingsFields.hpp>

#include <vtbackend/core/ColorPalette.hpp>
#include <vtbackend/core/CommandBlockOutcome.hpp>
#include <vtbackend/links/LinkMatcher.hpp>
#include <vtbackend/links/LinkPatterns.hpp>
#include <vtbackend/links/ScanText.hpp>
#include <vtbackend/screen/GutterSettings.hpp>
#include <vtbackend/screen/StatusLineBuilder.hpp>
#include <vtbackend/shell/Folding.hpp>
#include <vtbackend/shell/ScrollbarMarks.hpp>
#include <vtbackend/shell/StickyHeader.hpp>

#include <vtpty/CommandLine.hpp>
#include <vtpty/Process.hpp>

#include <text_shaper/Font.hpp>

#include <core/Assert.hpp>
#include <core/Utf8Path.hpp>
#include <core/Utils.hpp>
#include <core/log/LogStore.hpp>

#include <yaml-cpp/yaml.h>

#include <QtCore/QStringList>
#include <QtCore/QVariantMap>
#include <QtGui/QColor>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <format>
#include <functional>
#include <iterator>
#include <limits>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace contour::window::fields
{

using config::TerminalProfile;
using namespace std::string_view_literals;

namespace
{
    /// Builds a bool profile-field descriptor.
    /// @param accessor Returns the bool the row edits, of a const and a non-const profile alike: a bool
    ///                 ConfigEntry's value, or a bool member of a struct-valued one.
    /// @return The descriptor.
    template <typename Accessor>
    ProfileFieldDescriptor boolField(QString key, QString label, QString help, Accessor accessor)
    {
        return { std::move(key),
                 std::move(label),
                 std::move(help),
                 SettingsValueType::Bool,
                 [accessor](TerminalProfile const& p) { return QVariant(accessor(p)); },
                 [accessor](TerminalProfile& p, QVariant const& v) { accessor(p) = v.toBool(); } };
    }

    /// Builds one `scrollbar.marks` source as a checkbox. The YAML list holds the sources that are on,
    /// so the row is "is this source in the list" -- one checkbox per source rather than a list editor,
    /// because the list is a set of known values, not free text.
    /// @param source The source this row switches.
    /// @return The descriptor.
    ProfileFieldDescriptor scrollbarMarkField(QString key,
                                              QString label,
                                              QString help,
                                              vtbackend::ScrollbarMarkSource source)
    {
        return { std::move(key),
                 std::move(label),
                 std::move(help),
                 SettingsValueType::Bool,
                 [source](TerminalProfile const& p) {
                     return QVariant(p.scrollbar.value().marks.test(source));
                 },
                 [source](TerminalProfile& p, QVariant const& v) {
                     auto& marks = p.scrollbar.value().marks;
                     if (v.toBool())
                         marks.enable(source);
                     else
                         marks.disable(source);
                 } };
    }

    /// The configuration tokens of every value of configuration enum @p Enum, in table order.
    template <typename Enum>
    [[nodiscard]] QStringList configEnumTokens()
    {
        auto tokens = QStringList {};
        for (auto const& info: config::configEnumValues<Enum>())
            tokens.push_back(toQString(info.token));
        return tokens;
    }

    /// The labels of every value of configuration enum @p Enum, in table order.
    template <typename Enum>
    [[nodiscard]] QStringList configEnumLabels()
    {
        auto labels = QStringList {};
        for (auto const& info: config::configEnumValues<Enum>())
            labels.push_back(toQString(info.label));
        return labels;
    }

    /// A fraction of one shown as a whole percentage, on a slider.
    constexpr auto PercentRange =
        NumberRange { .min = 0.0, .max = 1.0, .step = 0.01, .decimals = 0, .unit = NumberUnit::Percent };

    /// No bound below or above.
    constexpr auto Unbounded = std::numeric_limits<double>::infinity();

    /// A whole number in @p unit from @p lowest up, without a bound above.
    [[nodiscard]] constexpr NumberRange countFrom(double lowest, NumberUnit unit) noexcept
    {
        return NumberRange { .min = lowest, .max = Unbounded, .step = 1.0, .decimals = 0, .unit = unit };
    }

    /// A colour spelled "#rgb" or "#rrggbb", as the colour well's hex field takes it.
    /// @return The colour, or nullopt for anything else.
    [[nodiscard]] std::optional<vtbackend::RGBColor> parseHexColor(QString const& text)
    {
        constexpr auto ShortLength = 4; // "#rgb"
        constexpr auto LongLength = 7;  // "#rrggbb"
        auto const isHexDigit = [](QChar ch) {
            return ch.isDigit() || QStringLiteral("abcdefABCDEF").contains(ch);
        };
        if (!text.startsWith(u'#') || (text.size() != ShortLength && text.size() != LongLength)
            || !std::ranges::all_of(text.sliced(1), isHexDigit))
            return std::nullopt;
        auto const color = QColor::fromString(text);
        return vtbackend::RGBColor { static_cast<uint8_t>(color.red()),
                                     static_cast<uint8_t>(color.green()),
                                     static_cast<uint8_t>(color.blue()) };
    }

    /// Every cursor shape paired with the token a configuration file names it by.
    ///
    /// Mirrors what vtbackend::makeCursorShape() accepts. It is spelled out here rather than derived
    /// from that function because the function only parses -- it maps a token to a shape and throws on
    /// anything else, so it can neither name a shape nor list the shapes a combo box should offer.
    constexpr auto CursorShapeNames = std::array {
        std::pair { "block"sv, vtbackend::CursorShape::Block },
        std::pair { "rectangle"sv, vtbackend::CursorShape::Rectangle },
        std::pair { "underscore"sv, vtbackend::CursorShape::Underscore },
        std::pair { "bar"sv, vtbackend::CursorShape::Bar },
    };

    /// One of the profile's `history:` depths, in the configuration's own `-1 == unlimited` spelling.
    ///
    /// A pointer-to-member rather than a getter/setter pair, because the two rows this builds differ
    /// in nothing else: written out by hand they were character-for-character identical but for the
    /// field name, and a third depth tomorrow would have been a third copy of the same encoding.
    ///
    /// -1 in both directions, matching what the HistoryConfig writer emits, so what the page shows is
    /// what the file holds. Mapping Infinite to 0 on the way out while reading 0 back as LineCount(0)
    /// -- as this once did -- displayed unlimited scrollback as "0" and then turned it into literally
    /// no scrollback the first time the field was touched.
    ProfileFieldDescriptor historyLimitField(QString key,
                                             QString label,
                                             QString help,
                                             vtbackend::MaxHistoryLineCount config::HistoryConfig::* field)
    {
        return { std::move(key),
                 std::move(label),
                 std::move(help),
                 SettingsValueType::Int,
                 [field](TerminalProfile const& p) {
                     auto const& limit = p.history.value().*field;
                     if (auto const* lineCount = std::get_if<vtbackend::LineCount>(&limit))
                         return QVariant(static_cast<int>(unbox(*lineCount)));
                     return QVariant(-1);
                 },
                 [field](TerminalProfile& p, QVariant const& v) {
                     auto history = p.history.value();
                     auto const lines = v.toInt();
                     if (lines < 0)
                         history.*field = vtbackend::Infinite {};
                     else
                         history.*field = vtbackend::LineCount(lines);
                     p.history = history;
                 },
                 {},
                 {},
                 {},
                 // -1 is unlimited, the floor.
                 countFrom(-1.0, NumberUnit::Lines) };
    }

    /// enumField() for an enum that already has a ConfigEnum table.
    ///
    /// The overload below takes the token/value pairs by hand, which for a table-backed enum means
    /// spelling every value a second time, in a file that no test compares against the table. This
    /// one reads the table, so adding a value stays what ConfigEnum.hpp promises it is: adding a row.
    template <typename Enum, typename Getter, typename Setter>
    ProfileFieldDescriptor enumFieldFromTable(
        QString key, QString label, QString help, Getter getter, Setter setter)
    {
        return { std::move(key),
                 std::move(label),
                 std::move(help),
                 SettingsValueType::Enum,
                 [getter](TerminalProfile const& p) -> QVariant {
                     return QVariant(toQString(config::configEnumToken(getter(p))));
                 },
                 [setter](TerminalProfile& p, QVariant const& v) {
                     if (auto const value = config::configEnumFromToken<Enum>(v.toString().toStdString()))
                         setter(p, *value);
                 },
                 configEnumTokens<Enum>(),
                 {},
                 configEnumLabels<Enum>() };
    }

    /// One command-line word as shellSplit() reads it back: bare where nothing in it needs quoting,
    /// else double-quoted with `\\` and `\"` escaped.
    [[nodiscard]] std::string quotedWord(std::string_view word)
    {
        auto const needsQuotes = word.empty() || std::ranges::any_of(word, [](char ch) {
                                     return ch == ' ' || ch == '\t' || ch == '"' || ch == '\'' || ch == '\\';
                                 });
        if (!needsQuotes)
            return std::string { word };
        auto quoted = std::string { '"' };
        for (auto const ch: word)
        {
            if (ch == '"' || ch == '\\')
                quoted += '\\';
            quoted += ch;
        }
        quoted += '"';
        return quoted;
    }

    /// A shell's arguments as the one line the Arguments row edits.
    [[nodiscard]] QString joinedArguments(std::vector<std::string> const& arguments)
    {
        auto line = std::string {};
        for (auto const& argument: arguments)
        {
            if (!line.empty())
                line += ' ';
            line += quotedWord(argument);
        }
        return toQString(line);
    }

    /// A shell's initial working directory as the row shows it: `~` for the home directory.
    [[nodiscard]] QString shownWorkingDirectory(std::filesystem::path const& directory)
    {
        auto const spelled = config::spelledWorkingDirectory(directory);
        return spelled == "\"~\"" ? QStringLiteral("~") : toQString(spelled);
    }

    /// The working directory a row's text names; empty text and `~` name the home directory.
    [[nodiscard]] std::filesystem::path workingDirectoryNamed(std::string const& text)
    {
        return core::homeResolvedPath(text.empty() ? "~" : text, vtpty::Process::homeDirectory())
            .value_or(std::filesystem::path {});
    }

    /// What an option a token-to-value table names reads as: the token with its words spaced and its first
    /// letter capitalised (`dotted-underline` reads "Dotted underline"), so a hand-made table shows labels as
    /// a ConfigEnum table does, not the configuration's own spelling.
    /// @param token The configuration token.
    /// @return Its label.
    [[nodiscard]] QString tokenLabel(std::string_view token)
    {
        auto label = toQString(token);
        label.replace(QLatin1Char('-'), QLatin1Char(' '));
        if (!label.isEmpty())
            label[0] = label[0].toUpper();
        return label;
    }

    /// Builds an enum profile-field descriptor from a token-to-value table.
    ///
    /// The combo-box options, the getter's display token and the setter's parse are all derived from
    /// @p mappings, so the set of values a user can pick and the set the setter understands cannot drift
    /// apart. Both halves used to be written out by hand -- an option list beside a chain of string
    /// comparisons -- while the getter derived its token from `std::format`, a third spelling again:
    /// the formatters render values for people ("host writable", "Logical", "Bold"), not as the tokens
    /// this option list and the config grammar use. A `Decorator` field would have shown nothing
    /// selected, because "dotted-underline" lowercases to itself but "DottedUnderline" does not.
    /// One value of a hand-listed enum row: its configuration token, and what it reads as where tokenLabel()
    /// would misspell it (`vt100` is "VT100", never "Vt100").
    template <typename Enum>
    struct TokenOption
    {
        std::string_view token {}; ///< The configuration's spelling, stored and parsed.
        Enum value {};             ///< The value it names.
        std::string_view label {}; ///< What it reads as; empty: tokenLabel() of @ref token.
    };

    template <typename Enum, size_t N, typename Getter, typename Setter>
    ProfileFieldDescriptor enumField(QString key,
                                     QString label,
                                     QString help,
                                     std::array<TokenOption<Enum>, N> mappings,
                                     Getter getter,
                                     Setter setter)
    {
        auto options = QStringList {};
        auto labels = QStringList {};
        for (auto const& option: mappings)
        {
            options.push_back(toQString(option.token));
            labels.push_back(option.label.empty() ? tokenLabel(option.token) : toQString(option.label));
        }

        return { .key = std::move(key),
                 .label = std::move(label),
                 .help = std::move(help),
                 .type = SettingsValueType::Enum,
                 .get = [mappings, getter](TerminalProfile const& p) -> QVariant {
                     auto const current = getter(p);
                     for (auto const& option: mappings)
                         if (option.value == current)
                             return QVariant(toQString(option.token));
                     // A value this table has no token for cannot be shown in the combo box; an empty
                     // string leaves it unselected rather than silently displaying a neighbour's token.
                     return QVariant { QString {} };
                 },
                 .set =
                     [mappings, setter](TerminalProfile& p, QVariant const& v) {
                         auto const token = v.toString().toStdString();
                         for (auto const& option: mappings)
                             if (option.token == token)
                             {
                                 setter(p, option.value);
                                 return;
                             }
                     },
                 .options = std::move(options),
                 .optionLabels = std::move(labels) };
    }

    /// enumField() for a table of token-to-value pairs, each labelled by tokenLabel().
    template <typename Enum, size_t N, typename Getter, typename Setter>
    ProfileFieldDescriptor enumField(QString key,
                                     QString label,
                                     QString help,
                                     std::array<std::pair<std::string_view, Enum>, N> const& mappings,
                                     Getter getter,
                                     Setter setter)
    {
        auto options = std::array<TokenOption<Enum>, N> {};
        for (auto const [index, mapping]: core::views::enumerate(mappings))
            options.at(static_cast<std::size_t>(index)) = { .token = mapping.first, .value = mapping.second };
        return enumField(std::move(key), std::move(label), std::move(help), options, getter, setter);
    }

} // namespace

/// The editable scalar profile fields, in the groups the settings page shows them under.
///
/// Data-driven twice over: it grows one row at a time toward full parity without touching any other
/// code (the page renders each row by its `type`), and a row's section is the group it sits in (the
/// page renders one collapsible card per group). Nothing here knows what a section looks like, and
/// nothing in QML knows which fields belong together.
std::vector<ProfileFieldGroup> const& profileFieldGroups()
{
    using vtbackend::CursorShape;
    using vtbackend::LineCount;
    using vtbackend::LineOffset;
    using Ms = std::chrono::milliseconds;
    static auto const groups = std::vector<ProfileFieldGroup> {
        { SettingsGroup::ProfileShell,
          {
              { "shell",
                "Program",
                "The program this profile runs, or a command line such as 'zsh -l'. A login shell is "
                "asked for the way the shell spells it, with -l or --login.",
                SettingsValueType::String,
                [](TerminalProfile const& p) { return QVariant(toQString(p.shell.value().program)); },
                [](TerminalProfile& p, QVariant const& v) {
                    auto shell = p.shell.value();
                    shell.program = v.toString().toStdString();
                    p.shell = std::move(shell);
                } },
              { "arguments",
                "Arguments",
                "What the program receives, separated by spaces; double quotes group a word.",
                SettingsValueType::String,
                [](TerminalProfile const& p) { return QVariant(joinedArguments(p.shell.value().arguments)); },
                [](TerminalProfile& p, QVariant const& v) {
                    auto shell = p.shell.value();
                    shell.arguments = vtpty::shellSplit(v.toString().toStdString());
                    p.shell = std::move(shell);
                } },
              { "initial_working_directory",
                "Initial working directory",
                "Where a new session starts. A leading ~ is the home directory, which is also the default.",
                SettingsValueType::String,
                [](TerminalProfile const& p) {
                    return QVariant(shownWorkingDirectory(p.shell.value().workingDirectory));
                },
                [](TerminalProfile& p, QVariant const& v) {
                    auto shell = p.shell.value();
                    shell.workingDirectory = workingDirectoryNamed(v.toString().toStdString());
                    p.shell = std::move(shell);
                } },
              { "environment",
                "Environment variables",
                "Variables for new sessions. Built-in SSH profiles send these to the remote host.",
                SettingsValueType::Environment,
                [](TerminalProfile const& profile) {
                    auto values = QVariantMap {};
                    for (auto const& [name, value]: profile.configuredEnvironment)
                        values.insert(toQString(name), toQString(value));
                    return QVariant(values);
                },
                [](TerminalProfile& profile, QVariant const& value) {
                    profile.configuredEnvironment.clear();
                    auto const values = value.toMap();
                    for (auto entry = values.cbegin(); entry != values.cend(); ++entry)
                        profile.configuredEnvironment.emplace(entry.key().toStdString(),
                                                              entry.value().toString().toStdString());
                },
                {},
                [](QVariant const& value) -> QString {
                    if (value.metaType() != QMetaType::fromType<QVariantMap>())
                        return QStringLiteral("Enter a map of environment variable names and values.");
                    auto const values = value.toMap();
                    for (auto entry = values.cbegin(); entry != values.cend(); ++entry)
                        if (auto const problem = config::profileEnvironmentProblem(
                                entry.key().toStdString(), entry.value().toString().toStdString());
                            !problem.empty())
                            return toQString(problem);
                    return {};
                } },
          } },
        { SettingsGroup::ProfileWindow,
          {
              boolField("show_title_bar",
                        "Show title bar",
                        "Whether the window shows its title bar.",
                        [](auto& p) -> auto& { return p.showTitleBar.value(); }),
              boolField("maximized",
                        "Start maximized",
                        "Open the window maximized.",
                        [](auto& p) -> auto& { return p.maximized.value(); }),
              boolField("fullscreen",
                        "Start fullscreen",
                        "Open the window in fullscreen.",
                        [](auto& p) -> auto& { return p.fullscreen.value(); }),
              boolField("size_indicator_on_resize",
                        "Show size on resize",
                        "Briefly show the terminal dimensions when the window is resized.",
                        [](auto& p) -> auto& { return p.sizeIndicatorOnResize.value(); }),
              // Canvas copy (F8).
              { "dim_unfocused",
                "Dim inactive panes",
                "How far a pane without focus steps back.",
                SettingsValueType::Double,
                [](TerminalProfile const& p) { return QVariant(p.dimUnfocused.value()); },
                [](TerminalProfile& p, QVariant const& v) { p.dimUnfocused = v.toDouble(); },
                {},
                {},
                {},
                PercentRange },
              // R-i's colour well; empty is no colour of its own (Q1).
              { "tab_color",
                "Tab color",
                "The color of this profile's tabs and of its tile in the sidebar. Empty for none.",
                SettingsValueType::Color,
                [](TerminalProfile const& p) {
                    auto const color = p.tabColor.value();
                    return QVariant(color ? toQString(std::format(
                                                "#{:02x}{:02x}{:02x}", color->red, color->green, color->blue))
                                          : QString {});
                },
                [](TerminalProfile& p, QVariant const& v) {
                    auto const text = v.toString().trimmed();
                    if (text.isEmpty())
                        p.tabColor = std::nullopt;
                    else if (auto color = parseHexColor(text))
                        p.tabColor = color;
                },
                {},
                [](QVariant const& v) -> QString {
                    auto const text = v.toString().trimmed();
                    if (text.isEmpty() || parseHexColor(text))
                        return {};
                    return QStringLiteral("Enter a color as #rgb or #rrggbb, or leave it empty for none.");
                } },
          } },
        { SettingsGroup::ProfileFont,
          {
              { "font_family",
                "Font",
                "The family the terminal's text is drawn in.",
                SettingsValueType::FontFamily,
                [](TerminalProfile const& p) {
                    return QVariant(QString::fromStdString(p.fonts.value().regular.familyName));
                },
                [](TerminalProfile& p, QVariant const& v) {
                    p.fonts.value().regular.familyName = v.toString().toStdString();
                } },
              // The help as the Fluent board draws it (§4 gaps).
              { "font_size",
                "Font size",
                "Ctrl + wheel changes it for the session only.",
                SettingsValueType::Double,
                [](TerminalProfile const& p) { return QVariant(p.fonts.value().size.pt); },
                [](TerminalProfile& p, QVariant const& v) {
                    p.fonts.value().size = text::FontSize { v.toDouble() };
                },
                {},
                {},
                {},
                NumberRange {
                    .min = 0.0, .max = Unbounded, .step = 0.5, .decimals = 1, .unit = NumberUnit::Points } },
              boolField("draw_bold_text_with_bright_colors",
                        "Bold text uses bright colors",
                        "Render bold text using the bright ANSI colors.",
                        [](auto& p) -> auto& { return p.drawBoldTextWithBrightColors.value(); }),
          } },
        { SettingsGroup::ProfileScrolling,
          {
              boolField("smooth_scrolling",
                        "Smooth scrolling",
                        "Animate scrolling between lines.",
                        [](auto& p) -> auto& { return p.smoothScrolling.value(); }),
              boolField("momentum_scrolling",
                        "Momentum scrolling",
                        "Continue scrolling with momentum.",
                        [](auto& p) -> auto& { return p.momentumScrolling.value(); }),
              { "slow_scrolling_time",
                "Slow scrolling time (ms)",
                "Duration of one smooth line-scroll step, in milliseconds.",
                SettingsValueType::Int,
                [](TerminalProfile const& p) {
                    return QVariant(static_cast<int>(p.smoothLineScrolling.value().count()));
                },
                [](TerminalProfile& p, QVariant const& v) { p.smoothLineScrolling = Ms { v.toInt() }; },
                {},
                {},
                {},
                countFrom(0.0, NumberUnit::Milliseconds) },
              { "vi_mode_scrolloff",
                "Vi mode scroll-off",
                "Minimum lines kept above/below the cursor while scrolling in Vi mode.",
                SettingsValueType::Int,
                [](TerminalProfile const& p) {
                    return QVariant(static_cast<int>(unbox(p.modalCursorScrollOff.value())));
                },
                [](TerminalProfile& p, QVariant const& v) {
                    p.modalCursorScrollOff = LineCount(v.toInt());
                } },
              { "copy_last_mark_range_offset",
                "Copy last-mark range offset",
                "Line offset applied to the CopyPreviousMarkRange action.",
                SettingsValueType::Int,
                [](TerminalProfile const& p) {
                    return QVariant(static_cast<int>(unbox(p.copyLastMarkRangeOffset.value())));
                },
                [](TerminalProfile& p, QVariant const& v) {
                    p.copyLastMarkRangeOffset = LineOffset(v.toInt());
                } },
          } },
        { SettingsGroup::ProfileBehaviour,
          {
              boolField("escape_sandbox",
                        "Escape sandbox",
                        "Escape a Flatpak/Snap sandbox when spawning.",
                        [](auto& p) -> auto& { return p.escapeSandbox.value(); }),
              boolField("insert_after_yank",
                        "Insert after yank",
                        "Enter insert mode after yanking in Vi mode.",
                        [](auto& p) -> auto& { return p.insertAfterYank.value(); }),
              boolField("input_method_editor",
                        "Input method editor",
                        "Enable IME (input method) support.",
                        [](auto& p) -> auto& { return p.inputMethodEditor.value(); }),
              enumFieldFromTable<vtbackend::PreeditStyle>(
                  "input_method_editor_style",
                  "Input method text",
                  "How the text an input method is composing is drawn: highlighted as a block, or inline "
                  "and underlined as the text it will become.",
                  [](TerminalProfile const& p) { return p.inputMethodEditorStyle.value(); },
                  [](TerminalProfile& p, auto v) { p.inputMethodEditorStyle = v; }),
              boolField("highlight_word_and_matches_on_double_click",
                        "Highlight word on double-click",
                        "Highlight the double-clicked word and its other occurrences.",
                        [](auto& p) -> auto& { return p.highlightDoubleClickedWord.value(); }),
              { "vi_mode_highlight_timeout",
                "Vi highlight timeout (ms)",
                "How long a Vi-mode yank highlight stays visible, in milliseconds.",
                SettingsValueType::Int,
                [](TerminalProfile const& p) {
                    return QVariant(static_cast<int>(p.highlightTimeout.value().count()));
                },
                [](TerminalProfile& p, QVariant const& v) { p.highlightTimeout = Ms { v.toInt() }; },
                {},
                {},
                {},
                countFrom(0.0, NumberUnit::Milliseconds) },
              { "screen_transition_duration",
                "Screen transition (ms)",
                "Duration of the alt-screen transition animation, in milliseconds.",
                SettingsValueType::Int,
                [](TerminalProfile const& p) {
                    return QVariant(static_cast<int>(p.screenTransitionDuration.value().count()));
                },
                [](TerminalProfile& p, QVariant const& v) { p.screenTransitionDuration = Ms { v.toInt() }; },
                {},
                {},
                {},
                countFrom(0.0, NumberUnit::Milliseconds) },
          } },
        { SettingsGroup::ProfileTerminal,
          {
              { "terminal_size_lines",
                "Terminal rows",
                "Default number of rows in the terminal grid.",
                SettingsValueType::Int,
                [](TerminalProfile const& p) {
                    return QVariant(static_cast<int>(unbox(p.terminalSize.value().lines)));
                },
                [](TerminalProfile& p, QVariant const& v) {
                    auto size = p.terminalSize.value();
                    size.lines = vtbackend::LineCount(v.toInt());
                    p.terminalSize = size;
                } },
              { "terminal_size_columns",
                "Terminal columns",
                "Default number of columns in the terminal grid.",
                SettingsValueType::Int,
                [](TerminalProfile const& p) {
                    return QVariant(static_cast<int>(unbox(p.terminalSize.value().columns)));
                },
                [](TerminalProfile& p, QVariant const& v) {
                    auto size = p.terminalSize.value();
                    size.columns = vtbackend::ColumnCount(v.toInt());
                    p.terminalSize = size;
                } },
              { "margins_horizontal",
                "Horizontal margin (px)",
                "Horizontal window margin in pixels.",
                SettingsValueType::Int,
                [](TerminalProfile const& p) {
                    return QVariant(static_cast<int>(*p.margins.value().horizontal));
                },
                [](TerminalProfile& p, QVariant const& v) {
                    auto m = p.margins.value();
                    m.horizontal = config::HorizontalMargin(static_cast<unsigned>(v.toInt()));
                    p.margins = m;
                } },
              { "margins_vertical",
                "Vertical margin (px)",
                "Vertical window margin in pixels.",
                SettingsValueType::Int,
                [](TerminalProfile const& p) {
                    return QVariant(static_cast<int>(*p.margins.value().vertical));
                },
                [](TerminalProfile& p, QVariant const& v) {
                    auto m = p.margins.value();
                    m.vertical = config::VerticalMargin(static_cast<unsigned>(v.toInt()));
                    p.margins = m;
                } },
              enumFieldFromTable<vtbackend::SearchCaseSensitivity>(
                  "search_case_sensitivity",
                  "Search case sensitivity",
                  "How the find bar compares letters when it opens. Its Aa button cycles the same "
                  "three at any time.",
                  [](TerminalProfile const& p) { return p.searchCaseSensitivity.value(); },
                  [](TerminalProfile& p, auto v) { p.searchCaseSensitivity = v; }),
              enumFieldFromTable<vtbackend::MouseForwarding>(
                  "mouse_forwarding",
                  "Mouse Forwarding",
                  "Whether mouse events reach an application that asks for them. Blocked keeps selection, "
                  "scrolling and links working while such an application runs.",
                  [](TerminalProfile const& p) { return p.mouseForwarding.value(); },
                  [](TerminalProfile& p, auto v) { p.mouseForwarding = v; }),
              enumField(
                  "pixel_reporting",
                  "Pixel reporting",
                  "How image dimensions are reported: logical pixels or device pixels.",
                  std::array {
                      std::pair { "logical"sv, config::PixelReporting::Logical },
                      std::pair { "device"sv, config::PixelReporting::Device },
                  },
                  [](TerminalProfile const& p) { return p.pixelReporting.value(); },
                  [](TerminalProfile& p, auto v) { p.pixelReporting = v; }),
              enumField(
                  "terminal_id",
                  "Terminal ID",
                  "The VT terminal type to emulate.",
                  std::array {
                      TokenOption<vtbackend::VTType> {
                          .token = "vt100", .value = vtbackend::VTType::VT100, .label = "VT100" },
                      TokenOption<vtbackend::VTType> {
                          .token = "vt220", .value = vtbackend::VTType::VT220, .label = "VT220" },
                      TokenOption<vtbackend::VTType> {
                          .token = "vt240", .value = vtbackend::VTType::VT240, .label = "VT240" },
                      TokenOption<vtbackend::VTType> {
                          .token = "vt320", .value = vtbackend::VTType::VT320, .label = "VT320" },
                      TokenOption<vtbackend::VTType> {
                          .token = "vt330", .value = vtbackend::VTType::VT330, .label = "VT330" },
                      TokenOption<vtbackend::VTType> {
                          .token = "vt340", .value = vtbackend::VTType::VT340, .label = "VT340" },
                      TokenOption<vtbackend::VTType> {
                          .token = "vt420", .value = vtbackend::VTType::VT420, .label = "VT420" },
                      TokenOption<vtbackend::VTType> {
                          .token = "vt510", .value = vtbackend::VTType::VT510, .label = "VT510" },
                      TokenOption<vtbackend::VTType> {
                          .token = "vt520", .value = vtbackend::VTType::VT520, .label = "VT520" },
                      TokenOption<vtbackend::VTType> {
                          .token = "vt525", .value = vtbackend::VTType::VT525, .label = "VT525" },
                  },
                  [](TerminalProfile const& p) { return p.terminalId.value(); },
                  [](TerminalProfile& p, auto v) { p.terminalId = v; }),
              { "wm_class",
                "WM class",
                "The X11 WM_CLASS property string.",
                SettingsValueType::String,
                [](TerminalProfile const& p) { return QVariant(QString::fromStdString(p.wmClass.value())); },
                [](TerminalProfile& p, QVariant const& v) { p.wmClass = v.toString().toStdString(); } },
              { "tab_label",
                "Tab label",
                "Template for the tab title (e.g. {TabName}).",
                SettingsValueType::String,
                [](TerminalProfile const& p) { return QVariant(QString::fromStdString(p.tabLabel.value())); },
                [](TerminalProfile& p, QVariant const& v) { p.tabLabel = v.toString().toStdString(); } },
              { "tab_icon",
                "Tab icon",
                "auto for the running program's initial, none for no icon, or the path to an image.",
                SettingsValueType::String,
                [](TerminalProfile const& p) { return QVariant(QString::fromStdString(p.tabIcon.value())); },
                [](TerminalProfile& p, QVariant const& v) { p.tabIcon = v.toString().toStdString(); } },
          } },
        { SettingsGroup::ProfileKeyboard,
          {
              enumFieldFromTable<config::OptionAsAlt>(
                  "option_as_alt",
                  "Use Option as Meta",
                  "The other Option key keeps typing accents like é and ü.",
                  [](TerminalProfile const& p) { return p.optionAsAlt.value(); },
                  [](TerminalProfile& p, auto v) { p.optionAsAlt = v; }),
          } },
        { SettingsGroup::ProfileHistory,
          {
              historyLimitField("history_max_lines",
                                "Scrollback lines",
                                "Maximum number of scrollback lines to keep (-1 = unlimited).",
                                &config::HistoryConfig::maxHistoryLineCount),
              historyLimitField(
                  "history_hard_limit",
                  "History hard limit",
                  "Upper bound on the scrollback (-1 = unlimited). Above the max, the extra "
                  "lines are headroom in which whole (prompt, output) blocks are evicted instead "
                  "of cutting mid-command. Values at or below the max disable that.",
                  &config::HistoryConfig::hardLimit),
              { "history_scroll_multiplier",
                "History scroll multiplier",
                "Number of lines scrolled per scroll wheel step.",
                SettingsValueType::Int,
                [](TerminalProfile const& p) {
                    return QVariant(static_cast<int>(unbox(p.history.value().historyScrollMultiplier)));
                },
                [](TerminalProfile& p, QVariant const& v) {
                    auto h = p.history.value();
                    h.historyScrollMultiplier = vtbackend::LineCount(v.toInt());
                    p.history = h;
                } },
              boolField("auto_scroll_on_update",
                        "Auto-scroll on update",
                        "Scroll to the bottom automatically when new output arrives.",
                        [](auto& p) -> auto& { return p.history.value().autoScrollOnUpdate; }),
              enumField(
                  "scrollbar_position",
                  "Scrollbar position",
                  "Where the scrollbar is shown. Right is the default for new configurations; a "
                  "contour.yml written by an earlier version keeps hidden. Hidden also hides the "
                  "command marks.",
                  std::array {
                      std::pair { "hidden"sv, config::ScrollBarPosition::Hidden },
                      std::pair { "left"sv, config::ScrollBarPosition::Left },
                      std::pair { "right"sv, config::ScrollBarPosition::Right },
                  },
                  [](TerminalProfile const& p) { return p.scrollbar.value().position; },
                  [](TerminalProfile& p, auto v) {
                      auto sb = p.scrollbar.value();
                      sb.position = v;
                      p.scrollbar = sb;
                  }),
              enumFieldFromTable<config::ScrollBarModePreference>(
                  "scrollbar_mode",
                  "Scrollbar behaviour",
                  "Whether the scrollbar hides at the bottom of the scrollback (overlay) or stays while "
                  "there is scrollback (always). The default follows the system's scroller style.",
                  [](TerminalProfile const& p) { return p.scrollbar.value().mode; },
                  [](TerminalProfile& p, auto v) {
                      auto sb = p.scrollbar.value();
                      sb.mode = v;
                      p.scrollbar = sb;
                  }),
              boolField("hide_scrollbar_in_alt_screen",
                        "Hide scrollbar in alt screen",
                        "Automatically hide the scrollbar when the application enters alternate screen mode.",
                        [](auto& p) -> auto& { return p.scrollbar.value().hideScrollbarInAltScreen; }),
          } },
        { SettingsGroup::ProfileCommandBlocks,
          {
              scrollbarMarkField(
                  "scrollbar_marks_failures",
                  "Scrollbar marks: failed commands",
                  "Mark every command that failed on the scrollbar. Click a mark to jump to it.",
                  vtbackend::ScrollbarMarkSource::Failures),
              scrollbarMarkField("scrollbar_marks_commands",
                                 "Scrollbar marks: other commands",
                                 "Mark every finished command that did not fail on the scrollbar. A "
                                 "failed command is marked by the row above alone.",
                                 vtbackend::ScrollbarMarkSource::Commands),
              scrollbarMarkField("scrollbar_marks_running",
                                 "Scrollbar marks: running commands",
                                 "Mark every command that is still running on the scrollbar, as a "
                                 "hollow tick.",
                                 vtbackend::ScrollbarMarkSource::Running),
              scrollbarMarkField("scrollbar_marks_user_marks",
                                 "Scrollbar marks: user marks",
                                 "Mark the lines you marked with Vi mode's mm on the scrollbar.",
                                 vtbackend::ScrollbarMarkSource::UserMarks),
              scrollbarMarkField("scrollbar_marks_search_matches",
                                 "Scrollbar marks: search matches",
                                 "Mark the rows the active search matches on the scrollbar, in yellow.",
                                 vtbackend::ScrollbarMarkSource::SearchMatches),
              enumFieldFromTable<vtbackend::StickyHeaderMode>(
                  "sticky_header_mode",
                  "Sticky command header",
                  "Pin the command whose output fills the top of the page above it: never, only while "
                  "scrolled back into the history (scrolled), or also while following live output "
                  "(always).",
                  [](TerminalProfile const& p) { return p.stickyHeader.value().mode; },
                  [](TerminalProfile& p, auto v) { p.stickyHeader.value().mode = v; }),
              boolField("sticky_header_show_evicted",
                        "Name evicted commands",
                        "When a command's own line was evicted from the history, name it in the header "
                        "instead: wherever the header shows, and at the very top of the history even "
                        "when the sticky header is set to never.",
                        [](auto& p) -> auto& { return p.stickyHeader.value().showEvicted; }),
              enumFieldFromTable<config::NotifyWhen>(
                  "notify_on_command_finish_when",
                  "Notify on finish",
                  "When a finished command raises a notification: never; when its pane is not focused "
                  "(unfocused); only while its pane is off screen, on another tab, behind a zoomed "
                  "sibling or in a minimised window (hidden); or always.",
                  [](TerminalProfile const& p) { return p.notifyOnCommandFinish.value().when; },
                  [](TerminalProfile& p, auto v) { p.notifyOnCommandFinish.value().when = v; }),
              { "notify_on_command_finish_min_duration",
                "Notify: minimum duration (s)",
                "Commands that finish faster than this never notify.",
                SettingsValueType::Int,
                [](TerminalProfile const& p) {
                    return QVariant(static_cast<int>(p.notifyOnCommandFinish.value().minDuration.count()));
                },
                [](TerminalProfile& p, QVariant const& v) {
                    p.notifyOnCommandFinish.value().minDuration =
                        std::chrono::seconds { std::max(0, v.toInt()) };
                },
                {},
                {},
                {},
                countFrom(0.0, NumberUnit::None) },
              enumFieldFromTable<config::NotifyOutcome>(
                  "notify_on_command_finish_outcome",
                  "Notify: outcome",
                  "Notify for every command (any), or only for one that failed (failure).",
                  [](TerminalProfile const& p) { return p.notifyOnCommandFinish.value().outcome; },
                  [](TerminalProfile& p, auto v) { p.notifyOnCommandFinish.value().outcome = v; }),
              enumFieldFromTable<config::NotifyAction>(
                  "notify_on_command_finish_action",
                  "Notify: how",
                  "A desktop notification (notify), the profile's bell (bell), or both (notify_bell).",
                  [](TerminalProfile const& p) { return p.notifyOnCommandFinish.value().action; },
                  [](TerminalProfile& p, auto v) { p.notifyOnCommandFinish.value().action = v; }),
              enumFieldFromTable<config::NotifyClearOn>(
                  "notify_on_command_finish_clear_on",
                  "Notify: withdraw on",
                  "Withdraw the notification when the pane is focused (focus), when the next command "
                  "there starts (next), or never.",
                  [](TerminalProfile const& p) { return p.notifyOnCommandFinish.value().clearOn; },
                  [](TerminalProfile& p, auto v) { p.notifyOnCommandFinish.value().clearOn = v; }),
          } },
        { SettingsGroup::ProfileMouse,
          {
              boolField("hide_mouse_while_typing",
                        "Hide mouse while typing",
                        "Automatically hide the mouse cursor while typing.",
                        [](auto& p) -> auto& { return p.mouse.value().hideWhileTyping; }),
              enumField(
                  "permission_capture_buffer",
                  "Capture buffer permission",
                  "Permission required for the application to capture the screen buffer.",
                  std::array {
                      std::pair { "allow"sv, config::Permission::Allow },
                      std::pair { "deny"sv, config::Permission::Deny },
                      std::pair { "ask"sv, config::Permission::Ask },
                  },
                  [](TerminalProfile const& p) { return p.permissions.value().captureBuffer; },
                  [](TerminalProfile& p, auto v) {
                      auto perm = p.permissions.value();
                      perm.captureBuffer = v;
                      p.permissions = perm;
                  }),
              enumField(
                  "permission_change_font",
                  "Change font permission",
                  "Permission required for the application to change the font.",
                  std::array {
                      std::pair { "allow"sv, config::Permission::Allow },
                      std::pair { "deny"sv, config::Permission::Deny },
                      std::pair { "ask"sv, config::Permission::Ask },
                  },
                  [](TerminalProfile const& p) { return p.permissions.value().changeFont; },
                  [](TerminalProfile& p, auto v) {
                      auto perm = p.permissions.value();
                      perm.changeFont = v;
                      p.permissions = perm;
                  }),
              enumField(
                  "permission_display_statusline",
                  "Display statusline permission",
                  "Permission required for the application to show the host-writable status line.",
                  std::array {
                      std::pair { "allow"sv, config::Permission::Allow },
                      std::pair { "deny"sv, config::Permission::Deny },
                      std::pair { "ask"sv, config::Permission::Ask },
                  },
                  [](TerminalProfile const& p) {
                      return p.permissions.value().displayHostWritableStatusLine;
                  },
                  [](TerminalProfile& p, auto v) {
                      auto perm = p.permissions.value();
                      perm.displayHostWritableStatusLine = v;
                      p.permissions = perm;
                  }),
          } },
        { SettingsGroup::ProfileVisualEffects,
          {
              enumField(
                  "blink_style",
                  "Blink style",
                  "How blinking text (SGR 5/6) is animated: classic toggle, smooth pulse, "
                  "or linger.",
                  std::array {
                      std::pair { "classic"sv, vtbackend::BlinkStyle::Classic },
                      std::pair { "smooth"sv, vtbackend::BlinkStyle::Smooth },
                      std::pair { "linger"sv, vtbackend::BlinkStyle::Linger },
                  },
                  [](TerminalProfile const& p) { return p.blinkStyle.value(); },
                  [](TerminalProfile& p, auto v) { p.blinkStyle = v; }),
              enumField(
                  "screen_transition_style",
                  "Screen transition style",
                  "The visual animation when switching between primary and alternate screens.",
                  std::array {
                      std::pair { "classic"sv, vtbackend::ScreenTransitionStyle::Classic },
                      std::pair { "fade"sv, vtbackend::ScreenTransitionStyle::Fade },
                  },
                  [](TerminalProfile const& p) { return p.screenTransitionStyle.value(); },
                  [](TerminalProfile& p, auto v) { p.screenTransitionStyle = v; }),
              { "cursor_motion_animation_duration",
                "Cursor motion animation (ms)",
                "Duration of the cursor motion animation, in milliseconds (0 = instant).",
                SettingsValueType::Int,
                [](TerminalProfile const& p) {
                    return QVariant(static_cast<int>(p.cursorMotionAnimationDuration.value().count()));
                },
                [](TerminalProfile& p, QVariant const& v) {
                    p.cursorMotionAnimationDuration = Ms { v.toInt() };
                },
                {},
                {},
                {},
                countFrom(0.0, NumberUnit::Milliseconds) },
          } },
        { SettingsGroup::ProfileCursor,
          {
              { "insert_mode_cursor_blinking",
                "Insert mode: blinking",
                "Whether the cursor blinks in Insert mode.",
                SettingsValueType::Bool,
                [](TerminalProfile const& p) {
                    return QVariant(p.modeInsert.value().cursor.cursorDisplay
                                    == vtbackend::CursorDisplay::Blink);
                },
                [](TerminalProfile& p, QVariant const& v) {
                    auto mode = p.modeInsert.value();
                    mode.cursor.cursorDisplay =
                        v.toBool() ? vtbackend::CursorDisplay::Blink : vtbackend::CursorDisplay::Steady;
                    p.modeInsert = mode;
                } },
              enumField(
                  "insert_mode_cursor_shape",
                  "Insert mode: cursor shape",
                  "Cursor shape in Insert mode.",
                  CursorShapeNames,
                  [](TerminalProfile const& p) { return p.modeInsert.value().cursor.cursorShape; },
                  [](TerminalProfile& p, auto v) {
                      auto mode = p.modeInsert.value();
                      mode.cursor.cursorShape = v;
                      p.modeInsert = mode;
                  }),
              { "insert_mode_cursor_blink_interval",
                "Insert mode: blink interval (ms)",
                "Cursor blink interval in Insert mode, in milliseconds.",
                SettingsValueType::Int,
                [](TerminalProfile const& p) {
                    return QVariant(
                        static_cast<int>(p.modeInsert.value().cursor.cursorBlinkInterval.count()));
                },
                [](TerminalProfile& p, QVariant const& v) {
                    auto mode = p.modeInsert.value();
                    mode.cursor.cursorBlinkInterval = Ms { v.toInt() };
                    p.modeInsert = mode;
                },
                {},
                {},
                {},
                countFrom(0.0, NumberUnit::Milliseconds) },
              { "normal_mode_cursor_blinking",
                "Normal mode: blinking",
                "Whether the cursor blinks in Normal (Vi) mode.",
                SettingsValueType::Bool,
                [](TerminalProfile const& p) {
                    return QVariant(p.modeNormal.value().cursor.cursorDisplay
                                    == vtbackend::CursorDisplay::Blink);
                },
                [](TerminalProfile& p, QVariant const& v) {
                    auto mode = p.modeNormal.value();
                    mode.cursor.cursorDisplay =
                        v.toBool() ? vtbackend::CursorDisplay::Blink : vtbackend::CursorDisplay::Steady;
                    p.modeNormal = mode;
                } },
              enumField(
                  "normal_mode_cursor_shape",
                  "Normal mode: cursor shape",
                  "Cursor shape in Normal (Vi) mode.",
                  CursorShapeNames,
                  [](TerminalProfile const& p) { return p.modeNormal.value().cursor.cursorShape; },
                  [](TerminalProfile& p, auto v) {
                      auto mode = p.modeNormal.value();
                      mode.cursor.cursorShape = v;
                      p.modeNormal = mode;
                  }),
              { "normal_mode_cursor_blink_interval",
                "Normal mode: blink interval (ms)",
                "Cursor blink interval in Normal (Vi) mode, in milliseconds.",
                SettingsValueType::Int,
                [](TerminalProfile const& p) {
                    return QVariant(
                        static_cast<int>(p.modeNormal.value().cursor.cursorBlinkInterval.count()));
                },
                [](TerminalProfile& p, QVariant const& v) {
                    auto mode = p.modeNormal.value();
                    mode.cursor.cursorBlinkInterval = Ms { v.toInt() };
                    p.modeNormal = mode;
                },
                {},
                {},
                {},
                countFrom(0.0, NumberUnit::Milliseconds) },
              { "visual_mode_cursor_blinking",
                "Visual mode: blinking",
                "Whether the cursor blinks in Visual (Vi) mode.",
                SettingsValueType::Bool,
                [](TerminalProfile const& p) {
                    return QVariant(p.modeVisual.value().cursor.cursorDisplay
                                    == vtbackend::CursorDisplay::Blink);
                },
                [](TerminalProfile& p, QVariant const& v) {
                    auto mode = p.modeVisual.value();
                    mode.cursor.cursorDisplay =
                        v.toBool() ? vtbackend::CursorDisplay::Blink : vtbackend::CursorDisplay::Steady;
                    p.modeVisual = mode;
                } },
              enumField(
                  "visual_mode_cursor_shape",
                  "Visual mode: cursor shape",
                  "Cursor shape in Visual (Vi) mode.",
                  CursorShapeNames,
                  [](TerminalProfile const& p) { return p.modeVisual.value().cursor.cursorShape; },
                  [](TerminalProfile& p, auto v) {
                      auto mode = p.modeVisual.value();
                      mode.cursor.cursorShape = v;
                      p.modeVisual = mode;
                  }),
              { "visual_mode_cursor_blink_interval",
                "Visual mode: blink interval (ms)",
                "Cursor blink interval in Visual (Vi) mode, in milliseconds.",
                SettingsValueType::Int,
                [](TerminalProfile const& p) {
                    return QVariant(
                        static_cast<int>(p.modeVisual.value().cursor.cursorBlinkInterval.count()));
                },
                [](TerminalProfile& p, QVariant const& v) {
                    auto mode = p.modeVisual.value();
                    mode.cursor.cursorBlinkInterval = Ms { v.toInt() };
                    p.modeVisual = mode;
                },
                {},
                {},
                {},
                countFrom(0.0, NumberUnit::Milliseconds) },
          } },
        { SettingsGroup::ProfileBell,
          {
              { "bell_sound",
                "Bell sound",
                "Path to a sound file for the terminal bell, or 'default', or 'off'.",
                SettingsValueType::String,
                [](TerminalProfile const& p) {
                    return QVariant(QString::fromStdString(p.bell.value().sound));
                },
                [](TerminalProfile& p, QVariant const& v) {
                    auto b = p.bell.value();
                    b.sound = v.toString().toStdString();
                    p.bell = b;
                } },
              boolField("bell_alert",
                        "Bell flash",
                        "Flash the terminal window when the bell rings.",
                        [](auto& p) -> auto& { return p.bell.value().alert; }),
              { "bell_volume",
                "Bell volume",
                "Volume of the bell sound (0.0 = silent, 1.0 = full).",
                SettingsValueType::Double,
                [](TerminalProfile const& p) { return QVariant(static_cast<double>(p.bell.value().volume)); },
                [](TerminalProfile& p, QVariant const& v) {
                    auto b = p.bell.value();
                    b.volume = static_cast<float>(v.toDouble());
                    p.bell = b;
                },
                {},
                {},
                {},
                PercentRange },
          } },
        { SettingsGroup::ProfileBackground,
          {
              { "background_opacity",
                "Background opacity",
                "Terminal background opacity (0.0 = fully transparent, 1.0 = fully opaque).",
                SettingsValueType::Double,
                [](TerminalProfile const& p) {
                    return QVariant(static_cast<double>(static_cast<uint8_t>(p.background.value().opacity))
                                    / 255.0);
                },
                [](TerminalProfile& p, QVariant const& v) {
                    auto bg = p.background.value();
                    bg.opacity =
                        vtbackend::Opacity(static_cast<unsigned>(255 * std::clamp(v.toDouble(), 0.0, 1.0)));
                    p.background = bg;
                },
                {},
                {},
                {},
                PercentRange },
              boolField(
                  "background_blur",
                  "Background blur",
                  "Whether to blur content behind the transparent terminal window (platform dependent).",
                  [](auto& p) -> auto& { return p.background.value().blur; }),
          } },
        { SettingsGroup::ProfileLinks,
          {
              enumFieldFromTable<vtbackend::LinkDecorationMode>(
                  "hyperlink_decoration_mode",
                  "Show links",
                  "When links are decorated: always, only the one under the pointer, all of them while "
                  "the "
                  "follow modifier is held, or never. Applies to OSC 8 hyperlinks and detected links "
                  "alike.",
                  [](TerminalProfile const& p) { return p.hyperlinkDecoration.value().mode; },
                  [](TerminalProfile& p, auto v) {
                      auto hd = p.hyperlinkDecoration.value();
                      hd.mode = v;
                      p.hyperlinkDecoration = hd;
                  }),
              enumField(
                  "hyperlink_decoration_normal",
                  "Normal style",
                  "The underline style for hyperlinks in their normal state.",
                  vtrasterizer::DecoratorNames,
                  [](TerminalProfile const& p) { return p.hyperlinkDecoration.value().normal; },
                  [](TerminalProfile& p, auto v) {
                      auto hd = p.hyperlinkDecoration.value();
                      hd.normal = v;
                      p.hyperlinkDecoration = hd;
                  }),
              enumField(
                  "hyperlink_decoration_hover",
                  "Hover style",
                  "The underline style for hyperlinks when hovered.",
                  vtrasterizer::DecoratorNames,
                  [](TerminalProfile const& p) { return p.hyperlinkDecoration.value().hover; },
                  [](TerminalProfile& p, auto v) {
                      auto hd = p.hyperlinkDecoration.value();
                      hd.hover = v;
                      p.hyperlinkDecoration = hd;
                  }),
              boolField("link_detection_primary_urls",
                        "Detect URLs on the primary screen",
                        "URLs are detected on the primary screen, where the shell prompt and its output "
                        "live. OSC 8 hyperlinks are always links.",
                        [](auto& p) -> auto& { return p.linkDetection.value().primaryScreen.urls; }),
              boolField("link_detection_primary_file_paths",
                        "Detect file paths on the primary screen",
                        "File paths are detected on the primary screen, where the shell prompt and its "
                        "output live. OSC 8 hyperlinks are always links.",
                        [](auto& p) -> auto& { return p.linkDetection.value().primaryScreen.filePaths; }),
              boolField("link_detection_other_urls",
                        "Detect URLs on other screens",
                        "URLs are detected on other screens. Other screens are the alternate screen used "
                        "by full-screen programs (vim, less, htop) and any further page. OSC 8 "
                        "hyperlinks are always links.",
                        [](auto& p) -> auto& { return p.linkDetection.value().otherScreens.urls; }),
              boolField("link_detection_other_file_paths",
                        "Detect file paths on other screens",
                        "File paths are detected on other screens. Other screens are the alternate "
                        "screen used by full-screen programs (vim, less, htop) and any further page. OSC "
                        "8 hyperlinks are always links.",
                        [](auto& p) -> auto& { return p.linkDetection.value().otherScreens.filePaths; }),
              ProfileFieldDescriptor {
                  .key = "file_opener_command",
                  .label = "Open files with",
                  .help = "A command line for detected file paths, with {path}, {line} and {column}; empty "
                          "opens them with the system's default application. No shell is involved.",
                  .type = SettingsValueType::String,
                  .get =
                      [](TerminalProfile const& p) {
                          return QVariant(toQString(p.fileOpener.value().command));
                      },
                  .set =
                      [](TerminalProfile& p, QVariant const& v) {
                          auto opener = p.fileOpener.value();
                          opener.command = v.toString().toStdString();
                          p.fileOpener = opener;
                      },
                  .options = {},
                  .validate = [](QVariant const& v) -> QString {
                      auto const text = v.toString().toStdString();
                      if (text.empty())
                          return {};
                      auto const parsed = config::FileOpenerTemplate::parse(text);
                      return parsed ? QString {} : toQString(config::describe(parsed.error()));
                  } },
              enumFieldFromTable<actions::OutputPlacement>(
                  "file_opener_placement",
                  "Open in",
                  "Where a file opened with the command above appears: a program of its own "
                  "(detached), or a Contour pane running it (split, tab).",
                  [](TerminalProfile const& p) { return p.fileOpener.value().placement; },
                  [](TerminalProfile& p, auto v) {
                      auto opener = p.fileOpener.value();
                      opener.placement = v;
                      p.fileOpener = opener;
                  }),
          } },
        { SettingsGroup::ProfileStatusLine,
          {
              enumField(
                  "status_line_display",
                  "Status line display",
                  "Initial state of the status line: None hides it, Indicator shows it.",
                  // HostWritable is deliberately absent: it is a state the host puts the
                  // terminal into at runtime, not an initial state a profile may request.
                  std::array {
                      std::pair { "none"sv, vtbackend::StatusDisplayType::None },
                      std::pair { "indicator"sv, vtbackend::StatusDisplayType::Indicator },
                  },
                  [](TerminalProfile const& p) { return p.statusLine.value().initialType; },
                  [](TerminalProfile& p, auto v) {
                      auto sl = p.statusLine.value();
                      sl.initialType = v;
                      p.statusLine = sl;
                  }),
              enumField(
                  "status_line_position",
                  "Status line position",
                  "Where the status line appears: top or bottom of the terminal.",
                  std::array {
                      std::pair { "top"sv, vtbackend::StatusDisplayPosition::Top },
                      std::pair { "bottom"sv, vtbackend::StatusDisplayPosition::Bottom },
                  },
                  [](TerminalProfile const& p) { return p.statusLine.value().position; },
                  [](TerminalProfile& p, auto v) {
                      auto sl = p.statusLine.value();
                      sl.position = v;
                      p.statusLine = sl;
                  }),
              boolField(
                  "status_line_sync_window_title",
                  "Sync window title with status line",
                  "Synchronize the window title with the host-writable status line content when denied.",
                  [](auto& p) -> auto& {
                      return p.statusLine.value().syncWindowTitleWithHostWritableStatusDisplay;
                  }),
          } },
    };
    return groups;
}

namespace
{
    /// The "Rendering GPU" entries: the three keywords, every present GPU by title, and the configured
    /// GPU when it is gone, so the current value stays representable.
    [[nodiscard]] std::vector<EnumOption> gpuOptions(OptionContext const& context)
    {
        auto options = std::vector<EnumOption> {
            { .value = "auto", .label = "Automatic (system default)" },
            { .value = "integrated", .label = "Integrated GPU" },
            { .value = "discrete", .label = "Discrete GPU" },
        };
        for (auto const& gpu: context.gpus)
            options.push_back({ .value = QString::fromStdString(std::format("{}", gpu.id)),
                                .label = QString::fromStdString(gpu.title) });
        auto const& selector = context.config.renderer.value().gpu;
        if (selector.preference == config::GpuPreference::Specific && selector.id
            && std::ranges::none_of(context.gpus, [&](auto const& gpu) { return gpu.id == *selector.id; }))
            options.push_back(
                { .value = QString::fromStdString(std::format("{}", *selector.id)),
                  .label = QString::fromStdString(std::format("Unavailable GPU ({})", *selector.id)) });
        return options;
    }

    /// Reads @p text as the loader reads a scalar of type @p T: through yaml-cpp, which takes `True` for a
    /// bool and `0x10` for a number.
    /// @return The value, or an invalid QVariant where the loader would refuse it.
    template <typename T>
    [[nodiscard]] QVariant scalarFromYaml(std::string const& text)
    {
        auto value = T {};
        if (YAML::convert<T>::decode(YAML::Node(text), value))
            return QVariant(value);
        return {};
    }

    /// Reads @p text as one of @p options, in any case, as the enum loaders do.
    /// @return The option, or an invalid QVariant when @p text is none of them.
    [[nodiscard]] QVariant optionFromYaml(QStringList const& options, std::string const& text)
    {
        auto const wanted = QString::fromStdString(text);
        auto const option = std::ranges::find_if(options, [&wanted](QString const& candidate) {
            return candidate.compare(wanted, Qt::CaseInsensitive) == 0;
        });
        return option != options.end() ? QVariant(*option) : QVariant();
    }

    /// The refusal of @p token, a word none of the offered values is spelled as.
    [[nodiscard]] std::unexpected<std::string> notOffered(std::string const& token)
    {
        return std::unexpected(std::format("'{}' is not one of the offered values.", token));
    }

    /// Builds a bool global-field descriptor.
    /// @param key   The contour.yml key path (see GlobalFieldDescriptor::key).
    /// @param label Human-readable label.
    /// @param help  One-line help text.
    /// @param get   Reads the effective value from the configuration.
    /// @return The descriptor.
    GlobalFieldDescriptor globalBoolField(QString key,
                                          QString label,
                                          QString help,
                                          std::function<bool(config::Config const&)> get)
    {
        return { .key = std::move(key),
                 .label = std::move(label),
                 .help = std::move(help),
                 .type = SettingsValueType::Bool,
                 .get = [get = std::move(get)](config::Config const& c) { return QVariant(get(c)); },
                 .toYaml = [](QVariant const& v) { return std::string { v.toBool() ? "true" : "false" }; },
                 .fromYaml = scalarFromYaml<bool> };
    }

    /// A hotkey as the page shows it: the chord spelled as the platform spells shortcuts, or nothing.
    /// @param chord The hotkey, if one is set.
    /// @return The text; empty for none.
    [[nodiscard]] QString hotkeyText(std::optional<config::HotkeyChord> const& chord)
    {
        if (!chord)
            return {};
        auto input = chord->key;
        // Letters are stored in lower case, as the key table lists them, and shown as shortcuts are.
        if (auto* const character = std::get_if<char32_t>(&input);
            character != nullptr && *character >= U'a' && *character <= U'z')
            *character = *character - U'a' + U'A';
        return QString::fromStdString(
            command::shortcutText(chord->modifiers, input, command::platformShortcutStyle()));
    }

    /// The row of the quick terminal's hotkey: its value is the chord as shown, and what is staged is the
    /// chord's YAML (config::hotkeyYaml), written by SettingsController::setHotkey.
    GlobalFieldDescriptor hotkeyField()
    {
        return { .key = "quick_terminal.hotkey",
                 .label = "Hotkey",
                 .help = "Shows or hides a terminal from anywhere. Not set by default.",
                 .type = SettingsValueType::Shortcut,
                 .get =
                     [](config::Config const& c) {
                         return QVariant(hotkeyText(c.quickTerminal.value().hotkey));
                     },
                 .toYaml = [](QVariant const& v) { return v.toString().toStdString(); },
                 .fromYaml =
                     [](std::string const& text) {
                         auto const chord = config::parseHotkeyYaml(text);
                         return chord ? QVariant(hotkeyText(chord)) : QVariant();
                     },
                 .validate = [](QVariant const& v) -> std::expected<void, std::string> {
                     if (config::parseHotkeyYaml(v.toString().toStdString()))
                         return {};
                     return std::unexpected(std::string { "That is not a hotkey." });
                 },
                 .control = SettingsControl::Shortcut };
    }

    /// Builds an integer global-field descriptor that refuses values outside [@p lowest, @p highest], so
    /// the page cannot write a value the loader would clamp or reject.
    /// @param key     The contour.yml key path (see GlobalFieldDescriptor::key).
    /// @param label   Human-readable label.
    /// @param help    One-line help text.
    /// @param get     Reads the effective value from the configuration.
    /// @param lowest  The smallest accepted value.
    /// @param highest The largest accepted value; std::numeric_limits<int>::max() for no bound.
    /// @param unit    The unit displayed beside the value.
    /// @return The descriptor, whose range is [@p lowest, @p highest].
    GlobalFieldDescriptor globalIntField(QString key,
                                         QString label,
                                         QString help,
                                         std::function<int(config::Config const&)> get,
                                         int lowest,
                                         int highest,
                                         NumberUnit unit = NumberUnit::None)
    {
        auto const unbounded = highest == std::numeric_limits<int>::max();
        return { .key = std::move(key),
                 .label = std::move(label),
                 .help = std::move(help),
                 .type = SettingsValueType::Int,
                 .get = [get = std::move(get)](config::Config const& c) { return QVariant(get(c)); },
                 .toYaml = [](QVariant const& v) { return std::to_string(v.toInt()); },
                 .fromYaml = scalarFromYaml<int>,
                 .validate = [lowest, highest](QVariant const& v) -> std::expected<void, std::string> {
                     auto isNumber = false; // Qt's out-parameter
                     auto const number = v.toInt(&isNumber);
                     if (isNumber && number >= lowest && number <= highest)
                         return {};
                     if (highest == std::numeric_limits<int>::max())
                         return std::unexpected(std::format("Enter a whole number of at least {}.", lowest));
                     return std::unexpected(
                         std::format("Enter a whole number from {} to {}.", lowest, highest));
                 },
                 .optionLabels = {},
                 .range = NumberRange { .min = static_cast<double>(lowest),
                                        .max = unbounded ? Unbounded : static_cast<double>(highest),
                                        .step = 1.0,
                                        .decimals = 0,
                                        .unit = unit },
                 .control = {} };
    }

    /// Builds a decimal global-field descriptor that refuses values below @p range's minimum.
    /// @param key   The contour.yml key path (see GlobalFieldDescriptor::key).
    /// @param label Human-readable label.
    /// @param help  One-line help text.
    /// @param get   Reads the effective value from the configuration.
    /// @param range Its bounds, step and unit; the minimum is what the validator refuses below.
    /// @return The descriptor.
    GlobalFieldDescriptor globalDoubleField(QString key,
                                            QString label,
                                            QString help,
                                            std::function<double(config::Config const&)> get,
                                            NumberRange range)
    {
        auto const lowest = range.min;
        return { .key = std::move(key),
                 .label = std::move(label),
                 .help = std::move(help),
                 .type = SettingsValueType::Double,
                 .get = [get = std::move(get)](config::Config const& c) { return QVariant(get(c)); },
                 .toYaml = [](QVariant const& v) { return std::format("{}", v.toDouble()); },
                 .fromYaml = scalarFromYaml<double>,
                 .validate = [lowest](QVariant const& v) -> std::expected<void, std::string> {
                     auto isNumber = false; // Qt's out-parameter
                     if (auto const number = v.toDouble(&isNumber); isNumber && number >= lowest)
                         return {};
                     return std::unexpected(std::format("Enter a number of at least {}.", lowest));
                 },
                 .optionLabels = {},
                 .range = range,
                 .control = {} };
    }

    /// Builds a string global-field descriptor, optionally checked by @p validate before it is written.
    /// @param key      The contour.yml key path (see GlobalFieldDescriptor::key).
    /// @param label    Human-readable label.
    /// @param help     One-line help text.
    /// @param get      Reads the effective value from the configuration.
    /// @param validate Refuses a value the loader would reject; empty accepts every string.
    /// @return The descriptor.
    GlobalFieldDescriptor globalStringField(QString key,
                                            QString label,
                                            QString help,
                                            std::function<std::string(config::Config const&)> get,
                                            GlobalFieldValidator validate = {})
    {
        return { .key = std::move(key),
                 .label = std::move(label),
                 .help = std::move(help),
                 .type = SettingsValueType::String,
                 .get = [get = std::move(get)](
                            config::Config const& c) { return QVariant(QString::fromStdString(get(c))); },
                 .toYaml = [](QVariant const& v) { return v.toString().toStdString(); },
                 .fromYaml = [](std::string const& text) { return QVariant(QString::fromStdString(text)); },
                 .validate = std::move(validate) };
    }

    /// An enum option: the token the loader reads, and the label a person reads.
    using TokenLabel = std::pair<std::string_view, std::string_view>;

    /// Builds an enum global-field descriptor offering @p choices.
    /// @param key      The contour.yml key path (see GlobalFieldDescriptor::key).
    /// @param label    Human-readable label.
    /// @param help     One-line help text.
    /// @param get      Reads the effective value from the configuration, spelled as one of the tokens.
    /// @param choices  The values offered: each token, spelled as the loader reads it, with its label.
    /// @param validate Refuses a value the loader would reject; empty accepts the tokens alone.
    /// @return The descriptor.
    GlobalFieldDescriptor globalEnumField(QString key,
                                          QString label,
                                          QString help,
                                          std::function<std::string(config::Config const&)> get,
                                          std::span<TokenLabel const> choices,
                                          GlobalFieldValidator validate = {})
    {
        auto options = QStringList {};
        auto labels = QStringList {};
        for (auto const& [token, shown]: choices)
        {
            options.push_back(toQString(token));
            labels.push_back(toQString(shown));
        }
        if (!validate)
            validate = [options](QVariant const& v) -> std::expected<void, std::string> {
                if (options.contains(v.toString()))
                    return {};
                return notOffered(v.toString().toStdString());
            };
        return { .key = std::move(key),
                 .label = std::move(label),
                 .help = std::move(help),
                 .type = SettingsValueType::Enum,
                 .get = [get = std::move(get)](
                            config::Config const& c) { return QVariant(QString::fromStdString(get(c))); },
                 .toYaml = [](QVariant const& v) { return v.toString().toStdString(); },
                 .fromYaml = [options](std::string const& text) { return optionFromYaml(options, text); },
                 .options = options,
                 .optionsProvider = {},
                 .validate = std::move(validate),
                 .group = SettingsGroup::GeneralWindows,
                 .optionLabels = labels,
                 .range = {},
                 .control = {} };
    }

    /// Builds an enum global-field descriptor whose options, displayed value and accepted set all come
    /// from the enum's ConfigEnum table -- the one the loader parses with -- so the page can neither
    /// offer nor write a token the loader rejects.
    /// @param key   The contour.yml key path (see GlobalFieldDescriptor::key).
    /// @param label Human-readable label.
    /// @param help  One-line help text.
    /// @param get   Reads the effective value from the configuration.
    /// @return The descriptor.
    template <typename Enum>
    GlobalFieldDescriptor globalEnumFieldFromTable(QString key,
                                                   QString label,
                                                   QString help,
                                                   std::function<Enum(config::Config const&)> get)
    {
        auto choices = std::vector<TokenLabel> {};
        for (auto const& info: config::configEnumValues<Enum>())
            choices.emplace_back(info.token, info.label);
        return globalEnumField(
            std::move(key),
            std::move(label),
            std::move(help),
            [get = std::move(get)](config::Config const& c) {
                return std::string { config::configEnumToken(get(c)) };
            },
            choices,
            [](QVariant const& v) -> std::expected<void, std::string> {
                auto const token = v.toString().toStdString();
                if (config::configEnumFromToken<Enum>(token))
                    return {};
                return notOffered(token);
            });
    }

    /// The text scaling methods, as vtrasterizer::methodFromName() reads them.
    constexpr auto TextScalingChoices = std::array {
        TokenLabel { "stretch", "Stretch" },
        TokenLabel { "rerasterize", "Rerasterize" },
    };

    /// The gutter's own timestamp-format check, vtbackend::measureTimestampFormat() -- the one the
    /// GutterConfig loader uses -- phrased for the page with vtbackend::timestampFormatErrorText()'s reason.
    /// @param value The format the user typed.
    /// @return Nothing when valid, or the message the page shows.
    [[nodiscard]] std::expected<void, std::string> checkTimestampFormat(QVariant const& value)
    {
        return vtbackend::measureTimestampFormat(value.toString().toStdString())
            .transform([](int /*columns*/) {})
            .transform_error([](vtbackend::TimestampFormatError error) {
                return std::format("The gutter's timestamp format cannot be used because {}.",
                                   vtbackend::timestampFormatErrorText(error));
            });
    }

    /// Refuses a GPU the loader cannot parse: one of the three keywords, or a vendor:device id.
    /// @param value The GPU picked.
    /// @return Nothing when it parses, or the message the page shows.
    [[nodiscard]] std::expected<void, std::string> checkGpu(QVariant const& value)
    {
        auto const token = value.toString().toStdString();
        if (config::parseGpuSelector(token))
            return {};
        return notOffered(token);
    }

    /// Refuses a blank pager: every OpenCommandOutput binding without a program of its own would then fail
    /// for want of one.
    /// @param value The pager the user typed.
    /// @return Nothing when it names something, or the message the page shows.
    [[nodiscard]] std::expected<void, std::string> checkPager(QVariant const& value)
    {
        if (!value.toString().trimmed().isEmpty())
            return {};
        return std::unexpected(std::string { "Enter the program to open a command's output with. To go "
                                             "back to the one contour.yml names, use Reset." });
    }

    /// Refuses a tab fill the loader cannot parse (config::parseTabFill).
    /// @param value The fill the user typed.
    /// @return Nothing when it parses, or the message the page shows.
    [[nodiscard]] std::expected<void, std::string> checkTabFill(QVariant const& value)
    {
        if (config::parseTabFill(value.toString().trimmed().toStdString()))
            return {};
        return std::unexpected(std::string { "Enter auto, accent, subtle, or a colour as #RRGGBB." });
    }

    /// Refuses an indicator colour the loader cannot parse (config::parseIndicatorColor).
    /// @param value The colour the user typed.
    /// @return Nothing when it parses, or the message the page shows.
    [[nodiscard]] std::expected<void, std::string> checkIndicatorColor(QVariant const& value)
    {
        if (config::parseIndicatorColor(value.toString().trimmed().toStdString()))
            return {};
        return std::unexpected(std::string { "Enter accent, or a colour as #RRGGBB." });
    }

} // namespace

namespace
{
    /// A key that has no row here fails globalFieldDescriptors().
    constexpr auto GlobalFieldGroups = std::array {
        GlobalFieldGroupRow { .key = "reflow_on_resize", .group = SettingsGroup::GeneralWindows },
        GlobalFieldGroupRow { .key = "snap_to_rows", .group = SettingsGroup::GeneralWindows },
        GlobalFieldGroupRow { .key = "connect_picker_on_start", .group = SettingsGroup::GeneralWindows },
        GlobalFieldGroupRow { .key = "remember_window_position", .group = SettingsGroup::GeneralWindows },
        GlobalFieldGroupRow { .key = "confirm_close", .group = SettingsGroup::GeneralWindows },
        GlobalFieldGroupRow { .key = "confirm_paste", .group = SettingsGroup::GeneralWindows },
        GlobalFieldGroupRow { .key = "spawn_new_process", .group = SettingsGroup::GeneralWindows },
        GlobalFieldGroupRow { .key = "ssh_default_term", .group = SettingsGroup::GeneralAdvanced },
        GlobalFieldGroupRow { .key = "tab_switch_on_horizontal_wheel",
                              .group = SettingsGroup::GeneralWindows },
        GlobalFieldGroupRow { .key = "quick_terminal.hotkey", .group = SettingsGroup::GeneralQuickTerminal },
        GlobalFieldGroupRow { .key = "quick_terminal.hide_on_focus_loss",
                              .group = SettingsGroup::GeneralQuickTerminal },
        GlobalFieldGroupRow { .key = "command_palette_recent_count", .group = SettingsGroup::GeneralPalette },
        GlobalFieldGroupRow { .key = "word_delimiters", .group = SettingsGroup::GeneralPalette },
        GlobalFieldGroupRow { .key = "read_buffer_size", .group = SettingsGroup::GeneralAdvanced },
        GlobalFieldGroupRow { .key = "secure_input", .group = SettingsGroup::GeneralAdvanced },
        GlobalFieldGroupRow { .key = "grapheme_clustering", .group = SettingsGroup::GeneralAdvanced },
        GlobalFieldGroupRow { .key = "text_scaling_method", .group = SettingsGroup::GeneralAdvanced },
        GlobalFieldGroupRow { .key = "renderer.gpu", .group = SettingsGroup::GeneralAdvanced },
        GlobalFieldGroupRow { .key = "theme", .group = SettingsGroup::AppearanceChrome },
        GlobalFieldGroupRow { .key = "ui_style", .group = SettingsGroup::AppearanceChrome },
        GlobalFieldGroupRow { .key = "chrome_density", .group = SettingsGroup::AppearanceChrome },
        GlobalFieldGroupRow { .key = "window_control_style", .group = SettingsGroup::AppearanceChrome },
        GlobalFieldGroupRow { .key = "ui_font_family", .group = SettingsGroup::AppearanceChrome },
        GlobalFieldGroupRow { .key = "ui_font_size", .group = SettingsGroup::AppearanceChrome },
        GlobalFieldGroupRow { .key = "tab_bar_position", .group = SettingsGroup::TabBarPlacement },
        GlobalFieldGroupRow { .key = "tab_bar_visibility", .group = SettingsGroup::TabBarPlacement },
        GlobalFieldGroupRow { .key = "tab_placement", .group = SettingsGroup::TabBarPlacement },
        GlobalFieldGroupRow { .key = "sidebar.row_spacing", .group = SettingsGroup::TabBarPlacement },
        GlobalFieldGroupRow { .key = "progress_show_delay", .group = SettingsGroup::TabBarTabs },
        GlobalFieldGroupRow { .key = "tab_style.active_fill", .group = SettingsGroup::TabBarTabs },
        GlobalFieldGroupRow { .key = "tab_style.inactive_fill", .group = SettingsGroup::TabBarTabs },
        GlobalFieldGroupRow { .key = "tab_style.tab_color_mode", .group = SettingsGroup::TabBarTabs },
        GlobalFieldGroupRow { .key = "tab_style.active_indicator", .group = SettingsGroup::TabBarTabs },
        GlobalFieldGroupRow { .key = "tab_style.indicator_color", .group = SettingsGroup::TabBarTabs },
        GlobalFieldGroupRow { .key = "tab_style.close_button", .group = SettingsGroup::TabBarButtons },
        GlobalFieldGroupRow { .key = "tab_style.new_tab_button", .group = SettingsGroup::TabBarButtons },
        GlobalFieldGroupRow { .key = "tab_style.tab_width", .group = SettingsGroup::TabBarButtons },
        GlobalFieldGroupRow { .key = "tab_style.min_tab_width", .group = SettingsGroup::TabBarButtons },
        GlobalFieldGroupRow { .key = "tab_style.max_tab_width", .group = SettingsGroup::TabBarButtons },
        // The rest of the section: shape, spacing, material and the bar's fill.
        GlobalFieldGroupRow { .key = "tab_style.", .group = SettingsGroup::TabBarShape },
        GlobalFieldGroupRow { .key = "gutter.", .group = SettingsGroup::ShellGutter },
        GlobalFieldGroupRow { .key = "command_blocks.", .group = SettingsGroup::ShellCommandBlocks },
        GlobalFieldGroupRow { .key = "folding.", .group = SettingsGroup::ShellFolding },
    };

    /// The group @p key is shown in: its own row, else its section's.
    [[nodiscard]] SettingsGroup globalFieldGroupOf(std::string_view key)
    {
        auto const exact = std::ranges::find(GlobalFieldGroups, key, &GlobalFieldGroupRow::key);
        if (exact != GlobalFieldGroups.end())
            return exact->group;
        auto const section = std::ranges::find_if(GlobalFieldGroups, [key](GlobalFieldGroupRow const& row) {
            return row.key.ends_with('.') && key.starts_with(row.key);
        });
        Require(section != GlobalFieldGroups.end()); // every global field has a group
        return section->group;
    }
} // namespace

std::span<GlobalFieldGroupRow const> globalFieldGroupRows()
{
    return GlobalFieldGroups;
}

/// The editable global settings. A key is a contour.yml key path -- top-level ("reflow_on_resize")
/// or one level into a section ("renderer.gpu"), which settings.yml stores nested -- and needs a row
/// of config::globalOverrides() that applies it (for a dotted key, its section's), or setGlobalField
/// refuses to save it. A leaf of a section that has a row needs nothing more.
std::vector<GlobalFieldDescriptor> const& globalFieldDescriptors()
{
    static auto const descriptors = [] {
        auto list = std::vector<GlobalFieldDescriptor> {
            globalBoolField("reflow_on_resize",
                            "Reflow on resize",
                            "Reflow lines when the terminal is resized.",
                            [](config::Config const& c) { return c.reflowOnResize.value(); }),
            globalBoolField("snap_to_rows",
                            "Snap window height to rows",
                            "Align startup and manual resizing with one visible pane.",
                            [](config::Config const& c) { return c.snapToRows.value(); }),
            globalBoolField("connect_picker_on_start",
                            "Ask where to connect when Contour starts",
                            "A plain launch first shows the Connect picker: this computer's daemon, this "
                            "window only, or a saved host.",
                            [](config::Config const& c) { return c.connectPickerOnStart.value(); }),
            globalBoolField("remember_window_position",
                            "Remember window position",
                            "Remember position and monitor, without saving size. Restores on next startup.",
                            [](config::Config const& c) { return c.rememberWindowPosition.value(); }),
            globalBoolField("tab_switch_on_horizontal_wheel",
                            "Switch tabs on horizontal wheel",
                            "A horizontal wheel tilt or trackpad swipe switches to the previous/next tab.",
                            [](config::Config const& c) { return c.tabSwitchOnHorizontalWheel.value(); }),
            globalIntField(
                "progress_show_delay",
                "Progress show delay",
                "How long running or busy progress waits before appearing on tabs and desktop indicators. "
                "Enter 0 to show it immediately.",
                [](config::Config const& c) { return static_cast<int>(c.progressShowDelay.value().count()); },
                0,
                std::numeric_limits<int>::max(),
                NumberUnit::Milliseconds),
            hotkeyField(),
            globalBoolField("quick_terminal.hide_on_focus_loss",
                            "Hide when it loses focus",
                            "The quick terminal slides away when another window takes the focus.",
                            [](config::Config const& c) {
                                return c.quickTerminal.value().focusLoss
                                       == config::QuickTerminalFocusLoss::Hide;
                            }),
            globalBoolField("spawn_new_process",
                            "Spawn new process",
                            "Spawn a separate process for each new terminal window.",
                            [](config::Config const& c) { return c.spawnNewProcess.value(); }),
            // At least 1 byte: the size reaches the terminal as an unsigned one, where a negative one would
            // wrap around.
            globalIntField(
                "read_buffer_size",
                "PTY read buffer size",
                "Most bytes read from the pseudo-terminal and parsed in one go.",
                [](config::Config const& c) { return c.ptyReadBufferSize.value(); },
                1,
                std::numeric_limits<int>::max()),
            // 0 is a choice: it turns the recently used section off.
            globalIntField(
                "command_palette_recent_count",
                "Recent commands",
                "How many recently-used commands the command palette lists first.",
                [](config::Config const& c) { return c.commandPaletteRecentCount.value(); },
                0,
                std::numeric_limits<int>::max()),
            globalStringField("ssh_default_term",
                              "Default SSH terminal type",
                              "Used for built-in SSH profiles without a TERM override. Leave blank to use "
                              "the process TERM and platform fallback.",
                              [](config::Config const& c) { return c.sshDefaultTerm.value(); }),
            globalStringField("word_delimiters",
                              "Word delimiters",
                              "Characters that separate words when selecting by double-click.",
                              [](config::Config const& c) { return c.wordDelimiters.value(); }),
            // The options and their labels are GuiTheme's table, "Match terminal" first (Phase 0 R7).
            globalEnumFieldFromTable<config::GuiTheme>(
                "theme",
                "GUI theme",
                "Light/dark appearance of the GUI chrome (menus, tabs, dialogs): match the terminal's "
                "background, follow the system, or always dark or light.",
                [](config::Config const& c) { return c.theme.value(); }),
            // Both tab bar rows read their options, their rendered value and their accepted set from
            // contour/TabBarMode.h, so the page cannot offer a token the configuration reader would
            // then reject -- and a new mode shows up here with this file untouched.
            globalEnumFieldFromTable<config::TabBarPosition>(
                "tab_bar_position",
                "Tab bar position",
                "Where the tab strip sits relative to the terminal content.",
                [](config::Config const& c) { return c.tabBarPosition.value(); }),
            globalEnumFieldFromTable<config::TabBarVisibility>(
                "tab_bar_visibility",
                "Tab bar visibility",
                "When the tab strip is shown: always, never, or only once a window has more than one tab.",
                [](config::Config const& c) { return c.tabBarVisibility.value(); }),
            globalEnumFieldFromTable<config::TabPlacement>(
                "tab_placement",
                "Tab placement",
                "Whether the tabs sit in the tab strip, or under their workspace in the workspace sidebar.",
                [](config::Config const& c) { return c.tabPlacement.value(); }),
            // Read when a window opens (WindowController::restoreSidebar), as sidebar.tab_color is: a window
            // already open keeps its rows, and the help says so.
            globalEnumFieldFromTable<config::SidebarRowSpacing>(
                "sidebar.row_spacing",
                "Sidebar row spacing",
                "How much room a tab's or a pane's row takes in the workspace sidebar. Applies to windows "
                "opened afterwards.",
                [](config::Config const& c) { return c.sidebar.value().rowSpacing; }),
            // The tab_style section, applied live like the density: the chrome style provider is rebuilt on
            // reload. The fills and the opacity are words or values, so they are checked strings rather
            // than combo boxes.
            globalEnumFieldFromTable<config::TabPreset>(
                "tab_style.preset",
                "Preset",
                "A named look that sets the shape, spacing, material and fills at once. A setting below "
                "changed from its default wins over the preset.",
                [](config::Config const& c) { return c.tabStyle.value().preset; }),
            globalEnumFieldFromTable<config::TabLook>(
                "tab_style.shape",
                "Tab shape",
                "How each tab is drawn: the interface style's own, a floating pill, a flat square, an "
                "underline only, or an outline. No effect in the terminal interface style.",
                [](config::Config const& c) { return c.tabStyle.value().shape; }),
            globalEnumFieldFromTable<config::TabBarMaterial>(
                "tab_style.material",
                "Tab bar material",
                "What the tab bar is made of: opaque, frosted, or see-through glass.",
                [](config::Config const& c) { return c.tabStyle.value().material; }),
            globalEnumFieldFromTable<config::TabIndicator>(
                "tab_style.active_indicator",
                "Active tab indicator",
                "A line on the active tab: none, along its bottom, or along its top.",
                [](config::Config const& c) { return c.tabStyle.value().activeIndicator; }),
            globalStringField(
                "tab_style.bar_fill",
                "Tab bar fill",
                "The bar's own fill: auto, accent, subtle, or a colour as #RRGGBB. Labels and buttons on "
                "the bar are inked for it.",
                [](config::Config const& c) { return config::tabFillText(c.tabStyle.value().barFill); },
                checkTabFill),
            globalStringField(
                "tab_style.indicator_color",
                "Indicator colour",
                "The indicator line's colour: accent for the system accent colour, or a colour as #RRGGBB.",
                [](config::Config const& c) {
                    return config::tabFillText(c.tabStyle.value().indicatorColor);
                },
                checkIndicatorColor),
            globalEnumFieldFromTable<config::TabColorMode>(
                "tab_style.tab_color_mode",
                "Tab colour shown as",
                "How a tab shows a colour of its own, from its profile or picked for it: as its fill, as a "
                "tint over the styled tab, or only as its indicator line.",
                [](config::Config const& c) { return c.tabStyle.value().tabColorMode; }),
            globalEnumFieldFromTable<config::TabCloseButton>(
                "tab_style.close_button",
                "Close button",
                "When a tab shows its close button: the interface style's own, on hover, on the active tab "
                "and on hover, always, or never (close with a middle click, the tab's menu or the keyboard).",
                [](config::Config const& c) { return c.tabStyle.value().closeButton; }),
            globalEnumFieldFromTable<config::NewTabButton>(
                "tab_style.new_tab_button",
                "New tab button",
                "Whether the \"+\" button is shown. Without it, open tabs from the keyboard, the menus or "
                "the "
                "command palette.",
                [](config::Config const& c) { return c.tabStyle.value().newTabButton; }),
            globalStringField(
                "tab_style.active_fill",
                "Active tab fill",
                "auto keeps the interface style's own; accent, subtle, or a colour as #RRGGBB replace it. "
                "A colour given to a tab itself wins.",
                [](config::Config const& c) { return config::tabFillText(c.tabStyle.value().activeFill); },
                checkTabFill),
            globalStringField(
                "tab_style.inactive_fill",
                "Inactive tab fill",
                "The fill of every tab but the active one: auto, accent, subtle, or a colour as #RRGGBB.",
                [](config::Config const& c) { return config::tabFillText(c.tabStyle.value().inactiveFill); },
                checkTabFill),
            globalIntField(
                "tab_style.spacing",
                "Tab spacing",
                "The gap between two tabs, in pixels. With a gap, no line is drawn between tabs. The "
                "pills of macOS and Linux keep their own gap.",
                [](config::Config const& c) { return c.tabStyle.value().spacing; },
                0,
                config::MaxTabSpacing),
            globalEnumFieldFromTable<config::TabWidth>(
                "tab_style.tab_width",
                "Tab width",
                "Every tab as wide as the others, shrinking together as tabs are added, or each as wide as "
                "its title. The pills of macOS and Linux are always equal.",
                [](config::Config const& c) { return c.tabStyle.value().tabWidth; }),
            globalIntField(
                "tab_style.min_tab_width",
                "Minimum tab width",
                "The narrowest a tab gets, in pixels. 0 keeps the interface style's own.",
                [](config::Config const& c) { return c.tabStyle.value().minTabWidth; },
                0,
                config::MaxTabWidthSetting),
            globalIntField(
                "tab_style.max_tab_width",
                "Maximum tab width",
                "The widest a tab gets, in pixels. 0 keeps the interface style's own.",
                [](config::Config const& c) { return c.tabStyle.value().maxTabWidth; },
                0,
                config::MaxTabWidthSetting),
            // Reads its options and its accepted set from contour/UiStyle.h, like the tab bar rows
            // above. The restart note is part of the help text rather than a separate affordance
            // because the limitation is Qt's: the Quick Controls style is chosen once, before the
            // first control exists (see ContourGuiApp), so there is nothing to apply live.
            globalEnumFieldFromTable<config::UiStyle>(
                "ui_style",
                "Interface style",
                "Native GUI chrome, or cell-quantized terminal (TUI) chrome drawn in a monospace font. "
                "Takes effect after restart.",
                [](config::Config const& c) { return c.uiStyle.value(); }),
            // Takes effect after restart for the same reason as ui_style: the GPU is fixed before the
            // first window exists (see ContourGuiApp::applyGraphicsDevice / applyOpenGlGpuSelection).
            // Shown on macOS too, where it does nothing, and its platform note says so
            // (SettingsPlatformNotes): one row table for every platform beats a platform-gated row whose
            // tests would need the same gate.
            { .key = "renderer.gpu",
              .label = "Rendering GPU",
              .help = "Which GPU draws the terminal. Takes effect after restart.",
              .type = SettingsValueType::Enum,
              .get =
                  [](config::Config const& c) {
                      return QVariant(QString::fromStdString(std::format("{}", c.renderer.value().gpu)));
                  },
              .toYaml = [](QVariant const& v) { return v.toString().toStdString(); },
              .fromYaml =
                  [](std::string const& text) {
                      auto const selector = config::parseGpuSelector(text);
                      return selector ? QVariant(QString::fromStdString(std::format("{}", *selector)))
                                      : QVariant();
                  },
              .optionsProvider = gpuOptions,
              .validate = checkGpu },
            // No restart note, unlike the three ui_* rows around it: this one IS applied live (see
            // ContourGuiApp::applyWindowControlStyle), because nothing about it is pinned before the
            // first control exists -- it only decides what the title bar draws and where.
            globalEnumFieldFromTable<config::WindowControlStyle>(
                "window_control_style",
                "Window controls",
                "How the minimize/maximize/close buttons are drawn, and which side they sit on. Only "
                "applies while the native title bar is hidden.",
                [](config::Config const& c) { return c.windowControlStyle.value(); }),
            // No restart note either: the chrome style provider is rebuilt on reload.
            globalEnumFieldFromTable<config::ChromeDensity>(
                "chrome_density",
                "Density",
                "How much room the window chrome takes: pane cards with headers, or bare split lines.",
                [](config::Config const& c) { return c.chromeDensity.value(); }),
            // Same restart note as ui_style above, and for the same reason: the chrome's design
            // tokens are resolved from this font once, when the provider is built (ContourGuiApp),
            // and every property of it is CONSTANT. Saying so here is the whole difference between
            // "this setting needs a restart" and "this setting is broken".
            globalStringField("ui_font_family",
                              "Interface font",
                              "Font the terminal-style chrome is drawn with. Empty inherits the running "
                              "profile's font, which is what makes the chrome match the terminal grid. Takes "
                              "effect after restart.",
                              [](config::Config const& c) { return c.uiFontFamily.value(); }),
            globalDoubleField(
                "ui_font_size",
                "Interface font size",
                "Size, in points, the terminal-style chrome is drawn with. 0 inherits the "
                "running profile's font size. Takes effect after restart.",
                [](config::Config const& c) { return c.uiFontSize.value(); },
                NumberRange {
                    .min = 0.0, .max = Unbounded, .step = 0.5, .decimals = 1, .unit = NumberUnit::Points }),
            globalEnumFieldFromTable<config::ConfirmClose>(
                "confirm_close",
                "Ask before closing",
                "When closing a pane, a tab, a workspace or a window, or quitting, asks first. While a "
                "program runs: an idle shell closes without a question. From the sidebar: its menus always "
                "ask, and other ways of closing a tab or a window never do.",
                [](config::Config const& c) { return c.confirmClose.value(); }),
            globalEnumFieldFromTable<config::ConfirmPaste>(
                "confirm_paste",
                "Ask before pasting",
                "When pasting asks first. Several lines or a large text: a line break the program would run "
                "at once, or more than 5 KiB. Only a very large text: more than 512 KiB.",
                [](config::Config const& c) { return c.confirmPaste.value(); }),
            // Read where the lock is decided (TerminalSession::secureIndicator), so a change applies live.
            globalEnumFieldFromTable<config::SecureInputMode>(
                "secure_input",
                "Secure input",
                "Whether a pane that hides what you type (a password prompt) shows a lock.",
                [](config::Config const& c) { return c.secureInput.value(); }),
            globalBoolField("grapheme_clustering",
                            "Grapheme clustering",
                            "Whether DEC mode 2027 starts out set, letting a codepoint arriving after the "
                            "first revise its grapheme cluster's width. Applications may still toggle it at "
                            "runtime.",
                            [](config::Config const& c) { return c.graphemeClustering.value(); }),
            // Reuse the std::formatter<GlyphScalingMethod>, which formats via nameOf() -- the same source of
            // truth the config reader parses, so the two cannot drift apart.
            globalEnumField(
                "text_scaling_method",
                "Scaled text quality",
                "How a glyph is enlarged when an application asks for scaled text. Stretch is "
                "free but softens at large sizes; rerasterize stays crisp at the cost of memory "
                "and rasterization.",
                [](config::Config const& c) { return std::format("{}", c.textScalingMethod.value()); },
                TextScalingChoices),
            // {{{ Command blocks. A dotted key is a path to one leaf of a contour.yml section; settings.yml
            // stores it nested and the merge applies that leaf alone (see mergeGuiManagedSideFiles), so a
            // row here never resets its section's other keys.
            globalBoolField("gutter.exit_status",
                            "Gutter: exit status",
                            "Color each command's fold controls by how it ended, draw a triangle beside "
                            "a running command, and a dot beside a finished one that shows no fold "
                            "control: one with nothing to fold, or any one while fold markers are off.",
                            [](config::Config const& c) { return c.gutter.value().exitStatus; }),
            globalBoolField("gutter.user_marks",
                            "Gutter: user marks",
                            "Show the lines you marked with Vi mode's mm in the gutter.",
                            [](config::Config const& c) { return c.gutter.value().userMarks; }),
            globalBoolField("gutter.bold_on_hover",
                            "Gutter: bold on hover",
                            "Draw the fold under the pointer -- its line, its box and its end -- one stroke "
                            "heavier, as well as at full strength.",
                            [](config::Config const& c) { return c.gutter.value().boldOnHover; }),
            globalIntField(
                "gutter.block_column_width",
                "Gutter: block column width",
                QString::fromStdString(
                    std::format("Cells the fold controls and command marks are drawn across, "
                                "{} to {}. Changing it resizes the page.",
                                vtbackend::MinBlockColumnWidth,
                                vtbackend::MaxBlockColumnWidth)),
                [](config::Config const& c) { return c.gutter.value().blockColumnWidth; },
                vtbackend::MinBlockColumnWidth,
                vtbackend::MaxBlockColumnWidth),
            globalEnumFieldFromTable<vtbackend::LineNumberMode>(
                "gutter.line_numbers",
                "Gutter: line numbers",
                "off, absolute (counted from the session's first line), relative (distance from the "
                "cursor line) or hybrid (the cursor line absolute, the others relative).",
                [](config::Config const& c) { return c.gutter.value().lineNumbers; }),
            globalIntField(
                "gutter.line_number_width",
                "Gutter: line number width",
                QString::fromStdString(std::format("Columns reserved for line numbers, {} to {}. Changing "
                                                   "it resizes the page.",
                                                   vtbackend::MinLineNumberWidth,
                                                   vtbackend::MaxLineNumberWidth)),
                [](config::Config const& c) { return c.gutter.value().lineNumberWidth; },
                vtbackend::MinLineNumberWidth,
                vtbackend::MaxLineNumberWidth),
            globalBoolField("gutter.timestamps",
                            "Gutter: timestamps",
                            "Show beside each line the time it was first written.",
                            [](config::Config const& c) { return c.gutter.value().timestamps; }),
            globalStringField(
                "gutter.timestamp_format",
                "Gutter: timestamp format",
                "A std::format chrono format in local time, such as %H:%M:%S. It begins with "
                "a % conversion, and every character it spells takes one column.",
                [](config::Config const& c) { return c.gutter.value().timestampFormat; },
                checkTimestampFormat),
            globalIntField(
                "command_blocks.max_records",
                "Command blocks: records kept",
                "How many commands are remembered (command line, exit status, times, "
                "directory), including ones whose output has left the history. A change applies to "
                "sessions opened afterwards.",
                [](config::Config const& c) { return static_cast<int>(c.commandBlocks.value().maxRecords); },
                1,
                static_cast<int>(config::MaxCommandBlockRecords)),
            globalStringField(
                "command_blocks.pager",
                "Command blocks: pager",
                "The program a command's output is opened in when an OpenCommandOutput "
                "binding names none.",
                [](config::Config const& c) { return c.commandBlocks.value().pager; },
                checkPager),
            globalEnumFieldFromTable<actions::OutputFormat>(
                "command_blocks.pager_format",
                "Command blocks: pager format",
                "Whether the pager renders colors: sgr keeps them in the file it is given, plain writes "
                "text only. A binding's own format wins, and a binding's own program gets sgr.",
                [](config::Config const& c) { return c.commandBlocks.value().pagerFormat; }),
            globalBoolField("folding.enabled",
                            "Folding: enabled",
                            "Whether a finished command's output can be collapsed to its prompt line.",
                            [](config::Config const& c) { return c.folding.value().enabled; }),
            globalBoolField("folding.show_markers",
                            "Folding: fold markers",
                            "Draw the fold controls in the gutter's block column.",
                            [](config::Config const& c) { return c.folding.value().showMarkers; }),
            globalBoolField(
                "folding.auto_collapse_on_new_command",
                "Folding: collapse on next prompt",
                "Collapse a command's output as soon as the next prompt appears.",
                [](config::Config const& c) { return c.folding.value().autoCollapseOnNewCommand; }),
            globalEnumFieldFromTable<vtbackend::FoldJumpBehavior>(
                "folding.on_jump_into_fold",
                "Folding: jump into a fold",
                "What a Vi-mode jump to a line inside a collapsed block does: expand it, or skip to "
                "its prompt line.",
                [](config::Config const& c) { return c.folding.value().onJumpIntoFold; }),
            // }}}
        };
        for (auto& descriptor: list)
            descriptor.group = globalFieldGroupOf(descriptor.key.toStdString());
        return list;
    }();
    return descriptors;
}

SettingsControl controlOf(SettingsValueType type,
                          QStringList const& optionLabels,
                          std::optional<NumberRange> range,
                          std::optional<SettingsControl> control)
{
    if (control)
        return *control;
    auto utf8 = std::vector<std::string> {};
    for (auto const& label: optionLabels)
        utf8.push_back(label.toStdString());
    auto labels = std::vector<std::string_view> {};
    for (auto const& label: utf8)
        labels.emplace_back(label);
    return defaultControlFor(type, labels, range);
}

NumberRange unboundedRange(SettingsValueType type)
{
    auto const isDouble = type == SettingsValueType::Double;
    return NumberRange { .min = -Unbounded,
                         .max = Unbounded,
                         .step = isDouble ? 0.1 : 1.0,
                         .decimals = isDouble ? 1 : 0,
                         .unit = NumberUnit::None };
}

} // namespace contour::window::fields
