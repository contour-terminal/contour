// SPDX-License-Identifier: Apache-2.0
//
// Tests for resolveChromeFont(), the config-to-font decision the whole terminal chrome is built on.
//
// It is worth its own file because nothing else exercises it: every other test constructs the
// provider through test/QmlChromeStyle.h, which hands it QGuiApplication::font() directly and so
// never runs this function at all. A regression here -- the wrong profile, ui_font_* applied to the
// native chrome, a lost fixed-pitch hint -- would first be seen by a user whose title bar and tab
// strip are drawn in the wrong font.

#include <contour/config/ChromeTokenRows.hpp>
#include <contour/config/Config.hpp>
#include <contour/config/HighlightPair.hpp>
#include <contour/config/UiStyle.hpp>
#include <contour/platform/ColorConversion.hpp>
#include <contour/session/EndReason.hpp>
#include <contour/test/QmlChromeStyle.hpp>
#include <contour/test/QmlMessageCapture.hpp>
#include <contour/window/ChromeStyleHost.hpp>
#include <contour/window/ChromeTokenObjects.hpp>
#include <contour/window/HeaderBarLayout.hpp>
#include <contour/window/HostChipState.hpp>
#include <contour/window/LinkPillPlacement.hpp>
#include <contour/window/PaneHeaderPolicy.hpp>
#include <contour/window/PickerAccessory.hpp>
#include <contour/window/StickyHeaderChrome.hpp>
#include <contour/window/TabBadge.hpp>
#include <contour/window/TitleBandLayout.hpp>
#include <contour/window/TitleBandSurface.hpp>
#include <contour/window/UiStyleProvider.hpp>

#include <vtbackend/core/Color.hpp>
#include <vtbackend/core/ColorPalette.hpp>

#include <text_shaper/Font.hpp>

#include <QtCore/QByteArrayView>
#include <QtCore/QCoreApplication>
#include <QtCore/QEvent>
#include <QtCore/QMetaProperty>
#include <QtCore/QPointer>
#include <QtCore/QVariant>
#include <QtGui/QColor>
#include <QtGui/QFont>
#include <QtGui/QFontMetricsF>
#include <QtGui/QGuiApplication>
#include <QtGui/QPalette>
#include <QtQml/QQmlComponent>
#include <QtQml/QQmlEngine>
#include <QtQml/QQmlExpression>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <vtworkspace/ModelEvents.hpp>
#include <vtworkspace/SessionModel.hpp>

using contour::config::UiStyle;
using contour::window::resolveChromeFont;

namespace
{

/// The chrome row a style resolves to on a host with no platform convention of its own, so the
/// assertions below do not depend on the machine running them.
[[nodiscard]] contour::config::ChromeStyle rowOf(UiStyle style)
{
    return contour::config::resolveChromeStyle(style, contour::config::HostPlatform::Other);
}

/// @return The row @p config's `ui_style` resolves to, per rowOf().
[[nodiscard]] contour::config::ChromeStyle chromeRowOf(contour::config::Config const& config)
{
    return rowOf(config.uiStyle.value());
}

/// A config with two profiles whose fonts differ, which is what makes "which profile?" observable.
///
/// @return A config carrying `main` (12pt) and `big` (20pt), with `main` as the default.
[[nodiscard]] contour::config::Config twoProfileConfig()
{
    auto config = contour::config::Config {};

    auto& profiles = config.profiles.value();
    REQUIRE(profiles.contains("main"));

    auto& mainProfile = profiles.at("main");
    mainProfile.fonts.value().regular.familyName = "Main Mono";
    mainProfile.fonts.value().size = text::FontSize { 12.0 };

    auto big = mainProfile;
    big.fonts.value().regular.familyName = "Big Mono";
    big.fonts.value().size = text::FontSize { 20.0 };
    profiles["big"] = std::move(big);

    config.defaultProfileName = "main";
    return config;
}

} // namespace

TEST_CASE("UiStyleProvider: the drag dwell and the tab gaps are the policy's", "[contour][uistyle][drop]")
{
    // QML reads them as tokens, so the strip's timer and its tabs' drop areas never restate the policy.
    CHECK(contour::window::UiStyleProvider::tabDwellMs() == 600);
    auto const style =
        contour::window::UiStyleProvider(rowOf(contour::config::UiStyle::Native), QGuiApplication::font());
    CHECK(style.tabGapHalfWidthOf(200.0) == contour::window::TabGapHalfWidth);
    CHECK(style.tabGapHalfWidthOf(15.0) == 3.75);
}

TEST_CASE("resolveChromeFont: the native chrome keeps the platform UI font", "[contour][uistyle]")
{
    auto config = twoProfileConfig();
    config.uiStyle = UiStyle::Native;

    // Not merely "some font": the point of the native style is that its chrome is indistinguishable
    // from any other application's, which is exactly what the platform font buys.
    CHECK(resolveChromeFont(config, chromeRowOf(config), "main") == QGuiApplication::font());

    // And the ui_font_* keys, which exist to put a cell-counting chrome on the terminal's grid, are
    // deliberately not applied to a chrome that has no grid -- setting one must not restyle it.
    config.uiFontFamily = "JetBrains Mono";
    config.uiFontSize = 18.0;
    CHECK(resolveChromeFont(config, chromeRowOf(config), "main") == QGuiApplication::font());
}

TEST_CASE("resolveChromeFont: the Fluent chrome font is the first installed Fluent family",
          "[contour][uistyle]")
{
    // The installed families are a fake, so the outcome does not depend on the fonts of the machine
    // running the test: Windows CI's offscreen run does have Segoe UI.
    auto config = twoProfileConfig();
    config.uiStyle = UiStyle::Native;
    auto const fluent = contour::config::ChromeStyle::Fluent;
    auto const installed = [](std::vector<std::string_view> names) {
        return [names = std::move(names)](std::string_view family) {
            return std::ranges::contains(names, family);
        };
    };

    SECTION("neither installed: the platform UI font, unchanged")
    {
        CHECK(resolveChromeFont(config, fluent, "main", installed({})) == QGuiApplication::font());
    }

    SECTION("only the Windows 10 family: Segoe UI")
    {
        auto const font = resolveChromeFont(config, fluent, "main", installed({ "Segoe UI" }));
        CHECK(font.family() == QStringLiteral("Segoe UI"));
        CHECK(font.pointSizeF() == QGuiApplication::font().pointSizeF());
    }

    SECTION("both: the Windows 11 variable family first")
    {
        auto const font =
            resolveChromeFont(config, fluent, "main", installed({ "Segoe UI", "Segoe UI Variable Text" }));
        CHECK(font.family() == QStringLiteral("Segoe UI Variable Text"));
    }

    SECTION("a row without families never asks")
    {
        auto const never = [](std::string_view) {
            FAIL("a row without font families asked for one");
            return true;
        };
        CHECK(resolveChromeFont(config, contour::config::ChromeStyle::ContourLinux, "main", never)
              == QGuiApplication::font());
    }
}

TEST_CASE("resolveChromeFont: the terminal chrome inherits the running profile's font", "[contour][uistyle]")
{
    auto config = twoProfileConfig();
    config.uiStyle = UiStyle::Terminal;

    SECTION("the default profile, when that is what the window runs")
    {
        auto const font = resolveChromeFont(config, chromeRowOf(config), "main");
        CHECK(font.family() == QStringLiteral("Main Mono"));
        CHECK(font.pointSizeF() == 12.0);
    }

    SECTION("the profile actually launched, not the configured default")
    {
        // `contour profile=big` puts a 20pt grid on screen. A chrome quantized to the 12pt default's
        // cell would line up with nothing below it, which is the entire premise of the style.
        auto const font = resolveChromeFont(config, chromeRowOf(config), "big");
        CHECK(font.family() == QStringLiteral("Big Mono"));
        CHECK(font.pointSizeF() == 20.0);
    }

    SECTION("a fixed-pitch substitute when the family is missing")
    {
        // The style counts in character cells, so a proportional substitute would put the whole
        // chrome off the grid -- worse than a family that merely looks different.
        CHECK(resolveChromeFont(config, chromeRowOf(config), "main").styleHint() == QFont::Monospace);
    }
}

TEST_CASE("resolveChromeFont: ui_font_* override the profile's font", "[contour][uistyle]")
{
    auto config = twoProfileConfig();
    config.uiStyle = UiStyle::Terminal;

    SECTION("family and size independently")
    {
        config.uiFontFamily = "JetBrains Mono";
        auto const family = resolveChromeFont(config, chromeRowOf(config), "big");
        CHECK(family.family() == QStringLiteral("JetBrains Mono"));
        CHECK(family.pointSizeF() == 20.0); // still the profile's size

        config.uiFontFamily = "";
        config.uiFontSize = 9.5;
        auto const size = resolveChromeFont(config, chromeRowOf(config), "big");
        CHECK(size.family() == QStringLiteral("Big Mono")); // still the profile's family
        CHECK(size.pointSizeF() == 9.5);
    }

    SECTION("a generic family is the one the grid is drawn in")
    {
        // Qt knows `monospace` only through fontconfig; elsewhere it picks a substitute of its own,
        // which is not the grid's, and a chrome counting in that font's cells would not line up.
        config.uiFontFamily = "monospace";
        auto const font = resolveChromeFont(config, chromeRowOf(config), "main");
        CHECK(font.family() == QString::fromUtf8(text::platformFontFamily("monospace")));
    }

    SECTION("the unset values inherit rather than clearing the font")
    {
        // Empty and 0 are the documented "inherit" values, so they must not reach QFont -- an empty
        // family or a zero point size would leave the chrome unrenderable rather than inherited.
        config.uiFontFamily = "";
        config.uiFontSize = 0.0;
        auto const font = resolveChromeFont(config, chromeRowOf(config), "main");
        CHECK(font.family() == QStringLiteral("Main Mono"));
        CHECK(font.pointSizeF() == 12.0);
    }
}

TEST_CASE("resolveChromeFont: an unknown profile still resolves to a usable font", "[contour][uistyle]")
{
    // Reachable from a mistyped `-p` and from a partial configuration whose `default_profile` names
    // a profile that is not there. The chrome has to come up either way; it just cannot promise to
    // match a grid it was given no font for (the fallback is logged, see UiStyleProvider.cpp).
    auto config = twoProfileConfig();
    config.uiStyle = UiStyle::Terminal;

    auto const font = resolveChromeFont(config, chromeRowOf(config), "no-such-profile");
    CHECK(font.family() == QGuiApplication::font().family());
    CHECK(font.styleHint() == QFont::Monospace);

    // The explicit override still applies: it does not depend on a profile having been found.
    config.uiFontFamily = "JetBrains Mono";
    CHECK(resolveChromeFont(config, chromeRowOf(config), "no-such-profile").family()
          == QStringLiteral("JetBrains Mono"));
}

TEST_CASE("UiStyleProvider resolves the token row against the chrome font's cell", "[contour][uistyle]")
{
    // The provider is what turns a row of units into logical pixels, and the unit is the only
    // difference between the two styles. Pinning both ends of that keeps a token from being resolved
    // with the wrong multiplier -- which no QML test would notice, because the QML just reads it.
    auto const font = QGuiApplication::font();
    auto const metrics = QFontMetricsF(font);

    auto const native = contour::window::UiStyleProvider(rowOf(UiStyle::Native), font);
    auto const& nativeTokens = contour::config::uiStyleTokens(rowOf(UiStyle::Native));
    CHECK(native.widthQuantum() == 1.0); // pixels: every token passes through unscaled
    CHECK(native.labelPadding() == nativeTokens.labelPaddingUnits);
    CHECK(native.trailingPadding() == nativeTokens.trailingPaddingUnits);
    CHECK(native.tabSlack() == nativeTokens.tabSlackUnits);

    auto const terminal = contour::window::UiStyleProvider(rowOf(UiStyle::Terminal), font);
    auto const& terminalTokens = contour::config::uiStyleTokens(rowOf(UiStyle::Terminal));
    CHECK(terminal.widthQuantum() == terminal.cellWidth());
    CHECK(terminal.cellWidth() == metrics.horizontalAdvance(QStringLiteral("M")));
    CHECK(terminal.labelPadding() == terminalTokens.labelPaddingUnits * terminal.cellWidth());
    // Both ends of the tab, in cells. The trailing one is what keeps the close glyph off the rule
    // this style ends every tab with.
    CHECK(terminal.trailingPadding() == terminalTokens.trailingPaddingUnits * terminal.cellWidth());
    CHECK(terminal.trailingPadding() > 0.0);
    CHECK(terminal.tabSlack() == 0.0); // a cell of padding at either end is already the breathing room

    // The window-control extents go through the SAME quantum, which is the whole reason they live in
    // this table rather than in the window-control style's own row: it is what lets a macOS-style
    // traffic light land on a whole cell under `ui_style: terminal` instead of straddling two.
    CHECK(native.trafficLightDotSize() == nativeTokens.trafficLightDotUnits);
    CHECK(native.trafficLightGap() == nativeTokens.trafficLightGapUnits);
    CHECK(native.windowControlInset() == nativeTokens.windowControlInsetUnits);
    CHECK(native.windowControlGutter() == nativeTokens.windowControlGutterUnits);

    CHECK(terminal.trafficLightDotSize() == terminal.cellWidth());
    CHECK(terminal.trafficLightGap() == terminal.cellWidth());
    CHECK(terminal.windowControlInset() == terminal.cellWidth());
    CHECK(terminal.windowControlGutter() == terminal.cellWidth());

    // Note the check above is against cellWidth, not cellHeight: a dot is a circle, and resolving its
    // width and height through different quanta would make it an ellipse wherever the cell is not
    // square -- which is every font this chrome is ever set in.

    // The glyph is the switch the QML branches on. Empty means "draw the shape", so a style that
    // stated one would silently change which delegate every window control uses.
    CHECK(native.trafficLightGlyph().isEmpty());
    CHECK(terminal.trafficLightGlyph() == QStringLiteral("●"));

    // The three translucent overlays are the token row's alphas applied to a palette color, so they
    // keep the color and change only its opacity -- a scrim that dropped the hue would dim the window
    // to grey rather than to shadow.
    auto const shadow = QColor(0x20, 0x30, 0x40);
    for (auto const style: { UiStyle::Native, UiStyle::Terminal })
    {
        auto const provider = contour::window::UiStyleProvider(rowOf(style), font);
        auto const& tokens = contour::config::uiStyleTokens(rowOf(style));
        INFO("style: " << static_cast<int>(style));

        // One 8-bit step of margin: QColor stores alpha as a byte, so a percentage never survives
        // the round trip exactly and an equality here would be asserting the quantization, not the
        // token.
        auto const percent = [](int value) {
            return Catch::Approx(static_cast<double>(value) / 100.0).margin(1.0 / 255.0);
        };

        CHECK(provider.modalScrim(shadow).rgb() == shadow.rgb());
        CHECK(provider.modalScrim(shadow).alphaF() == percent(tokens.modalScrimPercent));
        CHECK(provider.modelessScrim(shadow).alphaF() == percent(tokens.modelessScrimPercent));
        // A modal popup must read as more firmly "not now" than a merely dimmed one.
        CHECK(provider.modalScrim(shadow).alphaF() > provider.modelessScrim(shadow).alphaF());
        CHECK(provider.wash(shadow).alphaF() == percent(tokens.hoverWashPercent));
    }

    // QML reaches these by NAME through the meta-object -- the style's Popup.qml and Menu.qml write
    // `chromeStyle.modalScrim(control.palette.shadow)` -- so being Q_INVOKABLE is part of the
    // contract, not an implementation detail. A plain member function leaves the binding resolving to
    // undefined, i.e. a fully transparent scrim, behind a runtime warning nobody reads.
    auto styleProvider = contour::window::UiStyleProvider(rowOf(UiStyle::Terminal), font);
    for (auto const* name: { "wash", "modalScrim", "modelessScrim" })
    {
        INFO("method: " << name);
        auto overlay = QColor {};
        REQUIRE(QMetaObject::invokeMethod(
            &styleProvider, name, Q_RETURN_ARG(QColor, overlay), Q_ARG(QColor, QColor(Qt::black))));
        CHECK(overlay.alphaF() > 0.0); // an invisible overlay is the bug, not the feature
        CHECK(overlay.alphaF() < 1.0); // and an opaque one hides what it is laid over
    }

    // Every glyph the chrome draws has to arrive in QML as a non-empty string, or the control that
    // draws it silently disappears. The separator is the documented exception.
    for (auto const style: { UiStyle::Native, UiStyle::Terminal })
    {
        auto const provider = contour::window::UiStyleProvider(rowOf(style), font);
        INFO("style: " << static_cast<int>(style));
        CHECK(!provider.closeGlyph().isEmpty());
        CHECK(!provider.zoomGlyph().isEmpty());
        CHECK(!provider.newTabGlyph().isEmpty());
        CHECK(!provider.menuGlyph().isEmpty());
        CHECK(!provider.submenuGlyph().isEmpty());
    }
}

namespace
{

/// Runs @p body with the application palette's Window colour set to @p window, restoring it after.
template <typename Body>
void withWindowColor(QColor const& window, Body&& body)
{
    auto const saved = QGuiApplication::palette();
    auto palette = saved;
    palette.setColor(QPalette::Window, window);
    palette.setColor(QPalette::Highlight, QColor(0x12, 0x34, 0x56));
    QGuiApplication::setPalette(palette);
    std::forward<Body>(body)();
    QGuiApplication::setPalette(saved);
}

/// Runs @p body with the application palette's selected-row pair set, restoring it after.
template <typename Body>
void withHighlightPair(QColor const& highlight, QColor const& highlightedText, Body&& body)
{
    auto const saved = QGuiApplication::palette();
    auto palette = saved;
    palette.setColor(QPalette::Highlight, highlight);
    palette.setColor(QPalette::HighlightedText, highlightedText);
    QGuiApplication::setPalette(palette);
    std::forward<Body>(body)();
    QGuiApplication::setPalette(saved);
}

} // namespace

TEST_CASE("UiStyleProvider.statusColor picks the light or dark pair by the palette's window",
          "[contour][uistyle]")
{
    using contour::config::StatusColorRole;
    auto const provider = contour::window::UiStyleProvider(rowOf(UiStyle::Native), QGuiApplication::font());
    auto const role = [](StatusColorRole value) {
        return static_cast<int>(value);
    };

    withWindowColor(QColor(0xF6, 0xF6, 0xF6), [&] {
        CHECK(provider.statusColor(0) == QColor(0xD7, 0x00, 0x15));
        CHECK(provider.statusColor(role(StatusColorRole::Warning)) == QColor(0xC9, 0x34, 0x00));
        CHECK(provider.statusColor(role(StatusColorRole::Success)) == QColor(0x24, 0x8A, 0x3D));
    });

    withWindowColor(QColor(0x1E, 0x1E, 0x1E), [&] {
        CHECK(provider.statusColor(0) == QColor(0xFF, 0x69, 0x61));
        CHECK(provider.statusColor(role(StatusColorRole::Warning)) == QColor(0xFF, 0x9F, 0x0A));
        CHECK(provider.statusColor(role(StatusColorRole::Success)) == QColor(0x32, 0xD7, 0x4B));
    });
}

TEST_CASE("UiStyleProvider.statusColor: Running is the palette accent and bad roles are transparent",
          "[contour][uistyle]")
{
    auto const provider = contour::window::UiStyleProvider(rowOf(UiStyle::Native), QGuiApplication::font());
    auto const running = static_cast<int>(contour::config::StatusColorRole::Running);

    for (auto const window: { QColor(0xF6, 0xF6, 0xF6), QColor(0x1E, 0x1E, 0x1E) })
        withWindowColor(window, [&] {
            CHECK(provider.statusColor(running) == QColor(0x12, 0x34, 0x56));
            CHECK(provider.statusColor(-1).alpha() == 0);
            CHECK(provider.statusColor(99).alpha() == 0);
        });
}

TEST_CASE("UiStyleProvider publishes the pane-dim, notice and font-scale tokens", "[contour][uistyle]")
{
    auto const font = QGuiApplication::font();
    auto const provider = contour::window::UiStyleProvider(rowOf(UiStyle::Native), font);

    CHECK(provider.paneDimColor().rgb() == QColor(Qt::black).rgb());
    CHECK(provider.dotGlyphColor().alpha() == 153);
    CHECK(provider.captionFont().pointSizeF() < font.pointSizeF());
    CHECK(provider.headlineFont().pointSizeF() > font.pointSizeF());
}

TEST_CASE("UiStyleProvider.onStatusColor is white on the status fill in either appearance",
          "[contour][uistyle]")
{
    using contour::config::StatusColorRole;
    auto const provider = contour::window::UiStyleProvider(rowOf(UiStyle::Native), QGuiApplication::font());
    auto const danger = static_cast<int>(StatusColorRole::Danger);

    auto const ratio = [](QColor const& a, QColor const& b) {
        return vtbackend::contrastRatio(contour::platform::toRGBColor(a), contour::platform::toRGBColor(b));
    };

    // A fill takes the light appearance's saturated hue in either one: the dark appearance's pastel text red
    // would want black, and a destructive button would flip ink with the appearance.
    for (auto const window: { QColor(0x1E, 0x1E, 0x1E), QColor(0xF6, 0xF6, 0xF6) })
        withWindowColor(window, [&] {
            CHECK(provider.onStatusColor(danger) == QColor(Qt::white));
            CHECK(ratio(provider.onStatusColor(danger), provider.statusFill(danger)) >= 4.5);
        });
}

TEST_CASE("chromeStyle names the status roles as properties in QML", "[contour][uistyle][qml]")
{
    using contour::window::UiStyleProvider;
    auto engine = QQmlEngine();
    contour::test::installChromeStyle(engine);

    auto const evaluate = [&engine](char const* expression) {
        auto qmlExpression = QQmlExpression(engine.rootContext(), nullptr, QString::fromLatin1(expression));
        auto ok = false;
        auto const value = qmlExpression.evaluate(&ok);
        REQUIRE(!qmlExpression.hasError());
        return value;
    };

    // Not undefined (which toInt() would also report as 0):
    CHECK(evaluate("typeof chromeStyle.statusDanger").toString() == QStringLiteral("number"));
    // Not undefined: statusColor(undefined) would quietly be transparent and nothing else would notice.
    CHECK(evaluate("chromeStyle.statusDanger").toInt() == 0);
    CHECK(evaluate("chromeStyle.statusWarning").toInt() == 1);
    CHECK(evaluate("chromeStyle.statusSuccess").toInt() == 2);
    CHECK(evaluate("chromeStyle.statusRunning").toInt() == 3);

    withWindowColor(QColor(0xF6, 0xF6, 0xF6), [&] {
        auto const color = evaluate("chromeStyle.statusColor(chromeStyle.statusDanger)").value<QColor>();
        CHECK(color == QColor(0xD7, 0x00, 0x15));
    });

    // A new config::StatusColorRole must get a QML name too: one `status...` property per role.
    auto const& meta = UiStyleProvider::staticMetaObject;
    auto const statusProperties =
        std::ranges::count_if(std::views::iota(meta.propertyOffset(), meta.propertyCount()), [](int index) {
            return QByteArrayView(UiStyleProvider::staticMetaObject.property(index).name())
                .startsWith("status");
        });
    CHECK(std::cmp_equal(statusProperties, contour::config::StatusColorRoleCount));
}

TEST_CASE("UiStyleProvider.paletteRevision changes when the application palette does", "[contour][uistyle]")
{
    auto provider = contour::window::UiStyleProvider(rowOf(UiStyle::Native), QGuiApplication::font());
    auto notified = 0;
    QObject::connect(
        &provider, &contour::window::UiStyleProvider::paletteRevisionChanged, [&] { ++notified; });

    auto const before = provider.paletteRevision();
    withWindowColor(QColor(0x1E, 0x1E, 0x1E), [&] { CHECK(provider.paletteRevision() != before); });
    CHECK(notified >= 2); // Once for the change, once for the restore.
}

TEST_CASE("chromeStyle.textWidth is the width a Text lays the label out in", "[contour][uistyle][qml]")
{
    // A budget made of it equals the label drawn. FontMetrics.advanceWidth() does not: Qt gives a bold face
    // at exactly weight 700 a pixel more in the layout than in the advance, which a chip budget fell short
    // by.
    auto engine = QQmlEngine();
    contour::test::installChromeStyle(engine);
    auto const weight = GENERATE(400, 600, 700, 900);
    auto const text = GENERATE(as<QString> {}, QStringLiteral("docs"), QStringLiteral("billing \u25BE"));
    INFO("weight " << weight << ", text " << text.toStdString());

    auto component = QQmlComponent(&engine);
    component.setData("import QtQuick\n"
                      "Text {\n"
                      "    textFormat: Text.PlainText\n"
                      "    font.pixelSize: 11\n"
                      "    readonly property real budget: chromeStyle.textWidth(font, text)\n"
                      "}\n",
                      QUrl());
    auto const label = std::unique_ptr<QObject>(component.create());
    REQUIRE(label);
    auto font = label->property("font").value<QFont>();
    font.setWeight(static_cast<QFont::Weight>(weight));
    label->setProperty("font", font);
    label->setProperty("text", text);
    CHECK(label->property("budget").toReal() == label->property("implicitWidth").toReal());
}

