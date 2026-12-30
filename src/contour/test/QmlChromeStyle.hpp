// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <contour/config/AccessibilityPreferences.hpp>
#include <contour/config/ChromeTokenGroups.hpp>
#include <contour/config/DesktopButtonLayout.hpp>
#include <contour/config/GpuSelector.hpp>
#include <contour/config/TabBarMode.hpp>
#include <contour/config/UiStyle.hpp>
#include <contour/config/WindowControlStyle.hpp>
#include <contour/platform/GuiTheme.hpp>
#include <contour/platform/PlatformAppearance.hpp>
#include <contour/window/PopupShadowImageProvider.hpp>
#include <contour/window/TabBarHitValue.hpp>
#include <contour/window/UiStyleProvider.hpp>
#include <contour/window/WindowControlStyleProvider.hpp>

#include <vtbackend/core/ColorPalette.hpp>

#include <QtGui/QFont>
#include <QtGui/QFontDatabase>
#include <QtGui/QGuiApplication>
#include <QtGui/QPalette>
#include <QtGui/QStyleHints>
#include <QtQml/QQmlContext>
#include <QtQml/QQmlEngine>

#include <catch2/catch_test_macros.hpp>

#include <functional>
#include <optional>
#include <string_view>

namespace contour::test
{

/// Everything the chrome's two context properties are built from, so a test can name a row
/// (including ones that no HostPlatform::Other resolution reaches, such as MacOS and Fluent).
struct ChromeSetup
{
    config::ChromeStyle row;                   ///< The resolved chrome token row.
    QFont font;                                ///< The application font the tokens derive text sizes from.
    config::WindowControlStyle windowControls; ///< Which window controls the QML sees.
    /// The desktop's button layout, which places the Linux style's controls; none takes the fallback.
    std::optional<config::WindowButtonLayout> buttonLayout {};
    config::AccessibilityPreferences accessibility {}; ///< The OS accessibility choices the tokens apply.
    platform::PlatformAppearance appearance {};        ///< What the OS publishes about its own look.
    /// The terminal scheme the Terminal row paints with: the default palette's unless a test names one.
    config::ChromeSchemeColors scheme { config::chromeSchemeColorsOf(vtbackend::ColorPalette {}) };
    config::ChromeDensity density {}; ///< The chrome density the tokens resolve with.
    /// Whether the OS turns secure keyboard entry on: the words beside the lock. None unless a test names it.
    platform::SecureInputSupport secureInput = platform::SecureInputSupport::None;
    /// The fixed-width face code is set in off the cell grid: the system's, as the app passes, unless a test
    /// names one.
    QFont fixedFont { QFontDatabase::systemFont(QFontDatabase::FixedFont) };
    config::TabStyleConfig
        tabStyle {}; ///< The `tab_style:` the tokens resolve with; the row's own by default.
    /// Where the line between two joined tabs goes: the classic rule unless a test names the native2026 one.
    config::TabSeparators tabSeparators = config::TabSeparators::Classic;
    /// What draws the windows: a GPU unless a test names the software renderer.
    config::RenderingDevice rendering = config::RenderingDevice::Hardware;
    /// Whether a font family is installed, for the window controls' icon font: none by default, so a test's
    /// glyphs never depend on the fonts of the machine it runs on.
    std::function<bool(std::string_view)> isFontInstalled = [](std::string_view) {
        return false;
    };
};

/// Installs the chrome's design tokens on @p engine, as ContourGuiApp does for the real one.
///
/// Every chrome component reads its metrics, fonts and glyphs from the `chromeStyle` context
/// property and its window-control placement from `windowControls`, so an engine without both loads
/// nothing. Being context properties they are per-engine -- which is what lets one test binary drive
/// every combination of the two (see UiStyleProvider.hpp for why context properties rather than QML
/// singletons).
///
/// Both are installed together, by one call, because a chrome component needs both to load: making
/// the second a separate call every test had to remember would mean the ones that forgot fail with
/// a QML reference error rather than with whatever they were actually asserting.
///
/// @param engine             The engine to install into. Also becomes both providers' parent, so the
///                           tokens live exactly as long as the engine that reads them.
/// @param setup              The row, font and window controls to install.
/// @return The chrome provider installed, which the engine owns.
inline contour::window::UiStyleProvider* installChromeStyle(QQmlEngine& engine, ChromeSetup const& setup)
{
    auto* provider = new contour::window::UiStyleProvider(
        contour::window::ChromeInputs { .row = setup.row,
                                        .font = setup.font,
                                        .fixedFont = setup.fixedFont,
                                        .accessibility = setup.accessibility,
                                        .appearance = setup.appearance,
                                        .scheme = setup.scheme,
                                        .density = setup.density,
                                        .secureInput = setup.secureInput,
                                        .tabStyle = setup.tabStyle,
                                        .tabSeparators = setup.tabSeparators,
                                        .rendering = setup.rendering },
        &engine);
    engine.rootContext()->setContextProperty(QStringLiteral("chromeStyle"), provider);
    // The tab strip names TabBarSpot, which ContourGuiApp registers with the engine's types.
    contour::window::registerTabBarQmlTypes();

    auto* controls = new contour::window::WindowControlStyleProvider(
        setup.windowControls,
        config::windowButtonPlacement(setup.windowControls, setup.buttonLayout),
        setup.row,
        setup.appearance.contrastTheme,
        setup.isFontInstalled,
        &engine);
    engine.rootContext()->setContextProperty(QStringLiteral("windowControls"), controls);

    // The popups' drop shadow is served as an image, exactly as ContourGuiApp serves it: without
    // this every popup logs "Invalid image provider", which the run-wide gate turns into a failure.
    engine.addImageProvider(QStringLiteral("popupshadow"), new contour::window::PopupShadowImageProvider());
    return provider;
}

/// Builds the chrome setup that a test sees when it names no row: @p style resolved against
/// HostPlatform::Other, the application font, and @p windowControlStyle.
/// @param style              The chrome style to resolve.
/// @param windowControlStyle Which window controls the QML under test should see.
/// @return The resolved setup.
[[nodiscard]] inline ChromeSetup defaultChromeSetup(
    config::UiStyle style = config::UiStyle::Native,
    config::WindowControlStyle windowControlStyle = config::WindowControlStyle::Windows)
{
    return ChromeSetup { .row = config::resolveChromeStyle(style, config::HostPlatform::Other),
                         .font = QGuiApplication::font(),
                         .windowControls = windowControlStyle };
}

/// Installs the chrome's design tokens resolved from @p style against HostPlatform::Other, so a
/// test that names no row sees today's tokens. See the ChromeSetup overload for the details.
/// @param engine             The engine to install into.
/// @param style              The chrome style the QML under test should see.
/// @param windowControlStyle Which window controls the QML under test should see. Defaults to
///                           @c Windows rather than @c Auto ON PURPOSE: Auto resolves against the host.
inline void installChromeStyle(
    QQmlEngine& engine,
    config::UiStyle style = config::UiStyle::Native,
    config::WindowControlStyle windowControlStyle = config::WindowControlStyle::Windows)
{
    installChromeStyle(engine, defaultChromeSetup(style, windowControlStyle));
}

/// Reads a `chromeStyle.sidebar` token that depends on `sidebar.row_spacing`, which QML calls with the
/// window's spacing rather than reading as a property.
/// @param context The context the chrome style is visible in.
/// @param name    `twoLineRowHeight` or `lineGap`.
/// @param spacing The spacing to read it at.
/// @return The token at @p spacing.
[[nodiscard]] inline qreal sidebarSpacedToken(QQmlContext const& context,
                                              char const* name,
                                              config::SidebarRowSpacing spacing)
{
    auto const* style = context.contextProperty(QStringLiteral("chromeStyle")).value<QObject*>();
    REQUIRE(style != nullptr);
    auto* sidebar = style->property("sidebar").value<QObject*>();
    REQUIRE(sidebar != nullptr);
    auto value = qreal { 0 };
    REQUIRE(QMetaObject::invokeMethod(
        sidebar, name, Q_RETURN_ARG(qreal, value), Q_ARG(int, static_cast<int>(spacing))));
    return value;
}

/// Reads a `chromeStyle.type` font.
/// @param context The context the chrome style is visible in.
/// @param name    The token's name, such as `monospace` or `monospaceFootnote`.
/// @return The font the token publishes.
[[nodiscard]] inline QFont chromeTypeFont(QQmlContext const& context, char const* name)
{
    auto const* style = context.contextProperty(QStringLiteral("chromeStyle")).value<QObject*>();
    REQUIRE(style != nullptr);
    auto const* type = style->property("type").value<QObject*>();
    REQUIRE(type != nullptr);
    return type->property(name).value<QFont>();
}

/// Forces the application's palette and color scheme to one appearance for the lifetime of the scope.
///
/// The suite never pins a scheme (see test_main.cpp), so the destructor gives back the palette it found
/// and unpins the scheme.
class ScopedChromeAppearance
{
  public:
    /// @param appearance The appearance to force: buildThemePalette's palette, and on Qt 6.8 or later
    ///                   the matching QStyleHints color scheme.
    explicit ScopedChromeAppearance(vtbackend::ColorPreference appearance):
        _saved { QGuiApplication::palette() }
    {
        auto const scheme =
            appearance == vtbackend::ColorPreference::Light ? Qt::ColorScheme::Light : Qt::ColorScheme::Dark;
        QGuiApplication::setPalette(platform::buildThemePalette(scheme));
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
        QGuiApplication::styleHints()->setColorScheme(scheme);
#endif
    }

    ~ScopedChromeAppearance()
    {
        QGuiApplication::setPalette(_saved);
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
        QGuiApplication::styleHints()->unsetColorScheme();
#endif
    }

    ScopedChromeAppearance(ScopedChromeAppearance const&) = delete;
    ScopedChromeAppearance& operator=(ScopedChromeAppearance const&) = delete;
    ScopedChromeAppearance(ScopedChromeAppearance&&) = delete;
    ScopedChromeAppearance& operator=(ScopedChromeAppearance&&) = delete;

  private:
    QPalette _saved;
};

} // namespace contour::test