TEST_CASE("chromeStyle.statusColor bindings re-evaluate on a palette change", "[contour][uistyle][qml]")
{
    auto engine = QQmlEngine();
    contour::test::installChromeStyle(engine);

    auto component = QQmlComponent(&engine);
    component.setData("import QtQuick\n"
                      "QtObject {\n"
                      "    property color danger: chromeStyle.paletteRevision < 0\n"
                      "        ? \"transparent\" : chromeStyle.statusColor(chromeStyle.statusDanger)\n"
                      "}\n",
                      QUrl());
    withWindowColor(QColor(0xF6, 0xF6, 0xF6), [&] {
        auto const object = std::unique_ptr<QObject>(component.create());
        REQUIRE(object);
        CHECK(object->property("danger").value<QColor>() == QColor(0xD7, 0x00, 0x15));

        withWindowColor(QColor(0x1E, 0x1E, 0x1E), [&] {
            CHECK(object->property("danger").value<QColor>() == QColor(0xFF, 0x69, 0x61));
        });
    });
}

namespace
{

/// @return @p provider's group @p group, as QML reaches it through `chromeStyle.<group>`.
[[nodiscard]] QObject* groupOf(contour::window::UiStyleProvider const& provider, char const* group)
{
    auto* object = provider.property(group).value<QObject*>();
    REQUIRE(object != nullptr);
    return object;
}

/// @return Token @p name of @p provider's group @p group.
[[nodiscard]] QVariant tokenOf(contour::window::UiStyleProvider const& provider,
                               char const* group,
                               char const* name)
{
    auto const value = groupOf(provider, group)->property(name);
    REQUIRE(value.isValid());
    return value;
}

} // namespace

TEST_CASE("UiStyleProvider publishes the 1a token groups per row", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::window::chromeInputsFor;
    using contour::window::UiStyleProvider;
    auto const font = QGuiApplication::font();

    auto const mac = UiStyleProvider(chromeInputsFor(ChromeStyle::MacOS, font));
    CHECK(tokenOf(mac, "size", "toast").toReal() == 36.0);
    CHECK(tokenOf(mac, "radii", "toast").toReal() == 18.0);
    CHECK(tokenOf(mac, "size", "swatchWidth").toReal() == 16.0);
    CHECK(tokenOf(mac, "size", "swatchHeight").toReal() == 16.0);
    CHECK(tokenOf(mac, "size", "settingsWidth").toReal() == 960.0);
    CHECK(tokenOf(mac, "size", "settingsMinHeight").toReal() == 480.0);
    CHECK(tokenOf(mac, "motion", "standard").toInt() == 160);
    CHECK(tokenOf(mac, "space", "s10").toReal() == 32.0);
    CHECK(tokenOf(mac, "material", "titleBand").toInt() == tokenOf(mac, "material", "solid").toInt());
    CHECK(tokenOf(mac, "layout", "dialog").toInt() == tokenOf(mac, "layout", "sheet").toInt());
    CHECK(tokenOf(mac, "contrast", "separatorAlpha").toReal() == Catch::Approx(0.10));
    CHECK(tokenOf(mac, "type", "body").value<QFont>().pixelSize() == 13);
    auto* e2 = tokenOf(mac, "elevation", "e2").value<QObject*>();
    REQUIRE(e2 != nullptr);
    CHECK(e2->property("blur").toReal() == 16.0);
    CHECK(e2->property("opacity").toReal() == Catch::Approx(0.25));

    auto const terminal = UiStyleProvider(chromeInputsFor(ChromeStyle::Terminal, font));
    CHECK(tokenOf(terminal, "size", "toast").toReal() == terminal.cellHeight());
    CHECK(tokenOf(terminal, "size", "dialogWidth").toReal() == Catch::Approx(32 * terminal.widthQuantum()));
    // A swatch is a two-cell block, one row high.
    CHECK(tokenOf(terminal, "size", "swatchWidth").toReal() == Catch::Approx(2 * terminal.cellWidth()));
    CHECK(tokenOf(terminal, "size", "swatchHeight").toReal() == Catch::Approx(terminal.cellHeight()));
    CHECK(tokenOf(terminal, "size", "settingsWidth").toReal()
          == Catch::Approx(120 * terminal.widthQuantum()));
    CHECK(tokenOf(terminal, "size", "settingsHeight").toReal() == Catch::Approx(40 * terminal.cellHeight()));
    CHECK(tokenOf(terminal, "size", "settingsMinWidth").toReal()
          == Catch::Approx(90 * terminal.widthQuantum()));
    CHECK(tokenOf(terminal, "radii", "toast").toReal() == 0.0);
    CHECK(tokenOf(terminal, "tui", "toastStyle").toInt() == tokenOf(terminal, "tui", "inverse").toInt());
    CHECK(tokenOf(terminal, "tui", "inactivePaneOpacity").toReal() == Catch::Approx(0.62));
    // A zero type size is the chrome font itself, which keeps the Terminal row on the grid.
    CHECK(tokenOf(terminal, "type", "title").value<QFont>() == font);
}

TEST_CASE("UiStyleProvider publishes the header bar's tokens under ContourLinux", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::config::HeaderBarArrangement;
    auto const linuxStyle = contour::window::UiStyleProvider(
        contour::window::chromeInputsFor(ChromeStyle::ContourLinux, QGuiApplication::font()));
    CHECK(tokenOf(linuxStyle, "size", "windowButton").toReal() == 24.0);
    CHECK(tokenOf(linuxStyle, "size", "windowButtonGlyph").toReal() == 10.0);
    CHECK(tokenOf(linuxStyle, "size", "headerIcon").toReal() == 16.0);
    CHECK(tokenOf(linuxStyle, "size", "controlsSeparator").toReal() == 20.0);
    CHECK(tokenOf(linuxStyle, "size", "findBar").toReal() == 34.0);
    CHECK(tokenOf(linuxStyle, "radii", "window").toReal() == 12.0);
    CHECK(tokenOf(linuxStyle, "radii", "windowButton").toReal() == 12.0);
    CHECK(tokenOf(linuxStyle, "radii", "menuRow").toReal() == 6.0);
    CHECK(tokenOf(linuxStyle, "layout", "headerBar").toInt()
          == static_cast<int>(HeaderBarArrangement::Unified));
    CHECK(tokenOf(linuxStyle, "layout", "band").toInt() == static_cast<int>(HeaderBarArrangement::Band));
    CHECK(tokenOf(linuxStyle, "layout", "unified").toInt()
          == static_cast<int>(HeaderBarArrangement::Unified));
}

TEST_CASE("UiStyleProvider: headerBarVariant names the canvas's header bar", "[contour][uistyle]")
{
    using contour::config::HeaderBarArrangement;
    using contour::config::TabShape;
    using namespace contour::window;
    auto const map =
        headerBarVariant(resolveHeaderBar(HeaderBarInputs { .arrangement = HeaderBarArrangement::Unified,
                                                            .shape = TabShape::Pill,
                                                            .frame = WindowFrame::ClientBand,
                                                            .leading = ControlsPresence::None,
                                                            .trailing = ControlsPresence::Present }));
    CHECK(map["newTab"].toString() == "leading");
    CHECK(map["search"].toString() == "trailing");
    CHECK(map["mainMenu"].toString() == "trailing");
    CHECK_FALSE(map["leadingSeparator"].toBool());
    CHECK(map["trailingSeparator"].toBool());
    // The same slots, indexed by HeaderBarItem, which is how the QML's Repeater filters the item rows.
    CHECK(map["slots"].toStringList() == QStringList { "leading", "trailing", "trailing" });
    CHECK(map["slots"].toList().size() == static_cast<qsizetype>(HeaderBarItemCount));
}

TEST_CASE("UiStyleProvider: headerBar answers the table for every row, frame and side", "[contour][uistyle]")
{
    using namespace contour::window;
    for (auto const index: std::views::iota(std::size_t { 0 }, contour::config::detail::ChromeStyleCount))
    {
        auto const style = static_cast<contour::config::ChromeStyle>(index);
        auto const provider = UiStyleProvider(chromeInputsFor(style, QGuiApplication::font()));
        auto const& layout = provider.resolvedRow().layout;
        for (auto const nativeFrame: { false, true })
            for (auto const [leading, trailing]: { std::pair { 0, 0 }, { 0, 3 }, { 3, 0 }, { 1, 2 } })
            {
                INFO("row " << index << " native " << nativeFrame << " leading " << leading << " trailing "
                            << trailing);
                auto const presence = [](int count) {
                    return count > 0 ? ControlsPresence::Present : ControlsPresence::None;
                };
                auto const expected = resolveHeaderBar(HeaderBarInputs {
                    .arrangement = layout.headerBar,
                    .shape = layout.tabShape,
                    .frame = nativeFrame ? WindowFrame::NativeFrame : WindowFrame::ClientBand,
                    .leading = presence(leading),
                    .trailing = presence(trailing) });
                CHECK(provider.headerBar(nativeFrame, leading, trailing) == headerBarVariant(expected));
            }
    }
}

TEST_CASE("UiStyleProvider publishes the header bar's items", "[contour][uistyle]")
{
    using namespace contour::window;
    auto const provider =
        UiStyleProvider(chromeInputsFor(contour::config::ChromeStyle::ContourLinux, QGuiApplication::font()));
    auto const items = provider.headerBarItems();
    REQUIRE(std::cmp_equal(items.size(), HeaderBarItems.size()));
    for (auto const& [value, row]: std::views::zip(items, HeaderBarItems))
    {
        auto const map = value.toMap();
        CHECK(map["item"].toInt() == static_cast<int>(row.item));
        CHECK(map["objectName"].toString().toStdString() == row.objectName);
        CHECK(map["accessibleName"].toString().toStdString() == row.accessibleName);
        CHECK(map["iconName"].toString().toStdString() == row.iconName);
        CHECK(map["bundledIcon"].toString().toStdString() == row.bundledIcon);
        CHECK(map["menu"].toString().toStdString() == headerBarMenuName(row.menu));
    }
}

TEST_CASE("UiStyleProvider publishes the picker row's open-in-new-window face",
          "[contour][uistyle][switcher]")
{
    using contour::config::ChromeStyle;
    using contour::config::SidebarLook;
    struct Case
    {
        ChromeStyle row;
        SidebarLook look;
    };
    for (auto const& [row, look]: { Case { ChromeStyle::MacOS, SidebarLook::SourceList },
                                    Case { ChromeStyle::Fluent, SidebarLook::NavigationPane },
                                    Case { ChromeStyle::ContourLinux, SidebarLook::HeaderPane },
                                    Case { ChromeStyle::Terminal, SidebarLook::CellTree } })
    {
        INFO("row " << static_cast<int>(row));
        auto const provider =
            contour::window::UiStyleProvider(contour::window::chromeInputsFor(row, QGuiApplication::font()));
        auto const map = provider.pickerAccessory();
        auto const& face = contour::window::pickerAccessoryFace(look);
        CHECK(map["iconName"].toString().toStdString() == face.iconName);
        CHECK(map["bundledIcon"].toString().toStdString() == face.bundledIcon);
        CHECK(map["glyph"].toString().toStdString() == face.glyph);
    }
}

TEST_CASE("UiStyleProvider applies Reduce Motion", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::config::MotionPreference;
    auto inputs = contour::window::chromeInputsFor(ChromeStyle::MacOS, QGuiApplication::font());
    inputs.accessibility.motion = MotionPreference::Reduced;
    auto const provider = contour::window::UiStyleProvider(inputs);

    CHECK(tokenOf(provider, "motion", "fast").toInt() == 100);
    CHECK(tokenOf(provider, "motion", "standard").toInt() == 100);
    CHECK(tokenOf(provider, "motion", "emphasized").toInt() == 100);
    CHECK(tokenOf(provider, "motion", "travel").toReal() == 0.0);
}

TEST_CASE("UiStyleProvider takes Running from the platform accent", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::window::UiStyleProvider;
    using vtbackend::operator""_rgb;
    auto inputs = contour::window::chromeInputsFor(ChromeStyle::MacOS, QGuiApplication::font());

    SECTION("with a platform accent")
    {
        inputs.appearance.accent = 0xFF00AA_rgb;
        auto const provider = UiStyleProvider(inputs);
        CHECK(provider.statusColor(UiStyleProvider::statusRunning()) == QColor(0xFF, 0x00, 0xAA));
        CHECK(provider.accentColor() == QColor(0xFF, 0x00, 0xAA));
        CHECK(provider.property("accentColor").value<QColor>() == QColor(0xFF, 0x00, 0xAA));
    }

    SECTION("without one")
    {
        auto const provider = UiStyleProvider(inputs);
        auto const highlight = QGuiApplication::palette().color(QPalette::Highlight);
        CHECK(provider.statusColor(UiStyleProvider::statusRunning()) == highlight);
        CHECK(provider.accentColor() == highlight);
    }
}

TEST_CASE("UiStyleProvider.contrastWash keeps a hovered primary label at 3:1 on every accent",
          "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::window::UiStyleProvider;
    using vtbackend::operator""_rgb;

    auto const composite = [](QColor const& wash, QColor const& fill) {
        auto const a = wash.alphaF();
        auto const mix = [a](float top, float bottom) {
            return (top * a) + (bottom * (1.0F - a));
        };
        return QColor::fromRgbF(mix(wash.redF(), fill.redF()),
                                mix(wash.greenF(), fill.greenF()),
                                mix(wash.blueF(), fill.blueF()));
    };
    auto const contrast = [](QColor const& a, QColor const& b) {
        return vtbackend::contrastRatio(contour::platform::toRGBColor(a), contour::platform::toRGBColor(b));
    };

    constexpr auto Levels = std::array<uint8_t, 6> { 0x00, 0x40, 0x80, 0xA0, 0xC0, 0xFF };
    constexpr auto MinimumLabelContrast = 3.0;
    auto const row = GENERATE(ChromeStyle::MacOS, ChromeStyle::Fluent, ChromeStyle::ContourLinux);
    auto inputs = contour::window::chromeInputsFor(row, QGuiApplication::font());
    // Every accent on a 6x6x6 grid. Nested loops rather than std::views::cartesian_product, which libc++
    // lacks.
    auto accents = std::vector<vtbackend::RGBColor> {};
    for (auto const r: Levels)
        for (auto const g: Levels)
            for (auto const b: Levels)
                accents.emplace_back(r, g, b);
    for (auto const accent: accents)
    {
        inputs.appearance.accent = accent;
        auto const provider = UiStyleProvider(inputs);
        auto const fill = provider.accentColor();
        auto const ink = provider.onStatusColor(UiStyleProvider::statusRunning());
        CAPTURE(fill.name().toStdString(), ink.name().toStdString());
        // Hovered and pressed lay the same wash.
        CHECK(contrast(composite(provider.contrastWash(ink), fill), ink) >= MinimumLabelContrast);
        // And it never costs the label contrast it had.
        CHECK(contrast(composite(provider.contrastWash(ink), fill), ink) >= contrast(fill, ink));
    }
}

TEST_CASE("UiStyleProvider resolves the colour roles", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::config::SchemeSlot;
    using contour::window::UiStyleProvider;
    auto const font = QGuiApplication::font();

    auto terminalInputs = contour::window::chromeInputsFor(ChromeStyle::Terminal, font);
    terminalInputs.scheme.bySlot[static_cast<size_t>(SchemeSlot::Bar)] = vtbackend::RGBColor(0x123456);
    auto const terminal = UiStyleProvider(terminalInputs);
    CHECK(tokenOf(terminal, "colors", "bannerFill").value<QColor>() == QColor(0x12, 0x34, 0x56));

    auto const mac = UiStyleProvider(contour::window::chromeInputsFor(ChromeStyle::MacOS, font));
    auto const toastFill = tokenOf(mac, "colors", "toastFill").value<QColor>();
    CHECK(toastFill.rgb() == QColor(0x28, 0x28, 0x2C).rgb());
    CHECK(toastFill.alphaF() == Catch::Approx(0.92).margin(0.005));

    // A palette source follows the application palette, and says so.
    auto notified = 0;
    auto const* colors = qobject_cast<contour::window::ChromeColorTokens const*>(groupOf(mac, "colors"));
    REQUIRE(colors != nullptr);
    QObject::connect(colors, &contour::window::ChromeColorTokens::changed, [&] { ++notified; });
    withWindowColor(QColor(0x1E, 0x1E, 0x1E), [&] {
        CHECK(tokenOf(mac, "colors", "bannerFill").value<QColor>() == QColor(0x1E, 0x1E, 0x1E));
    });
    CHECK(notified >= 2);
}

TEST_CASE("ChromeStyleHost republishes chromeStyle and keeps the old provider alive for the event",
          "[contour][chromehost][qml]")
{
    using contour::config::ChromeStyle;
    using contour::config::MotionPreference;
    using contour::window::ChromeStyleHost;

    // Declared before the engine so the host, and the provider the engine borrows, outlive it.
    auto host = std::optional<ChromeStyleHost>();
    auto engine = QQmlEngine();

    auto inputs = contour::window::chromeInputsFor(ChromeStyle::MacOS, QGuiApplication::font());
    host.emplace(*engine.rootContext(), inputs);
    // After the first provider: its font metrics may log Qt's one-off font-alias notice, which says
    // nothing about the QML under test.
    auto const capture = contour::test::QmlMessageCapture();

    auto component = QQmlComponent(&engine);
    component.setData("import QtQuick\nItem { property int d: chromeStyle.motion.standard }\n", QUrl());
    auto const object = std::unique_ptr<QObject>(component.create());
    REQUIRE(object);
    CHECK(object->property("d").toInt() == 160);

    auto* const unchanged = &host->provider();
    host->update(inputs);
    CHECK(&host->provider() == unchanged);

    auto const first = QPointer<contour::window::UiStyleProvider>(&host->provider());
    inputs.accessibility.motion = MotionPreference::Reduced;
    host->update(inputs);
    CHECK(object->property("d").toInt() == 100);
    CHECK(host->inputs() == inputs);
    CHECK(&host->provider() != first.data());
    CHECK(!first.isNull());

    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    CHECK(first.isNull());
    INFO(capture.messages().join(QStringLiteral("\n")).toStdString());
    CHECK(capture.messages().isEmpty());
}

TEST_CASE("ChromeStyleHost: a scroller-style flip rebuilds no provider", "[contour][chromehost][qml]")
{
    // The scroller style is a session's (the overlay scrollbar's mode); the chrome reads none of it.
    using contour::config::ScrollBarMode;
    auto engine = QQmlEngine();
    auto inputs =
        contour::window::chromeInputsFor(contour::config::ChromeStyle::MacOS, QGuiApplication::font());
    auto appearance = contour::platform::PlatformAppearance {};
    appearance.scrollBars = ScrollBarMode::Overlay;
    inputs.appearance = contour::window::chromeAppearanceOf(appearance);
    auto host = contour::window::ChromeStyleHost(*engine.rootContext(), inputs);
    auto const* const provider = &host.provider();

    appearance.scrollBars = ScrollBarMode::Always;
    inputs.appearance = contour::window::chromeAppearanceOf(appearance);
    host.update(inputs);
    CHECK(&host.provider() == provider);
    CHECK_FALSE(contour::window::chromeAppearanceOf(appearance).scrollBars.has_value());
}

TEST_CASE("ChromeStyleHost: an OS light/dark or button-layout flip rebuilds no provider",
          "[contour][chromehost][qml]")
{
    // The OS's light/dark is the terminal's preference; the chrome reads it only through the scheme of the
    // palette that preference selects, which is an input of its own.
    using vtbackend::ColorPreference;
    auto engine = QQmlEngine();
    auto inputs =
        contour::window::chromeInputsFor(contour::config::ChromeStyle::MacOS, QGuiApplication::font());
    auto appearance = contour::platform::PlatformAppearance {};
    appearance.colorScheme = ColorPreference::Dark;
    inputs.appearance = contour::window::chromeAppearanceOf(appearance);
    auto host = contour::window::ChromeStyleHost(*engine.rootContext(), inputs);
    auto const* const provider = &host.provider();

    appearance.colorScheme = ColorPreference::Light;
    inputs.appearance = contour::window::chromeAppearanceOf(appearance);
    host.update(inputs);
    CHECK(&host.provider() == provider);
    CHECK_FALSE(contour::window::chromeAppearanceOf(appearance).colorScheme.has_value());

    appearance.buttonLayout =
        contour::config::WindowButtonLayout { .leading = { contour::config::WindowControlKind::Close },
                                              .trailing = {} };
    inputs.appearance = contour::window::chromeAppearanceOf(appearance);
    host.update(inputs);
    CHECK(&host.provider() == provider);
    CHECK_FALSE(contour::window::chromeAppearanceOf(appearance).buttonLayout.has_value());
}

namespace
{

/// @p top laid over the opaque @p bottom, as the compositor paints it.
[[nodiscard]] QColor over(QColor const& top, QColor const& bottom)
{
    auto const a = top.alphaF();
    auto const mix = [a](float t, float b) {
        return (t * a) + (b * (1.0F - a));
    };
    return QColor::fromRgbF(
        mix(top.redF(), bottom.redF()), mix(top.greenF(), bottom.greenF()), mix(top.blueF(), bottom.blueF()));
}

/// @return The WCAG contrast ratio of two opaque colours.
[[nodiscard]] double contrastOf(QColor const& a, QColor const& b)
{
    return vtbackend::contrastRatio(contour::platform::toRGBColor(a), contour::platform::toRGBColor(b));
}

/// A model that reports nothing, for reading its tab colour palette.
class SilentModelEvents final: public vtworkspace::ModelEvents
{
  public:
    void tabAdded(vtworkspace::WorkspaceId, vtworkspace::TabId, int) override {}
    void tabClosed(vtworkspace::WorkspaceId, vtworkspace::TabId, int) override {}
    void tabMoved(vtworkspace::WorkspaceId, vtworkspace::TabId, int, int) override {}
    void activeTabChanged(vtworkspace::WorkspaceId, vtworkspace::TabId, int) override {}
    void paneSplit(vtworkspace::TabId, vtworkspace::PaneId, vtworkspace::PaneId) override {}
    void paneClosed(vtworkspace::TabId, vtworkspace::PaneId, vtworkspace::PaneId) override {}
    void activePaneChanged(vtworkspace::TabId, vtworkspace::PaneId) override {}
    void paneRatioChanged(vtworkspace::TabId, vtworkspace::PaneId, double) override {}
    void tabTitleChanged(vtworkspace::TabId) override {}
    void tabColorChanged(vtworkspace::TabId) override {}
};

/// The window colours of the two chromes the kit's tables are drawn for.
constexpr auto LightChrome = QRgb { 0xF5F5F7 };
constexpr auto DarkChrome = QRgb { 0x1E1E1E };

} // namespace

TEST_CASE("UiStyleProvider resolves the tab and chip roles on a light and a dark chrome",
          "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::platform::atOpacity;
    auto const mac = contour::window::UiStyleProvider(
        contour::window::chromeInputsFor(ChromeStyle::MacOS, QGuiApplication::font()));
    auto const role = [&mac](char const* name) {
        return tokenOf(mac, "colors", name).value<QColor>();
    };

    withWindowColor(QColor(LightChrome), [&] {
        CHECK(role("tabWellFill") == atOpacity(QColor(Qt::black), 5));
        CHECK(role("tabHoverFill") == atOpacity(QColor(Qt::black), 8));
        CHECK(role("controlPressedFill") == atOpacity(QColor(Qt::black), 12));
        CHECK(role("tabTextActive") == atOpacity(QColor(Qt::black), 88));
        CHECK(role("tabText") == atOpacity(QColor(Qt::black), 60));
        CHECK(role("tabTextDimmed") == atOpacity(QColor(Qt::black), 45));
        CHECK(role("tabActiveFill") == QColor(0xFFFFFF));
        CHECK(role("chipFill") == atOpacity(QColor(Qt::black), 5));
        CHECK(role("chipTextStrong") == atOpacity(QColor(Qt::black), 88));
    });
    withWindowColor(QColor(DarkChrome), [&] {
        CHECK(role("tabWellFill") == atOpacity(QColor(Qt::white), 6));
        CHECK(role("tabTextActive") == atOpacity(QColor(Qt::white), 92));
        CHECK(role("tabText") == atOpacity(QColor(Qt::white), 62));
        CHECK(role("tabTextDimmed") == atOpacity(QColor(Qt::white), 50));
        CHECK(role("tabActiveFill") == QColor(0x2C2C2E));
    });
}

TEST_CASE("UiStyleProvider: the tab text reads at 4.5:1 on every fill it sits on", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    auto const mac = contour::window::UiStyleProvider(
        contour::window::chromeInputsFor(ChromeStyle::MacOS, QGuiApplication::font()));
    auto const role = [&mac](char const* name) {
        return tokenOf(mac, "colors", name).value<QColor>();
    };
    auto const tint = tokenOf(mac, "tint", "tab").toReal();
    CHECK(tint == Catch::Approx(0.20));

    auto events = SilentModelEvents {};
    auto nextSession = uint64_t { 1 };
    auto const model =
        vtworkspace::SessionModel { events, [&] { return vtworkspace::SessionId { nextSession++ }; } };
    REQUIRE(!model.colorPalette().empty());

    for (auto const window: { QColor(LightChrome), QColor(DarkChrome) })
        withWindowColor(window, [&] {
            INFO("chrome: " << window.name().toStdString());
            auto const well = over(role("tabWellFill"), window);
            auto const active = over(role("tabActiveFill"), window);
            auto const chip = over(role("chipFill"), window);
            CHECK(contrastOf(over(role("tabTextActive"), active), active) >= 4.5);
            CHECK(contrastOf(over(role("tabText"), well), well) >= 4.5);
            CHECK(contrastOf(over(role("chipText"), chip), chip) >= 4.5);
            // The dimmed label is the inactive window's: WCAG 1.4.3 exempts an inactive component's
            // text, so it is held to the 3:1 a non-text mark (the uncoloured tab icon) needs.
            CHECK(contrastOf(over(role("tabTextDimmed"), well), well) >= 3.0);

            for (auto const& swatch: model.colorPalette())
            {
                auto tinted = contour::platform::toQColor(swatch);
                tinted.setAlphaF(static_cast<float>(tint));
                auto const activePill = over(tinted, active);
                auto const inactivePill = over(tinted, well);
                INFO("swatch: " << contour::platform::toQColor(swatch).name().toStdString());
                CHECK(contrastOf(over(role("tabTextActive"), activePill), activePill) >= 4.5);
                // A coloured inactive tab is still active UI: its label is the tinted one.
                CHECK(contrastOf(over(role("tabTextTinted"), inactivePill), inactivePill) >= 4.5);
            }
        });
}

namespace
{
/// @return The hue of @p color in degrees.
[[nodiscard]] double hueOf(QColor const& color)
{
    return color.hsvHueF() * 360.0;
}

/// @return How far apart two hues are on the colour wheel, in degrees.
[[nodiscard]] double hueDistance(double a, double b)
{
    auto const apart = std::fmod(std::abs(a - b), 360.0);
    return std::min(apart, 360.0 - apart);
}
} // namespace

TEST_CASE("UiStyleProvider: the active tab and the window buttons read on every row, appearance and bundled "
          "scheme",
          "[contour][uistyle]")
{
    // The active tab's label on its fill (text, 4.5:1), and a window button's glyph on the button's round
    // fill (a non-text mark, 3:1) at rest, hovered and pressed, each composited over the bar the way QML
    // draws them. The glyph (WindowButtonGlyph) is the bar's own ink: the kit's primary label on a native
    // row, the bar's ink on the Terminal row. The round fill itself is not held to a ratio against the bar:
    // the glyph identifies the button (WCAG 1.4.11), and the fill is the canvas's quiet 11 % wash.
    using contour::config::ChromeColorRole;
    using contour::config::ChromeStyle;
    using contour::config::MinimumMarkContrast;
    using contour::config::MinimumTextContrast;
    using contour::config::SchemeSlot;
    using contour::window::UiStyleProvider;
    using enum ChromeColorRole;

    for (auto const name: vtbackend::defaultColorPaletteNames())
    {
        INFO("scheme: " << name);
        auto palette = vtbackend::ColorPalette {};
        REQUIRE(vtbackend::defaultColorPalettes(name, palette));
        for (auto const index: std::views::iota(size_t { 0 }, contour::config::detail::ChromeStyleCount))
        {
            auto const style = static_cast<ChromeStyle>(index);
            CAPTURE(index);
            auto inputs = contour::window::chromeInputsFor(style, QGuiApplication::font());
            inputs.scheme = contour::config::chromeSchemeColorsOf(palette);
            auto const provider = UiStyleProvider(inputs);
            auto const* colors =
                qobject_cast<contour::window::ChromeColorTokens const*>(groupOf(provider, "colors"));
            REQUIRE(colors != nullptr);
            for (auto const window: { QColor(LightChrome), QColor(DarkChrome) })
                withWindowColor(window, [&] {
                    INFO("chrome: " << window.name().toStdString());
                    auto const bar = style == ChromeStyle::Terminal ? colors->color(BannerFill) : window;
                    auto const active = over(colors->color(TabActiveFill), bar);
                    CHECK(contrastOf(over(colors->color(TabTextActive), active), active)
                          >= MinimumTextContrast);
                    // At rest, hovered and pressed: the glyph is drawn in WindowButtonGlyph on each fill.
                    for (auto const fill:
                         { WindowButtonFill, WindowButtonHoverFill, WindowButtonPressedFill })
                    {
                        CAPTURE(static_cast<int>(fill));
                        auto const button = over(colors->color(fill), bar);
                        CHECK(contrastOf(over(colors->color(WindowButtonGlyph), button), button)
                              >= MinimumMarkContrast);
                    }
                });
        }
    }
}

TEST_CASE("UiStyleProvider: the native rows' status marks read as their meaning", "[contour][uistyle]")
{
    // A mark -- a badge's dot, ring, disc or glyph, the host chip's dot -- is drawn in the status hue's mark
    // ink, not in the ink its text is darkened to: on a light chrome the text Warning is darkened so far
    // towards red that a Blocked disc read as a failure. A mark is a non-text graphic, so it is held to
    // WCAG 1.4.11's 3:1 against every surface it sits on.
    using contour::config::ChromeStyle;
    using contour::config::StatusColorRole;
    using contour::window::TabBadgeKind;
    using vtbackend::operator""_rgb;
    constexpr auto MarkKinds = std::array {
        TabBadgeKind::Output,  TabBadgeKind::Error,   TabBadgeKind::Done,
        TabBadgeKind::Blocked, TabBadgeKind::Working,
    };
    for (auto const row: { ChromeStyle::MacOS, ChromeStyle::Fluent, ChromeStyle::ContourLinux })
    {
        auto inputs = contour::window::chromeInputsFor(row, QGuiApplication::font());
        inputs.appearance.accent = 0x007AFF_rgb; // Running is the system accent: measured at the kit's
        auto const provider = contour::window::UiStyleProvider(inputs);
        auto const role = [&provider](char const* name) {
            return tokenOf(provider, "colors", name).value<QColor>();
        };
        for (auto const window: { QColor(LightChrome), QColor(DarkChrome) })
            withWindowColor(window, [&] {
                INFO("row " << int(row) << ", chrome " << window.name().toStdString());
                auto const warning = provider.statusInk(static_cast<int>(StatusColorRole::Warning));
                auto const danger = provider.statusInk(static_cast<int>(StatusColorRole::Danger));
                // The kit's own pair (#FF9500, #D70015) is 41 degrees apart; the text pair, 21.
                CHECK(hueDistance(hueOf(warning), hueOf(danger)) >= 30.0);

                auto const surfaces = std::array {
                    window,
                    over(role("tabWellFill"), window),
                    over(role("tabActiveFill"), window),
                    over(role("chipFill"), window),
                };
                auto marks = std::vector<std::pair<std::string, QColor>> {};
                for (auto const kind: MarkKinds)
                {
                    auto const look = provider.badgeLook(static_cast<int>(kind));
                    marks.emplace_back(look.value("name").toString().toStdString(),
                                       look.value("ink").value<QColor>());
                }
                for (auto const state:
                     std::views::iota(std::size_t { 0 }, contour::window::HostChipStateCount))
                    marks.emplace_back(
                        "host dot " + std::to_string(state),
                        provider.hostChipLook(static_cast<int>(state)).value("dot").value<QColor>());
                for (auto const& [name, ink]: marks)
                    for (auto const& surface: surfaces)
                    {
                        INFO(name << " on " << surface.name().toStdString());
                        CHECK(contrastOf(over(ink, surface), surface) >= 3.0);
                    }
            });
    }
}

TEST_CASE("UiStyleProvider: progressColor is the accent while running", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::config::StatusColorRole;
    using vtbackend::operator""_rgb;
    auto inputs = contour::window::chromeInputsFor(ChromeStyle::MacOS, QGuiApplication::font());
    inputs.appearance.accent = 0x007AFF_rgb;
    auto const provider = contour::window::UiStyleProvider(inputs);
    auto const danger = static_cast<int>(StatusColorRole::Danger);

    for (auto const window: { QColor(LightChrome), QColor(DarkChrome) })
        withWindowColor(window, [&] {
            CHECK(provider.progressColor(1) == QColor(0x007AFF));
            CHECK(provider.progressColor(3) == QColor(0x007AFF));
            // A progress bar is a mark: the mark ink, which for Danger is its text ink too.
            CHECK(provider.progressColor(2) == provider.statusColor(danger));
            CHECK(provider.progressColor(4)
                  == provider.statusColor(StatusColorRole::Warning, contour::config::StatusInkUse::Mark));
            CHECK(provider.progressColor(0).alpha() == 0);
            CHECK(provider.progressColor(5).alpha() == 0);
            CHECK(provider.progressColor(-1).alpha() == 0);
            // "This failed" is the status token, on any surface the error text sits on.
            CHECK(provider.errorColor() == provider.statusColor(danger));
        });
    CHECK(provider.statusInk(-1).alpha() == 0);
    CHECK(provider.statusInk(static_cast<int>(contour::config::StatusColorRoleCount)).alpha() == 0);
}

TEST_CASE("UiStyleProvider: the Terminal row's band is its bar, in either appearance", "[contour][uistyle]")
{
    // Every chrome surface of the Terminal row takes its colours from the scheme's bar: the band too. Painted
    // in the palette's window colour, a light appearance put the bar's white title, controls and status
    // glyphs on a light band.
    using contour::config::BandFill;
    using contour::config::ChromeStyle;
    using contour::config::SchemeSlot;
    auto const appearance = GENERATE(vtbackend::ColorPreference::Light, vtbackend::ColorPreference::Dark);
    auto const schemeName = GENERATE(as<std::string_view> {}, "contour-light", "contour-dark", "contour");
    CAPTURE(static_cast<int>(appearance), schemeName);
    contour::test::ScopedChromeAppearance const forced { appearance };
    auto palette = vtbackend::ColorPalette {};
    REQUIRE(vtbackend::defaultColorPalettes(std::string(schemeName), palette));
    auto inputs = contour::window::chromeInputsFor(ChromeStyle::Terminal, QGuiApplication::font());
    inputs.scheme = contour::config::chromeSchemeColorsOf(palette);
    auto const terminal = contour::window::UiStyleProvider(inputs);
    auto const bar = contour::platform::toQColor(inputs.scheme.bySlot[static_cast<size_t>(SchemeSlot::Bar)]);

    // The band and the tabs-only bar paint the bar, for every frame, mode and centre.
    CHECK(terminal.restingBandFill() == static_cast<int>(BandFill::SchemeBar));
    CHECK(terminal.bandFillColor(terminal.restingBandFill()) == bar);
    for (auto const frame: { 0, 1 })
        for (auto const mode: { 0, 1 })
            for (auto const* centre: { "empty", "tabs", "title" })
            {
                CAPTURE(frame, mode, centre);
                CHECK(terminal.bandFill(frame, mode, QString::fromLatin1(centre)) == bar);
            }

    // What is drawn on it reads on it: the title and tabs at 4.5:1, the window's dots and status glyphs as
    // marks at 3:1 at least (they keep 4.5:1, being inks of the bar), the inactive controls at 3:1.
    auto const role = [&terminal](char const* name) {
        return tokenOf(terminal, "colors", name).value<QColor>();
    };
    for (auto const* name: { "tabText", "windowButtonGlyph", "chipText", "paletteText" })
    {
        CAPTURE(name);
        CHECK(contrastOf(role(name), bar) >= 4.5);
    }
    CHECK(contrastOf(role("captionGlyphInactive"), bar) >= 3.0);
    for (auto const status: std::views::iota(0, static_cast<int>(contour::config::StatusColorRoleCount)))
    {
        CAPTURE(status);
        CHECK(contrastOf(terminal.statusInk(status), bar) >= 4.5);
    }
    // The surfaces beside the band are the same bar: one palette per appearance.
    for (auto const* name: { "sidebarFill", "paletteSurface", "paneHeaderFill", "bannerFill", "tabWellFill" })
    {
        CAPTURE(name);
        CHECK(role(name) == bar);
    }
}

TEST_CASE("UiStyleProvider: a status fill carries the one on-accent ink", "[contour][uistyle]")
{
    // A default button, the exited footer's Run Again: white on the accent wherever white can read on a shade
    // of it, on every row and in either appearance -- never near-black on blue in one place and white in
    // another.
    using contour::config::ChromeStyle;
    auto const appearance = GENERATE(vtbackend::ColorPreference::Light, vtbackend::ColorPreference::Dark);
    auto const style =
        GENERATE(ChromeStyle::MacOS, ChromeStyle::Fluent, ChromeStyle::ContourLinux, ChromeStyle::Terminal);
    CAPTURE(static_cast<int>(appearance), static_cast<int>(style));
    contour::test::ScopedChromeAppearance const forced { appearance };
    auto const provider =
        contour::window::UiStyleProvider(contour::window::chromeInputsFor(style, QGuiApplication::font()));
    for (auto const role: std::views::iota(0, static_cast<int>(contour::config::StatusColorRoleCount)))
    {
        CAPTURE(role);
        CHECK(contrastOf(provider.onStatusColor(role), provider.statusFill(role)) >= 4.5);
    }
    auto const running = contour::window::UiStyleProvider::statusRunning();
    auto const danger = contour::window::UiStyleProvider::statusDanger();
    CHECK(provider.onStatusColor(running) == QColor(Qt::white));
    CHECK(provider.onStatusColor(danger) == QColor(Qt::white));
    CHECK(provider.statusFill(-1).alpha() == 0);
    CHECK(provider.onStatusColor(-1).alpha() == 0);
}

TEST_CASE("UiStyleProvider: the macOS row's emphasized selection is the accent under white",
          "[contour][uistyle]")
{
    // Qt's Highlight on macOS is the pale text-selection blue; the palette's, the sidebar's and the Settings
    // sidebar's selected row is the system accent (selectedContentBackgroundColor), as AppKit draws it.
    using contour::config::ChromeStyle;
    auto inputs = contour::window::chromeInputsFor(ChromeStyle::MacOS, QGuiApplication::font());
    inputs.appearance.accent = vtbackend::RGBColor { 0x0A, 0x84, 0xFF };
    auto const mac = contour::window::UiStyleProvider(inputs);
    auto const role = [&mac](char const* name) {
        return tokenOf(mac, "colors", name).value<QColor>();
    };
    auto const expected = contour::config::onAccentPairOf(vtbackend::RGBColor { 0x0A, 0x84, 0xFF });
    for (auto const* fill: { "paletteSelectionFill", "sidebarSelectionFill", "settingsSelectionFill" })
    {
        CAPTURE(fill);
        CHECK(role(fill) == contour::platform::toQColor(expected.fill));
    }
    for (auto const* ink: { "paletteSelectionText", "sidebarSelectionInk", "settingsSelectionText" })
    {
        CAPTURE(ink);
        CHECK(role(ink) == QColor(Qt::white));
        CHECK(contrastOf(role(ink), role("paletteSelectionFill")) >= 4.5);
    }
    // The other rows keep the platform palette's own selection.
    auto const linuxRow = contour::window::UiStyleProvider(
        contour::window::chromeInputsFor(ChromeStyle::ContourLinux, QGuiApplication::font()));
    CHECK(tokenOf(linuxRow, "colors", "paletteSelectionFill").value<QColor>().rgb()
          == QGuiApplication::palette().color(QPalette::Highlight).rgb());
}

TEST_CASE("UiStyleProvider: the Terminal row's inks stay legible on its bar", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::config::SchemeSlot;
    using contour::config::StatusColorRole;
    auto palette = vtbackend::ColorPalette {};
    REQUIRE(vtbackend::defaultColorPalettes("contour-light", palette));
    auto inputs = contour::window::chromeInputsFor(ChromeStyle::Terminal, QGuiApplication::font());
    inputs.scheme = contour::config::chromeSchemeColorsOf(palette);
    auto const terminal = contour::window::UiStyleProvider(inputs);

    auto const slot = [&](SchemeSlot value) {
        return contour::platform::toQColor(inputs.scheme.bySlot[static_cast<size_t>(value)]);
    };
    // Blue on contour-light's dark bar fails 4.5:1, so Running falls back to the bar's ink.
    CHECK(terminal.statusInk(static_cast<int>(StatusColorRole::Running)) == slot(SchemeSlot::BarInk));
    CHECK(terminal.progressColor(1) == slot(SchemeSlot::BarInk));
    for (auto const role: std::views::iota(0, static_cast<int>(contour::config::StatusColorRoleCount)))
    {
        CAPTURE(role);
        CHECK(contrastOf(terminal.statusInk(role), slot(SchemeSlot::Bar)) >= 4.5);
    }
    auto const role = [&terminal](char const* name) {
        return tokenOf(terminal, "colors", name).value<QColor>();
    };
    CHECK(role("tabActiveFill") == slot(SchemeSlot::Selection));
    CHECK(role("tabTextActive") == slot(SchemeSlot::SelectionText));
    CHECK(role("tabText") == slot(SchemeSlot::BarInk));
    CHECK(contrastOf(role("tabTextActive"), role("tabActiveFill")) >= 4.5);
    CHECK(contrastOf(role("tabText"), role("tabWellFill")) >= 4.5);
}

TEST_CASE("UiStyleProvider: badgeLook, hostChipLook, titleBand and tabWellLayout answer the pure tables",
          "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::window::chromeInputsFor;
    using contour::window::UiStyleProvider;
    auto const font = QGuiApplication::font();
    auto const mac = UiStyleProvider(chromeInputsFor(ChromeStyle::MacOS, font));

    auto const blocked = mac.badgeLook(static_cast<int>(contour::window::TabBadgeKind::Blocked));
    CHECK(blocked.value("mark").toString() == QStringLiteral("disc"));
    CHECK(blocked.value("glyph").toString() == QStringLiteral("!"));
    CHECK(blocked.value("name").toString() == QStringLiteral("Waiting for you"));
    CHECK(blocked.value("ink").value<QColor>()
          == mac.statusInk(static_cast<int>(contour::config::StatusColorRole::Warning)));
    CHECK(mac.badgeLook(-1).isEmpty());
    CHECK(mac.badgeLook(static_cast<int>(contour::window::TabBadgeKindCount)).isEmpty());

    auto const reconnecting =
        mac.hostChipLook(static_cast<int>(contour::window::HostChipState::Reconnecting));
    CHECK(reconnecting.value("status").toString() == QStringLiteral("Reconnecting…"));
    CHECK(reconnecting.value("accessibleState").toString() == QStringLiteral("reconnecting"));
    CHECK(reconnecting.value("dot").value<QColor>()
          == mac.statusInk(static_cast<int>(contour::config::StatusColorRole::Warning)));
    CHECK(mac.hostChipLook(99).isEmpty());

    // The tab well keeps room for one icon-only pill while the location chip takes what it can.
    CHECK(mac.tabWellMinimum(0) == 0.0);
    CHECK(mac.tabWellMinimum(1) > 0.0);
    CHECK(mac.tabWellMinimum(12) == mac.tabWellMinimum(1));
    CHECK(mac.tabWellLayout(mac.tabWellMinimum(1), 1).value("label").toString()
          == QStringLiteral("iconOnly"));

    auto const macBand = mac.titleBand(0, 0, 0, 0, {}, 0, 0, 0);
    CHECK(macBand.value("band").toString() == QStringLiteral("shown"));
    CHECK(macBand.value("bandEdge").toString() == QStringLiteral("top"));
    CHECK(macBand.value("centre").toString() == QStringLiteral("title"));
    CHECK(macBand.value("tabBar").toString() == QStringLiteral("hidden"));
    auto const contourLinux = UiStyleProvider(chromeInputsFor(ChromeStyle::ContourLinux, font));
    CHECK(contourLinux.titleBand(0, 0, 0, 0, {}, 0, 0, 0).value("band").toString()
          == QStringLiteral("hidden"));
    CHECK(contourLinux.titleBand(0, 0, 1, 0, {}, 0, 0, 0).value("centre").toString()
          == QStringLiteral("tabs"));
    CHECK(mac.titleBand(0, 1, 1, 0, {}, 0, 0, 0).value("band").toString() == QStringLiteral("reveal"));
    CHECK(mac.titleBand(2, 0, 0, 0, {}, 0, 0, 0).isEmpty());
    CHECK(mac.titleBand(0, 0, 0, -1, {}, 0, 0, 0).isEmpty());
    // A remote window whose connection is not up shows the strip whatever the gate says; a local one, or a
    // connected one, does not.
    constexpr auto Reconnecting = static_cast<int>(contour::window::HostChipState::Reconnecting);
    constexpr auto Disconnected = static_cast<int>(contour::window::HostChipState::Disconnected);
    CHECK(contourLinux.titleBand(0, 0, 0, 0, QStringLiteral("home"), Reconnecting, 0, 0)
              .value("band")
              .toString()
          == QStringLiteral("shown"));
    CHECK(contourLinux.titleBand(0, 0, 0, 1, QStringLiteral("home"), Disconnected, 0, 0)
              .value("bandEdge")
              .toString()
          == QStringLiteral("bottom"));
    CHECK(contourLinux.titleBand(0, 0, 0, 0, QStringLiteral("home"), 0, 0, 0).value("band").toString()
          == QStringLiteral("hidden"));
    CHECK(contourLinux.titleBand(0, 0, 0, 0, {}, Disconnected, 0, 0).value("band").toString()
          == QStringLiteral("hidden"));
    CHECK(contourLinux.titleBand(0, 0, 0, 0, {}, static_cast<int>(contour::window::HostChipStateCount), 0, 0)
              .isEmpty());
    // Fluent's joined band always shows, for its caption buttons: the tabs while the gate shows them, else
    // the title.
    auto const fluent = UiStyleProvider(chromeInputsFor(ChromeStyle::Fluent, font));
    CHECK(fluent.titleBand(0, 0, 0, 0, {}, 0, 0, 0).value("band").toString() == QStringLiteral("shown"));
    CHECK(fluent.titleBand(0, 0, 0, 0, {}, 0, 0, 0).value("centre").toString() == QStringLiteral("title"));
    CHECK(fluent.titleBand(0, 0, 1, 0, {}, 0, 0, 0).value("centre").toString() == QStringLiteral("tabs"));

    // The workspace sidebar: it holds the tabs, so the band shows a breadcrumb; hidden, the band takes them.
    CHECK(mac.titleBand(0, 0, 1, 0, {}, 0, 1, 1).value("centre").toString() == QStringLiteral("breadcrumb"));
    CHECK(mac.titleBand(0, 0, 1, 0, {}, 0, 1, 0).value("centre").toString() == QStringLiteral("chip+tabs"));
    CHECK(mac.titleBand(0, 0, 1, 0, {}, 0, 2, 0).isEmpty());
    CHECK(mac.titleBand(0, 0, 1, 0, {}, 0, 0, 2).isEmpty());

    // Crowded, the pills keep their labels at the minimum and the well scrolls, showing two whole pills
    // (2·2 + 2·120 + 2); icon-only only below one labelled pill.
    auto const crowded = mac.tabWellLayout(300, 12);
    CHECK(crowded.value("scrolls").toBool());
    CHECK(crowded.value("label").toString() == QStringLiteral("full"));
    CHECK(crowded.value("tabWidth").toReal() == 120.0);
    CHECK(crowded.value("wellWidth").toReal() == 246.0);
    auto const cramped = mac.tabWellLayout(100, 12);
    CHECK(cramped.value("label").toString() == QStringLiteral("iconOnly"));
    CHECK(cramped.value("tabWidth").toReal() == 34.0);
    auto const roomy = mac.tabWellLayout(1000, 3);
    CHECK(!roomy.value("scrolls").toBool());
    CHECK(roomy.value("tabWidth").toReal() == 240.0);
    CHECK(roomy.value("wellWidth").toReal() == 728.0);
    CHECK(roomy.value("label").toString() == QStringLiteral("full"));
    // ContourLinux has no well (size.tabWell 0): its pills sit on the bar, flush at the ends and s2 apart.
    auto const linuxRoomy = contourLinux.tabWellLayout(1000, 3);
    CHECK(linuxRoomy.value("tabWidth").toReal() == 240.0);
    CHECK(linuxRoomy.value("wellWidth").toReal()
          == (3 * 240.0) + (2 * groupOf(contourLinux, "space")->property("s2").toReal()));
}

TEST_CASE("UiStyleProvider: snapToCells rounds up to whole cells on the Terminal row", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::window::chromeInputsFor;
    using contour::window::UiStyleProvider;
    auto const font = QGuiApplication::font();

    auto const terminal = UiStyleProvider(chromeInputsFor(ChromeStyle::Terminal, font));
    auto const cell = terminal.widthQuantum();
    REQUIRE(cell > 1.0);
    CHECK(terminal.snapToCells(8.75 * cell) == Catch::Approx(9 * cell));
    CHECK(terminal.snapToCells(9 * cell) == Catch::Approx(9 * cell));
    CHECK(terminal.snapToCells(0.0) == 0.0);

    auto const mac = UiStyleProvider(chromeInputsFor(ChromeStyle::MacOS, font));
    CHECK(mac.snapToCells(70) == 70.0);
}

TEST_CASE("UiStyleProvider: the active tab's font is bold only where the row sets it apart by weight",
          "[contour][uistyle]")
{
    using contour::config::ActiveTabWeight;
    using contour::config::ChromeStyle;
    using contour::window::chromeInputsFor;
    using contour::window::UiStyleProvider;
    auto base = QGuiApplication::font();
    base.setBold(false);
    for (auto const index: std::views::iota(std::size_t { 0 }, contour::config::detail::ChromeStyleCount))
    {
        auto const row = static_cast<ChromeStyle>(index);
        CAPTURE(index);
        auto const provider = UiStyleProvider(chromeInputsFor(row, base));
        auto const font = provider.activeTabFont(base);
        auto const bold =
            contour::config::ChromeTokenRows[index].layout.activeTabWeight == ActiveTabWeight::Bold;
        CHECK(font.bold() == bold);
        CHECK(font.family() == base.family());
        CHECK(font.pointSizeF() == base.pointSizeF());
    }
}

TEST_CASE("UiStyleProvider: the shape and motion flags QML reads follow the tokens", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::window::chromeInputsFor;
    using contour::window::UiStyleProvider;
    auto const font = QGuiApplication::font();
    for (auto const index: std::views::iota(std::size_t { 0 }, contour::config::detail::ChromeStyleCount))
    {
        CAPTURE(index);
        auto provider = UiStyleProvider(chromeInputsFor(static_cast<ChromeStyle>(index), font));
        auto const* layout = provider.layout();
        auto const* motion = provider.motion();
        REQUIRE(layout != nullptr);
        REQUIRE(motion != nullptr);
        CHECK(
            layout->property("isPill").toBool()
            == (contour::config::ChromeTokenRows[index].layout.tabShape == contour::config::TabShape::Pill));
        CHECK(layout->property("isJoined").toBool()
              == (contour::config::ChromeTokenRows[index].layout.tabShape
                  == contour::config::TabShape::Joined));
        CHECK(motion->property("animates").toBool()); // no row reduces motion of its own accord
    }

    auto inputs = chromeInputsFor(ChromeStyle::MacOS, font);
    inputs.accessibility.motion = contour::config::MotionPreference::Reduced;
    auto reduced = UiStyleProvider(inputs);
    CHECK_FALSE(reduced.motion()->property("animates").toBool());
}

TEST_CASE("UiStyleProvider: endless animations need full motion and a GPU", "[contour][uistyle]")
{
    using contour::config::MotionPreference;
    using contour::config::RenderingDevice;
    struct Row
    {
        MotionPreference motion;
        RenderingDevice rendering;
        bool animates;          ///< Slides and other transitions that end.
        bool animatesEndlessly; ///< Spinners and pulses.
    };
    for (auto const& row: { Row { MotionPreference::Full, RenderingDevice::Hardware, true, true },
                            Row { MotionPreference::Full, RenderingDevice::Software, true, false },
                            Row { MotionPreference::Reduced, RenderingDevice::Hardware, false, false },
                            Row { MotionPreference::Reduced, RenderingDevice::Software, false, false } })
    {
        CAPTURE(static_cast<int>(row.motion), static_cast<int>(row.rendering));
        auto inputs =
            contour::window::chromeInputsFor(contour::config::ChromeStyle::MacOS, QGuiApplication::font());
        inputs.accessibility.motion = row.motion;
        inputs.rendering = row.rendering;
        auto const provider = contour::window::UiStyleProvider(inputs);
        CHECK(tokenOf(provider, "motion", "animates").toBool() == row.animates);
        CHECK(tokenOf(provider, "motion", "animatesEndlessly").toBool() == row.animatesEndlessly);
        // The transitions keep their durations: only what never ends is stopped.
        CHECK(tokenOf(provider, "motion", "standard").toInt()
              == (row.motion == MotionPreference::Full ? 160 : 100));
    }
}

TEST_CASE("UiStyleProvider publishes the band's tokens", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::config::MotionPreference;
    using contour::window::chromeInputsFor;
    using contour::window::UiStyleProvider;
    auto const font = QGuiApplication::font();

    auto const mac = UiStyleProvider(chromeInputsFor(ChromeStyle::MacOS, font));
    CHECK(tokenOf(mac, "size", "tabIcon").toReal() == 14.0);
    CHECK(tokenOf(mac, "size", "toolbarButton").toReal() == 28.0);
    CHECK(tokenOf(mac, "size", "hostDot").toReal() == 7.0);
    CHECK(tokenOf(mac, "space", "dragReserve").toReal() == 40.0);
    CHECK(tokenOf(mac, "space", "revealEdge").toReal() == 2.0);
    CHECK(tokenOf(mac, "space", "toolbarChipPadding").toReal() == 9.0);
    CHECK(tokenOf(mac, "radii", "tab").toReal() == 12.0);
    CHECK(tokenOf(mac, "radii", "tabWell").toReal() == 14.0);
    CHECK(tokenOf(mac, "radii", "toolbarChip").toReal() == 11.0);
    CHECK(tokenOf(mac, "motion", "spinner").toInt() == 1200);
    CHECK(tokenOf(mac, "motion", "pulse").toInt() == 700);
    CHECK(tokenOf(mac, "motion", "style").toInt() == tokenOf(mac, "motion", "full").toInt());
    CHECK(tokenOf(mac, "motion", "full").toInt() != tokenOf(mac, "motion", "crossFade").toInt());
    CHECK(tokenOf(mac, "layout", "tabShape").toInt() == tokenOf(mac, "layout", "pill").toInt());
    CHECK(tokenOf(mac, "layout", "flat").toInt() != tokenOf(mac, "layout", "pill").toInt());
    CHECK(tokenOf(mac, "layout", "profileMenu").toInt() == tokenOf(mac, "layout", "secondaryClick").toInt());
    CHECK(tokenOf(mac, "layout", "caret").toInt() != tokenOf(mac, "layout", "secondaryClick").toInt());
    // The Pill band is the title bar's own height (the Linux header bar's 46); a Joined bar is its strip, 40
    // on the win board.
    for (auto const [row, expected]: { std::pair { ChromeStyle::MacOS, 38.0 },
                                       std::pair { ChromeStyle::Fluent, 40.0 },
                                       std::pair { ChromeStyle::ContourLinux, 46.0 } })
    {
        CAPTURE(static_cast<int>(row));
        auto const provider = UiStyleProvider(chromeInputsFor(row, font));
        CHECK(provider.property("bandHeight").toReal() == expected);
        // A Flat tab's corners are the 1a corner radius (3), not radii.tab (the pill's, 6 or 8 on
        // Fluent and Linux): binding the Flat strip to the pill's radius would move today's geometry.
        CHECK(provider.radius() == 3);
        CHECK(provider.radius() == contour::config::uiStyleTokens(row).cornerRadiusPixels);
    }
    CHECK(tokenOf(UiStyleProvider(chromeInputsFor(ChromeStyle::Fluent, font)), "radii", "tab").toReal()
          != 3.0);
    CHECK(mac.property("tabColorGlyph").toString().isEmpty());

    auto const fluent = UiStyleProvider(chromeInputsFor(ChromeStyle::Fluent, font));
    CHECK(fluent.property("bandHeight").toReal() == fluent.chromeHeight());
    CHECK(fluent.chromeHeight() == 40.0);
    CHECK(tokenOf(fluent, "layout", "tabShape").toInt() == tokenOf(fluent, "layout", "joined").toInt());
    CHECK(tokenOf(fluent, "layout", "joined").toInt() != tokenOf(fluent, "layout", "flat").toInt());
    CHECK(tokenOf(fluent, "layout", "profileMenu").toInt() == tokenOf(fluent, "layout", "caret").toInt());
    // The joined strip's buttons and inset, as QML reads them.
    CHECK(tokenOf(fluent, "size", "stripButton").toReal() == 30.0);
    CHECK(tokenOf(fluent, "size", "profileButton").toReal() == 28.0);
    CHECK(tokenOf(fluent, "space", "tabStripLeading").toReal() == 8.0);

    auto inputs = chromeInputsFor(ChromeStyle::MacOS, font);
    inputs.accessibility.motion = MotionPreference::Reduced;
    auto const reduced = UiStyleProvider(inputs);
    CHECK(tokenOf(reduced, "motion", "style").toInt() == tokenOf(reduced, "motion", "crossFade").toInt());
    CHECK(tokenOf(reduced, "motion", "spinner").toInt() == 1200);

    auto const terminal = UiStyleProvider(chromeInputsFor(ChromeStyle::Terminal, font));
    CHECK(tokenOf(terminal, "size", "tabIcon").toReal() == Catch::Approx(terminal.widthQuantum()));
    CHECK(tokenOf(terminal, "size", "hostChip").toReal() == Catch::Approx(terminal.cellHeight()));
    CHECK(tokenOf(terminal, "space", "dragReserve").toReal() == Catch::Approx(4 * terminal.widthQuantum()));
    CHECK(tokenOf(terminal, "tint", "tab").toReal() == 0.0);
    CHECK(terminal.property("bandHeight").toReal() == terminal.chromeHeight());
    CHECK(terminal.property("tabColorGlyph").toString() == QStringLiteral("▌"));
    CHECK(terminal.property("chipOpenGlyph").toString() == QStringLiteral("["));
    CHECK(terminal.property("chipCloseGlyph").toString() == QStringLiteral("]"));
}

// {{{ Panes (Step 2)

namespace
{

/// @return @p provider's resolution of pane colour role @p role on @p background.
[[nodiscard]] QColor paneColorOn(contour::window::UiStyleProvider const& provider,
                                 contour::config::ChromeColorRole role,
                                 QColor const& background)
{
    return provider.colorOn(static_cast<int>(role), background);
}

/// The inputs of @p row in @p density, nothing else set.
[[nodiscard]] contour::window::ChromeInputs densityInputs(contour::config::ChromeStyle row,
                                                          contour::config::ChromeDensity density)
{
    auto inputs = contour::window::chromeInputsFor(row, QGuiApplication::font());
    inputs.density = density;
    return inputs;
}

} // namespace

TEST_CASE("UiStyleProvider takes the density from its inputs", "[contour][uistyle]")
{
    using contour::config::ChromeDensity;
    using contour::config::ChromeStyle;
    using contour::window::UiStyleProvider;

    auto const minimalInputs = densityInputs(ChromeStyle::MacOS, ChromeDensity::Minimal);
    auto const comfortableInputs = densityInputs(ChromeStyle::MacOS, ChromeDensity::Comfortable);
    CHECK(minimalInputs != comfortableInputs);
    CHECK(contour::window::chromeInputsFor(ChromeStyle::MacOS, QGuiApplication::font()).density
          == ChromeDensity::Comfortable);

    auto const minimal = UiStyleProvider(minimalInputs);
    CHECK(minimal.property("density").toString() == QStringLiteral("minimal"));
    CHECK(tokenOf(minimal, "size", "paneHeader").toReal() == 0.0);
    CHECK(tokenOf(minimal, "space", "paneGap").toReal() == 1.0);
    CHECK(tokenOf(minimal, "space", "splitHit").toReal() == 8.0);
    CHECK(tokenOf(minimal, "radii", "paneCard").toReal() == 0.0);
    // The held modifier's overlay takes no room, so Minimal still draws it at the row's header height.
    CHECK(minimal.property("overlayPaneHeader").toReal() == 22.0);

    auto const comfortable = UiStyleProvider(comfortableInputs);
    CHECK(comfortable.property("density").toString() == QStringLiteral("comfortable"));
    CHECK(tokenOf(comfortable, "size", "paneHeader").toReal() == 22.0);
    CHECK(comfortable.overlayPaneHeader() == 22.0);
}

TEST_CASE("UiStyleProvider publishes the pane tokens", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::config::PaneHeaderAction;
    using contour::window::chromeInputsFor;
    using contour::window::UiStyleProvider;
    auto const font = QGuiApplication::font();

    auto const mac = UiStyleProvider(chromeInputsFor(ChromeStyle::MacOS, font));
    CHECK(tokenOf(mac, "size", "bareBand").toReal() == 32.0);
    CHECK(tokenOf(mac, "size", "grabber").toReal() == 2.0);
    CHECK(tokenOf(mac, "size", "grabberLength").toReal() == 32.0);
    CHECK(tokenOf(mac, "size", "paneHeaderAction").toReal() == 22.0);
    CHECK(tokenOf(mac, "size", "paneFooter").toReal() == 34.0);
    CHECK(tokenOf(mac, "size", "footerButton").toReal() == 24.0);
    CHECK(tokenOf(mac, "space", "paneGapRows").toReal() == 6.0);
    CHECK(tokenOf(mac, "space", "paneHeaderGap").toReal() == 6.0);
    CHECK(tokenOf(mac, "space", "footerLeading").toReal() == 14.0);
    CHECK(tokenOf(mac, "radii", "grabber").toReal() == 1.0);
    CHECK(tokenOf(mac, "type", "paneHeader").value<QFont>().pixelSize() == 11);
    CHECK(tokenOf(mac, "type", "paneHeader").value<QFont>().weight() == QFont::Medium);
    CHECK(tokenOf(mac, "type", "paneHeaderWeight").toInt() == 500);
    CHECK(tokenOf(mac, "motion", "headerReveal").toInt() == 500);
    CHECK(tokenOf(mac, "layout", "paneActions").toInt() == tokenOf(mac, "layout", "onHover").toInt());
    CHECK(tokenOf(mac, "layout", "onHover").toInt() != tokenOf(mac, "layout", "onHoverOrFocus").toInt());

    auto const glyphs = mac.property("paneActionGlyphs").toStringList();
    auto const glyphCount = static_cast<size_t>(glyphs.size());
    REQUIRE(glyphCount == contour::config::PaneHeaderActionCount);
    CHECK(glyphs[static_cast<qsizetype>(PaneHeaderAction::Zoom)] == QStringLiteral("⤢"));
    CHECK(mac.property("splitLineGlyphs").toStringList() == QStringList { QString(), QString() });
    CHECK(mac.property("restartGlyph").toString() == QStringLiteral("↩"));

    // The accessible names come from the header actions' own table, in its order.
    auto const names = mac.property("paneHeaderActionNames").toStringList();
    auto const nameCount = static_cast<size_t>(names.size());
    REQUIRE(nameCount == contour::window::PaneHeaderActions.size());
    for (auto const& row: contour::window::PaneHeaderActions)
        CHECK(names[static_cast<qsizetype>(row.action)] == QString::fromUtf8(row.accessibleName));
    // So do the commands a tooltip asks the controller for the bound chord of.
    auto const commands = mac.property("paneHeaderActionCommands").toStringList();
    REQUIRE(static_cast<size_t>(commands.size()) == contour::window::PaneHeaderActions.size());
    for (auto const& row: contour::window::PaneHeaderActions)
        CHECK(commands[static_cast<qsizetype>(row.action)] == QString::fromUtf8(row.commandName));
    CHECK(commands == QStringList { "SplitVertical", "SplitHorizontal", "TogglePaneZoom", "ClosePane" });

    // The find bar's fixed keys are spelled as the host spells shortcuts; an unknown name has none.
    CHECK_FALSE(mac.findBarShortcutText(QStringLiteral("FindNext")).isEmpty());
    CHECK(mac.findBarShortcutText(QStringLiteral("NoSuchKey")).isEmpty());

    auto const terminal = UiStyleProvider(chromeInputsFor(ChromeStyle::Terminal, font));
    // A vertical gap is one cell's height on the Terminal row, its horizontal twin one cell's width.
    CHECK(tokenOf(terminal, "space", "paneGapRows").toReal() == Catch::Approx(terminal.cellHeight()));
    CHECK(tokenOf(terminal, "space", "paneGap").toReal() == Catch::Approx(terminal.widthQuantum()));
    CHECK(tokenOf(terminal, "size", "paneFooter").toReal() == Catch::Approx(terminal.cellHeight()));
    CHECK(tokenOf(terminal, "size", "grabber").toReal() == 0.0);
    CHECK(tokenOf(terminal, "layout", "paneActions").toInt()
          == tokenOf(terminal, "layout", "onHoverOrFocus").toInt());
    CHECK(terminal.property("paneActionGlyphs").toStringList()[static_cast<qsizetype>(PaneHeaderAction::Zoom)]
          == QStringLiteral("Z"));
    CHECK(terminal.property("splitLineGlyphs").toStringList()
          == QStringList { QStringLiteral("│"), QStringLiteral("─") });
}

TEST_CASE("chromeStyle names the pane colour roles and the badge kinds in QML", "[contour][uistyle][qml]")
{
    using contour::config::ChromeColorRole;
    auto engine = QQmlEngine();
    contour::test::installChromeStyle(engine);
    auto const evaluate = [&engine](char const* expression) {
        auto qmlExpression = QQmlExpression(engine.rootContext(), nullptr, QString::fromLatin1(expression));
        auto const value = qmlExpression.evaluate();
        REQUIRE(!qmlExpression.hasError());
        return value;
    };

    CHECK(evaluate("chromeStyle.roles.paneGapFill").toInt()
          == static_cast<int>(ChromeColorRole::PaneGapFill));
    CHECK(evaluate("chromeStyle.roles.paneHeaderText").toInt()
          == static_cast<int>(ChromeColorRole::PaneHeaderText));
    CHECK(evaluate("chromeStyle.roles.paneFooterText").toInt()
          == static_cast<int>(ChromeColorRole::PaneFooterText));
    CHECK(evaluate("chromeStyle.badgeKinds.working").toInt()
          == static_cast<int>(contour::window::TabBadgeKind::Working));
    CHECK(evaluate("chromeStyle.badgeKinds.bell").toInt()
          == static_cast<int>(contour::window::TabBadgeKind::Bell));

    // One name per pane role and per badge kind, so a new enumerator needs a QML name too.
    auto const propertiesOf = [](QMetaObject const& meta) {
        return static_cast<size_t>(meta.propertyCount() - meta.propertyOffset());
    };
    // The pane roles, and the overlay scrollbar's, which colorOn() resolves on the pane's own background,
    // and the joined tab's, which it resolves on the content's colour.
    CHECK(propertiesOf(contour::window::ChromePaneRoleNames::staticMetaObject)
          == (contour::config::PaneColorRoleEnd - contour::config::PaneColorRoleBegin)
                 + (contour::config::FindColorRoleEnd - contour::config::FindColorRoleBegin)
                 + (contour::config::OverlayColorRoleEnd - contour::config::ScrollbarColorRoleBegin)
                 + contour::window::JoinedTabColorRoles.size());
    CHECK(evaluate("chromeStyle.roles.tabTextActive").toInt()
          == static_cast<int>(ChromeColorRole::TabTextActive));
    CHECK(propertiesOf(contour::window::ChromeBadgeKindNames::staticMetaObject)
          == contour::window::TabBadgeKindCount);
}

TEST_CASE("UiStyleProvider: statusMarkOn inks a mark for the ground it sits on", "[contour][uistyle]")
{
    using contour::config::StatusColorRole;
    using contour::config::StatusInkUse;
    auto const style = contour::window::UiStyleProvider(rowOf(UiStyle::Native), QGuiApplication::font());
    auto const warning = static_cast<int>(StatusColorRole::Warning);
    auto const& hues = contour::config::StatusColors[static_cast<size_t>(warning)].hues(StatusInkUse::Mark);

    // The tone of the ground picks the hue, not the palette's: a dark pill on a light chrome takes the
    // dark-ground hue.
    auto const black = QColor(Qt::black);
    CHECK(style.statusMarkOn(warning, black) == QColor::fromRgb(hues.dark));
    // Every answer reads at the mark ratio on its ground, falling back to black or white where the hue
    // cannot.
    for (auto const& ground:
         { QColor(Qt::black), QColor(Qt::white), QColor(0xD9, 0xDC, 0xE3), QColor(0x80, 0x80, 0x80) })
    {
        INFO("ground " << ground.name().toStdString());
        CHECK(vtbackend::contrastRatio(contour::platform::toRGBColor(style.statusMarkOn(warning, ground)),
                                       contour::platform::toRGBColor(ground))
              >= contour::config::MinimumMarkContrast);
    }
    CHECK(style.statusMarkOn(static_cast<int>(StatusColorRole::Running), black) == style.accentColor());
    CHECK(style.statusMarkOn(-1, black) == QColor(Qt::transparent));
}

TEST_CASE("UiStyleProvider: statusTextOn inks words for the ground they sit on", "[contour][uistyle]")
{
    using contour::config::StatusColorRole;
    using contour::config::StatusInkUse;
    auto const style = contour::window::UiStyleProvider(rowOf(UiStyle::Native), QGuiApplication::font());
    auto const warning = static_cast<int>(StatusColorRole::Warning);
    auto const& hues = contour::config::StatusColors[static_cast<size_t>(warning)].hues(StatusInkUse::Text);

    // The tone of the ground picks the hue, and it is the text hue, not the mark's.
    auto const black = QColor(Qt::black);
    CHECK(style.statusTextOn(warning, black) == QColor::fromRgb(hues.dark));
    // Every answer reads at the text ratio on its ground, every status role over: a hue that falls short is
    // shaded away from its ground rather than given up for black or white (config::legibleShadeOn(), whose
    // table covers the fallback that remains).
    auto shaded = 0;
    for (auto const& ground:
         { QColor(Qt::black), QColor(Qt::white), QColor(0xD9, 0xDC, 0xE3), QColor(0x80, 0x80, 0x80) })
        for (auto const role: std::views::iota(0, static_cast<int>(contour::config::StatusColorRoleCount)))
        {
            INFO("ground " << ground.name().toStdString() << ", role " << role);
            auto const ink = style.statusTextOn(role, ground);
            CHECK(vtbackend::contrastRatio(contour::platform::toRGBColor(ink),
                                           contour::platform::toRGBColor(ground))
                  >= contour::config::MinimumTextContrast);
            auto const& roleHues =
                contour::config::StatusColors[static_cast<size_t>(role)].hues(StatusInkUse::Text);
            auto const asIs = std::array { QColor::fromRgb(roleHues.light),
                                           QColor::fromRgb(roleHues.dark),
                                           style.accentColor(),
                                           style.onColor(ground) };
            shaded += std::ranges::find(asIs, ink) == asIs.end() ? 1 : 0;
        }
    CHECK(shaded > 0);
    CHECK(style.statusTextOn(-1, black) == QColor(Qt::transparent));
}

TEST_CASE("chromeStyle names an ended pane's ends and the footers in QML", "[contour][uistyle][qml]")
{
    using contour::session::EndReason;
    using contour::window::PaneFooterKind;
    auto engine = QQmlEngine();
    contour::test::installChromeStyle(engine);
    auto const evaluate = [&engine](char const* expression) {
        auto qmlExpression = QQmlExpression(engine.rootContext(), nullptr, QString::fromLatin1(expression));
        auto const value = qmlExpression.evaluate();
        REQUIRE(!qmlExpression.hasError());
        return value;
    };

    CHECK(evaluate("chromeStyle.paneEnds.none").toInt() == static_cast<int>(EndReason::None));
    CHECK(evaluate("chromeStyle.paneEnds.exited").toInt() == static_cast<int>(EndReason::Exited));
    CHECK(evaluate("chromeStyle.paneEnds.signalled").toInt() == static_cast<int>(EndReason::Signalled));
    CHECK(evaluate("chromeStyle.paneEnds.startFailed").toInt() == static_cast<int>(EndReason::StartFailed));
    CHECK(evaluate("chromeStyle.paneEnds.disconnected").toInt() == static_cast<int>(EndReason::Disconnected));
    CHECK(evaluate("chromeStyle.paneEnds.footerNone").toInt() == static_cast<int>(PaneFooterKind::None));
    CHECK(evaluate("chromeStyle.paneEnds.footerEnded").toInt() == static_cast<int>(PaneFooterKind::Ended));
    CHECK(evaluate("chromeStyle.paneEnds.footerInterrupted").toInt()
          == static_cast<int>(PaneFooterKind::Interrupted));

    // One name per end and per footer, so a new enumerator needs a QML name too.
    auto const& meta = contour::window::ChromePaneEndNames::staticMetaObject;
    CHECK(static_cast<size_t>(meta.propertyCount() - meta.propertyOffset())
          == contour::session::PaneFooterRows.size() + contour::window::PaneFooterKindCount);
}

TEST_CASE("UiStyleProvider: paneStates names every window::PaneState for QML", "[contour][uistyle]")
{
    using contour::window::PaneState;
    auto engine = QQmlEngine();
    contour::test::installChromeStyle(engine);
    auto const evaluate = [&engine](char const* expression) {
        auto qmlExpression = QQmlExpression(engine.rootContext(), nullptr, QString::fromLatin1(expression));
        auto const value = qmlExpression.evaluate();
        REQUIRE(!qmlExpression.hasError());
        return value;
    };

    CHECK(evaluate("chromeStyle.paneStates.live").toInt() == static_cast<int>(PaneState::Live));
    CHECK(evaluate("chromeStyle.paneStates.reconnecting").toInt()
          == static_cast<int>(PaneState::Reconnecting));
    CHECK(evaluate("chromeStyle.paneStates.ended").toInt() == static_cast<int>(PaneState::Ended));

    // One name per state, so a new enumerator needs a QML name too.
    auto const& meta = contour::window::ChromePaneStateNames::staticMetaObject;
    auto const names = static_cast<size_t>(meta.propertyCount() - meta.propertyOffset());
    CHECK(names == contour::window::PaneStateCount);
}

TEST_CASE("UiStyleProvider: headerOccupants names every window::HeaderTrailingOccupant for QML",
          "[contour][uistyle]")
{
    using contour::window::HeaderTrailingOccupant;
    auto engine = QQmlEngine();
    contour::test::installChromeStyle(engine);
    auto const evaluate = [&engine](char const* expression) {
        auto qmlExpression = QQmlExpression(engine.rootContext(), nullptr, QString::fromLatin1(expression));
        return qmlExpression.evaluate();
    };

    CHECK(evaluate("chromeStyle.headerOccupants.none").toInt()
          == static_cast<int>(HeaderTrailingOccupant::None));
    CHECK(evaluate("chromeStyle.headerOccupants.find").toInt()
          == static_cast<int>(HeaderTrailingOccupant::Find));
    CHECK(evaluate("chromeStyle.headerOccupants.linkPill").toInt()
          == static_cast<int>(HeaderTrailingOccupant::LinkPill));

    // One name per occupant, so a new enumerator needs a QML name too.
    auto const& meta = contour::window::ChromeHeaderOccupantNames::staticMetaObject;
    auto const names = static_cast<size_t>(meta.propertyCount() - meta.propertyOffset());
    CHECK(names == contour::window::HeaderTrailingOccupantCount);
}

TEST_CASE("UiStyleProvider: the block names are the enums' values", "[contour][uistyle][blocks]")
{
    using namespace contour::window;
    QQmlEngine engine;
    contour::test::installChromeStyle(engine);
    auto const evaluate = [&engine](char const* expression) {
        auto qmlExpression = QQmlExpression(engine.rootContext(), nullptr, QString::fromLatin1(expression));
        return qmlExpression.evaluate();
    };

    CHECK(evaluate("chromeStyle.blocks.hostGrid").toInt() == static_cast<int>(StickyHeaderHost::Grid));
    CHECK(evaluate("chromeStyle.blocks.hostPaneHeader").toInt()
          == static_cast<int>(StickyHeaderHost::PaneHeader));
    CHECK(evaluate("chromeStyle.blocks.hostTitleBand").toInt()
          == static_cast<int>(StickyHeaderHost::TitleBand));
    CHECK(evaluate("chromeStyle.blocks.headerHidden").toInt() == static_cast<int>(PaneHeaderContent::Hidden));
    CHECK(evaluate("chromeStyle.blocks.headerShown").toInt() != static_cast<int>(PaneHeaderContent::Hidden));
    CHECK(evaluate("chromeStyle.blocks.bandAbsent").toInt() == static_cast<int>(TitleBandPresence::Absent));
    CHECK(evaluate("chromeStyle.blocks.bandShown").toInt() == static_cast<int>(TitleBandPresence::Shown));
    CHECK(evaluate("chromeStyle.blocks.tickSolid").toInt()
          == static_cast<int>(vtbackend::ScrollbarTickStyle::Solid));
    CHECK(evaluate("chromeStyle.blocks.tickHollow").toInt()
          == static_cast<int>(vtbackend::ScrollbarTickStyle::Hollow));
}

TEST_CASE("UiStyleProvider: stickyHeaderHost decides as stickyHeaderHostFor does",
          "[contour][uistyle][blocks]")
{
    using contour::config::ChromeDensity;
    using contour::config::ChromeStyle;
    using namespace contour::window;

    auto const provider = UiStyleProvider(densityInputs(ChromeStyle::MacOS, ChromeDensity::Comfortable));
    auto const hostOf = [&](PaneHeaderContent header, int panes, TitleBandPresence band) {
        return provider.stickyHeaderHost(static_cast<int>(header), panes, static_cast<int>(band));
    };
    // Every combination the enums allow, against the pure decision it forwards to.
    for (auto const header:
         { PaneHeaderContent::Hidden, PaneHeaderContent::Name, PaneHeaderContent::NameAndCwd })
        for (auto const panes: { 1, 2 })
            for (auto const band: { TitleBandPresence::Absent, TitleBandPresence::Shown })
            {
                CAPTURE(static_cast<int>(header), panes, static_cast<int>(band));
                CHECK(hostOf(header, panes, band)
                      == static_cast<int>(stickyHeaderHostFor(
                          StickyHeaderHostInputs { .header = header, .visiblePanes = panes, .band = band })));
            }
    CHECK(hostOf(PaneHeaderContent::Name, 2, TitleBandPresence::Shown)
          == static_cast<int>(StickyHeaderHost::PaneHeader));
    CHECK(hostOf(PaneHeaderContent::Hidden, 1, TitleBandPresence::Shown)
          == static_cast<int>(StickyHeaderHost::TitleBand));
    // A value past an enum's end, as QML could pass it, is the grid.
    CHECK(provider.stickyHeaderHost(static_cast<int>(PaneHeaderContentCount), 1, 1)
          == static_cast<int>(StickyHeaderHost::Grid));
    CHECK(provider.stickyHeaderHost(0, 1, static_cast<int>(TitleBandPresenceCount))
          == static_cast<int>(StickyHeaderHost::Grid));
}

TEST_CASE("UiStyleProvider: dropZones and dropPayloads name every window::DropZone and DropPayload for QML",
          "[contour][uistyle]")
{
    using contour::window::DropPayload;
    using contour::window::DropZone;
    auto engine = QQmlEngine();
    contour::test::installChromeStyle(engine);
    auto const evaluate = [&engine](char const* expression) {
        auto qmlExpression = QQmlExpression(engine.rootContext(), nullptr, QString::fromLatin1(expression));
        return qmlExpression.evaluate();
    };

    CHECK(evaluate("chromeStyle.dropZones.none").toInt() == static_cast<int>(DropZone::None));
    CHECK(evaluate("chromeStyle.dropZones.insertText").toInt() == static_cast<int>(DropZone::InsertText));
    CHECK(evaluate("chromeStyle.dropZones.passThrough").toInt() == static_cast<int>(DropZone::PassThrough));
    CHECK(evaluate("chromeStyle.dropZones.splitLeft").toInt() == static_cast<int>(DropZone::SplitLeft));
    CHECK(evaluate("chromeStyle.dropZones.splitRight").toInt() == static_cast<int>(DropZone::SplitRight));
    CHECK(evaluate("chromeStyle.dropZones.splitTop").toInt() == static_cast<int>(DropZone::SplitTop));
    CHECK(evaluate("chromeStyle.dropZones.splitBottom").toInt() == static_cast<int>(DropZone::SplitBottom));
    CHECK(evaluate("chromeStyle.dropZones.swap").toInt() == static_cast<int>(DropZone::Swap));
    CHECK(evaluate("chromeStyle.dropZones.noOp").toInt() == static_cast<int>(DropZone::NoOp));
    CHECK(evaluate("chromeStyle.dropZones.refused").toInt() == static_cast<int>(DropZone::Refused));
    CHECK(evaluate("chromeStyle.dropPayloads.pane").toInt() == static_cast<int>(DropPayload::Pane));
    CHECK(evaluate("chromeStyle.dropPayloads.none").toInt() == static_cast<int>(DropPayload::None));
    CHECK(evaluate("chromeStyle.dropPayloads.files").toInt() == static_cast<int>(DropPayload::Files));
    CHECK(evaluate("chromeStyle.dropPayloads.text").toInt() == static_cast<int>(DropPayload::Text));
    CHECK(evaluate("chromeStyle.dropPayloads.tab").toInt() == static_cast<int>(DropPayload::Tab));
    CHECK(evaluate("chromeStyle.dropPayloads.workspace").toInt() == static_cast<int>(DropPayload::Workspace));

    // One name per zone and per payload, so a new enumerator needs a QML name too.
    auto const names = [](QMetaObject const& meta) {
        return static_cast<size_t>(meta.propertyCount() - meta.propertyOffset());
    };
    CHECK(names(contour::window::ChromeDropZoneNames::staticMetaObject) == contour::window::DropZoneCount);
    CHECK(names(contour::window::ChromeDropPayloadNames::staticMetaObject)
          == contour::window::DropPayloadCount);
}

TEST_CASE("UiStyleProvider: paneHeader answers the pure policy", "[contour][uistyle]")
{
    using contour::config::ChromeDensity;
    using contour::config::ChromeStyle;
    using contour::window::UiStyleProvider;

    auto const comfortable = UiStyleProvider(densityInputs(ChromeStyle::MacOS, ChromeDensity::Comfortable));
    auto const header = comfortable.paneHeader(0, 1, 1, 2, 400, 300, 0);
    CHECK(header.value("content").toString() == QStringLiteral("nameAndCwd"));
    CHECK(header.value("actions").toString() == QStringLiteral("shown"));
    CHECK(header.value("placement").toString() == QStringLiteral("inline"));
    CHECK(header.value("emphasis").toString() == QStringLiteral("primary"));
    // A lone pane has no header, and a pane too short for the header and a row of cells neither.
    CHECK(comfortable.paneHeader(0, 1, 1, 1, 400, 300, 0).value("content").toString()
          == QStringLiteral("hidden"));
    CHECK(comfortable.paneHeader(0, 1, 1, 2, 400, 22, 0).value("content").toString()
          == QStringLiteral("hidden"));
    // Each enum's first value past its end, as QML could pass it, answers nothing.
    auto constexpr PastReveal = static_cast<int>(contour::window::HeaderRevealCount);
    auto constexpr PastPointer = static_cast<int>(contour::window::PointerPresenceCount);
    auto constexpr PastFocus = static_cast<int>(contour::window::PaneFocusCount);
    CHECK(comfortable.paneHeader(-1, 0, 0, 2, 400, 300, 0).isEmpty());
    CHECK(comfortable.paneHeader(PastReveal, 0, 0, 2, 400, 300, 0).isEmpty());
    CHECK(comfortable.paneHeader(0, PastPointer, 0, 2, 400, 300, 0).isEmpty());
    CHECK(comfortable.paneHeader(0, 0, PastFocus, 2, 400, 300, 0).isEmpty());
    CHECK(!comfortable.paneHeader(PastReveal - 1, PastPointer - 1, PastFocus - 1, 2, 400, 300, 0).isEmpty());
    CHECK(comfortable.paneHeader(0, 0, 0, 2, 400, 300, static_cast<int>(contour::window::PaneSourceCount))
              .isEmpty());
    // A served pane's header shows alone: name only, inline, no actions.
    auto const served =
        comfortable.paneHeader(0, 1, 1, 1, 400, 300, static_cast<int>(contour::window::PaneSource::Served));
    CHECK(served.value("content").toString() == QStringLiteral("name"));
    CHECK(served.value("actions").toString() == QStringLiteral("hidden"));
    CHECK(served.value("placement").toString() == QStringLiteral("inline"));

    auto const minimal = UiStyleProvider(densityInputs(ChromeStyle::MacOS, ChromeDensity::Minimal));
    CHECK(minimal.paneHeader(1, 0, 0, 2, 400, 300, 0).value("placement").toString()
          == QStringLiteral("overlay"));
    CHECK(minimal.paneHeader(0, 0, 0, 2, 400, 300, 0).value("content").toString()
          == QStringLiteral("hidden"));
    // Minimal takes the inline header away, but not a served pane's: it keeps the row's own height.
    auto constexpr Served = static_cast<int>(contour::window::PaneSource::Served);
    CHECK(minimal.paneHeaderHeight(1.0) == 0.0);
    CHECK(minimal.servedPaneHeaderHeight(1.0) == comfortable.paneHeaderHeight(1.0));
    CHECK(minimal.servedPaneHeaderHeight(1.0) > 0.0);
    CHECK(minimal.paneHeader(0, 0, 0, 1, 400, 300, Served).value("placement").toString()
          == QStringLiteral("inline"));
    // Too short for that height and a row of cells, it gives way: the policy is asked with the real height.
    CHECK(minimal.paneHeader(0, 0, 0, 1, 400, minimal.servedPaneHeaderHeight(1.0), Served)
              .value("content")
              .toString()
          == QStringLiteral("hidden"));

    // The Terminal row shows the actions on the focused pane too.
    auto const terminal = UiStyleProvider(densityInputs(ChromeStyle::Terminal, ChromeDensity::Comfortable));
    CHECK(terminal.paneHeader(0, 0, 1, 2, 400, 300, 0).value("actions").toString()
          == QStringLiteral("shown"));
    CHECK(comfortable.paneHeader(0, 0, 1, 2, 400, 300, 0).value("actions").toString()
          == QStringLiteral("hidden"));

    CHECK(comfortable.paneHeaderName(QStringLiteral("vim"), QStringLiteral("~/src"))
          == QStringLiteral("vim"));
    CHECK(comfortable.paneHeaderName(QString(), QStringLiteral("~/src")) == QStringLiteral("~/src"));
}

TEST_CASE("UiStyleProvider: a pane's dimmed header and footer text read at 4.5:1 on every bundled scheme",
          "[contour][uistyle]")
{
    // colorOn() picks black or white ink by the pane's tone at the kit's label alphas; a mid-grey scheme
    // background near the tone threshold is where that would fall short. The footer's text sits on the
    // footer's wash, which is resolved against the same background.
    using contour::config::ChromeColorRole;
    using contour::config::ChromeStyle;
    using contour::window::UiStyleProvider;
    auto const row = GENERATE(ChromeStyle::MacOS, ChromeStyle::Fluent, ChromeStyle::ContourLinux);
    CAPTURE(static_cast<int>(row));
    auto const provider = UiStyleProvider(contour::window::chromeInputsFor(row, QGuiApplication::font()));
    for (auto const name: vtbackend::defaultColorPaletteNames())
    {
        INFO("scheme: " << name);
        auto palette = vtbackend::ColorPalette {};
        REQUIRE(vtbackend::defaultColorPalettes(name, palette));
        auto const background = contour::platform::toQColor(palette.defaultBackground);
        auto const dimmed =
            over(paneColorOn(provider, ChromeColorRole::PaneHeaderTextDimmed, background), background);
        CHECK(contrastOf(dimmed, background) >= 4.5);
        auto const footer =
            over(paneColorOn(provider, ChromeColorRole::PaneFooterFill, background), background);
        auto const footerText =
            over(paneColorOn(provider, ChromeColorRole::PaneFooterText, background), footer);
        CHECK(contrastOf(footerText, footer) >= 4.5);
        // Close's label on its fill (the wash once more), and on that fill under the pointer (the wash
        // again) and pressed (the wash a third time): ExitedFooter's FooterButton states.
        auto const text = paneColorOn(provider, ChromeColorRole::PaneFooterText, background);
        auto const close = over(paneColorOn(provider, ChromeColorRole::PaneFooterFill, background), footer);
        auto const hovered = over(paneColorOn(provider, ChromeColorRole::PaneFooterFill, background), close);
        auto const pressed =
            over(paneColorOn(provider, ChromeColorRole::PaneHeaderActionHover, background), footer);
        CHECK(contrastOf(over(text, close), close) >= 4.5);
        CHECK(contrastOf(over(text, hovered), hovered) >= 4.5);
        CHECK(contrastOf(over(text, pressed), pressed) >= 4.5);
    }
}

TEST_CASE("UiStyleProvider: colorOn picks the label by the pane's own background", "[contour][uistyle]")
{
    using contour::config::ChromeColorRole;
    using contour::config::ChromeStyle;
    using contour::platform::atOpacity;
    using contour::window::UiStyleProvider;
    auto const mac =
        UiStyleProvider(contour::window::chromeInputsFor(ChromeStyle::MacOS, QGuiApplication::font()));

    withWindowColor(QColor(DarkChrome), [&] {
        CHECK(paneColorOn(mac, ChromeColorRole::PaneHeaderText, QColor(0xFAFAF8))
              == atOpacity(QColor(Qt::black), 88));
        CHECK(paneColorOn(mac, ChromeColorRole::PaneHeaderText, QColor(0x1C1E24))
              == atOpacity(QColor(Qt::white), 92));
        CHECK(paneColorOn(mac, ChromeColorRole::PaneCardBorder, QColor(0xFAFAF8))
              == atOpacity(QColor(Qt::black), 10));
        CHECK(paneColorOn(mac, ChromeColorRole::PaneCardBorder, QColor(0x1C1E24))
              == atOpacity(QColor(Qt::white), 10));
    });
    CHECK(mac.colorOn(-1, QColor(Qt::black)).alpha() == 0);
    CHECK(mac.colorOn(static_cast<int>(contour::config::ChromeColorRoleCount), QColor(Qt::black)).alpha()
          == 0);

    // The gap is the chrome scheme's background shaded: a SchemeShade ignores the pane's background.
    auto inputs = contour::window::chromeInputsFor(ChromeStyle::MacOS, QGuiApplication::font());
    inputs.scheme.bySlot[static_cast<size_t>(contour::config::SchemeSlot::Background)] =
        vtbackend::RGBColor(0x1C1E24);
    auto const shaded = UiStyleProvider(inputs);
    auto const gap = paneColorOn(shaded, ChromeColorRole::PaneGapFill, QColor(Qt::white));
    CHECK(gap
          == contour::platform::toQColor(contour::config::shadeLightness(vtbackend::RGBColor(0x1C1E24), -4)));
    CHECK(tokenOf(shaded, "colors", "paneGapFill").value<QColor>() == gap);
}

TEST_CASE("UiStyleProvider: tabStyle is the row's own until tab_style names something", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::config::TabFillKind;
    using contour::config::TabIndicator;
    using contour::window::UiStyleProvider;
    using vtbackend::operator""_rgb;

    // Untouched: the row's line between two tabs, the row's fills and no indicator.
    auto const fluent =
        UiStyleProvider(contour::window::chromeInputsFor(ChromeStyle::Fluent, QGuiApplication::font()));
    auto const mac =
        UiStyleProvider(contour::window::chromeInputsFor(ChromeStyle::MacOS, QGuiApplication::font()));
    // The classic rule unless the inputs name native2026's: the chrome's separator strength everywhere.
    CHECK(tokenOf(fluent, "tabStyle", "separatorAlpha").toReal() == Catch::Approx(0.10));
    CHECK_FALSE(tokenOf(fluent, "tabStyle", "separatesRestingTabsOnly").toBool());
    CHECK(tokenOf(mac, "tabStyle", "separatorAlpha").toReal() == Catch::Approx(0.10));
    // Under native2026 the Windows row draws its stronger line, and only between tabs at rest.
    auto nativeInputs = contour::window::chromeInputsFor(ChromeStyle::Fluent, QGuiApplication::font());
    nativeInputs.tabSeparators = contour::config::TabSeparators::BetweenResting;
    auto const native2026 = UiStyleProvider(nativeInputs);
    CHECK(tokenOf(native2026, "tabStyle", "separatorAlpha").toReal() == Catch::Approx(0.20));
    CHECK(tokenOf(native2026, "tabStyle", "separatesRestingTabsOnly").toBool());
    CHECK_FALSE(tokenOf(fluent, "tabStyle", "hasActiveFill").toBool());
    CHECK_FALSE(tokenOf(fluent, "tabStyle", "hasInactiveFill").toBool());
    CHECK(tokenOf(fluent, "tabStyle", "activeFill").value<QColor>().alpha() == 0);
    CHECK(tokenOf(fluent, "tabStyle", "indicator").toInt() == tokenOf(fluent, "tabStyle", "none").toInt());

    // Every kind of fill, and where its colour comes from.
    auto inputs = contour::window::chromeInputsFor(ChromeStyle::Fluent, QGuiApplication::font());
    inputs.appearance.accent = 0x007AFF_rgb;
    inputs.tabStyle = { .spacing = 4,
                        .activeFill = { .kind = TabFillKind::Accent },
                        .inactiveFill = { .kind = TabFillKind::Subtle },
                        .activeIndicator = TabIndicator::TopLine };
    auto const styled = UiStyleProvider(inputs);
    // A gap between the tabs replaces the line.
    CHECK(tokenOf(styled, "tabStyle", "spacing").toReal() == 4.0);
    CHECK(tokenOf(styled, "tabStyle", "separatorAlpha").toReal() == 0.0);
    CHECK(tokenOf(styled, "tabStyle", "hasActiveFill").toBool());
    CHECK(tokenOf(styled, "tabStyle", "hasInactiveFill").toBool());
    CHECK(tokenOf(styled, "tabStyle", "activeFill").value<QColor>() == QColor(0x007AFF));
    CHECK(tokenOf(styled, "tabStyle", "inactiveFill").value<QColor>()
          == tokenOf(styled, "colors", "tabHoverFill").value<QColor>());
    CHECK(tokenOf(styled, "tabStyle", "indicator").toInt() == tokenOf(styled, "tabStyle", "topLine").toInt());

    inputs.tabStyle.activeFill = { .kind = TabFillKind::Custom, .color = 0x112233_rgb };
    inputs.tabStyle.activeIndicator = TabIndicator::Underline;
    auto const custom = UiStyleProvider(inputs);
    CHECK(tokenOf(custom, "tabStyle", "activeFill").value<QColor>() == QColor(0x112233));
    CHECK(tokenOf(custom, "tabStyle", "indicator").toInt()
          == tokenOf(custom, "tabStyle", "underline").toInt());

    // The row's own tab has no trait of a look, and the tabs touch.
    for (auto const* trait: { "roundsCorners",
                              "squaresCorners",
                              "floats",
                              "marksActive",
                              "washesActive",
                              "outlinesActive",
                              "underlinesActive" })
    {
        INFO(trait);
        CHECK_FALSE(tokenOf(fluent, "tabStyle", trait).toBool());
    }
    CHECK(tokenOf(fluent, "tabStyle", "spacing").toReal() == 0.0);

    // A look publishes its traits, not its name.
    inputs.tabStyle.shape = contour::config::TabLook::Outlined;
    auto const outlined = UiStyleProvider(inputs);
    CHECK(tokenOf(outlined, "tabStyle", "roundsCorners").toBool());
    CHECK(tokenOf(outlined, "tabStyle", "floats").toBool());
    CHECK(tokenOf(outlined, "tabStyle", "marksActive").toBool());
    CHECK(tokenOf(outlined, "tabStyle", "outlinesActive").toBool());
    CHECK_FALSE(tokenOf(outlined, "tabStyle", "washesActive").toBool());
    CHECK_FALSE(tokenOf(outlined, "tabStyle", "squaresCorners").toBool());

    // The Terminal row's tabs are cells: it takes neither the look nor the gap.
    auto terminalInputs = contour::window::chromeInputsFor(ChromeStyle::Terminal, QGuiApplication::font());
    terminalInputs.tabStyle = { .shape = contour::config::TabLook::Pill, .spacing = 8 };
    auto const terminal = UiStyleProvider(terminalInputs);
    CHECK_FALSE(tokenOf(terminal, "tabStyle", "marksActive").toBool());
    CHECK(tokenOf(terminal, "tabStyle", "spacing").toReal() == 0.0);

    // A bar left to the row has no ground of its own: what is drawn on it is inked as the rest of the chrome.
    CHECK_FALSE(fluent.barGround().has_value());
    CHECK_FALSE(tokenOf(fluent, "tabStyle", "hasBarGround").toBool());
    CHECK(tokenOf(fluent, "bandColors", "tabText").value<QColor>()
          == tokenOf(fluent, "colors", "tabText").value<QColor>());
    CHECK_FALSE(tokenOf(fluent, "tabStyle", "rulesBar").toBool());

    // A bar of the user's colour is the ground its labels are inked for, whatever the palette says: light
    // ink on a dark bar and dark ink on a light one, each legible on it, on either chrome.
    for (auto const window: { QColor(LightChrome), QColor(DarkChrome) })
        for (auto const bar: { 0x101418_rgb, 0xF2F2EE_rgb })
            withWindowColor(window, [&] {
                INFO("chrome: " << window.name().toStdString());
                auto barInputs =
                    contour::window::chromeInputsFor(ChromeStyle::Fluent, QGuiApplication::font());
                barInputs.tabStyle.barFill = { .kind = TabFillKind::Custom, .color = bar };
                auto const provider = UiStyleProvider(barInputs);
                auto const ground = contour::platform::toQColor(bar);
                REQUIRE(provider.barGround().has_value());
                CHECK(*provider.barGround() == ground);
                CHECK(tokenOf(provider, "tabStyle", "barGround").value<QColor>() == ground);
                for (auto const* role: { "tabText", "tabTextActive", "windowButtonGlyph", "chipText" })
                {
                    INFO(role);
                    auto const ink = over(tokenOf(provider, "bandColors", role).value<QColor>(), ground);
                    CHECK(contrastOf(ink, ground) >= 4.5);
                }
                // The bar paints the colour where it paints at all, and tints its material where it shows
                // one.
                auto const painted =
                    provider.bandFillColor(static_cast<int>(contour::config::BandFill::Tint));
                CHECK(painted == ground);
                auto const tinted =
                    provider.bandFillColor(static_cast<int>(contour::config::BandFill::Clear));
                CHECK(tinted.rgb() == ground.rgb());
                CHECK(tinted.alphaF()
                      == Catch::Approx(contour::config::BarFillOverMaterialPercent / 100.0).margin(0.01));
                // The rest of the chrome is untouched.
                CHECK(tokenOf(provider, "colors", "tabText").value<QColor>()
                      == tokenOf(fluent, "colors", "tabText").value<QColor>());
            });

    // A wash keeps the row's tone: no ground of its own, a step off the row's fill.
    auto washInputs = contour::window::chromeInputsFor(ChromeStyle::Fluent, QGuiApplication::font());
    washInputs.tabStyle.barFill = { .kind = TabFillKind::Subtle };
    auto const washed = UiStyleProvider(washInputs);
    CHECK_FALSE(washed.barGround().has_value());
    auto const tintFill = static_cast<int>(contour::config::BandFill::Tint);
    CHECK(washed.bandFillColor(tintFill) != fluent.bandFillColor(tintFill));
    CHECK(washed.bandFillColor(tintFill).alpha() == 255);
    CHECK(washed.bandFillColor(static_cast<int>(contour::config::BandFill::Clear))
          == tokenOf(washed, "colors", "tabHoverFill").value<QColor>());

    // The looks with square tabs rule the bar's foot.
    auto flatInputs = contour::window::chromeInputsFor(ChromeStyle::Fluent, QGuiApplication::font());
    flatInputs.tabStyle.shape = contour::config::TabLook::Flat;
    CHECK(tokenOf(UiStyleProvider(flatInputs), "tabStyle", "rulesBar").toBool());

    // The indicator line is the accent until the section names a colour.
    CHECK(tokenOf(custom, "tabStyle", "indicatorColor").value<QColor>() == QColor(0x007AFF));
    inputs.tabStyle.indicatorColor = { .kind = TabFillKind::Custom, .color = 0x11CC88_rgb };
    CHECK(tokenOf(UiStyleProvider(inputs), "tabStyle", "indicatorColor").value<QColor>() == QColor(0x11CC88));

    // A tab's own colour is its fill unless the section says otherwise.
    CHECK(tokenOf(fluent, "tabStyle", "tabColorMode").toInt()
          == tokenOf(fluent, "tabStyle", "colorFill").toInt());
    inputs.tabStyle.tabColorMode = contour::config::TabColorMode::Indicator;
    auto const lined = UiStyleProvider(inputs);
    CHECK(tokenOf(lined, "tabStyle", "tabColorMode").toInt()
          == tokenOf(lined, "tabStyle", "colorIndicator").toInt());
    CHECK(tokenOf(lined, "tabStyle", "colorTint").toInt() != tokenOf(lined, "tabStyle", "colorFill").toInt());

    // The section is part of what a provider is built from, so a reload that changes it rebuilds the chrome.
    CHECK(inputs != contour::window::chromeInputsFor(ChromeStyle::Fluent, QGuiApplication::font()));
}

TEST_CASE("UiStyleProvider: tab_style's width limits replace the row's, and equalTabWidth shares within them",
          "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::config::TabWidth;
    using contour::window::UiStyleProvider;

    auto const plain =
        UiStyleProvider(contour::window::chromeInputsFor(ChromeStyle::Fluent, QGuiApplication::font()));
    auto inputs = contour::window::chromeInputsFor(ChromeStyle::Fluent, QGuiApplication::font());
    inputs.tabStyle = { .tabWidth = TabWidth::Equal, .minTabWidth = 90, .maxTabWidth = 200 };
    auto const styled = UiStyleProvider(inputs);

    CHECK(styled.minTabWidth() == 90);
    CHECK(styled.maxTabWidth() == 200);
    CHECK_FALSE(tokenOf(plain, "tabStyle", "equalWidths").toBool());
    CHECK(tokenOf(styled, "tabStyle", "equalWidths").toBool());

    // A roomy bar stops at the maximum; a crowded one at the minimum; in between, the share less the gaps.
    CHECK(styled.equalTabWidth(2000, 3, 4) == Catch::Approx(200));
    CHECK(styled.equalTabWidth(200, 10, 4) == Catch::Approx(90));
    CHECK(styled.equalTabWidth(458, 3, 4) == Catch::Approx(150));
}

TEST_CASE("UiStyleProvider: the pane text reads at 4.5:1 on every row, appearance and bundled scheme",
          "[contour][uistyle]")
{
    using contour::config::ChromeColorRole;
    using contour::config::ChromeStyle;
    using contour::window::UiStyleProvider;

    for (auto const name: vtbackend::defaultColorPaletteNames())
    {
        INFO("scheme: " << name);
        auto palette = vtbackend::ColorPalette {};
        REQUIRE(vtbackend::defaultColorPalettes(name, palette));
        auto const background = contour::platform::toQColor(palette.defaultBackground);
        for (auto const index: std::views::iota(size_t { 0 }, contour::config::detail::ChromeStyleCount))
        {
            CAPTURE(index);
            auto inputs =
                contour::window::chromeInputsFor(static_cast<ChromeStyle>(index), QGuiApplication::font());
            inputs.scheme = contour::config::chromeSchemeColorsOf(palette);
            auto const provider = UiStyleProvider(inputs);
            auto const on = [&](ChromeColorRole role, QColor const& ground) {
                return over(paneColorOn(provider, role, background), ground);
            };
            for (auto const window: { QColor(LightChrome), QColor(DarkChrome) })
                withWindowColor(window, [&] {
                    INFO("chrome: " << window.name().toStdString());
                    auto const header = on(ChromeColorRole::PaneHeaderFill, background);
                    CHECK(contrastOf(on(ChromeColorRole::PaneHeaderText, header), header) >= 4.5);
                    CHECK(contrastOf(on(ChromeColorRole::PaneHeaderTextDimmed, header), header) >= 4.5);
                    auto const footer = on(ChromeColorRole::PaneFooterFill, background);
                    CHECK(contrastOf(on(ChromeColorRole::PaneFooterText, footer), footer) >= 4.5);
                });
        }
    }
}

TEST_CASE("UiStyleProvider: the caption glyphs read on every row, appearance and bundled scheme",
          "[contour][uistyle][windowcontrols]")
{
    using contour::config::ChromeStyle;
    using contour::window::UiStyleProvider;

    for (auto const name: vtbackend::defaultColorPaletteNames())
    {
        INFO("scheme: " << name);
        auto palette = vtbackend::ColorPalette {};
        REQUIRE(vtbackend::defaultColorPalettes(name, palette));
        for (auto const index: std::views::iota(size_t { 0 }, contour::config::detail::ChromeStyleCount))
        {
            CAPTURE(index);
            auto inputs =
                contour::window::chromeInputsFor(static_cast<ChromeStyle>(index), QGuiApplication::font());
            inputs.scheme = contour::config::chromeSchemeColorsOf(palette);
            auto const provider = UiStyleProvider(inputs);
            auto const role = [&provider](char const* roleName) {
                return tokenOf(provider, "colors", roleName).value<QColor>();
            };
            for (auto const window: { QColor(LightChrome), QColor(DarkChrome) })
                withWindowColor(window, [&] {
                    INFO("chrome: " << window.name().toStdString());
                    // The bar the controls sit on, and a pressed control's fill over it.
                    auto const bar = over(role("tabWellFill"), window);
                    auto const pressed = over(role("captionWash"), bar);
                    CHECK(contrastOf(over(role("captionGlyphPressed"), pressed), pressed) >= 4.5);
                    // An inactive window's glyphs: an inactive component's, held to a mark's 3:1.
                    CHECK(contrastOf(over(role("captionGlyphInactive"), bar), bar) >= 3.0);
                });
        }
    }
}

TEST_CASE("UiStyleProvider: a joined tab's label reads on every joined row, appearance and bundled scheme",
          "[contour][uistyle]")
{
    using contour::config::ChromeColorRole;
    using contour::config::ChromeStyle;
    using contour::window::UiStyleProvider;

    auto const joinedRows = [] {
        auto rows = std::vector<size_t> {};
        for (auto const index: std::views::iota(size_t { 0 }, contour::config::detail::ChromeStyleCount))
            if (contour::config::ChromeTokenRows[index].layout.tabShape == contour::config::TabShape::Joined)
                rows.push_back(index);
        return rows;
    }();
    REQUIRE(!joinedRows.empty());

    for (auto const name: vtbackend::defaultColorPaletteNames())
    {
        INFO("scheme: " << name);
        auto palette = vtbackend::ColorPalette {};
        REQUIRE(vtbackend::defaultColorPalettes(name, palette));
        for (auto const index: joinedRows)
        {
            CAPTURE(index);
            auto inputs =
                contour::window::chromeInputsFor(static_cast<ChromeStyle>(index), QGuiApplication::font());
            inputs.scheme = contour::config::chromeSchemeColorsOf(palette);
            auto const provider = UiStyleProvider(inputs);
            for (auto const window: { QColor(LightChrome), QColor(DarkChrome) })
                withWindowColor(window, [&] {
                    INFO("chrome: " << window.name().toStdString());
                    // The active tab is the content's colour (R-k), opaque over the band.
                    auto const tab = over(tokenOf(provider, "colors", "paneGapFill").value<QColor>(), window);
                    auto const on = [&](ChromeColorRole role, QColor const& ground) {
                        return over(paneColorOn(provider, role, tab), ground);
                    };
                    CHECK(contrastOf(on(ChromeColorRole::TabTextActive, tab), tab) >= 4.5);
                    // Its close button's hover fill, under the same label.
                    auto const closeHover = on(ChromeColorRole::TabCloseFill, tab);
                    CHECK(contrastOf(on(ChromeColorRole::TabTextActive, closeHover), closeHover) >= 4.5);
                    // An inactive window's label: an inactive component's, held to a mark's 3:1.
                    CHECK(contrastOf(on(ChromeColorRole::TabTextDimmed, tab), tab) >= 3.0);

                    // An inactive joined tab is transparent over the band, and takes the hover fill.
                    auto const role = [&provider](char const* roleName) {
                        return tokenOf(provider, "colors", roleName).value<QColor>();
                    };
                    auto const hovered = over(role("tabHoverFill"), window);
                    CHECK(contrastOf(over(role("tabText"), window), window) >= 4.5);
                    CHECK(contrastOf(over(role("tabText"), hovered), hovered) >= 4.5);
                    CHECK(contrastOf(over(role("tabTextDimmed"), window), window) >= 3.0);
                });
        }
    }
}

TEST_CASE("UiStyleProvider: an unsupported material resolves the band solid", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::config::MaterialSupport;
    using contour::window::UiStyleProvider;
    auto inputs = contour::window::chromeInputsFor(ChromeStyle::Fluent, QGuiApplication::font());
    // A host that never said it draws Mica -- macOS, Linux, the offscreen platform -- gets the solid band.
    auto const unknown = UiStyleProvider(inputs);
    CHECK(tokenOf(unknown, "material", "titleBand").toInt() == tokenOf(unknown, "material", "solid").toInt());

    inputs.appearance.materials = MaterialSupport::Supported;
    auto const supported = UiStyleProvider(inputs);
    CHECK(tokenOf(supported, "material", "titleBand").toInt()
          == tokenOf(supported, "material", "mica").toInt());

    inputs.appearance.materials = MaterialSupport::Unsupported;
    auto const unsupported = UiStyleProvider(inputs);
    CHECK(tokenOf(unsupported, "material", "titleBand").toInt()
          == tokenOf(unsupported, "material", "solid").toInt());
}

TEST_CASE("UiStyleProvider: the pane dim is the kit's token", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::config::ContrastPreference;
    using contour::window::UiStyleProvider;
    auto const mac =
        UiStyleProvider(contour::window::chromeInputsFor(ChromeStyle::MacOS, QGuiApplication::font()));

    withWindowColor(QColor(DarkChrome), [&] {
        CHECK(mac.paneDimColor().rgb() == QColor(Qt::black).rgb());
        CHECK(mac.paneDimColor().alphaF() == Catch::Approx(0.15).margin(0.005));
    });
    withWindowColor(QColor(LightChrome),
                    [&] { CHECK(mac.paneDimColor().alphaF() == Catch::Approx(0.10).margin(0.005)); });

    auto inputs = contour::window::chromeInputsFor(ChromeStyle::MacOS, QGuiApplication::font());
    inputs.accessibility.contrast = ContrastPreference::Increased;
    auto const increased = UiStyleProvider(inputs);
    for (auto const window: { QColor(LightChrome), QColor(DarkChrome) })
        withWindowColor(
            window, [&] { CHECK(increased.paneDimColor().alphaF() == Catch::Approx(0.05).margin(0.005)); });

    // The dim follows the palette, so it notifies with it.
    auto const& meta = UiStyleProvider::staticMetaObject;
    auto const property = meta.property(meta.indexOfProperty("paneDimColor"));
    REQUIRE(property.hasNotifySignal());
    CHECK(property.notifySignal().name() == QByteArrayLiteral("paletteRevisionChanged"));
    auto dark = QColor();
    auto light = QColor();
    withWindowColor(QColor(DarkChrome), [&] { dark = mac.property("paneDimColor").value<QColor>(); });
    withWindowColor(QColor(LightChrome), [&] { light = mac.property("paneDimColor").value<QColor>(); });
    CHECK(dark != light);
}

TEST_CASE("UiStyleProvider: unfocusedDim floors every density and caps Increased Contrast",
          "[contour][uistyle]")
{
    using contour::config::ChromeDensity;
    using contour::config::ChromeStyle;
    using contour::config::ContrastPreference;
    using contour::window::UiStyleProvider;

    auto const comfortable = UiStyleProvider(densityInputs(ChromeStyle::MacOS, ChromeDensity::Comfortable));
    auto const minimal = UiStyleProvider(densityInputs(ChromeStyle::MacOS, ChromeDensity::Minimal));
    withWindowColor(QColor(DarkChrome), [&] {
        // Focus in a split is the others' dim, not an outline (native-chrome.md), whatever the profile says.
        CHECK(comfortable.unfocusedDim(0) == Catch::Approx(0.15));
        CHECK(comfortable.unfocusedDim(0.3) == Catch::Approx(0.3));
        CHECK(minimal.unfocusedDim(0) == Catch::Approx(0.15));
        CHECK(minimal.unfocusedDim(0.3) == Catch::Approx(0.3));
    });
    withWindowColor(QColor(LightChrome), [&] {
        CHECK(minimal.unfocusedDim(0) == Catch::Approx(0.10));
        CHECK(comfortable.unfocusedDim(0) == Catch::Approx(0.10));
    });

    for (auto const density: std::views::iota(size_t { 0 }, contour::config::ChromeDensityCount))
    {
        CAPTURE(density);
        auto inputs = densityInputs(ChromeStyle::MacOS, static_cast<ChromeDensity>(density));
        inputs.accessibility.contrast = ContrastPreference::Increased;
        auto const increased = UiStyleProvider(inputs);
        CHECK(increased.unfocusedDim(0.3) == Catch::Approx(0.05));
    }
}

TEST_CASE("UiStyleProvider: hairline is one device pixel", "[contour][uistyle]")
{
    auto const provider = contour::window::UiStyleProvider(rowOf(UiStyle::Native), QGuiApplication::font());
    CHECK(provider.hairline(2) == 0.5);
    CHECK(provider.hairline(1) == 1.0);
    CHECK(provider.hairline(0) == 1.0);
}

// }}}

namespace
{
/// The macOS row's inputs with @p background as the chrome scheme's background.
[[nodiscard]] contour::window::ChromeInputs bandInputs(contour::config::ChromeStyle row,
                                                       vtbackend::RGBColor background)
{
    auto inputs = contour::window::chromeInputsFor(row, QGuiApplication::font());
    inputs.scheme.bySlot[static_cast<size_t>(contour::config::SchemeSlot::Background)] = background;
    return inputs;
}
} // namespace

TEST_CASE("bandFill follows the material, the mode and the tone", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::config::TransparencyPreference;
    using contour::window::ChromeTone;
    using contour::window::legibleBandTint;
    using contour::window::UiStyleProvider;
    using contour::window::WindowFrameCount;
    using contour::window::WindowModeCount;
    auto const tabs = QStringLiteral("tabs");
    auto const paletteWindow = [] {
        return QGuiApplication::palette().color(QPalette::Window);
    };
    // The chrome's tone and the scheme's background agree in each pass (preflight F19), so the band paints
    // the tint; the scheme's background stands off the palette's window, so the tint is not the palette.
    struct TonePass
    {
        QRgb chrome = 0;
        vtbackend::RGBColor background {};
        ChromeTone tone = ChromeTone::Light;
    };
    for (auto const& pass: { TonePass { DarkChrome, vtbackend::RGBColor(0x1C1E24), ChromeTone::Dark },
                             TonePass { LightChrome, vtbackend::RGBColor(0xFAFAF8), ChromeTone::Light } })
    {
        CAPTURE(QColor(pass.chrome).name().toStdString());
        auto const tint = contour::platform::toQColor(*legibleBandTint(pass.background, pass.tone));
        withWindowColor(QColor(pass.chrome), [&] {
            auto const mac = UiStyleProvider(bandInputs(ChromeStyle::MacOS, pass.background));
            CHECK(mac.bandFill(0, 0, tabs) == tint);
            CHECK(mac.bandFill(0, 0, tabs) != paletteWindow());
            CHECK(mac.bandFill(0, 0, QStringLiteral("title")) == tint);
            CHECK(mac.bandFill(0, 0, QStringLiteral("empty")) == tint);

            // Reduce Transparency (Review Focus 2): the same opaque tint.
            auto reducedInputs = bandInputs(ChromeStyle::MacOS, pass.background);
            reducedInputs.accessibility.transparency = TransparencyPreference::Reduced;
            auto const reduced = UiStyleProvider(reducedInputs);
            CHECK(reduced.bandFill(0, 0, tabs) == tint);
            CHECK(reduced.bandFill(0, 0, tabs).alpha() == 255);

            // Full screen (Review Focus 5): opaque, never cleared behind terminal text.
            CHECK(mac.bandFill(0, 1, tabs) == tint);
            CHECK(mac.bandFill(0, 1, tabs).alpha() == 255);

            // A native frame has no band of ours: the palette, as today.
            CHECK(mac.bandFill(1, 0, tabs) == paletteWindow());

            // Linux unchanged: every frame and mode paints the palette window colour. (The Terminal row
            // paints its scheme's bar, tested apart.)
            for (auto const row: { ChromeStyle::ContourLinux })
            {
                CAPTURE(contour::config::chromeStyleName(row));
                auto const provider = UiStyleProvider(bandInputs(row, pass.background));
                for (auto const frame: std::views::iota(0, static_cast<int>(WindowFrameCount)))
                    for (auto const mode: std::views::iota(0, static_cast<int>(WindowModeCount)))
                        CHECK(provider.bandFill(frame, mode, tabs) == paletteWindow());
            }

            // Windows: the band is cleared over Mica, the tint without it, and the palette under a native
            // frame.
            auto micaInputs = bandInputs(ChromeStyle::Fluent, pass.background);
            micaInputs.appearance.materials = contour::config::MaterialSupport::Supported;
            auto const fluent = UiStyleProvider(micaInputs);
            CHECK(fluent.bandFill(0, 0, tabs).alpha() == 0);
            // A host that never said it draws Mica gets the tint.
            CHECK(UiStyleProvider(bandInputs(ChromeStyle::Fluent, pass.background)).bandFill(0, 0, tabs)
                  == tint);
            CHECK(fluent.bandFill(0, 1, tabs) == tint);
            CHECK(fluent.bandFill(1, 0, tabs) == paletteWindow());
            auto solidInputs = bandInputs(ChromeStyle::Fluent, pass.background);
            solidInputs.appearance.materials = contour::config::MaterialSupport::Unsupported;
            CHECK(UiStyleProvider(solidInputs).bandFill(0, 0, tabs) == tint);

            // Out of range, or a centre titleBand() never names: the palette window colour.
            CHECK(mac.bandFill(7, 9, tabs) == paletteWindow());
            CHECK(mac.bandFill(-1, 0, tabs) == paletteWindow());
            CHECK(mac.bandFill(0, 0, QStringLiteral("bogus")) == paletteWindow());
        });
    }

    // A dark scheme under a light chrome (Review Focus 3): the tint would carry the chrome's dark ink on a
    // dark ground, so the band keeps the palette window colour.
    withWindowColor(QColor(LightChrome), [&] {
        auto const mac = UiStyleProvider(bandInputs(ChromeStyle::MacOS, vtbackend::RGBColor(0x1E1E1E)));
        CHECK(mac.bandFill(0, 0, tabs) == QColor(LightChrome));
        CHECK(mac.bandFill(0, 1, tabs) == QColor(LightChrome));
    });
}

TEST_CASE("UiStyleProvider: Minimal's band, from the provider", "[contour][uistyle]")
{
    using contour::config::ChromeDensity;
    using contour::config::ChromeStyle;
    using contour::window::BarCentre;
    using contour::window::BarPresence;
    using contour::window::TabStripGate;
    using contour::window::TitleBandInputs;
    using contour::window::UiStyleProvider;
    auto const oneTab = TitleBandInputs { .strip = TabStripGate::Hidden };

    // macOS: one tab under Multiple is the bare band, 32 pt (ruling P3); Comfortable centres the title.
    auto const mac = UiStyleProvider(densityInputs(ChromeStyle::MacOS, ChromeDensity::Minimal));
    CHECK(mac.titleBandOf(oneTab).centre == BarCentre::Empty);
    CHECK(mac.titleBandTokens(BarCentre::Empty).height == 32);
    CHECK(mac.titleBandTokens(BarCentre::Empty).density == ChromeDensity::Minimal);
    CHECK(mac.titleBandTokens(BarCentre::Tabs).height == mac.bandHeight());
    CHECK(mac.titleBand(0, 0, 0, 0, {}, 0, 0, 0).value("centre").toString() == QStringLiteral("empty"));
    auto const macComfortable =
        UiStyleProvider(densityInputs(ChromeStyle::MacOS, ChromeDensity::Comfortable));
    CHECK(macComfortable.titleBandOf(oneTab).centre == BarCentre::Title);

    // Fluent and ContourLinux: the 28-pt bare-band token; their strip is never emptied.
    for (auto const row: { ChromeStyle::Fluent, ChromeStyle::ContourLinux })
    {
        CAPTURE(contour::config::chromeStyleName(row));
        auto const provider = UiStyleProvider(densityInputs(row, ChromeDensity::Minimal));
        CHECK(provider.titleBandTokens(BarCentre::Empty).height == 28);
        auto shown = oneTab;
        shown.strip = TabStripGate::Shown;
        CHECK(provider.titleBandOf(shown).band == BarPresence::Shown);
    }
}

TEST_CASE("bandFill keeps Minimal's bare band legible on every bundled scheme", "[contour][uistyle]")
{
    using contour::config::ChromeDensity;
    using contour::config::ChromeStyle;
    using contour::window::ChromeTone;
    using contour::window::UiStyleProvider;
    auto const empty = QStringLiteral("empty");
    auto mismatched = 0;
    for (auto const name: vtbackend::defaultColorPaletteNames())
    {
        INFO("scheme: " << name);
        auto palette = vtbackend::ColorPalette {};
        REQUIRE(vtbackend::defaultColorPalettes(name, palette));
        auto inputs = bandInputs(ChromeStyle::MacOS, palette.defaultBackground);
        inputs.density = ChromeDensity::Minimal;
        auto const provider = UiStyleProvider(inputs);
        auto const role = [&provider](char const* roleName) {
            return tokenOf(provider, "colors", roleName).value<QColor>();
        };
        for (auto const& [chrome, tone]:
             { std::pair { DarkChrome, ChromeTone::Dark }, std::pair { LightChrome, ChromeTone::Light } })
        {
            CAPTURE(QColor(chrome).name().toStdString());
            withWindowColor(QColor(chrome), [&] {
                auto const fill = provider.bandFill(0, 0, empty);
                auto const sameTone = contour::window::toneOf(palette.defaultBackground) == tone;
                // The terminal background where it has the chrome's tone; else the palette window colour,
                // as the tint falls back.
                CHECK(
                    fill
                    == (sameTone ? contour::platform::toQColor(palette.defaultBackground) : QColor(chrome)));
                mismatched += sameTone ? 0 : 1;
                // The host chip as it is drawn on the band: its text over its fill over the band's fill.
                auto const chip = over(role("chipFill"), fill);
                CHECK(contrastOf(over(role("chipText"), chip), chip) >= 4.5);
            });
        }
    }
    // The pass is not vacuous: schemes of the other tone take the fallback.
    CHECK(mismatched > 0);
}

TEST_CASE("UiStyleProvider publishes the command palette's tokens per row", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::config::MotionPreference;
    using contour::window::chromeInputsFor;
    using contour::window::UiStyleProvider;
    auto const font = QGuiApplication::font();

    auto const mac = UiStyleProvider(chromeInputsFor(ChromeStyle::MacOS, font));
    CHECK(tokenOf(mac, "size", "paletteWidth").toReal() == 640.0);
    CHECK(tokenOf(mac, "size", "paletteMaxHeight").toReal() == 420.0);
    CHECK(tokenOf(mac, "size", "paletteRow").toReal() == 32.0);
    CHECK(tokenOf(mac, "size", "paletteField").toReal() == 44.0);
    CHECK(tokenOf(mac, "space", "paletteInset").toReal() == 8.0);
    CHECK(tokenOf(mac, "type", "paletteInput").value<QFont>().pixelSize() == 17);
    CHECK(tokenOf(mac, "type", "shortcut").value<QFont>().pixelSize() == 12);
    CHECK(tokenOf(mac, "motion", "popoverScale").toReal() == Catch::Approx(0.97));
    CHECK(tokenOf(mac, "layout", "paletteTopPercent").toInt() == 18);
    CHECK(mac.property("drillInGlyph").toString() == QStringLiteral("›"));
    CHECK(mac.property("palettePromptGlyph").toString().isEmpty());

    auto const placement = mac.palettePlacement(1280, 800);
    CHECK(placement.value(QStringLiteral("x")).toReal() == 320.0);
    CHECK(placement.value(QStringLiteral("y")).toReal() == 144.0);
    CHECK(placement.value(QStringLiteral("width")).toReal() == 640.0);
    CHECK(placement.value(QStringLiteral("maxHeight")).toReal() == 420.0);
    // The margin is s7, 16 pixels: a 600 wide window leaves 568 of it.
    CHECK(mac.palettePlacement(600, 400).value(QStringLiteral("width")).toReal() == 568.0);

    // Hanging from a control (window::popupBelow): under it by s1, its leading edge on the control's, and
    // kept inside the window -- pushed in from the right edge, flipped above where there is no room below.
    auto const gap = tokenOf(mac, "space", "s1").toReal();
    auto const below = mac.popupBelow(QRectF(100, 10, 80, 24), 640, 300, 1280, 800);
    CHECK(below.value(QStringLiteral("x")).toReal() == 100.0);
    CHECK(below.value(QStringLiteral("y")).toReal() == 34.0 + gap);
    CHECK(mac.popupBelow(QRectF(1000, 10, 80, 24), 640, 300, 1280, 800).value(QStringLiteral("x")).toReal()
          == 640.0);
    CHECK(mac.popupBelow(QRectF(100, 700, 80, 24), 640, 300, 1280, 800).value(QStringLiteral("y")).toReal()
          == 700.0 - gap - 300.0);

    SECTION("the native surface is the kit's elevated one, and the selection the OS's own")
    {
        withWindowColor(QColor(0xF6, 0xF6, 0xF6), [&] {
            CHECK(tokenOf(mac, "colors", "paletteSurface").value<QColor>() == QColor(Qt::white));
            // A pair that reads is the OS's own; Breeze's blue under white is given black text.
            withHighlightPair(QColor(0x12, 0x34, 0x56), QColor(Qt::white), [&] {
                CHECK(tokenOf(mac, "colors", "paletteSelectionFill").value<QColor>()
                      == QColor(0x12, 0x34, 0x56));
                CHECK(tokenOf(mac, "colors", "paletteSelectionText").value<QColor>() == QColor(Qt::white));
            });
            withHighlightPair(QColor(0x3D, 0xAE, 0xE9), QColor(Qt::white), [&] {
                CHECK(tokenOf(mac, "colors", "paletteSelectionFill").value<QColor>()
                      == QColor(0x3D, 0xAE, 0xE9));
                CHECK(tokenOf(mac, "colors", "paletteSelectionText").value<QColor>() == QColor(Qt::black));
            });
        });
        withWindowColor(QColor(0x1E, 0x1E, 0x1E), [&] {
            CHECK(tokenOf(mac, "colors", "paletteSurface").value<QColor>() == QColor(0x2C, 0x2C, 0x2E));
        });
    }

    SECTION("Reduce Motion opens it at full size")
    {
        auto inputs = chromeInputsFor(ChromeStyle::MacOS, font);
        inputs.accessibility.motion = MotionPreference::Reduced;
        CHECK(tokenOf(UiStyleProvider(inputs), "motion", "popoverScale").toReal() == 1.0);
    }

    SECTION("the Terminal row counts cells")
    {
        auto const terminal = UiStyleProvider(chromeInputsFor(ChromeStyle::Terminal, font));
        CHECK(tokenOf(terminal, "size", "paletteWidth").toReal()
              == Catch::Approx(48 * terminal.widthQuantum()));
        CHECK(tokenOf(terminal, "size", "paletteRow").toReal() == Catch::Approx(terminal.cellHeight()));
        CHECK(tokenOf(terminal, "motion", "popoverScale").toReal() == 1.0);
        CHECK(terminal.property("drillInGlyph").toString() == QStringLiteral("▸"));
        CHECK(terminal.property("palettePromptGlyph").toString() == QStringLiteral("❯"));
        // The top edge lands on a whole row of cells.
        auto const y = terminal.palettePlacement(1280, 801).value(QStringLiteral("y")).toReal();
        CHECK(std::fmod(y, terminal.cellHeight()) == Catch::Approx(0.0).margin(1e-9));
    }
}

TEST_CASE("UiStyleProvider: the command palette's inks read on every row, appearance and bundled scheme",
          "[contour][uistyle]")
{
    using contour::config::ChromeColorRole;
    using contour::config::ChromeStyle;
    using contour::config::ColorSourceKind;
    using contour::config::MinimumMarkContrast;
    using contour::config::MinimumTextContrast;
    using contour::window::UiStyleProvider;
    using enum ChromeColorRole;

    // One row per ink the palette draws, against the ground it is drawn on. The surface carries the query,
    // the titles, the group headers, the shortcuts, the drill-in glyph, the placeholder, the empty label
    // and the footer's description and hints; the selected row carries its title and accessory.
    struct InkRow
    {
        ChromeColorRole ink = PaletteText;
        ChromeColorRole ground = PaletteSurface;
        double minimum = 0.0;
        char const* what = "";
    };
    auto const inks = std::array {
        InkRow {
            .ink = PaletteText, .ground = PaletteSurface, .minimum = MinimumTextContrast, .what = "titles" },
        InkRow { .ink = PaletteSecondaryText,
                 .ground = PaletteSurface,
                 .minimum = MinimumTextContrast,
                 .what = "headers, shortcuts, footer" },
        InkRow { .ink = PaletteSelectionText,
                 .ground = PaletteSelectionFill,
                 .minimum = MinimumTextContrast,
                 .what = "selected title and accessory" },
        // The selected row's fill is a state mark (WCAG 1.4.11) against the surface around it.
        InkRow { .ink = PaletteSelectionFill,
                 .ground = PaletteSurface,
                 .minimum = MinimumMarkContrast,
                 .what = "selection" },
    };
    // Not held to a ratio: PaletteSeparator draws the two rules (below the query, above the footer) and the
    // popover's border. They are decorative: the query, the list and the footer are told apart by their
    // content and position, and the popover from the window by its surface and its elevation shadow, so no
    // component depends on them being seen (WCAG 1.4.11 asks 3:1 of what identifies a component or state).
    // Nor is PaletteHoverFill: it echoes the pointer, and the row it marks is found by the pointer itself;
    // the selection, which the keyboard moves, is the state (checked above).
    auto const decorative = std::array { PaletteSeparator, PaletteHoverFill };

    // Every palette role is either checked or documented as decorative here, so a new one cannot slip by.
    auto covered = std::vector<ChromeColorRole> { decorative.begin(), decorative.end() };
    for (auto const& pair: inks)
        covered.insert(covered.end(), { pair.ink, pair.ground });
    std::ranges::sort(covered);
    auto const [first, last] = std::ranges::unique(covered);
    covered.erase(first, last);
    CHECK(covered.size() == contour::config::PaletteColorRoleEnd - contour::config::PaletteColorRoleBegin);

    for (auto const name: vtbackend::defaultColorPaletteNames())
    {
        INFO("scheme: " << name);
        auto palette = vtbackend::ColorPalette {};
        REQUIRE(vtbackend::defaultColorPalettes(name, palette));
        for (auto const index: std::views::iota(size_t { 0 }, contour::config::detail::ChromeStyleCount))
        {
            CAPTURE(index);
            auto inputs =
                contour::window::chromeInputsFor(static_cast<ChromeStyle>(index), QGuiApplication::font());
            inputs.scheme = contour::config::chromeSchemeColorsOf(palette);
            auto const provider = UiStyleProvider(inputs);
            auto const* colors =
                qobject_cast<contour::window::ChromeColorTokens const*>(groupOf(provider, "colors"));
            REQUIRE(colors != nullptr);
            // The OS's highlight, or the accent the macOS row selects with: the hue is the platform's.
            auto const osPainted = [&](ChromeColorRole role) {
                auto const kind = provider.resolvedRow().colors[static_cast<size_t>(role)].kind;
                return kind == ColorSourceKind::PaletteHighlight || kind == ColorSourceKind::AccentSelection;
            };
            // The desktop's selected-row pair: Breeze's #3DAEE9 under white (about 2.5:1), a pair that
            // already reads, and a saturated yellow under white.
            auto const osPairs = std::array { std::pair { QColor(0x3D, 0xAE, 0xE9), QColor(Qt::white) },
                                              std::pair { QColor(0x00, 0x00, 0x80), QColor(Qt::white) },
                                              std::pair { QColor(0xFF, 0xFF, 0x00), QColor(Qt::white) } };
            for (auto const window: { QColor(LightChrome), QColor(DarkChrome) })
                for (auto const& [highlight, highlightedText]: osPairs)
                    withWindowColor(window, [&] {
                        withHighlightPair(highlight, highlightedText, [&] {
                            INFO("chrome: " << window.name().toStdString()
                                            << ", highlight: " << highlight.name().toStdString());
                            for (auto const& pair: inks)
                            {
                                // The OS-painted fill's boundary against the surface is the desktop's
                                // choice of hue (Breeze's blue on a light surface reads 2.5:1): only
                                // its text is held to the ratio (config::legibleHighlight).
                                if (osPainted(pair.ink) && pair.minimum == MinimumMarkContrast)
                                    continue;
                                INFO(pair.what << ": role " << static_cast<int>(pair.ink) << " on role "
                                               << static_cast<int>(pair.ground));
                                auto const ground = colors->color(pair.ground);
                                CHECK(contrastOf(over(colors->color(pair.ink), ground), ground)
                                      >= pair.minimum);
                            }
                        });
                    });
        }
    }
}

TEST_CASE("UiStyleProvider publishes the Settings sidebar's icons per row", "[contour][uistyle][settings]")
{
    using contour::config::ChromeStyle;
    using contour::window::chromeInputsFor;
    using contour::window::UiStyleProvider;
    auto const font = QGuiApplication::font();
    auto const iconOf = [](UiStyleProvider const& provider, contour::window::SettingsIcon icon) {
        auto* layout = provider.property("layout").value<QObject*>();
        auto result = QVariantMap {};
        QMetaObject::invokeMethod(
            layout, "settingsIcon", Q_RETURN_ARG(QVariantMap, result), Q_ARG(int, static_cast<int>(icon)));
        return result;
    };
    using contour::window::SettingsIcon;

    // macOS: the bundled SF-shaped icon, nothing for a theme, no glyph.
    auto const mac = UiStyleProvider(chromeInputsFor(ChromeStyle::MacOS, font));
    CHECK(iconOf(mac, SettingsIcon::Gear).value("source").toString()
          == QStringLiteral("qrc:/contour/icons/settings-general-symbolic.svg"));
    CHECK(iconOf(mac, SettingsIcon::Gear).value("glyph").toString().isEmpty());
    CHECK(mac.property("layout").value<QObject*>()->property("settingsAddIcon").toMap().value("source")
          == QStringLiteral("qrc:/contour/icons/settings-add-symbolic.svg"));
    // The Linux header bar: the theme's icon first.
    auto const header = UiStyleProvider(chromeInputsFor(ChromeStyle::ContourLinux, font));
    CHECK(iconOf(header, SettingsIcon::Keyboard).value("name").toString()
          == QStringLiteral("input-keyboard-symbolic"));
    // The Terminal row: a glyph in a cell, no icon.
    auto const terminal = UiStyleProvider(chromeInputsFor(ChromeStyle::Terminal, font));
    CHECK(iconOf(terminal, SettingsIcon::Keyboard).value("source").toString().isEmpty());
    CHECK(!iconOf(terminal, SettingsIcon::Keyboard).value("glyph").toString().isEmpty());
    CHECK(terminal.property("layout").value<QObject*>()->property("settingsMoreIcon").toMap().value("glyph")
          == QStringLiteral("…"));
    // An icon out of range draws nothing.
    auto* layout = mac.property("layout").value<QObject*>();
    auto none = QVariantMap {};
    QMetaObject::invokeMethod(layout, "settingsIcon", Q_RETURN_ARG(QVariantMap, none), Q_ARG(int, 99));
    CHECK(none.value("source").toString().isEmpty());
    CHECK(none.value("glyph").toString().isEmpty());
}

TEST_CASE("UiStyleProvider publishes the find bar's tokens and placement", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::window::chromeInputsFor;
    using contour::window::UiStyleProvider;
    auto const font = QGuiApplication::font();

    auto const mac = UiStyleProvider(chromeInputsFor(ChromeStyle::MacOS, font));
    CHECK(tokenOf(mac, "size", "findBar").toReal() == 32.0);
    CHECK(tokenOf(mac, "size", "findBarWidth").toReal() == 380.0);
    CHECK(tokenOf(mac, "radii", "findBar").toReal() == 8.0);
    auto const placement = mac.findBarPlacement(0, 800, 400, 10, 30, 0, 0);
    CHECK(placement.value("anchor").toString() == QStringLiteral("bottomRight"));
    CHECK(placement.value("x").toReal() == 412.0);
    CHECK(placement.value("y").toReal() == 360.0);
    CHECK(placement.value("width").toReal() == 380.0);
    // No current match (bottom not below top): the top right.
    CHECK(mac.findBarPlacement(0, 800, 400, 0, 0, 0, 0).value("anchor").toString()
          == QStringLiteral("topRight"));
    // A status line in the bottom row: the bottom place stands above it.
    CHECK(mac.findBarPlacement(0, 800, 400, 10, 30, 380, 400).value("y").toReal() == 340.0);
    // An out-of-range header presence answers nothing.
    CHECK(mac.findBarPlacement(2, 800, 400, 0, 0, 0, 0).isEmpty());
    CHECK(mac.property("findPreviousGlyph").toString() == QStringLiteral("▴"));
    // The buttons' faces: the bundled chevrons and cross on macOS, nothing for the theme to resolve.
    auto const layoutOf = [](UiStyleProvider const& provider) {
        return provider.property("layout").value<QObject*>();
    };
    auto const iconOf = [&](UiStyleProvider const& provider, char const* button) {
        return layoutOf(provider)->property(button).toMap();
    };
    CHECK(iconOf(mac, "findPreviousIcon").value("source").toString()
          == QStringLiteral("qrc:/contour/icons/pan-up-symbolic.svg"));
    CHECK(iconOf(mac, "findPreviousIcon").value("name").toString().isEmpty());
    CHECK(iconOf(mac, "findNextIcon").value("source").toString()
          == QStringLiteral("qrc:/contour/icons/pan-down-symbolic.svg"));
    CHECK(iconOf(mac, "findCloseIcon").value("source").toString()
          == QStringLiteral("qrc:/contour/icons/window-close-symbolic.svg"));
    auto const header = UiStyleProvider(chromeInputsFor(ChromeStyle::ContourLinux, font));
    CHECK(iconOf(header, "findPreviousIcon").value("name").toString() == QStringLiteral("go-up-symbolic"));
    CHECK(iconOf(header, "findNextIcon").value("name").toString() == QStringLiteral("go-down-symbolic"));
    CHECK(mac.property("findNextGlyph").toString() == QStringLiteral("▾"));

    auto const terminal = UiStyleProvider(chromeInputsFor(ChromeStyle::Terminal, font));
    CHECK(tokenOf(terminal, "size", "findBar").toReal() == Catch::Approx(terminal.cellHeight()));
    CHECK(tokenOf(terminal, "size", "findBarWidth").toReal() == Catch::Approx(48 * terminal.widthQuantum()));
    // The two insets are a cell across and a row down (F16).
    CHECK(tokenOf(terminal, "space", "findBarInset").toReal() == Catch::Approx(terminal.widthQuantum()));
    CHECK(tokenOf(terminal, "space", "findBarInsetRows").toReal() == Catch::Approx(terminal.cellHeight()));
    CHECK(terminal.findBarPlacement(1, 800, 400, 0, 0, 0, 0).value("anchor").toString()
          == QStringLiteral("headerRow"));
    CHECK(terminal.property("findPreviousGlyph").toString() == QStringLiteral("↑"));
    CHECK(terminal.property("findNextGlyph").toString() == QStringLiteral("↓"));
    // The Terminal row draws its glyphs: no icon.
    CHECK(iconOf(terminal, "findPreviousIcon").value("source").toString().isEmpty());
    CHECK(iconOf(terminal, "findCloseIcon").value("source").toString().isEmpty());
    // The toggles' brackets are the chips' (F22).
    CHECK(terminal.property("chipOpenGlyph").toString() == QStringLiteral("["));
    CHECK(terminal.property("chipCloseGlyph").toString() == QStringLiteral("]"));
}

TEST_CASE("UiStyleProvider publishes one pane header action icon per action", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::window::chromeInputsFor;
    using contour::window::UiStyleProvider;
    auto const font = QGuiApplication::font();

    auto const provider = UiStyleProvider(chromeInputsFor(ChromeStyle::ContourLinux, font));
    auto const icons = provider.property("layout").value<QObject*>()->property("paneActionIcons").toList();
    // One `{ name, source }` map per action, never a list nested in a one-element list.
    REQUIRE(icons.size() == static_cast<qsizetype>(contour::config::PaneHeaderActionCount));
    for (auto const& icon: icons)
        CHECK(icon.typeId() == QMetaType::QVariantMap);
}

TEST_CASE("UiStyleProvider: the find bar's text reads on what it sits on", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::config::MinimumMarkContrast;
    using contour::config::MinimumTextContrast;
    using contour::config::SchemeSlot;
    using contour::config::StatusColorRole;

    // Native rows: a lit toggle's glyph on its 22 % accent wash, and the unlit glyphs and the count on the
    // bar, on a light and a dark chrome. A lit toggle is told from an unlit one by its ring: the accent, or
    // the chrome's ink where the accent would not reach 3:1 there (B-I4).
    for (auto const row: { ChromeStyle::MacOS, ChromeStyle::Fluent, ChromeStyle::ContourLinux })
    {
        CAPTURE(static_cast<int>(row));
        auto const provider =
            contour::window::UiStyleProvider(contour::window::chromeInputsFor(row, QGuiApplication::font()));
        auto const role = [&provider](char const* name) {
            return tokenOf(provider, "colors", name).value<QColor>();
        };
        for (auto const window: { QColor(LightChrome), QColor(DarkChrome) })
            withWindowColor(window, [&] {
                INFO("chrome: " << window.name().toStdString());
                auto const lit = over(role("findToggleOnFill"), window);
                CHECK(contrastOf(over(role("findToggleOnText"), lit), lit) >= MinimumTextContrast);
                CHECK(contrastOf(over(role("findToggleText"), window), window) >= MinimumTextContrast);
                CHECK(contrastOf(over(role("findCountText"), window), window) >= MinimumTextContrast);
                // A miss or a refused pattern reads the count in the error colour, on the same ground.
                CHECK(contrastOf(over(role("findErrorText"), window), window) >= MinimumTextContrast);
                CHECK(role("findErrorText") == provider.errorColor());
                auto const ring = role("findToggleOnRing");
                CHECK(ring == provider.statusMarkOn(static_cast<int>(StatusColorRole::Running), window));
                CHECK(contrastOf(ring, window) >= MinimumMarkContrast);
            });
    }

    // The Terminal row: on the bar, over every bundled scheme. A lit toggle is its cells in inverse video,
    // which stands off an unlit one on the bar.
    for (auto const name: vtbackend::defaultColorPaletteNames())
    {
        INFO("scheme: " << name);
        auto palette = vtbackend::ColorPalette {};
        REQUIRE(vtbackend::defaultColorPalettes(name, palette));
        auto inputs = contour::window::chromeInputsFor(ChromeStyle::Terminal, QGuiApplication::font());
        inputs.scheme = contour::config::chromeSchemeColorsOf(palette);
        auto const terminal = contour::window::UiStyleProvider(inputs);
        auto const role = [&terminal](char const* roleName) {
            return tokenOf(terminal, "colors", roleName).value<QColor>();
        };
        auto const bar =
            contour::platform::toQColor(inputs.scheme.bySlot[static_cast<size_t>(SchemeSlot::Bar)]);
        CHECK(contrastOf(role("findToggleOnText"), role("findToggleOnFill")) >= MinimumTextContrast);
        CHECK(contrastOf(role("findToggleOnFill"), bar) >= MinimumMarkContrast);
        CHECK(contrastOf(role("findToggleText"), bar) >= MinimumTextContrast);
        CHECK(contrastOf(role("findCountText"), bar) >= MinimumTextContrast);
        CHECK(contrastOf(role("findErrorText"), bar) >= MinimumTextContrast);
        CHECK(role("findToggleOnRing").alpha() == 0);
    }
}

TEST_CASE("UiStyleProvider: the keyboard focus ring marks on every chrome and scheme", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::config::MinimumMarkContrast;
    using contour::config::MinimumTextContrast;
    using contour::config::SchemeSlot;
    using contour::config::StatusColorRole;

    // Native rows: the ring is the accent where it reaches 3:1 on the window, else the window's ink, on a
    // light and a dark chrome; no row fills the focused item.
    for (auto const row: { ChromeStyle::MacOS, ChromeStyle::Fluent, ChromeStyle::ContourLinux })
    {
        CAPTURE(static_cast<int>(row));
        auto const provider =
            contour::window::UiStyleProvider(contour::window::chromeInputsFor(row, QGuiApplication::font()));
        CHECK(tokenOf(provider, "size", "focusRing").toReal() > 0.0);
        for (auto const window: { QColor(LightChrome), QColor(DarkChrome) })
            withWindowColor(window, [&] {
                INFO("chrome: " << window.name().toStdString());
                auto const ring = tokenOf(provider, "colors", "focusRing").value<QColor>();
                CHECK(ring == provider.statusMarkOn(static_cast<int>(StatusColorRole::Running), window));
                CHECK(contrastOf(ring, window) >= MinimumMarkContrast);
                CHECK(tokenOf(provider, "colors", "focusFill").value<QColor>().alpha() == 0);
            });
    }

    // The Terminal row draws no outset: the focused item is a run of selection-coloured cells that stands off
    // the bar at 3:1, with its text at 4.5:1 on it, over every bundled scheme.
    for (auto const name: vtbackend::defaultColorPaletteNames())
    {
        INFO("scheme: " << name);
        auto palette = vtbackend::ColorPalette {};
        REQUIRE(vtbackend::defaultColorPalettes(name, palette));
        auto inputs = contour::window::chromeInputsFor(ChromeStyle::Terminal, QGuiApplication::font());
        inputs.scheme = contour::config::chromeSchemeColorsOf(palette);
        auto const terminal = contour::window::UiStyleProvider(inputs);
        auto const role = [&terminal](char const* roleName) {
            return tokenOf(terminal, "colors", roleName).value<QColor>();
        };
        auto const bar =
            contour::platform::toQColor(inputs.scheme.bySlot[static_cast<size_t>(SchemeSlot::Bar)]);
        CHECK(tokenOf(terminal, "size", "focusRing").toReal() == 0.0);
        CHECK(role("focusRing").alpha() == 0);
        CHECK(contrastOf(role("focusFill"), bar) >= MinimumMarkContrast);
        CHECK(contrastOf(role("paletteSelectionText"), role("focusFill")) >= MinimumTextContrast);
    }
}

TEST_CASE("UiStyleProvider publishes the overlay tokens and places the link pill", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::window::chromeInputsFor;
    using contour::window::UiStyleProvider;
    auto const font = QGuiApplication::font();

    auto const mac = UiStyleProvider(chromeInputsFor(ChromeStyle::MacOS, font));
    CHECK(tokenOf(mac, "size", "linkPill").toReal() == 22.0);
    CHECK(tokenOf(mac, "size", "scrollbar").toReal() == 8.0);
    CHECK(tokenOf(mac, "space", "scrollbarInset").toReal() == 4.0);
    CHECK(tokenOf(mac, "radii", "linkPill").toReal() == 11.0);
    CHECK(tokenOf(mac, "radii", "scrollbar").toReal() == 4.0);
    CHECK(tokenOf(mac, "motion", "linger").toInt() == 600);
    CHECK(mac.property("scrollThumbGlyph").toString().isEmpty());
    CHECK(tokenOf(mac, "roles", "scrollbarThumb").toInt()
          == static_cast<int>(contour::config::ChromeColorRole::ScrollbarThumb));

    // The base case of LinkPillPlacement_test, through the map QML hands over (Task 10's clearance).
    auto clearance = QVariantMap {
        { QStringLiteral("marginLeft"), 0.0 },
        { QStringLiteral("marginTop"), 0.0 },
        { QStringLiteral("cellWidth"), 8.0 },
        { QStringLiteral("cellHeight"), 20.0 },
        { QStringLiteral("columns"), 100 },
        { QStringLiteral("trailingBlank"), QVariantList(20, QVariant(100)) },
        { QStringLiteral("avoidRows"), QVariantList {} },
    };
    auto const grid = static_cast<int>(contour::window::LinkPillHost::Grid);
    auto const closed = static_cast<int>(contour::window::FindBarPresence::Closed);
    auto const placed = mac.linkPillPlacement(grid, closed, 0, 800, 400, 300, 300, 22, clearance);
    CHECK(placed.value(QStringLiteral("anchor")).toString() == QStringLiteral("topRight"));
    CHECK(placed.value(QStringLiteral("x")).toReal() == 490.0);
    CHECK(placed.value(QStringLiteral("y")).toReal() == 8.0);
    CHECK(placed.value(QStringLiteral("width")).toReal() == 300.0);

    // In a header: cut to a slot that holds its minimum, flush with its trailing edge; to the grid from one
    // that does not.
    auto const header = static_cast<int>(contour::window::LinkPillHost::PaneHeader);
    auto const inHeader = mac.linkPillPlacement(header, closed, 200, 800, 400, 300, 120, 22, clearance);
    CHECK(inHeader.value(QStringLiteral("anchor")).toString() == QStringLiteral("headerTrailing"));
    CHECK(inHeader.value(QStringLiteral("x")).toReal() == 0.0);
    CHECK(inHeader.value(QStringLiteral("width")).toReal() == 200.0);
    CHECK(mac.linkPillPlacement(header, closed, 100, 800, 400, 300, 120, 22, clearance)
              .value(QStringLiteral("anchor"))
          == QStringLiteral("topRight"));

    // The insets are the row's s4 and s5, and a host or find bar out of range answers nothing.
    CHECK(mac.linkPillPlacement(-1, closed, 0, 800, 400, 300, 300, 22, clearance).isEmpty());
    CHECK(mac.linkPillPlacement(grid, 99, 0, 800, 400, 300, 300, 22, clearance).isEmpty());

    // The find bar's presence is read from its placement's anchor name: closed, or the places it holds.
    using contour::window::FindBarPresence;
    CHECK(mac.findBarPresence(QString {}) == static_cast<int>(FindBarPresence::Closed));
    CHECK(mac.findBarPresence(QStringLiteral("topRight")) == static_cast<int>(FindBarPresence::Top));
    CHECK(mac.findBarPresence(QStringLiteral("headerRow")) == static_cast<int>(FindBarPresence::Top));
    CHECK(mac.findBarPresence(QStringLiteral("bottomRight")) == static_cast<int>(FindBarPresence::Bottom));
    CHECK(mac.linkPillPlacement(
                 grid, mac.findBarPresence(QStringLiteral("nowhere")), 0, 800, 400, 300, 300, 22, clearance)
              .isEmpty());
    // A bar at the top sends the pill to the bottom right; a bar at the bottom leaves it the top.
    CHECK(mac.linkPillPlacement(
                 grid, mac.findBarPresence(QStringLiteral("topRight")), 0, 800, 400, 300, 300, 22, clearance)
              .value(QStringLiteral("anchor"))
          == QStringLiteral("bottomRight"));
    CHECK(
        mac.linkPillPlacement(
               grid, mac.findBarPresence(QStringLiteral("bottomRight")), 0, 800, 400, 300, 300, 22, clearance)
            .value(QStringLiteral("anchor"))
        == QStringLiteral("topRight"));

    // The prompt on the top row sends it to the bottom right.
    clearance.insert(QStringLiteral("avoidRows"), QVariantList { 0 });
    CHECK(mac.linkPillPlacement(grid, closed, 0, 800, 400, 300, 300, 22, clearance)
              .value(QStringLiteral("anchor"))
          == QStringLiteral("bottomRight"));

    auto const terminal = UiStyleProvider(chromeInputsFor(ChromeStyle::Terminal, font));
    CHECK(tokenOf(terminal, "size", "linkPill").toReal() == Catch::Approx(terminal.cellHeight()));
    CHECK(tokenOf(terminal, "size", "scrollbar").toReal() == Catch::Approx(terminal.widthQuantum()));
    CHECK(tokenOf(terminal, "motion", "linger").toInt() == 600);
    CHECK(terminal.property("scrollThumbGlyph").toString() == QStringLiteral("┃"));
    // The Terminal row's thumb is chosen against the pane it is drawn on: a light pane under the dark
    // default and a dark one alike get a thumb that stands off them at 3:1 -- and so does a pane whose
    // background is the very colour the default profile chose for its thumb, on which that one would vanish.
    auto* const colors = terminal.property("colors").value<QObject*>();
    REQUIRE(colors != nullptr);
    for (auto const ground: { QColor(0xFA, 0xFA, 0xF8),
                              QColor(0x1C, 0x1E, 0x24),
                              colors->property("scrollbarThumb").value<QColor>(),
                              colors->property("scrollbarThumbActive").value<QColor>() })
        for (auto const role: { contour::config::ChromeColorRole::ScrollbarThumb,
                                contour::config::ChromeColorRole::ScrollbarThumbActive })
        {
            CAPTURE(ground.name().toStdString(), static_cast<int>(role));
            auto const thumb = terminal.colorOn(static_cast<int>(role), ground);
            CHECK(vtbackend::contrastRatio(contour::platform::toRGBColor(thumb),
                                           contour::platform::toRGBColor(ground))
                  >= contour::config::MinimumMarkContrast);
        }
}

TEST_CASE("UiStyleProvider publishes the command blocks' tokens and the block column's form",
          "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::window::chromeInputsFor;
    using contour::window::UiStyleProvider;
    auto const font = QGuiApplication::font();

    auto const mac = UiStyleProvider(chromeInputsFor(ChromeStyle::MacOS, font));
    CHECK(tokenOf(mac, "size", "blockActions").toReal() == 22.0);
    CHECK(tokenOf(mac, "radii", "blockActions").toReal() == 6.0);
    CHECK(tokenOf(mac, "size", "scrollTick").toReal() == 3.0);
    CHECK(tokenOf(mac, "size", "scrollTickOutline").toReal() == 1.0);
    CHECK(tokenOf(mac, "space", "blockGutter").toReal() == 22.0);
    CHECK(tokenOf(mac, "layout", "isBlockRail").toBool());

    // The Terminal row's are cells: a one-cell button and tick, and no strip, its block column being glyphs.
    auto const terminal = UiStyleProvider(chromeInputsFor(ChromeStyle::Terminal, font));
    CHECK(tokenOf(terminal, "size", "blockActions").toReal() == Catch::Approx(terminal.widthQuantum()));
    CHECK(tokenOf(terminal, "size", "scrollTick").toReal() == Catch::Approx(terminal.cellHeight()));
    CHECK(tokenOf(terminal, "space", "blockGutter").toReal() == 0.0);
    CHECK_FALSE(tokenOf(terminal, "layout", "isBlockRail").toBool());
}

TEST_CASE(
    "UiStyleProvider: the drop ring and ghost edge read at 3:1, and their label at 4.5:1, on every row, "
    "appearance and bundled scheme",
    "[contour][uistyle]")
{
    // PaneCard.qml draws the ring around a card and the ghost's edge in the engaged scrollbar thumb's role,
    // resolved on the card's own fill (colorOn), and sets the ghost's label as a toast: a mark held to 3:1, a
    // text held to 4.5:1, over every scheme's background.
    using contour::config::ChromeColorRole;
    using contour::config::ChromeStyle;
    using contour::config::MinimumMarkContrast;
    using contour::config::MinimumTextContrast;
    using contour::window::UiStyleProvider;
    using enum ChromeColorRole;

    for (auto const name: vtbackend::defaultColorPaletteNames())
    {
        INFO("scheme: " << name);
        auto palette = vtbackend::ColorPalette {};
        REQUIRE(vtbackend::defaultColorPalettes(name, palette));
        auto const card = contour::platform::toQColor(palette.defaultBackground);
        for (auto const index: std::views::iota(size_t { 0 }, contour::config::detail::ChromeStyleCount))
        {
            auto const style = static_cast<ChromeStyle>(index);
            CAPTURE(index);
            auto inputs = contour::window::chromeInputsFor(style, QGuiApplication::font());
            inputs.scheme = contour::config::chromeSchemeColorsOf(palette);
            auto const provider = UiStyleProvider(inputs);
            auto const* colors =
                qobject_cast<contour::window::ChromeColorTokens const*>(groupOf(provider, "colors"));
            REQUIRE(colors != nullptr);
            for (auto const window: { QColor(LightChrome), QColor(DarkChrome) })
                withWindowColor(window, [&] {
                    INFO("chrome: " << window.name().toStdString());
                    auto const mark =
                        over(provider.colorOn(static_cast<int>(ScrollbarThumbActive), card), card);
                    CHECK(contrastOf(mark, card) >= MinimumMarkContrast);

                    auto const toast = over(colors->color(ToastFill), card);
                    CHECK(contrastOf(over(colors->color(ToastText), toast), toast) >= MinimumTextContrast);
                });
        }
    }
}

TEST_CASE("UiStyleProvider: the overlay's inks read on every row, appearance and bundled scheme",
          "[contour][uistyle]")
{
    // The link pill's hint on the toast, and the overlay scrollbar's thumb on the pane (resolved, as QML
    // does, by colorOn() on the pane's own background). The resting native thumb is a tint (passive, like the
    // plain match fill), exempt from a ratio; engaged it is a state mark, held to 3:1. Every one on the
    // Terminal row is.
    using contour::config::ChromeColorRole;
    using contour::config::ChromeStyle;
    using contour::config::MinimumMarkContrast;
    using contour::config::MinimumTextContrast;
    using contour::window::UiStyleProvider;
    using enum ChromeColorRole;

    for (auto const name: vtbackend::defaultColorPaletteNames())
    {
        INFO("scheme: " << name);
        auto palette = vtbackend::ColorPalette {};
        REQUIRE(vtbackend::defaultColorPalettes(name, palette));
        auto const pane = contour::platform::toQColor(palette.defaultBackground);
        for (auto const index: std::views::iota(size_t { 0 }, contour::config::detail::ChromeStyleCount))
        {
            auto const style = static_cast<ChromeStyle>(index);
            CAPTURE(index);
            auto inputs = contour::window::chromeInputsFor(style, QGuiApplication::font());
            inputs.scheme = contour::config::chromeSchemeColorsOf(palette);
            auto const provider = UiStyleProvider(inputs);
            auto const* colors =
                qobject_cast<contour::window::ChromeColorTokens const*>(groupOf(provider, "colors"));
            REQUIRE(colors != nullptr);
            for (auto const window: { QColor(LightChrome), QColor(DarkChrome) })
                withWindowColor(window, [&] {
                    INFO("chrome: " << window.name().toStdString());
                    auto const toast = over(colors->color(ToastFill), pane);
                    CHECK(contrastOf(over(colors->color(ToastTextSecondary), toast), toast)
                          >= MinimumTextContrast);

                    auto const thumbOf = [&](ChromeColorRole role) {
                        return over(provider.colorOn(static_cast<int>(role), pane), pane);
                    };
                    CHECK(contrastOf(thumbOf(ScrollbarThumbActive), pane) >= MinimumMarkContrast);
                    if (style == ChromeStyle::Terminal)
                        CHECK(contrastOf(thumbOf(ScrollbarThumb), pane) >= MinimumMarkContrast);
                });
        }
    }
}

TEST_CASE("UiStyleProvider: the sticky header's glyph reads in the pane header and the title band",
          "[contour][uistyle][stickyheader]")
{
    // The chrome inks the ✓/✗/▸ by its status role on the ground it sits on (statusMarkOn): a mark, so
    // 3:1, on every row, appearance and bundled scheme, in the pane header and on the band. Its command and
    // detail are the header's own text, which "the pane text reads at 4.5:1" covers; its jump link is the
    // accent's text ink (statusTextOn).
    using contour::config::ChromeColorRole;
    using contour::config::ChromeStyle;
    using contour::window::StickyHeaderGlyphRows;
    using contour::window::UiStyleProvider;
    auto const empty = QStringLiteral("empty");
    auto shaded = 0;
    for (auto const name: vtbackend::defaultColorPaletteNames())
    {
        INFO("scheme: " << name);
        auto palette = vtbackend::ColorPalette {};
        REQUIRE(vtbackend::defaultColorPalettes(name, palette));
        auto const background = contour::platform::toQColor(palette.defaultBackground);
        for (auto const index: std::views::iota(size_t { 0 }, contour::config::detail::ChromeStyleCount))
        {
            CAPTURE(index);
            auto inputs = bandInputs(static_cast<ChromeStyle>(index), palette.defaultBackground);
            inputs.scheme = contour::config::chromeSchemeColorsOf(palette);
            auto const provider = UiStyleProvider(inputs);
            for (auto const window: { QColor(LightChrome), QColor(DarkChrome) })
                withWindowColor(window, [&] {
                    INFO("chrome: " << window.name().toStdString());
                    auto const header =
                        over(paneColorOn(provider, ChromeColorRole::PaneHeaderFill, background), background);
                    auto const band = provider.bandFill(0, 0, empty);
                    // The jump link is words, in the accent: 4.5:1, on the header and on the band.
                    for (auto const& ground: { header, band })
                        CHECK(contrastOf(
                                  provider.statusTextOn(
                                      static_cast<int>(contour::config::StatusColorRole::Running), ground),
                                  ground)
                              >= contour::config::MinimumTextContrast);
                    for (auto const& row: StickyHeaderGlyphRows)
                    {
                        CAPTURE(static_cast<int>(row.outcome));
                        for (auto const& ground: { header, band })
                        {
                            auto const ink = provider.statusMarkOn(static_cast<int>(row.role), ground);
                            CHECK(contrastOf(ink, ground) >= contour::config::MinimumMarkContrast);
                            auto const& hues =
                                contour::config::StatusColors[static_cast<size_t>(row.role)].hues(
                                    contour::config::StatusInkUse::Mark);
                            auto const asIs = std::array { QColor::fromRgb(hues.light),
                                                           QColor::fromRgb(hues.dark),
                                                           provider.accentColor(),
                                                           provider.onColor(ground) };
                            shaded += std::ranges::find(asIs, ink) == asIs.end() ? 1 : 0;
                        }
                    }
                });
        }
    }
    // Not vacuous: some hues fall short somewhere, and are shaded until they read rather than given up for
    // black or white (config::legibleShadeOn()).
    CHECK(shaded > 0);
}

TEST_CASE("UiStyleProvider publishes the Settings window's tokens per row", "[contour][uistyle]")
{
    using contour::config::ChromeStyle;
    using contour::window::chromeInputsFor;
    using contour::window::UiStyleProvider;
    auto const font = QGuiApplication::font();

    auto const mac = UiStyleProvider(chromeInputsFor(ChromeStyle::MacOS, font));
    CHECK(tokenOf(mac, "settings", "row").toReal() == 44.0);
    CHECK(tokenOf(mac, "settings", "switchWidth").toReal() == 32.0);
    CHECK(tokenOf(mac, "settings", "labelType").toReal() == 13.0);
    CHECK(tokenOf(mac, "settings", "disabledOpacity").toReal() == Catch::Approx(0.35));
    CHECK(tokenOf(mac, "layout", "settings").toInt() == tokenOf(mac, "layout", "insetGrouped").toInt());
    CHECK(tokenOf(mac, "settingsTraits", "header").toInt()
          == tokenOf(mac, "settingsTraits", "toolbar").toInt());
    CHECK(tokenOf(mac, "settingsTraits", "stepper").toInt()
          == tokenOf(mac, "settingsTraits", "stacked").toInt());
    // The native rows draw shapes: no glyph for any control.
    for (auto const* glyph: { "switchOnGlyph",
                              "switchOffGlyph",
                              "segmentOnGlyph",
                              "segmentOffGlyph",
                              "sliderFillGlyph",
                              "sliderKnobGlyph",
                              "sliderTrackGlyph",
                              "stepperGlyph",
                              "colorWellGlyph" })
    {
        CAPTURE(glyph);
        CHECK(mac.property(glyph).toString().isEmpty());
    }

    auto const fluent = UiStyleProvider(chromeInputsFor(ChromeStyle::Fluent, font));
    CHECK(tokenOf(fluent, "layout", "settings").toInt() == tokenOf(fluent, "layout", "cards").toInt());
    CHECK(tokenOf(fluent, "settingsTraits", "rows").toInt()
          == tokenOf(fluent, "settingsTraits", "separateCards").toInt());
    CHECK(tokenOf(fluent, "settingsTraits", "stepper").toInt()
          == tokenOf(fluent, "settingsTraits", "inlineArrows").toInt());
    CHECK(tokenOf(fluent, "settings", "slider").toReal() == 180.0);

    auto const linux = UiStyleProvider(chromeInputsFor(ChromeStyle::ContourLinux, font));
    CHECK(tokenOf(linux, "layout", "settings").toInt() == tokenOf(linux, "layout", "boxedList").toInt());
    CHECK(tokenOf(linux, "settingsTraits", "header").toInt()
          == tokenOf(linux, "settingsTraits", "splitHeaderBar").toInt());
    CHECK(tokenOf(linux, "settingsTraits", "stepper").toInt()
          == tokenOf(linux, "settingsTraits", "sideBySide").toInt());

    // The Terminal row counts cells: a row is one cell high, a switch three cells wide and one high.
    auto const terminal = UiStyleProvider(chromeInputsFor(ChromeStyle::Terminal, font));
    CHECK(tokenOf(terminal, "settings", "row").toReal() == Catch::Approx(terminal.cellHeight()));
    CHECK(tokenOf(terminal, "settings", "rowWithHelp").toReal() == Catch::Approx(2 * terminal.cellHeight()));
    CHECK(tokenOf(terminal, "settings", "switchWidth").toReal()
          == Catch::Approx(3 * terminal.widthQuantum()));
    CHECK(tokenOf(terminal, "settings", "sidebarWidth").toReal()
          == Catch::Approx(24 * terminal.widthQuantum()));
    CHECK(tokenOf(terminal, "layout", "settings").toInt() == tokenOf(terminal, "layout", "cells").toInt());
    CHECK(terminal.property("switchOnGlyph").toString() == QStringLiteral("[x]"));
    CHECK(terminal.property("switchOffGlyph").toString() == QStringLiteral("[ ]"));
    CHECK(terminal.property("segmentOnGlyph").toString() == QStringLiteral("(•)"));
    CHECK(terminal.property("segmentOffGlyph").toString() == QStringLiteral("( )"));
    CHECK(terminal.property("sliderFillGlyph").toString() == QStringLiteral("━"));
    CHECK(terminal.property("sliderKnobGlyph").toString() == QStringLiteral("●"));
    CHECK(terminal.property("sliderTrackGlyph").toString() == QStringLiteral("─"));
    CHECK(terminal.property("stepperGlyph").toString() == QStringLiteral("▴▾"));
    CHECK(terminal.property("colorWellGlyph").toString() == QStringLiteral("██"));

    // Every Settings colour role is published by name on `chromeStyle.colors`, and reads a colour.
    auto* const colors = terminal.property("colors").value<QObject*>();
    REQUIRE(colors != nullptr);
    for (auto const* role: { "settingsSidebarFill",
                             "settingsPageFill",
                             "settingsGroupFill",
                             "settingsSeparator",
                             "settingsLabel",
                             "settingsHelp",
                             "settingsSelectionFill",
                             "settingsSelectionText",
                             "settingsModified",
                             "settingsIconTile",
                             "settingsIconGlyph",
                             "switchOnFill",
                             "switchOffFill",
                             "switchKnob",
                             "controlFill",
                             "controlText",
                             "previewFrame" })
    {
        CAPTURE(role);
        CHECK(colors->property(role).isValid());
    }
}

namespace
{
/// @return @p top laid over the opaque @p ground, by @p top's alpha, as the sRGB colour a viewer sees.
[[nodiscard]] vtbackend::RGBColor compositeOver(QColor top, vtbackend::RGBColor ground)
{
    auto const alpha = static_cast<double>(top.alphaF());
    auto const mix = [alpha](int over, uint8_t under) {
        return static_cast<uint8_t>(std::lround((alpha * over) + ((1.0 - alpha) * under)));
    };
    return vtbackend::RGBColor { mix(top.red(), ground.red),
                                 mix(top.green(), ground.green),
                                 mix(top.blue(), ground.blue) };
}
} // namespace

TEST_CASE("sidebar selection ink reaches 4.5:1 on its fill on every row (resolved colours)",
          "[contour][uistyle][sidebar]")
{
    using contour::config::ChromeColorRole;
    using contour::config::ChromeStyle;
    auto const font = QGuiApplication::font();
    for (auto const style:
         { ChromeStyle::MacOS, ChromeStyle::Fluent, ChromeStyle::ContourLinux, ChromeStyle::Terminal })
    {
        auto const provider = contour::window::UiStyleProvider(contour::window::chromeInputsFor(style, font));
        auto const* colors =
            qobject_cast<contour::window::ChromeColorTokens const*>(groupOf(provider, "colors"));
        REQUIRE(colors != nullptr);
        auto const& row = contour::config::ChromeTokenRows[static_cast<size_t>(style)];
        for (auto const& [fillRole, inkRole]:
             { std::pair { ChromeColorRole::SidebarSelectionFill, ChromeColorRole::SidebarSelectionInk },
               std::pair { ChromeColorRole::SidebarSelectionFillInactive,
                           ChromeColorRole::SidebarSelectionInkInactive } })
            for (auto const scheme: { Qt::ColorScheme::Light, Qt::ColorScheme::Dark })
            {
                auto const& fillSource = row.colors[static_cast<size_t>(fillRole)];
                auto const& inkSource = row.colors[static_cast<size_t>(inkRole)];
                CAPTURE(static_cast<int>(style), static_cast<int>(scheme), static_cast<int>(fillRole));
                // What the fill sits on: the sidebar's own fill, itself over the window.
                auto const window = scheme == Qt::ColorScheme::Light
                                        ? vtbackend::RGBColor { 0xEC, 0xEC, 0xEC }
                                        : vtbackend::RGBColor { 0x1E, 0x1E, 0x1E };
                auto const ground = compositeOver(
                    colors->resolve(row.colors[static_cast<size_t>(ChromeColorRole::SidebarFill)], scheme),
                    window);
                auto const fill = compositeOver(colors->resolve(fillSource, scheme), ground);
                auto const ink = compositeOver(colors->resolve(inkSource, scheme), fill);
                CHECK(vtbackend::contrastRatio(ink, fill) >= vtbackend::MinimumTextContrast);
            }
    }
}

TEST_CASE("UiStyleProvider resolves a tooltip's tone colours and edge", "[contour][uistyle][tooltip]")
{
    using contour::config::ChromeColorRole;
    using contour::config::ChromeStyle;
    auto const font = QGuiApplication::font();
    auto const provider =
        contour::window::UiStyleProvider(contour::window::chromeInputsFor(ChromeStyle::MacOS, font));
    auto const* colors = qobject_cast<contour::window::ChromeColorTokens const*>(groupOf(provider, "colors"));
    REQUIRE(colors != nullptr);
    auto const& fill = contour::config::ChromeTokenRows[static_cast<size_t>(ChromeStyle::MacOS)]
                           .colors[static_cast<size_t>(ChromeColorRole::TooltipFill)];
    CHECK(colors->resolve(fill, Qt::ColorScheme::Light).name() == QStringLiteral("#f6f6f6"));
    CHECK(colors->resolve(fill, Qt::ColorScheme::Dark).name() == QStringLiteral("#2c2c2e"));

    // macOS draws its edge one device pixel wide, Windows and Linux one pixel; the Terminal row's edge is
    // the palette's mid colour, so it has one too.
    CHECK(provider.tooltipEdgeWidth(2.0) == Catch::Approx(0.5));
    for (auto const style: { ChromeStyle::Fluent, ChromeStyle::ContourLinux, ChromeStyle::Terminal })
    {
        auto const other = contour::window::UiStyleProvider(contour::window::chromeInputsFor(style, font));
        CAPTURE(static_cast<int>(style));
        CHECK(other.tooltipEdgeWidth(2.0) == Catch::Approx(1.0));
    }
}

TEST_CASE("UiStyleProvider draws a workspace's disclosure as its row's chevron or cell glyph",
          "[contour][uistyle][sidebar]")
{
    using contour::config::ChromeStyle;
    auto const chevron =
        QString::fromUtf8(contour::config::SidebarChevronIcon.data(),
                          static_cast<qsizetype>(contour::config::SidebarChevronIcon.size()));
    auto const font = QGuiApplication::font();
    // The native rows turn a chevron icon; the Terminal row keeps its cells' glyphs (an empty icon).
    for (auto const& [style, icon]: { std::pair { ChromeStyle::MacOS, chevron },
                                      std::pair { ChromeStyle::Fluent, chevron },
                                      std::pair { ChromeStyle::ContourLinux, chevron },
                                      std::pair { ChromeStyle::Terminal, QString {} } })
    {
        CAPTURE(static_cast<int>(style));
        auto const provider = contour::window::UiStyleProvider(contour::window::chromeInputsFor(style, font));
        auto const* sidebar = groupOf(provider, "sidebar");
        REQUIRE(sidebar != nullptr);
        CHECK(sidebar->property("disclosureIcon").toString() == icon);
    }
}

TEST_CASE(
    "UiStyleProvider sizes a two-line sidebar row by the spacing QML hands it, Comfortable for no spacing",
    "[contour][uistyle][sidebar]")
{
    using contour::config::ChromeStyle;
    using contour::config::SidebarRowSpacing;
    auto const font = QGuiApplication::font();
    for (auto const style:
         { ChromeStyle::MacOS, ChromeStyle::Fluent, ChromeStyle::ContourLinux, ChromeStyle::Terminal })
    {
        CAPTURE(static_cast<int>(style));
        auto const provider = contour::window::UiStyleProvider(contour::window::chromeInputsFor(style, font));
        auto const* sidebar =
            qobject_cast<contour::window::ChromeSidebarTokens const*>(groupOf(provider, "sidebar"));
        REQUIRE(sidebar != nullptr);
        auto const comfortable = static_cast<int>(SidebarRowSpacing::Comfortable);
        auto const compact = static_cast<int>(SidebarRowSpacing::Compact);
        // Each spacing reads its own row; Comfortable is never the shorter.
        CHECK(sidebar->twoLineRowHeight(comfortable) >= sidebar->twoLineRowHeight(compact));
        // A missing controller's 0 is Comfortable already; a value no enumerator has falls back to it.
        for (auto const stray: { -1, static_cast<int>(contour::config::SidebarRowSpacingCount), 99 })
        {
            CAPTURE(stray);
            CHECK(sidebar->twoLineRowHeight(stray) == sidebar->twoLineRowHeight(comfortable));
            CHECK(sidebar->lineGap(stray) == sidebar->lineGap(comfortable));
        }
    }
}

TEST_CASE("UiStyleProvider snaps and bounds a dragged sidebar width, and says where its title row is",
          "[contour][uistyle][sidebar]")
{
    using contour::config::ChromeStyle;
    auto const font = QGuiApplication::font();
    for (auto const style:
         { ChromeStyle::MacOS, ChromeStyle::Fluent, ChromeStyle::ContourLinux, ChromeStyle::Terminal })
    {
        CAPTURE(static_cast<int>(style));
        auto inputs = contour::window::chromeInputsFor(style, font);
        inputs.fixedFont = QFont { QStringLiteral("Contour Test Mono") };
        auto const provider = contour::window::UiStyleProvider(inputs);
        auto const* sidebar = groupOf(provider, "sidebar");
        REQUIRE(sidebar != nullptr);
        auto const minWidth = sidebar->property("minWidth").toReal();
        auto const maxWidth = sidebar->property("maxWidth").toReal();
        CHECK(provider.snappedSidebarWidth(0) == minWidth);
        CHECK(provider.snappedSidebarWidth(maxWidth * 4) == maxWidth);
        auto const metrics = provider.sidebarMetrics();
        auto const middle = provider.snappedSidebarWidth(((minWidth + maxWidth) / 2) + 0.3);
        CHECK(std::abs(std::remainder(middle, metrics.scale.unitPixels)) < 0.01);

        // Every look keeps its heading in the sidebar, below the shared titlebar controls.
        CHECK_FALSE(provider.sidebarTitleInHeaderBar(true));
        CHECK_FALSE(provider.sidebarTitleInHeaderBar(false));
        auto const* type = groupOf(provider, "type");
        REQUIRE(type != nullptr);
        // Code is set in the fixed face the inputs name, or in the chrome's own where the chrome is cells.
        auto const expected =
            style == ChromeStyle::Terminal ? font.family() : QStringLiteral("Contour Test Mono");
        CHECK(type->property("monospace").value<QFont>().family() == expected);
    }
}
