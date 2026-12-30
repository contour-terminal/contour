set(AppId "org.contourterminal.Contour")

if(${CMAKE_SYSTEM_NAME} MATCHES "FreeBSD")
    set(FREEBSD TRUE)
elseif(${CMAKE_SYSTEM_NAME} MATCHES "OpenBSD")
    set(OPENBSD TRUE)
elseif(${CMAKE_SYSTEM_NAME} MATCHES "Linux")
    set(LINUX TRUE)
endif()

option(CONTOUR_PERF_STATS "Enables debug printing some performance stats." OFF)
option(CONTOUR_WAYLAND "Enables Wayland specific code paths." ON)

# CONTOUR_MACOS_APP_BUNDLE, whether this build produces a macOS application bundle, is decided in
# ../CMakeLists.txt: contour-extension-host is placed into the bundle too.

option(CONTOUR_MACOS_DEPLOY "Run macdeployqt + prune/verify/sign on the macOS app bundle" ON)

# {{{ Setup QT_COMPONENTS
# QT_COMPONENTS is the list of Qt libraries Contour requires for building.
# NB: Widgets is required for SystemTrayIcon's fallback implementation
# NB: GuiPrivate provides rhi/qrhi.h (RHI resource model) used by the display lib and the screenshot
#     readback test. It must be requested here explicitly: relying on a sibling subdirectory's
#     find_package to have populated the Qt6::GuiPrivate target is order-dependent and fails on some
#     Qt packagings (e.g. Homebrew Qt on macOS), where contour_gui_test then cannot link it.
# NB: without the GUI frontend, Qt is not looked for at all. What is left of the binary is
#     `contour daemon` and the CLI verbs, and none of them touches Qt: the message handler in
#     main.cpp is compiled out, the shell-integration scripts are embedded as C++ data rather than
#     as a Qt resource, and Config.cpp reads the environment through crispy::environment. Requiring
#     Qt for that build would put a Qt that renders in the way of the very configuration whose point
#     is not to render -- and on a platform where Qt6 does not exist, in the way of building at all.
if(CONTOUR_FRONTEND_GUI)
    # Qt warns, once per private module and on every configure, that a project using private headers
    # is tied to the exact Qt build it compiled against. That is true and it is deliberate: rhi/qrhi.h
    # comes from GuiPrivate (see the NB above), and QWaylandWindow from WaylandClientPrivate, to reach
    # the wl_surface that blur-behind and the window shadow attach to. Neither has a public
    # equivalent. So the statement is recorded here, where it is read once, rather than reprinted as
    # ~20 lines of configure output that teach the reader to skim warnings.
    #
    # The consequence is real and belongs to packaging, not to the build: a Contour binary must be
    # run against the Qt minor release it was built against. That is why CONTOUR_QT_VALIDATED_VERSION
    # below exists and why the bundles ship their own Qt.
    set(QT_NO_PRIVATE_MODULE_WARNING ON)

    # Gating GuiPrivate needs Qt6_VERSION, which nothing but find_package(Qt6) sets -- hence this
    # lookup, one line ahead of the gate that reads it.
    find_package(Qt6 COMPONENTS Core REQUIRED)
    set(QT_COMPONENTS Core Gui Qml Quick QuickControls2 Network Multimedia Widgets DBus)
    if(Qt6_VERSION VERSION_GREATER_EQUAL 6.10)
        list(APPEND QT_COMPONENTS GuiPrivate)
    endif()

    message(STATUS "Qt components: ${QT_COMPONENTS}")
    find_package(Qt6 COMPONENTS ${QT_COMPONENTS} REQUIRED)

    # One owner of the macOS title bar's safe area: Qt::ExpandedClientAreaHint, which needs Qt 6.9 and has
    # no fallback (Step 1d, ruling D1). Checked here, inside the GUI gate, because a headless build finds
    # no Qt and its empty Qt6_VERSION would compare as older.
    if(APPLE AND Qt6_VERSION VERSION_LESS 6.9)
        message(FATAL_ERROR "macOS builds need Qt 6.9 or later (Qt::ExpandedClientAreaHint, QWindow::safeAreaMargins).")
    endif()
endif()
# }}}

# {{{ Optional features excluded from this build
# The Qt version CI builds and validates against. Building against an older Qt is supported (on macOS
# only down to Qt 6.9, which the GUI gate above enforces), but a feature needing a newer Qt — or an
# optional Qt module that is not installed — is then silently left out of the binary. Silently is the
# problem: a packager discovers it from a bug report rather than from their build log.
#
# So a gate does not print its own warning. It records itself here, and the single report at the
# bottom of this file names every excluded feature at once. Adding a gated feature is adding one
# contour_note_excluded_feature() call next to the gate; the reporting needs no edit.
#
# NB: that report is printed for GUI builds only, because every gate so far belongs to the frontend.
# The first gate that can fire in a headless build has to widen it -- see the guard around it.
set(CONTOUR_QT_VALIDATED_VERSION "6.11")

# Records that FEATURE is not built, and why.
#
# @param FEATURE Human-readable feature name, as it should read in the warning.
# @param REASON  Why it is excluded, e.g. "requires Qt 6.11" or "Qt6::TextToSpeech not found".
function(contour_note_excluded_feature FEATURE REASON)
    set_property(GLOBAL APPEND PROPERTY CONTOUR_EXCLUDED_FEATURES "${FEATURE} (${REASON})")
endfunction()
# }}}

# {{{ Optional: Qt's TextToSpeech, for reading a selection aloud
# Optional rather than required, per AGENT.md's no-new-dependencies rule: a feature one action wide
# must not make every packager carry another Qt module. When it is missing the feature compiles out and
# the menu row disappears -- and the report at the bottom of this file names it, so that is visible in
# the build log rather than discovered from a bug report.
#
# Guarded, because the action lives in a context menu: a headless build has nowhere to offer it from,
# so probing for the module there would ask a build that renders nothing for a Qt that speaks, and
# then report a GUI feature as excluded from a binary that never had it.
if(CONTOUR_FRONTEND_GUI)
    find_package(Qt6 COMPONENTS TextToSpeech QUIET)
    if(Qt6TextToSpeech_FOUND)
        set(CONTOUR_WITH_TTS ON)
    else()
        contour_note_excluded_feature("Read selection aloud" "Qt6::TextToSpeech not found")
    endif()
endif()
# }}}

# {{{ GPU selection for Vulkan/Direct3D (renderer.gpu): QRhi::enumerateAdapters + fromRhiAdapter
# QQuickGraphicsDevice::fromRhiAdapter "was introduced in Qt 6.10". OpenGL selection (DRI_PRIME) does
# not need it and is built regardless. Linux and Windows only: macOS renders through Metal, which has
# no GPU choice to make here.
if(CONTOUR_FRONTEND_GUI)
    if(NOT (WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux"))
        contour_note_excluded_feature("GPU selection for Vulkan and Direct3D" "Linux and Windows only")
    elseif(Qt6_VERSION VERSION_GREATER_EQUAL 6.10)
        set(CONTOUR_WITH_GPU_SELECTION ON)
        # ContourGuiApp.hpp adds a member under this definition, and every target in src/contour that
        # includes it (contour_core, the display library, the tests) must see the same class. Defined here,
        # where it is decided, for this directory and the ones added after it.
        add_compile_definitions(CONTOUR_WITH_GPU_SELECTION)
    else()
        contour_note_excluded_feature("GPU selection for Vulkan and Direct3D" "requires Qt 6.10")
    endif()
endif()
# }}}

# {{{ Optional: Qt's WaylandClient, for blur-behind and the window shadow
# Looked up here rather than in platform/, which is the only directory that consumes it, because
# imported targets are directory scoped: a find_package() down there leaves Qt6::WaylandClient
# undeclared in *this* scope, where the deferred qt6_finalize_target(contour) walks
# contour_platform's dependencies -- and Qt then warns, four times, that the linking might be
# incomplete. Found here, the targets are visible to platform/ (a child scope) as well.
#
# QUIET and degrading rather than REQUIRED, for the same reason as TextToSpeech above: two
# decorations must not make every Linux packager carry Qt's Wayland module. Shadowing the
# CONTOUR_WAYLAND cache option with a normal variable is how that reaches the consumer -- the guard
# in platform/CMakeLists.txt reads the shadow, because a child scope sees it in place of the cache
# entry, and the C++ side is already guarded on the matching compile definition.
if(CONTOUR_FRONTEND_GUI AND LINUX AND CONTOUR_WAYLAND)
    find_package(Qt6 COMPONENTS WaylandClient WaylandClientPrivate QUIET)
    if(NOT Qt6WaylandClient_FOUND)
        set(CONTOUR_WAYLAND OFF)
        contour_note_excluded_feature("Wayland blur & shadow" "Qt6::WaylandClient not found")
    endif()
endif()
# }}}

# The imported-target name differs between a vendored yaml-cpp and a system one, so
# resolve it once here -- before add_subdirectory(config), which puts it in contour_config's
# PUBLIC interface (Config.hpp exposes yaml-cpp's headers).
if (TARGET yaml-cpp::yaml-cpp)
    set(YAML_CPP_LIBRARIES yaml-cpp::yaml-cpp)
else()
    set(YAML_CPP_LIBRARIES yaml-cpp)
endif()

# {{{ The frontend-independent layers
# Three Qt-free libraries, lowest first: the configuration model, the command vocabulary built on
# it, and the headless CLI application. Each is a target of its own rather than a pile of sources
# in contour_core, which is what makes the layering checkable instead of merely documented --
# contour_config cannot reach a QObject, because it does not link Qt.
#
# Added before display/ and before contour_core, both of which consume them.
add_subdirectory(config)
add_subdirectory(command)
add_subdirectory(cli)
add_subdirectory(askpass)

# Declared once, on the lowest layer, and inherited by every consumer through contour_config's
# PUBLIC usage requirements -- contour_command, contour_cli, contour_core, and through those the
# executable and both test binaries.
target_compile_definitions(contour_config PUBLIC
    CONTOUR_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
    CONTOUR_VERSION_MINOR=${PROJECT_VERSION_MINOR}
    CONTOUR_VERSION_PATCH=${PROJECT_VERSION_PATCH}
    CONTOUR_APP_ID="${AppId}"
)
# CONTOUR_VERSION_STRING embeds the branch name and HEAD sha, and CONTOUR_PROJECT_SOURCE_DIR is an
# absolute path that differs per worktree. Both are per-checkout values, and the compile cache keys
# on the command line: as target-wide definitions they would sit on nearly every compile and keep any
# object from being reused across worktrees, branches or commits. They are therefore attached only to
# the few sources that read them.
set(_per_checkout_definitions
    CONTOUR_VERSION_STRING="${CONTOUR_VERSION_STRING}"
    CONTOUR_PROJECT_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
)
foreach(_reader IN ITEMS
        config/Config.cpp
        cli/ContourApp.cpp)
    cmake_path(GET _reader PARENT_PATH _reader_dir)
    set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/${_reader}"
        DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/${_reader_dir}"
        APPEND PROPERTY COMPILE_DEFINITIONS ${_per_checkout_definitions})
endforeach()
set_property(SOURCE
        "${CMAKE_CURRENT_SOURCE_DIR}/ContourGuiApp.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/cli/ShellIntegration_test.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/config/Config_test.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/display/PanelCornersRendering_test.cpp"
    APPEND PROPERTY COMPILE_DEFINITIONS ${_per_checkout_definitions})
if(CONTOUR_FRONTEND_GUI)
    target_compile_definitions(contour_config PUBLIC CONTOUR_FRONTEND_GUI)
endif()
# }}}

# input/ and platform/ are GUI-only: one translates Qt events, the other adapts to Qt and the OS.
# Both sit below display/ and session/, which is why they are added before them.
if(CONTOUR_FRONTEND_GUI)
    if(APPLE)
        enable_language(OBJCXX)
    endif()
    add_subdirectory(input)
    add_subdirectory(platform)
    add_subdirectory(display)
endif()

if(CONTOUR_MACOS_APP_BUNDLE AND CONTOUR_MACOS_DEPLOY)
    #set(CMAKE_INSTALL_RPATH "@executable_path")
    set(CMAKE_INSTALL_RPATH "@executable_path/../Frameworks")
    # vcpkg gives its dylibs an `@rpath/libfoo.dylib` install name, and macdeployqt expands
    # @rpath using only the binary's own LC_RPATH -- its -libpath option is not consulted
    # for this. Without a search path that resolves, macdeployqt reports "Cannot resolve
    # rpath" and leaves openssl, freetype, harfbuzz, fontconfig and cairo out of the bundle.
    # So the deployment step gets a resolvable rpath, and the install rules delete it again
    # once macdeployqt has rewritten every reference to @executable_path/../Frameworks --
    # a build-machine path has no business shipping inside a release binary.
    if(DEFINED VCPKG_TOOLCHAIN AND DEFINED VCPKG_INSTALLED_DIR AND DEFINED VCPKG_TARGET_TRIPLET)
        set(CONTOUR_MACOS_DEPLOY_RPATH "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/lib")
        list(APPEND CMAKE_INSTALL_RPATH "${CONTOUR_MACOS_DEPLOY_RPATH}")
    endif()
    set(CMAKE_BUILD_RPATH "${CMAKE_INSTALL_RPATH}")
    set(CMAKE_MACOSX_RPATH ON)
    #set(CMAKE_BUILD_WITH_INSTALL_RPATH ON)
endif()

set(_header_files
    session/HyperlinkTooltip.hpp
    session/RestoreSummaryPolicy.hpp
    session/ScrollbarVisibility.hpp
    session/SizeIndicator.hpp
    session/SwitchPermission.hpp
    session/WindowSwitching.hpp
    window/ChromeFocus.hpp
    window/ChromeKeys.hpp
    window/QtChromeKeys.hpp
    window/DragEndPolicy.hpp
    window/DragEndProbe.hpp
    window/DropZonePolicy.hpp
    window/DroppedText.hpp
    window/SidebarDropPolicy.hpp
    window/SidebarSelection.hpp
    window/CloseDialogTable.hpp
    window/ClosePolicy.hpp
    window/PickerAccessory.hpp
    window/SidebarControls.hpp
    window/SidebarToggle.hpp
    window/PopupAnchor.hpp
    window/Utf16Offsets.hpp
    window/ScrollTicks.hpp
    window/SidebarTree.hpp
    window/TitleText.hpp
    window/SidebarTabColor.hpp
    window/SidebarWorkspaceColor.hpp
    window/SwitcherStatus.hpp
    window/SwitcherRows.hpp
    window/ExtensionRowsOf.hpp
    window/SwitcherKeys.hpp
    window/SwitcherText.hpp
    window/TabBarDropPolicy.hpp
    window/TabBarHitValue.hpp
    window/NodeDrag.hpp
    window/ProgramName.hpp
    window/ProgramStatusBadge.hpp
    window/QuickTerminalPolicy.hpp
    window/SecureInputPolicy.hpp
    window/SecureLockPlacement.hpp
    window/StickyHeaderChrome.hpp
    window/StickyHeaderPlacement.hpp
    window/TabGlassShapes.hpp
    window/TabLabel.hpp
    window/TaskbarAttentionTally.hpp
)

# Sources are split into a reusable object library (contour_core) and the thin executable entry
# point (main.cpp). The object library carries every translation unit of the frontend that is not
# yet a module of its own, so that both the `contour` executable AND the `contour_gui_test` target
# can link the exact same objects — this is what lets the GUI tests construct real
# TerminalSession/ContourGuiApp objects instead of only Qt-free surrogates. An OBJECT library (not
# STATIC) is used deliberately: it shares the compiled objects without a static archive's
# symbol-stripping, which would otherwise drop AUTOMOC/AUTORCC registration objects whose symbols
# are only referenced reflectively at runtime.
set(_core_source_files
    session/HyperlinkTooltip.cpp
    window/SidebarTree.cpp
    window/SwitcherStatus.cpp
    window/SwitcherRows.cpp
    window/ExtensionRowsOf.cpp
    window/SwitcherText.cpp
    window/TabLabel.cpp
)
# The executable entry point lives outside the object library so the test can supply its own main
# (Catch2's) without a duplicate-symbol clash.
set(_main_source_files
    main.cpp
)

# Everything below opens a window, drives one, or talks to a daemon on behalf of one. Without
# CONTOUR_FRONTEND_GUI the `contour` binary keeps its CLI verbs -- `contour daemon` among them,
# which is why a GUI-less build is worth having at all.
if(CONTOUR_FRONTEND_GUI)
    list(APPEND _header_files
        window/CommandPaletteModel.hpp
        window/AppMenuBar.hpp
        window/ContextMenuModel.hpp
        ContourGuiApp.hpp
        session/ExitCode.hpp
        session/HostedOperation.hpp
        config/LayoutBuilder.hpp
        config/LayoutStore.hpp
        session/PaneProxy.hpp
        session/ScreenshotFile.hpp
        session/MediaAccess.hpp
        session/SessionFactory.hpp
        session/FactoryBinding.hpp
        session/WindowBinding.hpp
        window/SettingsController.hpp
        window/QtString.hpp
        window/SettingsFields.hpp
        window/ProfileRules.hpp
        window/SettingsControls.hpp
        window/SettingsPlatformNotes.hpp
        window/SettingsIcons.hpp
        window/SettingsSearch.hpp
        window/ColorContrastReadout.hpp
        window/SettingsSections.hpp
        window/SettingsHostFields.hpp
        window/QtSaveScheduler.hpp
        window/SettingsPreview.hpp
        window/SettingsBackdrop.hpp
        window/ConnectPickerController.hpp
        window/SwitcherController.hpp
        window/SwitcherPresenter.hpp
        window/SettingsWindowHost.hpp
        session/PreviewTranscript.hpp
        session/PastePolicy.hpp
        session/PastePreview.hpp
        session/Permission.hpp
        session/PermissionPrompt.hpp
        session/PermissionQueue.hpp
        session/NodeDragSession.hpp
        session/TerminalSession.hpp
        session/TerminalSessionManager.hpp
        window/ChromeStyleHost.hpp
        window/NoticeModel.hpp
        window/SidebarModel.hpp
        window/LocationChipModel.hpp
        window/NoticeQueue.hpp
        window/ToastPlacement.hpp
        window/SaveLayoutCheck.hpp
        window/ChromeTokenObjects.hpp
        window/QmlEnumIndex.hpp
        window/MenuRouting.hpp
        window/SettingsWindowRules.hpp
        window/NewDefaultsNotice.hpp
        window/UiStyleProvider.hpp
        window/WindowActivation.hpp
        window/WindowControlStyleProvider.hpp
        window/PopupParent.hpp
        window/WindowLivenessQt.hpp
        session/SessionInput.hpp
        session/SessionRole.hpp
        session/FontControl.hpp
        session/GutterChrome.hpp
        session/SpawnCommand.hpp
        session/Logging.hpp
        Logging.hpp
        display/RenderState.hpp
        display/ShortcutOverride.hpp
        display/RenderingBackendSelection.hpp
        display/FirstFrameWatchdog.hpp
        display/LatencyProbeDriver.hpp
        display/GpuSelection.hpp
        display/GpuInventory.hpp
        display/DxgiGpuInventory.hpp
        display/OpenGlGpuEnvironment.hpp
        display/PciIds.hpp
        display/SysfsGpuInventory.hpp
        geometry/CellRectangle.hpp
        geometry/SidebarGeometry.hpp
        geometry/WindowGeometry.hpp
        askpass/AskpassBroker.hpp
        askpass/AskpassPromptRouter.hpp
        window/PromptHost.hpp
        askpass/AskpassPromptSink.hpp
        remote/DaemonDriftFollower.hpp
        remote/DaemonLink.hpp
        remote/LocalConsentProver.hpp
        remote/DaemonLinkHost.hpp
        remote/NativeController.hpp
        remote/PaneReveals.hpp
        remote/UrlOpens.hpp
        remote/RemoteController.hpp
        remote/ReactorThread.hpp
        remote/RemoteLayout.hpp
        remote/SelectAnswer.hpp
        remote/SwitchGrants.hpp
        remote/SwitchGuard.hpp
        remote/SwitchHost.hpp
        remote/SwitchPlan.hpp
        remote/SwitchingService.hpp
        remote/TmuxController.hpp
        remote/WindowSwitcher.hpp
    )
    list(APPEND _core_source_files
        window/AppMenuBar.cpp
        window/CommandPaletteModel.cpp
        window/ContextMenuModel.cpp
        window/DaemonDriftModel.cpp
        window/DaemonExtensionConsentModel.cpp
        window/PromptHost.cpp
        window/BootstrapPrompt.cpp
        window/NewDefaultsNotice.cpp
        ContourGuiApp.cpp
        session/PaneProxy.cpp
        config/LayoutBuilder.cpp
        config/LayoutStore.cpp
        session/SessionFactory.cpp
        window/SettingsController.cpp
        window/SettingsFields.cpp
        window/SettingsPreview.cpp
        window/ConnectPickerController.cpp
        window/SwitcherController.cpp
        window/SwitcherPresenter.cpp
        window/SettingsWindowHost.cpp
        session/Permission.cpp
        session/PermissionPrompt.cpp
        window/NoticeModel.cpp
        window/SidebarModel.cpp
        window/LocationChipModel.cpp
        window/QuickTerminalController.cpp
        session/TerminalSession.cpp
        session/TerminalSessionKeyInput.cpp
        display/TerminalAccessible.cpp
        display/FirstFrameWatchdog.cpp
        display/LatencyProbeDriver.cpp
        display/GpuInventory.cpp
        display/PciIds.cpp
        display/SysfsGpuInventory.cpp
        session/NodeDragSession.cpp
        session/TerminalSessionManager.cpp
        window/PopupShadowImageProvider.cpp
        window/ChromeStyleHost.cpp
        window/ChromeTokenObjects.cpp
        window/UiStyleProvider.cpp
        window/WindowControlStyleProvider.cpp
        window/DragEndProbe.cpp
        window/GeometryDump.cpp
        window/NodeDrag.cpp
        window/TabBarHitValue.cpp
        window/WindowController.cpp
        window/WindowPositionStore.cpp
        window/SettingsWindowRules.cpp
        session/SessionInput.cpp
        session/FontControl.cpp
        session/SpawnCommand.cpp
        askpass/AskpassBroker.cpp
        askpass/AskpassPinPrompt.cpp
        askpass/AskpassPromptRouter.cpp
        remote/DaemonLink.cpp
        remote/LocalConsentProver.cpp
        remote/StartupAttach.cpp
        remote/DaemonSwitchDirectory.cpp
        remote/NativeController.cpp
        remote/RemoteController.cpp
        remote/RemoteLayout.cpp
        remote/SwitchGuard.cpp
        remote/SwitchPlan.cpp
        remote/TmuxController.cpp
        remote/WindowSwitcher.cpp
        remote/WorkspaceLister.cpp
    )
    if(WIN32)
        list(APPEND _core_source_files display/DxgiGpuInventory.cpp)
    endif()
endif()

if(CONTOUR_WITH_GPU_SELECTION)
    list(APPEND _core_source_files display/GraphicsDeviceSelector.cpp)
    list(APPEND _header_files display/GraphicsDeviceSelector.hpp)
endif()

if(WIN32)
    # The application manifest, which makes contour.exe's process code page UTF-8 (see the file). A
    # .manifest source is embedded by the linker, and qt_add_executable() then generates none of its own.
    # These sources are the contour executable's alone, so no test binary gets it.
    list(APPEND _main_source_files packaging/contour.rc packaging/contour.manifest)

    # The version resource (Explorer's Details tab, SmartScreen, and the file version Windows Installer
    # records for contour.exe). The fourth field is the CI run number, empty in a local build.
    set(CONTOUR_FILE_VERSION_TWEAK 0)
    if(PROJECT_VERSION_TWEAK)
        set(CONTOUR_FILE_VERSION_TWEAK ${PROJECT_VERSION_TWEAK})
    endif()
    set(CONTOUR_FILE_VERSION
        "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}.${PROJECT_VERSION_PATCH}.${CONTOUR_FILE_VERSION_TWEAK}")
    string(REPLACE "." "," CONTOUR_FILE_VERSION_FIELDS "${CONTOUR_FILE_VERSION}")
    configure_file(packaging/VersionInfo.rc.in ${CMAKE_CURRENT_BINARY_DIR}/packaging/VersionInfo.rc @ONLY)
    list(APPEND _main_source_files ${CMAKE_CURRENT_BINARY_DIR}/packaging/VersionInfo.rc)
endif()

# Both QML modules exist only for the GUI frontend, so they are built only for it. Outside that
# guard a headless CLI-only build still ran qmlcachegen over all 45 QML files and compiled the
# ~3.6 MB of C++ it generates -- about 110 seconds of a clean build for code such a build can
# never load.
if(CONTOUR_FRONTEND_GUI)
    # {{{ Contour.Ui: the application's own QML, as a proper QML module
    # A module rather than a pile of files in resources.qrc: it gives the components a URI to be imported
    # by (so one is referenced by type name rather than by qrc path, and QML tooling can resolve them),
    # it lets qmlcachegen compile them ahead of time, and a module is the shape a custom Qt Quick
    # Controls style has to take.
    #
    # Its own target rather than contour_core, because qt_add_qml_module needs a real library to back the
    # module and contour_core is an OBJECT library. STATIC so it still links into both consumers (the
    # contour executable and contour_gui_test) without a second copy of the QML.
    #
    # NB: a QML module's type name is its file's stem, which must therefore start uppercase -- that is why
    # the window is Main.qml rather than the historical main.qml.
    set(_qml_files
        qml/Main.qml
        qml/ThemedWindow.qml
        qml/BellSound.qml
        qml/DeferredBell.qml
        qml/SearchBar.qml
        qml/SessionChrome.qml
        qml/TitleBar.qml
        qml/WorkspaceChip.qml
        qml/Breadcrumb.qml
        qml/Sidebar.qml
        qml/SidebarControlButton.qml
        qml/WorkspaceControls.qml
        qml/SidebarRow.qml
        qml/SidebarHoverCard.qml
        qml/SidebarNewWorkspaceDrop.qml
        qml/SidebarFooter.qml
        qml/ConfirmClose.qml
        qml/ToolbarButton.qml
        qml/IconOrGlyph.qml
        qml/FocusRing.qml
        qml/SymbolicIcon.qml
        qml/TabStrip.qml
        qml/TabItem.qml
        qml/TabIconMark.qml
        qml/DashedFrame.qml
        qml/DragCard.qml
        qml/NodeDragSource.qml
        qml/TabBadgeSlot.qml
        qml/TabColorFlyout.qml
        qml/WindowControls.qml
        qml/ResizeBorder.qml
        qml/TitleBarGestures.qml
        qml/PaneNode.qml
        qml/PaneCard.qml
        qml/PaneHeader.qml
        qml/ExitedFooter.qml
        qml/ShellIntegrationCard.qml
        qml/TerminalPane.qml
        qml/ActionContextMenu.qml
        qml/MenuSwatchRow.qml
        qml/CommandPalette.qml
        qml/PickerPopup.qml
        qml/PickerGroupHeader.qml
        qml/PickerRowSelection.qml
        qml/MatchedLabel.qml
        qml/SaveLayoutDialog.qml
        qml/SettingsPage.qml
        qml/SettingsSidebar.qml
        qml/SettingsGroup.qml
        qml/SettingsRow.qml
        qml/SettingsGroupsPage.qml
        qml/SettingsSectionPage.qml
        qml/ProfilePage.qml
        qml/HostPage.qml
        qml/SettingsPreview.qml
        qml/SettingsWindow.qml
        qml/ConnectPicker.qml
        qml/ConnectPickerWindow.qml
        qml/Switcher.qml
        qml/ConfirmDialog.qml
        qml/DaemonDriftBadge.qml
        qml/ContourMenu.qml
        qml/ContourMenuItem.qml
        qml/PopupSurface.qml
        qml/PopoverSurface.qml
        qml/ColorSchemesPage.qml
        qml/SchemeCard.qml
        qml/StatusLineIndicatorEditor.qml
        qml/LinkPatternsPage.qml
        qml/StatusLineSegmentRow.qml
        qml/StatusLinePage.qml
        qml/StatusLineChip.qml
        qml/StatusLineItemDialog.qml
        qml/StatusLineColorField.qml
        qml/Banner.qml
        qml/BlockActionsButton.qml
        qml/Toast.qml
        qml/LinkPill.qml
        qml/SecureInputLock.qml
        qml/SecureInputPill.qml
        qml/ElevationShadow.qml
        qml/KitToolTip.qml
        qml/KitToolTipBackground.qml
        qml/KitToolTipClock.qml
        qml/KitToolTipHost.qml
        qml/KitToolTipPlacer.qml
        qml/KitDialog.qml
        qml/KitSwitch.qml
        qml/KitSegmented.qml
        qml/KitStepper.qml
        qml/KitButton.qml
        qml/KitFieldBackground.qml
        qml/KitSlider.qml
        qml/KitPopUp.qml
        qml/KitColorWell.qml
        qml/KitShortcutField.qml
        qml/KitFontPicker.qml
        qml/PermissionDialog.qml
        qml/DaemonExtensionConsentDialog.qml
        qml/AskpassDialog.qml
        qml/PromptWindow.qml
    )

    # The files live in ui/ but the module is flat: without an alias each one would land at
    # :/qt/qml/Contour/Ui/qml/<Name>.qml, leaving a stray directory level in every resource path and in
    # the qmldir. Aliasing to the bare file name makes the resource layout match the module identity.
    foreach(_qml_file IN LISTS _qml_files)
        get_filename_component(_qml_name "${_qml_file}" NAME)
        set_source_files_properties("${_qml_file}" PROPERTIES QT_RESOURCE_ALIAS "${_qml_name}")
    endforeach()

    # This module is QML files and nothing else, which is what both NO_ options say. The C++ types the
    # QML talks to (ContourTerminal, TerminalSession, WindowController, ...) are registered by hand into
    # the separate Contour.Terminal URI from ContourGuiApp, because their compilation unit is contour_core
    # -- an OBJECT library, which qt_add_qml_module cannot back.
    #
    # NO_GENERATE_QMLTYPES: without it Qt asks this target for metatypes it has no C++ sources to produce,
    # and configuration fails demanding AUTOMOC.
    #
    # NO_PLUGIN: a plugin exists to register a module's C++ types, and there are none here. Left in, the
    # generated qmldir declares `optional plugin contour_qmlplugin`, which the engine then fails to load
    # because a STATIC module's plugin has to be linked and registered into every consuming executable --
    # and every QML component fails with `module "Contour.Ui" plugin ... not found`. Without it the module
    # resolves from its own qmldir under the default :/qt/qml import path, which is all it needs.
    # OUTPUT_DIRECTORY mirrors the URI: two QML modules in one CMake directory would otherwise both want
    # to drop their qmldir straight into the binary dir, which CMake rejects outright.
    qt_add_qml_module(contour_qml
        STATIC
        URI Contour.Ui
        VERSION 1.0
        RESOURCE_PREFIX /qt/qml
        OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/Contour/Ui
        NO_GENERATE_QMLTYPES
        NO_PLUGIN
        QML_FILES ${_qml_files}
    )
    # }}}

    # {{{ ContourTui: the Qt Quick Controls style that paints controls as terminal chrome
    # A Qt Quick Controls style IS a QML module whose URI is the style name, so that QQuickStyle can find
    # it on the import path -- which is the second reason the QML moved to qt_add_qml_module (see above).
    # Selecting it is app-wide and once-per-process (ContourGuiApp), which is why `ui_style` takes effect
    # on the next start.
    #
    # The same NO_GENERATE_QMLTYPES / NO_PLUGIN reasoning as Contour.Ui applies: QML files, no C++ types.
    set(_tui_style_files
        styles/ContourTui/Button.qml
        styles/ContourTui/CheckBox.qml
        styles/ContourTui/ComboBox.qml
        styles/ContourTui/ItemDelegate.qml
        styles/ContourTui/Label.qml
        styles/ContourTui/Menu.qml
        styles/ContourTui/MenuItem.qml
        styles/ContourTui/MenuSeparator.qml
        styles/ContourTui/Popup.qml
        styles/ContourTui/ScrollBar.qml
        styles/ContourTui/ScrollView.qml
        styles/ContourTui/Switch.qml
        styles/ContourTui/TextField.qml
        styles/ContourTui/ToolButton.qml
        styles/ContourTui/ToolTip.qml
    )

    foreach(_style_file IN LISTS _tui_style_files)
        get_filename_component(_style_name "${_style_file}" NAME)
        set_source_files_properties("${_style_file}" PROPERTIES QT_RESOURCE_ALIAS "${_style_name}")
    endforeach()

    qt_add_qml_module(contour_tui_style
        STATIC
        URI ContourTui
        VERSION 1.0
        RESOURCE_PREFIX /qt/qml
        OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/ContourTui
        NO_GENERATE_QMLTYPES
        NO_PLUGIN
        QML_FILES ${_tui_style_files}
    )
    # }}}

    # {{{ ContourLinux: the Qt Quick Controls style of the ContourLinux chrome row
    # Built the way ContourTui is (spec §3.15), for the same NO_GENERATE_QMLTYPES / NO_PLUGIN reasons.
    set(_linux_style_files
        styles/ContourLinux/Button.qml
        styles/ContourLinux/CheckBox.qml
        styles/ContourLinux/ComboBox.qml
        styles/ContourLinux/ItemDelegate.qml
        styles/ContourLinux/Label.qml
        styles/ContourLinux/Menu.qml
        styles/ContourLinux/MenuItem.qml
        styles/ContourLinux/MenuSeparator.qml
        styles/ContourLinux/Popup.qml
        styles/ContourLinux/ScrollBar.qml
        styles/ContourLinux/ScrollView.qml
        styles/ContourLinux/Switch.qml
        styles/ContourLinux/TextField.qml
        styles/ContourLinux/ToolButton.qml
        styles/ContourLinux/ToolTip.qml
    )

    foreach(_style_file IN LISTS _linux_style_files)
        get_filename_component(_style_name "${_style_file}" NAME)
        set_source_files_properties("${_style_file}" PROPERTIES QT_RESOURCE_ALIAS "${_style_name}")
    endforeach()

    qt_add_qml_module(contour_linux_style
        STATIC
        URI ContourLinux
        VERSION 1.0
        RESOURCE_PREFIX /qt/qml
        OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/ContourLinux
        NO_GENERATE_QMLTYPES
        NO_PLUGIN
        QML_FILES ${_linux_style_files}
    )
    # }}}

endif()

# Everything in resources.qrc is GUI-only (the bell sounds and the window icon), so a GUI-less build
# neither compiles it nor needs the resource compiler that would come with the Qt package.
set(_qt_resources "")
if(CONTOUR_FRONTEND_GUI)
    set(_qt_resources resources.qrc)
    qt_add_resources(_qt_resources ${_qt_resources})
endif()

source_group(Sources FILES ${_core_source_files} ${_main_source_files})
source_group(Headers FILES ${_header_files})
source_group(Resources FILES ${_qt_resources})
source_group(QML FILES ${_qml_files})

# {{{ contour_command_output: the private files that hand a command's output to a pager
# Qt-free, like config/, command/ and cli/, so that its tests run in a build without the GUI frontend too.
add_library(contour_command_output STATIC
    session/CommandOutputFiles.cpp
    session/CommandOutputFiles.hpp
)
target_link_libraries(contour_command_output PUBLIC core::base core::log core::platform vtpty)
target_include_directories(contour_command_output PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
# }}}

# {{{ contour_block_tooltip: what the gutter's block tooltip says about a command
# Qt-free for the same reason, and tested in contour_test rather than contour_gui_test: what proves it
# needs no Qt is a test binary that has none.
add_library(contour_block_tooltip STATIC
    session/CommandBlockTooltip.cpp
    session/CommandBlockTooltip.hpp
)
target_link_libraries(contour_block_tooltip PUBLIC vtbackend)
target_include_directories(contour_block_tooltip PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
# }}}

# {{{ contour_inprocess_directory: the workspace directory of a window whose sessions run in this process
# Qt-free, and tested in contour_test, for the reason contour_block_tooltip is.
add_library(contour_inprocess_directory STATIC
    session/InProcessDirectory.cpp
    session/InProcessDirectory.hpp
    window/WorkspaceDirectory.hpp
    window/WorkspaceDirectorySource.hpp
)
target_link_libraries(contour_inprocess_directory PUBLIC vthost vtworkspace)
target_include_directories(contour_inprocess_directory PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
# }}}

# {{{ contour_local_file: what following a hyperlink to a file on this machine does with it
# Qt-free, and tested in contour_test, for the reason contour_block_tooltip is.
add_library(contour_local_file STATIC
    session/LocalFileAction.cpp
    session/LocalFileAction.hpp
)
target_link_libraries(contour_local_file PUBLIC core::base core::platform)
target_include_directories(contour_local_file PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
# }}}

# {{{ contour_extensions: the extensions a configuration declares, as the extension runtime takes them
# Qt-free, and tested in contour_test: the configuration-to-declaration mapping, which both the GUI's
# sessions and `contour daemon` build their extensions from. The runtime itself is vtextension's, below
# both. Exists only with CONTOUR_EXTENSIONS; vtextension's PUBLIC CONTOUR_EXTENSIONS definition is what the
# sessions test for.
if(CONTOUR_EXTENSIONS)
    add_library(contour_extensions STATIC
        config/ExtensionDeclarations.cpp
        config/ExtensionDeclarations.hpp
    )
    target_link_libraries(contour_extensions PUBLIC contour_config vtextension)
    target_include_directories(contour_extensions PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
endif()
# }}}

# {{{ contour_core: the reusable object library (everything but main.cpp)
add_library(contour_core OBJECT)
target_sources(contour_core PRIVATE ${_core_source_files} ${_header_files} ${_qt_resources})

# Both the binary dir (for generated headers) and the parent src dir (so "#include <contour/...>"
# resolves) must be PUBLIC so consumers of the object library inherit them.
target_include_directories(contour_core PUBLIC "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/..")
# DXGI enumerates the GPUs for the settings page (display/DxgiGpuInventory.cpp).
if(WIN32)
    target_link_libraries(contour_core PUBLIC dxgi)
endif()
# }}}

# qt_add_executable() is a Qt command, and it does Qt things -- QML plugin importing, the Android and
# macOS finalizers. A GUI-less build wants a plain command-line executable and, more to the point,
# must not need the Qt CMake package to declare one.
if(CONTOUR_FRONTEND_GUI)
    qt_add_executable(contour)
else()
    add_executable(contour)
endif()
target_sources(contour PRIVATE ${_main_source_files})
target_link_libraries(contour PRIVATE contour_core)
contour_production_executable(contour)
# The backend the GUI's and `contour daemon`'s extensions run on, which their composition roots create
# (makeDefaultBackend()): the program links it, so that a test linking the same code names its own instead. Out
# of process, the helper is placed beside the build tree's contour, as it is installed beside the installed one.
if(CONTOUR_EXTENSIONS)
    target_link_libraries(contour PRIVATE vtextension_runtime)
    if(NOT CONTOUR_MACOS_APP_BUNDLE)
        contour_place_extension_host_beside(contour)
    endif()
endif()

# LLVM 22's ThreadSanitizer runtime does not intercept glibc's pthread_clockjoin_np, the only join Qt
# 6.10's QThread::wait() uses on Linux, so it takes every waited-for QThread to be still running and
# aborts once glibc reuses its descriptor: platform/ThreadSanitizerJoin.cpp explains it and forwards the
# join to one the runtime sees. One object library for both executables that load Qt, this one and
# contour_gui_test, built only with ThreadSanitizer against glibc. The definition must be exported for
# the dynamic linker to bind Qt's call to it.
if(CONTOUR_FRONTEND_GUI AND CONTOUR_SANITIZE STREQUAL "thread")
    include(CheckSymbolExists)
    check_symbol_exists(__GLIBC__ "features.h" CONTOUR_HAVE_GLIBC)
    if(CONTOUR_HAVE_GLIBC)
        add_library(contour_tsan_thread_join OBJECT platform/ThreadSanitizerJoin.cpp)
        target_link_options(contour_tsan_thread_join INTERFACE "LINKER:--export-dynamic-symbol=pthread_clockjoin_np")
        target_link_libraries(contour PRIVATE contour_tsan_thread_join)
    endif()
endif()

# Everything Qt about these two targets, in one place. moc and rcc are Qt tools and without the GUI
# frontend there is nothing for either to do: every Q_OBJECT in this directory belongs to a GUI-only
# translation unit, and resources.qrc is not compiled above. Leaving them on would merely ask a
# Qt-free build for Qt's code generators.
if(CONTOUR_FRONTEND_GUI)
    set_target_properties(contour_core contour PROPERTIES AUTOMOC ON AUTORCC ON)
    # Disable all deprecated Qt functions prior to Qt 6.0.
    target_compile_definitions(contour_core PUBLIC QT_DISABLE_DEPRECATED_BEFORE=0x050F00)
endif()

target_include_directories(contour PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")

# {{{ declare compiler definitions
# QML debugging can be enabled at runtime via -qmljsdebugger=... or QT_QML_DEBUG env var.
# Avoid compile-time defines that force the "QML debugging is enabled" message on every
# invocation, including headless CLI commands like `contour cat`.
#
# The version/app-identity definitions are NOT repeated here: they are declared once on
# contour_config (see the top of this file) and reach contour_core, the executable and both test
# binaries through its PUBLIC usage requirements. Only what is genuinely frontend-specific lives
# below.

# Create custom target to execute contour
add_custom_target(run COMMAND contour)

if(CONTOUR_PERF_STATS)
    target_compile_definitions(contour_core PUBLIC CONTOUR_PERF_STATS)
endif()

# }}}

# {{{ platform specific target set_target_properties
if(WIN32)
    # Shells wait for console executables. The manifest suppresses allocation of a new
    # console for desktop launches on Windows 11 24H2 and later.
    set_target_properties(contour PROPERTIES WIN32_EXECUTABLE OFF)
elseif(CONTOUR_MACOS_APP_BUNDLE)
    # qt_add_executable() sets MACOSX_BUNDLE_INFO_PLIST, so Info.plist comes from Qt's
    # template and only the properties it substitutes have any effect -- which excludes
    # the deprecated CFBundleGetInfoString and CFBundleLongVersionString. It supplies
    # LSMinimumSystemVersion from CMAKE_OSX_DEPLOYMENT_TARGET, and omits
    # NSHighResolutionCapable, whose absence means enabled. See
    # docs/internals/macos-code-signing.md.
    set_target_properties(contour PROPERTIES
        OUTPUT_NAME "contour"
        MACOSX_RPATH ON
        MACOSX_BUNDLE ON
        MACOSX_BUNDLE_BUNDLE_NAME "Contour"
        MACOSX_BUNDLE_GUI_IDENTIFIER "${AppId}"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${CONTOUR_VERSION}"
        MACOSX_BUNDLE_BUNDLE_VERSION "${CONTOUR_VERSION}"
        XCODE_ATTRIBUTE_PRODUCT_NAME "Contour Terminal Emulator"
        # Names the icon the install rules already place at Contents/Resources/contour.icns.
        # Without it CFBundleIconFile renders empty and both the app and the disk image
        # show the generic executable icon.
        MACOSX_BUNDLE_ICON_FILE "contour.icns"
    )
    # The extension host travels inside the bundle, in Contents/Helpers, where contour looks for it first
    # (locateExtensionHost()). The copy is a command whose output is the bundled helper itself, so it reruns
    # whenever the helper is rebuilt, even when contour is not; contour depends on the copy, never the helper
    # on the GUI. An OUTPUT may not name a target's directory by generator expression, so the bundle's place
    # is spelled out: beside this directory's binaries, per configuration in a multi-config generator.
    if(TARGET contour-extension-host)
        get_property(_contourIsMultiConfig GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
        if(_contourIsMultiConfig)
            set(_contourBundleDir "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/contour.app")
        else()
            set(_contourBundleDir "${CMAKE_CURRENT_BINARY_DIR}/contour.app")
        endif()
        set(_bundledExtensionHost "${_contourBundleDir}/Contents/Helpers/contour-extension-host")
        add_custom_command(
            OUTPUT "${_bundledExtensionHost}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${_contourBundleDir}/Contents/Helpers"
            COMMAND "${CMAKE_COMMAND}" -E copy "$<TARGET_FILE:contour-extension-host>" "${_bundledExtensionHost}"
            DEPENDS contour-extension-host "$<TARGET_FILE:contour-extension-host>"
            COMMENT "Bundling contour-extension-host into Contents/Helpers"
            VERBATIM
        )
        add_custom_target(contour_bundled_extension_host DEPENDS "${_bundledExtensionHost}")
        add_dependencies(contour contour_bundled_extension_host)
    endif()
endif()
# }}}

if(FREEBSD)
    # FreeBSD does not find yaml-cpp in /usr/local but weirdly everything else.
    target_link_directories(contour_core PUBLIC "/usr/local/lib")
endif()

# Link dependencies go on contour_core as PUBLIC so they propagate to the `contour` executable and
# the `contour_gui_test` target through the object library's usage requirements.
#
# contour_command and contour_cli carry the layers beneath the frontend, and contour_config comes
# with them -- along with crispy, vtbackend, vtpty, vtrasterizer, vtworkspace and yaml-cpp, which
# are its PUBLIC interface and so need no restating here. vtworkspace is named anyway because the
# frontend's own sources (the session manager's tab/pane tree) use it directly rather than through
# the configuration model.
target_link_libraries(contour_core
    PUBLIC
    contour::tracy
    contour_block_tooltip
    contour_command
    contour_inprocess_directory
    contour_askpass
    contour_command_output
    contour_cli
    contour_local_file
    vtworkspace
    # remote/ runs the daemon client on core-cpp's event loop, session/ writes command output through
    # core::platform's filesystem, and main.cpp suppresses the Windows error dialogs through
    # core::testing, as the test binaries do.
    core::async
    core::base
    core::cli
    core::log
    core::net
    core::platform
    core::testing
    PRIVATE
    vthost
)
# The askpass broker compares nonces with core-cpp's constant-time comparison, which lives beside its TLS code.
if(CONTOUR_FRONTEND_GUI)
    target_link_libraries(contour_core PRIVATE core::net_tls)
endif()
if(CONTOUR_EXTENSIONS)
    target_link_libraries(contour_core PUBLIC contour_extensions)
endif()

# The GUI-only layers beneath the frontend. Guarded for the same reason they are only added as
# subdirectories under it: without a frontend there is no Qt event to translate and no compositor,
# audio device or notification bus to adapt to.
if(CONTOUR_FRONTEND_GUI)
    target_link_libraries(contour_core PUBLIC contour_input contour_platform)
endif()

# {{{ GUI: Declare Qt build dependencies
# The QML modules are GUI-only (see the guard above), so the dependency on them is too -- as is
# Qt6::Core itself, which no longer has a single caller outside the frontend.
if(CONTOUR_FRONTEND_GUI)
    if(OPENBSD)
        find_package(X11 REQUIRED)
    endif()
    target_link_libraries(contour_core
        PUBLIC
        contour_qml
        contour_tui_style
        contour_linux_style
        ContourTerminalDisplay
        Qt6::Core
        Qt6::DBus
        Qt6::Multimedia
        Qt6::Network
        Qt6::Qml
        Qt6::QuickControls2
        Qt6::Widgets
        Qt6::QuickTemplates2
    )

    # xcb, Carbon and the Wayland blur protocol are declared by the targets that actually use them:
    # xcb and Wayland by contour_platform (BlurBehind.cpp is the only caller of either), Carbon by
    # contour_input (KeyboardLayout.cpp is the only caller). Restating them here would have generated
    # the Wayland protocol sources a second time, into a target that no longer holds the .xml.
    if(CONTOUR_BUILD_STATIC)
        qt_import_qml_plugins(contour)
    endif()

    # {{{ GUI frontend E2E tests (run under the Qt offscreen platform; no display server needed)
    option(CONTOUR_GUI_TESTING "Enables building of GUI frontend unittests [default: ON]" ${CONTOUR_TESTING})
    if(CONTOUR_GUI_TESTING)
        enable_testing()
        # Qt Test provides QAbstractItemModelTester, used to machine-verify the tab list-model's
        # QAbstractListModel contract (begin/end insert/remove/move pairing) in TabListModel_test.
        find_package(Qt6 COMPONENTS Test REQUIRED)
        # The test links contour_core (the frontend object library) so it can construct real
        # TerminalSession / ContourGuiApp objects (TerminalSession_test) in addition to the Qt-free
        # surrogates. contour_core already compiles the QML resources, so the test must NOT compile
        # resources.qrc again — doing so would duplicate the resource registration symbols.
        add_executable(contour_gui_test
            test/test_main.cpp
            askpass/AskpassBroker_test.cpp
            askpass/AskpassPinPrompt_test.cpp
            askpass/AskpassPromptRouter_test.cpp
            window/PromptHost_test.cpp
            remote/StartupAttach_test.cpp
            remote/PaneReveals_test.cpp
            remote/UrlOpens_test.cpp
            remote/LocalConsentProver_test.cpp
            remote/SwitchTrust_test.cpp
            remote/WorkspaceLister_test.cpp
            remote/RemoteController_test.cpp
            remote/DaemonSwitchDirectory_test.cpp
            remote/SwitchGuard_test.cpp
            remote/SwitchPlan_test.cpp
            remote/DirectorySource_test.cpp
            platform/AppearanceSources_test.cpp
            platform/WindowsAppearanceSources_test.cpp
            platform/WindowsSettings_test.cpp
            platform/ApplicationReadiness_test.cpp
            platform/AudioNote_test.cpp
            platform/ControlsStyleProbe_test.cpp
            platform/FontFamilySource_test.cpp
            platform/OpenFileLimit_test.cpp
            platform/GuiTheme_test.cpp
            platform/DBusGlobalShortcutsChannel_test.cpp
            platform/DBusPortalSettingsChannel_test.cpp
            platform/PortalGlobalHotkey_test.cpp
            platform/HotkeyQtKeys_test.cpp
            window/QuickTerminalController_test.cpp
            window/QuickTerminalWindow_test.cpp
            test/QuickTerminalFixtures.hpp
            platform/PortalAppearanceSources_test.cpp
            test/FakeGlobalShortcutsPortal.hpp
            test/FakeSettingsPortal.hpp
            test/AltGrTableLayout.hpp
            platform/MultimediaEnvironment_test.cpp
            test/BenignQtMessages_test.cpp
            config/GpuSelector_test.cpp
            test/Accessibility_qml_test.cpp
            test/ConnectPickerQml_test.cpp
            test/SwitcherController_test.cpp
            test/SwitcherQml_test.cpp
            test/SidebarQml_test.cpp
            test/SidebarFakes.hpp
            platform/SpeechSynthesizer_test.cpp
            display/ContentScale_test.cpp
            display/ImageDecoding_test.cpp
            display/ImagePremultiply_test.cpp
            display/InGridVisualsRendering_test.cpp
            display/PanelCornersRendering_test.cpp
            session/ExitCode_test.cpp
            session/MediaAccess_test.cpp
            session/WindowSwitching_test.cpp
            session/ShellIntegrationCard_test.cpp
            session/WindowSwitchingActions_test.cpp
            display/CaretReportGate_test.cpp
            session/HyperlinkTooltip_test.cpp
            input/HorizontalWheelGesture_test.cpp
            input/NativeKeyEvent_test.cpp
            input/KeyboardPlatform_test.cpp
            input/KeyRouter_test.cpp
            input/KeyPipeline_bench_test.cpp
            input/MacKeyboardPlatform_test.cpp
            input/Win32AltGrLevel_test.cpp
            input/Win32KeyboardPlatform_test.cpp
            input/XkbLayout_test.cpp
            session/KeyCharacterization_test.cpp
            display/ImeQueryRect_test.cpp
            display/ShortcutOverride_test.cpp
            display/ViewportTextIndex_test.cpp
            session/KeyboardRouting_test.cpp
            session/Permission_test.cpp
            session/PermissionPrompt_test.cpp
            window/NoticeModel_test.cpp
            window/SidebarModel_test.cpp
            window/LocationChipModel_test.cpp
            test/MainWindowControllerMock.hpp
            test/SwitcherHost.hpp
            test/MockMainController.hpp
            test/ContextMenuRows.hpp
            test/QmlMocks.hpp
            test/RecordingAnnouncer.hpp
            test/PermissionFixtures.hpp
            platform/FreeDesktopNotifier_test.cpp
            platform/NotificationRouter_test.cpp
            platform/Notifier_test.cpp
            platform/UserNotificationNotifier_test.cpp
            test/RecordingUserNotificationCenter.hpp
            platform/ExternalLauncher_test.cpp
            platform/PortalExternalLauncher_test.cpp
            platform/PortalNotificationTransport_test.cpp
            platform/TaskbarProgressRouter_test.cpp
            platform/LauncherProgress_test.cpp
            platform/LauncherProgressSink_test.cpp
            platform/NativeCaptionButtons_test.cpp
            platform/NativeWindowFrame_test.cpp
            platform/Win32CaptionButtons_test.cpp
            platform/Win32GlobalHotkey_test.cpp
            platform/Win32TaskbarOverlay_test.cpp
            platform/Win32Settings_test.cpp
            window/WindowPositionStore_test.cpp
            window/DragEndProbe_test.cpp
            window/GeometryDump_test.cpp
            window/ContextMenuModel_test.cpp
            window/SettingsWindowRules_test.cpp
            platform/PopupShadow_test.cpp
            platform/OffThreadJobs_test.cpp
            platform/QtInvoke_test.cpp
            platform/ExecutionPolicySource_test.cpp
            platform/Clipboard_test.cpp
            platform/RcText_test.cpp
            platform/ShellRcEditor_test.cpp
            platform/WindowShadowController_test.cpp
            platform/WindowShadowGeometry_test.cpp
            platform/WindowShadowTiles_test.cpp
            test/QmlDiagnosticPredicate_test.cpp
            test/ControlsStyle_test.cpp
            test/ThreadJoin_test.cpp
            display/RenderingBackendSelection_test.cpp
            display/FirstFrameWatchdog_test.cpp
            display/ShaderConfig_test.cpp
            config/HostsConfig_test.cpp
            display/GpuSelection_test.cpp
            display/GpuInventory_test.cpp
            display/OpenGlGpuEnvironment_test.cpp
            display/ScissorRect_test.cpp
            display/RhiVertexLayout_test.cpp
            display/ScreenshotReadback_test.cpp
            display/ScreenshotRhiReadback_test.cpp
            window/TabColorScheme_test.cpp
            test/ContourTuiStyle_test.cpp
            test/ContourLinuxStyle_test.cpp
            window/WindowControlStyleProvider_test.cpp
            window/TabLabel_test.cpp
            window/TabGlassShapes_test.cpp
            window/DaemonDriftModel_test.cpp
            window/DaemonExtensionConsentModel_test.cpp
            window/DaemonDriftChoice_test.cpp
            window/NewDefaultsNotice_test.cpp
            geometry/CellRectangle_test.cpp
            geometry/WindowGeometry_test.cpp
            platform/TitleBandMaterial_test.cpp
            platform/CompositorBlur_test.cpp
            platform/Win32TitleBandMaterial_test.cpp
            platform/WindowResizeGrid_test.cpp
            config/Config_test.cpp
            config/ConfigExtensions_test.cpp
            config/ConfigSideFiles_test.cpp
            display/CommandBlockRendering_test.cpp
            display/TerminalAccessible_test.cpp
            display/TerminalDisplayIme_test.cpp
            display/TerminalDisplayInput_test.cpp
            remote/TmuxController_test.cpp
            session/FocusRouting_test.cpp
            session/FontControl_test.cpp
            session/SessionInput_test.cpp
            session/TerminalSessionKeyInput_test.cpp
            session/TabSizeInheritance_test.cpp
            test/ContourGuiApp_test.cpp
            test/MainWindowQml_test.cpp
            test/QmlPalette_test.cpp
            test/QmlTitleBar_test.cpp
            test/QmlToolTip_test.cpp
            test/QmlDialogs_test.cpp
            window/CommandPaletteModel_test.cpp
            window/ExtensionPaletteRows_test.cpp
            window/SettingsController_test.cpp
            window/SettingsPreview_test.cpp
            window/SettingsBackdrop_test.cpp
            window/SettingsWindowHost_test.cpp
            window/SettingsWindowRouting_test.cpp
            window/TabListModel_test.cpp
            window/CaptionController_test.cpp
            window/TitleBandController_test.cpp
            window/SidebarController_test.cpp
            window/UiStyleProvider_test.cpp
            window/WindowSizing_test.cpp
        )
        set_target_properties(contour_gui_test PROPERTIES AUTOMOC ON)
        if(APPLE)
            target_sources(contour_gui_test PRIVATE
                platform/CocoaAppearanceSources_test.mm
                platform/CocoaGlobalHotkey_test.mm
                platform/CocoaKeyDelivery_test.mm
                platform/CocoaMenuBarIntegration_test.mm
                platform/CocoaNativeMenuPresenter_test.mm
                platform/CocoaQuickTerminalPanel_test.mm
                platform/CocoaSecureInput_test.mm
                platform/CocoaTaskbarProgressSink_test.mm
                platform/CocoaTitleBandMaterial_test.mm
                platform/CocoaUserNotificationCenter_test.mm
                platform/CocoaWindowFrame_test.mm
                platform/CocoaWindowResizeGrid_test.mm)
            set_target_properties(contour_gui_test PROPERTIES
                OBJCXX_STANDARD ${CMAKE_CXX_STANDARD}
                OBJCXX_STANDARD_REQUIRED ON)
            set_source_files_properties(
                platform/CocoaAppearanceSources_test.mm platform/CocoaGlobalHotkey_test.mm
                platform/CocoaKeyDelivery_test.mm platform/CocoaMenuBarIntegration_test.mm
                platform/CocoaNativeMenuPresenter_test.mm platform/CocoaQuickTerminalPanel_test.mm
                platform/CocoaSecureInput_test.mm
                platform/CocoaTaskbarProgressSink_test.mm platform/CocoaTitleBandMaterial_test.mm
                platform/CocoaUserNotificationCenter_test.mm platform/CocoaWindowFrame_test.mm
                PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        endif()
        if(UNIX AND NOT APPLE)
            # The adapter over libxkbcommon exists on these hosts only (input/CMakeLists.txt).
            target_sources(contour_gui_test PRIVATE input/XkbLiveKeymap_test.cpp)
        endif()
        if(CONTOUR_WITH_GPU_SELECTION)
            target_sources(contour_gui_test PRIVATE display/GraphicsDeviceSelector_test.cpp)
        endif()

        # The suite's heavyweight sources: every one whose compile peaks at 3 GB or more with GCC at -O2 -g, the flags
        # of CI's former RelWithDebInfo builds (they build Release, -O3, now), as the compiler's peak resident set
        # compiling each source alone. Measured with GCC 16.2.1 on 2026-10-30, over every source of src/contour: those listed here peak at 3.0 to 4.0 GB,
        # every other test source at 2.9 GB or less. TerminalSessionExtensions_test (2.9 GB) stays for the guest paths
        # only this library defines. The line was 2 GB until the window and session headers alone took a source that
        # includes them to 2.5 GB, which put 45 sources in the pool and made it the build's serial tail. One at a
        # time, beside three others of 3 GB or less, a 4-job build stays under 16 GB. Two sources that peaked at 10
        # and 11 GB outside the pool, MenuRouting_test and ChromeFocusController_test, did so for copy-assigning
        # Action variants; they move them in now. To re-measure, compile each source alone with the flags
        # compile_commands.json gives it, -O2 -g in place of the optimisation flags, and read the compiler's peak
        # (wait4's ru_maxrss).
        #
        # They compile in an object library of their own, in contour_heavy_compile_pool (see the top-level
        # CMakeLists.txt), as a pool is a target property before CMake 4.2 and CI has 3.31. A source listed
        # here is not listed in the suite's own sources.
        set(contour_gui_test_heavy_sources
            config/ConfigBlocksAndLinks_test.cpp
            display/DisplayRendering_test.cpp
            display/SettingsPreviewRendering_test.cpp
            remote/DaemonLink_test.cpp
            remote/NativeController_test.cpp
            remote/WindowSwitcher_test.cpp
            session/TerminalSessionBlocks_test.cpp
            session/TerminalSessionManager_test.cpp
            session/TerminalSessionPane_test.cpp
            session/TerminalSessionPermissions_test.cpp
            session/TerminalSessionView_test.cpp
            session/TerminalSession_test.cpp
            test/ChromeSnapshot_test.cpp
            test/QmlComponents_test.cpp
            test/QmlPaneCards_test.cpp
            test/SettingsPageQml_test.cpp
            window/AppMenuBar_test.cpp
            window/ChromeFocusController_test.cpp
            window/CloseQuestion_test.cpp
            window/MenuRouting_test.cpp
            window/MultiWindow_test.cpp
            window/WindowMenus_test.cpp
        )
        if(CONTOUR_EXTENSIONS)
            list(APPEND contour_gui_test_heavy_sources session/TerminalSessionExtensions_test.cpp)
        endif()
        add_library(contour_gui_test_heavy OBJECT ${contour_gui_test_heavy_sources}
            test/QmlComponentsTestSupport.hpp) # a header with QObjects, so AUTOMOC sees it
        # The chrome snapshots load the bundled fonts from the source tree, in every build type.
        target_compile_definitions(contour_gui_test_heavy PRIVATE CONTOUR_GUI_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
        # The end-to-end permission test runs a guest that runs a command; it exists where guests are built.
        if(CONTOUR_EXTENSIONS AND TARGET spawner_wasm)
            target_compile_definitions(contour_gui_test_heavy PRIVATE
                CONTOUR_TEST_SPAWNER_WASM="${CONTOUR_CARGO_TARGET_DIR}/${CONTOUR_WASM_TARGET}/release/spawner.wasm")
            add_dependencies(contour_gui_test_heavy spawner_wasm)
        endif()
        # The font test runs the echo guest, which describes the events it follows.
        if(CONTOUR_EXTENSIONS AND TARGET echo_wasm)
            target_compile_definitions(contour_gui_test_heavy PRIVATE
                CONTOUR_TEST_ECHO_WASM="${CONTOUR_CARGO_TARGET_DIR}/${CONTOUR_WASM_TARGET}/release/echo.wasm")
            add_dependencies(contour_gui_test_heavy echo_wasm)
        endif()
        if(CMAKE_GENERATOR MATCHES "Ninja")
            set_target_properties(contour_gui_test_heavy PROPERTIES JOB_POOL_COMPILE contour_heavy_compile_pool)
        endif()

        # Both are built alike: the same usage requirements, include path, options and moc.
        foreach(target IN ITEMS contour_gui_test contour_gui_test_heavy)
            set_target_properties(${target} PROPERTIES AUTOMOC ON)
            target_link_libraries(${target}
                PRIVATE
                contour_core
                core::net_tls # remote/NativeController_test serves TLS
                Qt6::Test
                Qt6::GuiPrivate # rhi/qrhi.h + qrhigles2_p.h for the end-to-end screenshot readback test
                Catch2::Catch2
            )
            target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
            if(NOT WIN32)
                target_compile_options(${target} PRIVATE -Wno-c2y-extensions)
            endif()
        endforeach()
        target_link_libraries(contour_gui_test PRIVATE contour_gui_test_heavy contour_test_trace)
        if(CONTOUR_EXTENSIONS)
            # The extensions ContourGuiApp runs in its tests run in this process, on WAMR's backend: a test
            # starts no extension host process.
            target_link_libraries(contour_gui_test PRIVATE vtextension_wamr)
        endif()

        # The QThread join forwarding, as for the executable itself (see contour_tsan_thread_join).
        if(TARGET contour_tsan_thread_join)
            target_link_libraries(contour_gui_test PRIVATE contour_tsan_thread_join)
        endif()

        # Windows found neither Qt6Test, the one Qt library `contour` does not link, nor the
        # offscreen QPA the registration below selects, so windeployqt's staging for the application
        # covers neither and the suite died in the loader before main(). The Windows plugin as well,
        # so that running the executable by hand needs no more than having built it.
        include(StageRuntimeDeps)
        contour_stage_runtime_dlls(contour_gui_test)
        contour_stage_qt_plugins(contour_gui_test platforms
                                 Qt6::QOffscreenIntegrationPlugin
                                 Qt6::QWindowsIntegrationPlugin)

        add_test(NAME contour_gui_test COMMAND contour_gui_test)

        # The offscreen QPA, because this suite constructs a QGuiApplication and its QML trees: without
        # it the run needs a real display and fails wherever there is none. It was passing only because
        # every invocation that mattered happened to export QT_QPA_PLATFORM by hand.
        #
        # LeakSanitizer is off for these four runs, and only for them. The system libraries' leaks are left out
        # of every report (cmake/lsan-suppressions.txt, docs/internals/sanitizers.md), but these suites still
        # end with indirect leaks inside Qt Quick's own grab paths, with no direct leak behind them: the
        # QQuickItemGrabResult that QQuickItem::grabToImage() creates (a reference cycle through its
        # QSharedPointer and signal connections), and the software renderer's QRasterPaintEngine and QImage
        # under QQuickWindow::grabWindow(), from the pixel checks in MainWindowQml_test, QmlPaneCards_test and
        # QmlComponents_test. Every assertion passes; the report alone fails the run. ASan proper stays on.
        #
        # A QML disk cache of this build tree's own. Qt's default is one per user and application name,
        # so every contour_gui_test on the machine -- across worktrees and build types -- shares one
        # cache, and a debug Qt has been seen to trip a V4 interpreter assert on the first run after a
        # fresh build (QTBUG-111385). And stderr for Qt's messages: on Windows they otherwise go to the
        # debugger, so a Qt assert that aborts a run under ctest names nothing.
        set(CONTOUR_QML_TEST_ENVIRONMENT
            "QML_DISK_CACHE_PATH=${CMAKE_CURRENT_BINARY_DIR}/qmlcache;QT_FORCE_STDERR_LOGGING=1")
        set_tests_properties(contour_gui_test
            PROPERTIES
                ENVIRONMENT
                    "QT_QPA_PLATFORM=offscreen;LSAN_OPTIONS=detect_leaks=0;${CONTOUR_QML_TEST_ENVIRONMENT}")

        # The chrome's QML once more under FluentWinUI3, the Fluent row's controls style. Qt resolves a style
        # once per process, so only a run of its own exercises it; test_main.cpp's run-wide gate then fails it
        # on any QML diagnostic the style raises against the hand-drawn chrome. Only this variant may skip: a
        # distribution's Qt need not package FluentWinUI3 (Ubuntu 26.04's does not), and test_main.cpp then
        # exits 77 (ControlsStyleMissingExitCode) before a test starts; not 4, Catch2's all-skipped code. The Contour styles below ship in this tree, so a missing one fails.
        add_test(NAME contour_gui_test_fluent COMMAND contour_gui_test "[contour][gui][qml]")
        set_tests_properties(contour_gui_test_fluent
            PROPERTIES
                SKIP_RETURN_CODE 77
                ENVIRONMENT
                    "CONTOUR_TEST_CONTROLS_STYLE=FluentWinUI3;QT_QPA_PLATFORM=offscreen;LSAN_OPTIONS=detect_leaks=0;${CONTOUR_QML_TEST_ENVIRONMENT}")

        # The QML suite again under the ContourLinux style, which production Linux runs every control
        # under: a QML warning that appears only under the style fails here rather than in front of a
        # user. A style is resolved once per process (test_main.cpp), hence a run of its own.
        add_test(NAME contour_gui_test_contourlinux
                 COMMAND $<TARGET_FILE:contour_gui_test> "[contour][gui][qml],[contourlinux],[headerbar]")
        set_tests_properties(contour_gui_test_contourlinux
            PROPERTIES
                ENVIRONMENT
                    "QT_QPA_PLATFORM=offscreen;LSAN_OPTIONS=detect_leaks=0;CONTOUR_TEST_CONTROLS_STYLE=ContourLinux;${CONTOUR_QML_TEST_ENVIRONMENT}")

        # And under ContourTui, the Terminal row's controls style: a style Qt resolves once per process, which
        # is how a control that states no implicit height (collapsing a header's window buttons to nothing)
        # shows up only here.
        add_test(NAME contour_gui_test_contourtui COMMAND contour_gui_test "[contour][gui][qml]")
        set_tests_properties(contour_gui_test_contourtui
            PROPERTIES
                ENVIRONMENT
                    "CONTOUR_TEST_CONTROLS_STYLE=ContourTui;QT_QPA_PLATFORM=offscreen;LSAN_OPTIONS=detect_leaks=0;${CONTOUR_QML_TEST_ENVIRONMENT}")

        # A budget of their own, over the presets' 10-minute default: on the Windows runner these four run
        # in parallel and each takes 8 to 10 minutes, so the slowest crossed 600 s on a busy runner and ctest
        # killed it mid-case -- a different "hung" case every time, though nothing hung. 20 minutes still
        # fails a real hang well inside the Test step's 30.
        set_tests_properties(contour_gui_test contour_gui_test_fluent contour_gui_test_contourlinux
                             contour_gui_test_contourtui PROPERTIES TIMEOUT 1200)

        if(WIN32)
            # Native HWND geometry cannot be exercised through the offscreen platform. Keep the
            # regular suite headless, and run the native cases separately on the Windows desktop.
            add_test(NAME contour_windows_native_test
                     COMMAND $<TARGET_FILE:contour_gui_test> "[native]")
            set_tests_properties(contour_windows_native_test
                PROPERTIES
                    ENVIRONMENT
                        "CONTOUR_TEST_DISPLAY=1;QT_QPA_PLATFORM=windows;QT_QUICK_BACKEND=software;${CONTOUR_QML_TEST_ENVIRONMENT}"
                    RUN_SERIAL TRUE
                    TIMEOUT 120
                    LABELS "native;windows")
            # The caption's hit test again at 150 %: Snap Layouts must trigger over the maximise button,
            # and nowhere else, after a move to a monitor of another scale.
            add_test(NAME contour_windows_native_scaled_test
                     COMMAND $<TARGET_FILE:contour_gui_test> "[win32][hittest]")
            set_tests_properties(contour_windows_native_scaled_test
                PROPERTIES
                    ENVIRONMENT
                        "CONTOUR_TEST_DISPLAY=1;QT_QPA_PLATFORM=windows;QT_QUICK_BACKEND=software;QT_SCALE_FACTOR=1.5;${CONTOUR_QML_TEST_ENVIRONMENT}"
                    RUN_SERIAL TRUE
                    TIMEOUT 120
                    LABELS "native;windows")
        endif()

        # Under ThreadSanitizer, ignore_noninstrumented_modules=1, for this suite only.
        #
        # Why: the distro Qt (and the glib and libdbus under it) is not instrumented, so its allocator and
        # teardown traffic shows as races the sanitizer cannot order. Qt hands memory between its threads
        # through synchronization it cannot see -- the futex-based QMutex and QSemaphore, QObject's
        # connection locks -- so a QDBusConnection hooking a receiver's destroyed() from its own thread,
        # the QML type loader's thread, the thread pool and QPainter's parallel span fills all read as
        # races. The option drops the memory accesses of interceptors those libraries call (malloc, free,
        # memcpy, ...) and keeps their mutex and condition-variable synchronization; Contour's own
        # accesses stay checked, in QThread::run(), QThreadPool tasks and queued slots alike.
        #
        # The blind spot: code that runs inside an interceptor called from uninstrumented code runs
        # unchecked -- the bodies of std::call_once and std::async through libstdc++, pthread_once and
        # qsort callbacks. A race planted in a std::call_once body or a std::async task goes unreported
        # here; one planted in QThread::run(), a QThreadPool task or a queued slot does not.
        #
        # So src/contour must not lean on this suite alone for races in such code: threaded logic that
        # runs in such bodies -- FontLocatorProvider's and SystemdScopePlacement's std::call_once, the
        # libssh2 initialisation in SshSession -- must have its races tested in an unsilenced module suite
        # (text_shaper_test, vtpty_test), not through contour_gui_test.
        set(CONTOUR_QML_TEST_TSAN_OPTIONS "TSAN_OPTIONS=string_append: ignore_noninstrumented_modules=1")
        # The style runs above are the same suite over the same uninstrumented Qt: under the Fluent style
        # alone, QPainter's parallel span fills (the popup shadow's mask) read as thousands of races.
        if(CONTOUR_SANITIZE STREQUAL "thread")
            set_property(TEST contour_gui_test contour_gui_test_fluent contour_gui_test_contourlinux
                              contour_gui_test_contourtui
                         APPEND PROPERTY ENVIRONMENT_MODIFICATION "${CONTOUR_QML_TEST_TSAN_OPTIONS}")
        endif()

        # The notification suite again, but against a session bus whose org.freedesktop.Notifications
        # is activatable and never answers -- a desktop with its notification daemon disabled, which
        # is what issue #2051 was reported from. It asserts a time budget rather than an output,
        # because the bug was not a wrong result but a 25-second wait per terminal session, paid on
        # the startup path before any window was mapped. Nothing else in the suite would notice a
        # synchronous D-Bus call coming back.
        #
        # Guarded on dbus-daemon: without it there is no way to stand up a wedged bus, and a machine
        # that lacks it simply does not run this one.
        find_program(DBUS_DAEMON_EXECUTABLE dbus-daemon)
        if(DBUS_DAEMON_EXECUTABLE AND NOT WIN32 AND NOT APPLE)
            add_test(NAME contour_notification_nonblocking
                     COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test/e2e/notification-nonblocking.sh
                             $<TARGET_FILE:contour_gui_test>)
            set_tests_properties(contour_notification_nonblocking
                PROPERTIES
                    ENVIRONMENT
                        "QT_QPA_PLATFORM=offscreen;${CONTOUR_QML_TEST_ENVIRONMENT}"
                    TIMEOUT 120
                    LABELS e2e)
            if(CONTOUR_SANITIZE STREQUAL "thread")
                set_property(TEST contour_notification_nonblocking APPEND PROPERTY ENVIRONMENT_MODIFICATION
                             "${CONTOUR_QML_TEST_TSAN_OPTIONS}")
            endif()
        else()
            message(STATUS "dbus-daemon not found: skipping contour_notification_nonblocking test")
        endif()

        # {{{ Offscreen end-to-end app runs
        # Each test boots the REAL contour binary headlessly (offscreen platform + software GL) and
        # exercises paths no unit test can construct: process entry, ContourGuiApp::run, PTY spawn,
        # the full scene-graph/RHI render loop, and clean teardown. They are the coverage source for
        # the not-headless-constructible stack (see scripts/coverage.sh) and double as lifecycle
        # smoke tests in every preset. Linux-only: they assume /bin/sh and the offscreen QPA.
        # No app run here reaches the machine's speech service, as contour_gui_test's test apps do not (see
        # AppFixture's defaultSpeech()): the real binary's synthesizer would connect to speech-dispatcher where
        # one runs, audibly, and under ThreadSanitizer libspeechd's event thread, which that uninstrumented library
        # starts and ends itself, finishes with the sanitizer's ignores still on: a fatal report, exit status 66.
        # An address nothing listens on makes the connection fail before that thread exists.
        set(CONTOUR_E2E_NO_SPEECH "SPEECHD_ADDRESS=unix_socket:/nonexistent/contour-e2e-speechd.sock")

        if(NOT WIN32 AND NOT APPLE)
            # The custom config drives non-default Config.cpp branches and the render paths behind
            # them (background image + blur, scrollbar, indicator status line). The image path must
            # be absolute (config paths resolve ~/variables only), hence the configured template.
            set(BACKGROUND_IMAGE_PATH "${CMAKE_SOURCE_DIR}/docs/screenshots/contour-font-ligatures.png")
            configure_file(test/e2e/coverage-config.yml.in
                           ${CMAKE_CURRENT_BINARY_DIR}/e2e/coverage-config.yml @ONLY)

            add_test(NAME contour_e2e_lifecycle
                COMMAND $<TARGET_FILE:contour>
                        daemon-mode in_process early-exit-threshold 0 execute sh -c "exit 0")
            add_test(NAME contour_e2e_vt_stream
                COMMAND $<TARGET_FILE:contour>
                        daemon-mode in_process early-exit-threshold 0
                        execute sh ${CMAKE_CURRENT_SOURCE_DIR}/test/e2e/vt-stream.sh)
            # NB: still no dump-state-at-exit e2e scenario. Two real bugs on that path were fixed
            # (dump ordering: inspect() now runs BEFORE the model prune that tears the display down;
            # and the stale QOpenGLContext gate that skipped the whole dump under the RHI render loop
            # was removed), but the screenshot half rides a deferred RHI offscreen readback that
            # only completes across scene-graph frames the offscreen platform does not schedule —
            # so the capture callback (which owns at-exit termination) never fires and the run hangs.
            # Driving that readback headlessly needs a render-loop change; tracked in ROADMAP.md.
            add_test(NAME contour_e2e_custom_config
                COMMAND $<TARGET_FILE:contour>
                        config ${CMAKE_CURRENT_BINARY_DIR}/e2e/coverage-config.yml
                        early-exit-threshold 0 execute sh -c "exit 0")
            # `setsid -w`, not a bare `sh`: the sweep runs `contour capture`, which reaches its terminal
            # peer by opening /dev/tty. That is the CONTROLLING terminal -- redirecting the script's
            # stdin/stdout does not detach from it -- so run from an interactive shell it drove the
            # developer's own terminal, right down to a permission prompt that could block the run. A
            # fresh session has no controlling terminal, which is both what the test means by "no terminal
            # peer" and what CI has anyway; -w propagates the exit status (bare setsid may fork and
            # return 0, which would make the test pass vacuously).
            add_test(NAME contour_e2e_cli
                COMMAND setsid -w sh ${CMAKE_CURRENT_SOURCE_DIR}/test/e2e/cli-surface.sh $<TARGET_FILE:contour>)
            # The only test that starts a real daemon. vthost_test drives runDaemon's internals
            # through injected sockets, which cannot reach the wiring between the CLI verb and the
            # daemon: argument validation, socket path derivation, SIGTERM handling, unlink-on-close.
            # `setsid -w` for the same reason as the sweep above -- a daemon must not inherit the
            # developer's controlling terminal.
            add_test(NAME contour_e2e_daemon
                COMMAND setsid -w sh ${CMAKE_CURRENT_SOURCE_DIR}/test/e2e/daemon-lifecycle.sh $<TARGET_FILE:contour>)
            # A client whose attach fails returns from the GUI verb before the event loop runs, with the QML
            # engine already built; it must still exit cleanly, the engine gone before QApplication.
            add_test(NAME contour_e2e_client_unreachable
                COMMAND setsid -w sh ${CMAKE_CURRENT_SOURCE_DIR}/test/e2e/client-unreachable.sh $<TARGET_FILE:contour>)
            # Where a launch hosts its sessions (`daemon.mode`): `required` ends it before any window, `auto`
            # falls back to in-process saying why, and `contour client --workspace` names a workspace the daemon
            # lacks. The default `in_process` is what every other app run here already covers.
            add_test(NAME contour_e2e_hosting
                COMMAND setsid -w sh ${CMAKE_CURRENT_SOURCE_DIR}/test/e2e/hosting.sh $<TARGET_FILE:contour>)
            # `contour connect`'s headless half: the target grammar's refusals and `--list [--json]`.
            add_test(NAME contour_e2e_connect
                COMMAND setsid -w sh ${CMAKE_CURRENT_SOURCE_DIR}/test/e2e/connect.sh $<TARGET_FILE:contour>)
            # `contour daemon --stdio`, the remote end of an ssh attach: stdout carries its preamble and
            # nothing else, not even a warning the configuration logs before logging is installed.
            add_test(NAME contour_e2e_stdio_relay
                COMMAND setsid -w sh ${CMAKE_CURRENT_SOURCE_DIR}/test/e2e/stdio-relay.sh $<TARGET_FILE:contour>)

            # A real `contour daemon --listen-tcp --auth keys` and a control client signing in with a key from an
            # ssh-agent: the options' wiring, the TLS fingerprint, the pin a first contact writes, and the
            # refusals. Skips (77) where the ssh tools are missing.
            add_test(NAME contour_e2e_tls_key_login
                COMMAND setsid -w sh ${CMAKE_CURRENT_SOURCE_DIR}/test/e2e/tls-key-login.sh $<TARGET_FILE:contour>)
            set_tests_properties(contour_e2e_tls_key_login PROPERTIES SKIP_RETURN_CODE 77)

            # LeakSanitizer checks the e2e app runs. Booting the real binary probes the audio, GPU and D-Bus
            # stacks, whose one-time allocations are freed, if at all, by the libraries' own atexit hooks after
            # LSan reports; those libraries are left out of the report by cmake/lsan-suppressions.txt, which an
            # ASan build compiles into the binary (docs/internals/sanitizers.md). A leak of ours still fails.
            set_tests_properties(
                contour_e2e_lifecycle contour_e2e_vt_stream
                contour_e2e_custom_config contour_e2e_cli contour_e2e_daemon
                contour_e2e_client_unreachable contour_e2e_hosting contour_e2e_stdio_relay contour_e2e_connect
                contour_e2e_tls_key_login
                PROPERTIES
                    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;LIBGL_ALWAYS_SOFTWARE=1;${CONTOUR_E2E_NO_SPEECH}"
                    TIMEOUT 120
                    RUN_SERIAL TRUE
                    LABELS e2e)
            # Also selectable with the daemon suites: `ctest -L daemon` must cover the feature
            # end to end, not just its unit layers.
            set_property(TEST contour_e2e_daemon contour_e2e_client_unreachable
                              contour_e2e_hosting contour_e2e_stdio_relay contour_e2e_tls_key_login
                         APPEND PROPERTY LABELS daemon)

            # Under ThreadSanitizer, the same ignore_noninstrumented_modules=1 as contour_gui_test, and
            # for the same reason: the application loads the same uninstrumented Qt, glib and libdbus,
            # plus Qt Multimedia's PulseAudio, whose allocator and teardown traffic between their own
            # threads shows as races the sanitizer cannot order. Contour's own accesses stay checked.
            # The same blind spot applies -- std::call_once and std::async bodies through libstdc++,
            # pthread_once and qsort callbacks run unchecked -- with the same consequence: threaded logic
            # in such bodies has its races tested in an unsilenced module suite, not through these runs.
            if(CONTOUR_SANITIZE STREQUAL "thread")
                set_property(TEST contour_e2e_lifecycle contour_e2e_vt_stream contour_e2e_custom_config
                                  contour_e2e_cli contour_e2e_daemon
                                  contour_e2e_client_unreachable contour_e2e_hosting contour_e2e_stdio_relay
                                  contour_e2e_connect
                             APPEND PROPERTY ENVIRONMENT_MODIFICATION "${CONTOUR_QML_TEST_TSAN_OPTIONS}")
            endif()
        endif()

        # {{{ The sidebar's workflows on a real X server (label e2e-display)
        # What the offscreen suites cannot run: the OS drag loop. Each case of sidebar-workflows.py starts its own
        # Xvfb (`-displayfd`, so it never takes a display someone else has), the minimal window manager beside
        # it, a private daemon and `contour client`, drives the window with xdotool's real pointer and keyboard
        # events, and asserts through the control API. One test per case, the cases listed by the script
        # itself so a new one is a function there and nothing here. Opt-in: they skip, saying so (exit 77),
        # unless CONTOUR_E2E_DISPLAY=1 is set (CI's e2e-display step sets it), and on a machine without Xvfb or
        # xdotool. LeakSanitizer is off for the reason given for the offscreen app runs above.
        if(NOT WIN32 AND NOT APPLE)
            find_package(Python3 COMPONENTS Interpreter QUIET)
        endif()
        if(NOT WIN32 AND NOT APPLE AND Python3_Interpreter_FOUND)
            set(_display_workflows ${CMAKE_CURRENT_SOURCE_DIR}/test/e2e/sidebar-workflows.py)
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_display_workflows})
            execute_process(COMMAND ${Python3_EXECUTABLE} -I ${_display_workflows} --list
                            OUTPUT_VARIABLE _display_cases OUTPUT_STRIP_TRAILING_WHITESPACE
                            RESULT_VARIABLE _display_list_status)
            if(NOT _display_list_status EQUAL 0)
                message(FATAL_ERROR "${_display_workflows} --list failed (${_display_list_status})")
            endif()
            string(REPLACE "\n" ";" _display_cases "${_display_cases}")
            foreach(_case IN LISTS _display_cases)
                add_test(NAME contour_e2e_display_${_case}
                         COMMAND setsid -w ${Python3_EXECUTABLE} -I ${_display_workflows} $<TARGET_FILE:contour>
                                 ${_case})
                set_tests_properties(contour_e2e_display_${_case}
                    PROPERTIES
                        TIMEOUT 300
                        RUN_SERIAL TRUE
                        SKIP_RETURN_CODE 77
                        LABELS e2e-display)
            endforeach()
        endif()
        # }}}

        # A real in-place daemon upgrade: the daemon re-execs itself while a program runs in a pane, and the
        # program, its screen (alternate screen, mouse modes, a kitty image), a non-default profile setting
        # and the counter it prints all come through; a configuration the new release cannot load refuses it,
        # and a reloaded one is carried over. On every host the live upgrade runs on, macOS among them: it
        # opens no window and drives only CLI verbs and a daemon, from a POSIX sh with no GNU tool. `setsid -w`
        # where there is one, for the same reason as contour_e2e_daemon's: a daemon must not inherit the
        # developer's controlling terminal. macOS ships no setsid(1); there the script runs as it is, its
        # daemon a background job of a non-interactive shell, which a terminal's ^C does not reach.
        if(UNIX)
            find_program(SETSID_EXECUTABLE setsid)
            set(_live_upgrade_launcher "")
            if(SETSID_EXECUTABLE)
                set(_live_upgrade_launcher ${SETSID_EXECUTABLE} -w)
            endif()
            add_test(NAME contour_e2e_daemon_live_upgrade
                COMMAND ${_live_upgrade_launcher} sh ${CMAKE_CURRENT_SOURCE_DIR}/test/e2e/daemon-live-upgrade.sh
                        $<TARGET_FILE:contour>)
            set_tests_properties(contour_e2e_daemon_live_upgrade
                PROPERTIES
                    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;LIBGL_ALWAYS_SOFTWARE=1;${CONTOUR_E2E_NO_SPEECH}"
                    TIMEOUT 120
                    RUN_SERIAL TRUE
                    LABELS "e2e;daemon")
            if(CONTOUR_SANITIZE STREQUAL "thread")
                set_property(TEST contour_e2e_daemon_live_upgrade
                             APPEND PROPERTY ENVIRONMENT_MODIFICATION "${CONTOUR_QML_TEST_TSAN_OPTIONS}")
            endif()

            # A real crash: the daemon its PTY keeper keeps is SIGKILLed twice, its configuration broken in
            # between, and the hosted program, its pane and its ids come through each restart.
            add_test(NAME contour_e2e_daemon_crash_recovery
                COMMAND ${_live_upgrade_launcher} sh ${CMAKE_CURRENT_SOURCE_DIR}/test/e2e/daemon-crash-recovery.sh
                        $<TARGET_FILE:contour>)
            set_tests_properties(contour_e2e_daemon_crash_recovery
                PROPERTIES
                    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;LIBGL_ALWAYS_SOFTWARE=1;${CONTOUR_E2E_NO_SPEECH};LSAN_OPTIONS=detect_leaks=0"
                    TIMEOUT 180
                    RUN_SERIAL TRUE
                    LABELS "e2e;daemon;keeper")
            if(CONTOUR_SANITIZE STREQUAL "thread")
                set_property(TEST contour_e2e_daemon_crash_recovery
                             APPEND PROPERTY ENVIRONMENT_MODIFICATION "${CONTOUR_QML_TEST_TSAN_OPTIONS}")
            endif()
        elseif(WIN32)
            # The same upgrade on Windows, where the daemon hands itself over to a successor process rather
            # than exec'ing in place: the daemon's pid changes and the program's does not. Windows PowerShell,
            # which every Windows has.
            add_test(NAME contour_e2e_daemon_live_upgrade
                COMMAND powershell.exe -NoProfile -ExecutionPolicy Bypass
                        -File ${CMAKE_CURRENT_SOURCE_DIR}/test/e2e/daemon-live-upgrade.ps1 $<TARGET_FILE:contour>)
            set_tests_properties(contour_e2e_daemon_live_upgrade
                PROPERTIES
                    ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
                    TIMEOUT 180
                    RUN_SERIAL TRUE
                    LABELS "e2e;daemon")
        endif()
        # }}}
    endif()
    # }}}
endif()
# }}}

# {{{ contour_application_restart: how the operating system starts the application again
# Qt-free, so that the decision (which command line a restart gets) is tested in contour_test, in a build
# without the GUI frontend too. The platform adapter is in contour_platform's care, which links this.
add_library(contour_application_restart STATIC
    platform/ApplicationRestart.cpp
    platform/ApplicationRestart.hpp
)
target_link_libraries(contour_application_restart PUBLIC core::base PRIVATE vtpty)
target_include_directories(contour_application_restart PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
# }}}

# {{{ contour_test: the Qt-free unit tests, in BOTH frontend configurations
# config/, command/ and cli/ link no Qt, so their tests need none either -- and a build configured
# without the GUI frontend has none to give them. That is how that configuration came to have no
# unit tests at all: every one of them lived in contour_gui_test, which needs a QGuiApplication.
#
# The Config_test*.cpp files stay with the GUI tests deliberately: besides the configuration model they also
# assert the Qt colour-scheme mapping and use qputenv, so they are not Qt-free however Qt-free the model is.
if(CONTOUR_TESTING)
    enable_testing()
    add_executable(contour_test
        test/core_test_main.cpp
        config/Actions_test.cpp
        config/BindingCollisions_test.cpp
        config/ChordParity_test.cpp
        session/DaemonCycle_test.cpp
        config/ChromeTokenGroups_test.cpp
        config/ControlsStyle_test.cpp
        config/ShellKind_test.cpp
        config/ExecutionPolicy_test.cpp
        config/DefaultBindings_test.cpp
        config/HighlightPair_test.cpp
        config/FileOpenerTemplate_test.cpp
        config/DaemonSettings_test.cpp
        config/QuickTerminalConfig_test.cpp
        config/DesktopButtonLayout_test.cpp
        config/ConfigSaveSettler_test.cpp
        config/GeneratedProfile_test.cpp
        config/GlobalOverrides_test.cpp
        config/GuiConfigStore_test.cpp
        config/SettingsEditSession_test.cpp
        config/GuiStateStore_test.cpp
        config/IndicatorTemplate_test.cpp
        config/HostUrl_test.cpp
        config/LaunchTarget_test.cpp
        config/LayoutBuilder_test.cpp
        config/NewDefaultsOffer_test.cpp
        config/OptionAsAlt_test.cpp
        config/PtyReadBufferSize_test.cpp
        config/ScrollBarMode_test.cpp
        config/TabBarMode_test.cpp
        geometry/SidebarGeometry_test.cpp
        config/TabStyle_test.cpp
        config/UiStyle_test.cpp
        config/WindowControlStyle_test.cpp
        test/ChromeSnapshotPlan_test.cpp
        command/BlockMenu_test.cpp
        command/CommandCatalog_test.cpp
        command/CommandPaletteTree_test.cpp
        command/CommandHistory_test.cpp
        command/ContextMenu_test.cpp
        command/FuzzyFilter_test.cpp
        command/MenuBarTable_test.cpp
        command/MenuTree_test.cpp
        command/Shortcut_test.cpp
        command/SidebarMenus_test.cpp
        command/SwitcherMenus_test.cpp
        command/TabMenus_test.cpp
        command/TitleBarContextMenu_test.cpp
        cli/AgentHookConfig_test.cpp
        cli/AgentIntegrations_test.cpp
        cli/AgentReport_test.cpp
        cli/AgentSkill_test.cpp
        cli/AgentRecord_test.cpp
        cli/AgentStats_test.cpp
        cli/AgentTranscript_test.cpp
        cli/BackgroundExecutor_test.cpp
        cli/McpCommand_test.cpp
        cli/McpScope_test.cpp
        cli/McpServer_test.cpp
        cli/McpTools_test.cpp
        cli/CaptureScreen_test.cpp
        cli/ContourApp_test.cpp
        cli/ControlVerbs_test.cpp
        cli/DaemonStart_test.cpp
        cli/KeeperVerb_test.cpp
        cli/DaemonVerbOptions_test.cpp
        cli/DaemonVerbs_test.cpp
        cli/ConnectList_test.cpp
        cli/ConnectProbe_test.cpp
        cli/DaemonDiscovery_test.cpp
        cli/NewDaemon_test.cpp
        cli/TerminalPinPrompt_test.cpp
        cli/WorkspaceListing_test.cpp
        cli/ClientAttach_test.cpp
        cli/Hosting_test.cpp
        command/LauncherEntries_test.cpp
        cli/HostTransport_test.cpp
        cli/LegacyArguments_test.cpp
        askpass/AskpassProtocol_test.cpp
        askpass/AskpassClient_test.cpp
        cli/CatImageArgs_test.cpp
        cli/ConfigProfileCatalog_test.cpp
        cli/ConfigReloadPoller_test.cpp
        cli/ShellIntegration_test.cpp
        cli/ShellIntegrationShells_test.cpp
        display/RedrawCoalescer_test.cpp
        session/SearchStatus_test.cpp
        session/PastePolicy_test.cpp
        session/PastePreview_test.cpp
        session/RestoreSummaryPolicy_test.cpp
        session/ScrollbarVisibility_test.cpp
        session/SizeIndicator_test.cpp
        session/ScreenshotFile_test.cpp
        session/CommandOutputFiles_test.cpp
        session/CommandBlockTooltip_test.cpp
        session/InProcessDirectory_test.cpp
        session/LocalFileAction_test.cpp
        session/EndReason_test.cpp
        platform/CaptionHitTest_test.cpp
        platform/ConsoleAttach_test.cpp
        platform/ApplicationRestart_test.cpp
        platform/SystemBackdrop_test.cpp
        platform/FinishNotification_test.cpp
        platform/AppBundle_test.cpp
        platform/UserNotificationCenter_test.cpp
        platform/PortalSettings_test.cpp
        platform/HotkeyKeys_test.cpp
        platform/NotificationOccasion_test.cpp
        platform/KeyEquivalentMatch_test.cpp
        platform/SecureInputGate_test.cpp
        platform/SessionVisibility_test.cpp
        window/ChromeFocus_test.cpp
        window/ChromeKeys_test.cpp
        window/HeldModifierReveal_test.cpp
        window/DragEndPolicy_test.cpp
        window/DropZonePolicy_test.cpp
        window/DroppedText_test.cpp
        window/TabBarDropPolicy_test.cpp
        window/FindBarPlacement_test.cpp
        window/LinkPillPlacement_test.cpp
        window/PaneHeaderPolicy_test.cpp
        window/PaneState_test.cpp
        window/HotkeyRefusals_test.cpp
        window/QuickTerminalPolicy_test.cpp
        window/WindowRole_test.cpp
        window/PalettePlacement_test.cpp
        window/SplitChrome_test.cpp
        window/ProgramStatusBadge_test.cpp
        window/RemoteChrome_test.cpp
        window/ServedChrome_test.cpp
        window/ScrollTicks_test.cpp
        window/TitleText_test.cpp
        window/SecureInputPolicy_test.cpp
        window/SecureLockPlacement_test.cpp
        window/HostChipState_test.cpp
        window/LocationChip_test.cpp
        window/TabAttention_test.cpp
        window/SidebarMenuState_test.cpp
        window/WorkspaceDirectory_test.cpp
        window/TabBadge_test.cpp
        window/TabIcon_test.cpp
        window/TabMarkPaint_test.cpp
        window/TabStripWindow_test.cpp
        window/StatusUrgency_test.cpp
        window/AttentionJump_test.cpp
        window/SidebarTree.cpp
        window/SidebarTree_test.cpp
        window/SidebarTabColor_test.cpp
        window/SidebarWorkspaceColor_test.cpp
        window/SwitcherStatus.cpp
        window/SwitcherStatus_test.cpp
        window/SwitcherRows.cpp
        window/SwitcherRows_test.cpp
        window/ExtensionRowsOf.cpp
        window/ExtensionRowsOf_test.cpp
        window/PickerAccessory_test.cpp
        window/SwitcherKeys_test.cpp
        window/SwitcherText.cpp
        window/SwitcherText_test.cpp
        window/SidebarDropPolicy_test.cpp
        window/SidebarSelection_test.cpp
        window/CloseDialogTable_test.cpp
        window/ClosePolicy_test.cpp
        window/SidebarToggle_test.cpp
        window/PopupAnchor_test.cpp
        window/Utf16Offsets_test.cpp
        window/ShellIntegrationOffer_test.cpp
        window/ShellInstallRows_test.cpp
        window/TaskbarAttentionTally_test.cpp
        platform/TaskbarOverlay_test.cpp
        window/NoticeQueue_test.cpp
        window/ToastPlacement_test.cpp
        window/SaveLayoutCheck_test.cpp
        window/ProfileRules_test.cpp
        window/SettingsControls_test.cpp
        window/SettingsSearch_test.cpp
        window/SettingsPlatformNotes_test.cpp
        window/SettingsIcons_test.cpp
        window/ColorContrastReadout_test.cpp
        window/SettingsSections_test.cpp
        window/HeaderBarLayout_test.cpp
        window/TabWellLayout_test.cpp
        window/TitleBandLayout_test.cpp
        window/TitleBandSurface_test.cpp
        window/TitleBandGeometry_test.cpp
        window/StickyHeaderPlacement_test.cpp
        window/StickyHeaderChrome_test.cpp
    )
    # vtbackend, deliberately: SearchStatus is a pure decision over vtbackend's SearchMatchTally,
    # ScreenshotFile one over its Screen, and FinishNotification one over its CommandBlockSummary; testing
    # them HERE rather than in contour_gui_test is what proves they need no Qt to reach.
    target_link_libraries(contour_test
        PRIVATE
        contour_application_restart
        contour_askpass
        contour_block_tooltip
        contour_command
        contour_inprocess_directory
        contour_command_output
        contour_cli
        contour_local_file
        vthost
        vtcontrol
        glaze::glaze
        vtbackend
        core::testing
        Catch2::Catch2
        contour_test_trace)
    target_include_directories(contour_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    # `contour api wit` must print the checked-in WIT package, and the exit statuses the docs list must be the
    # skill's; the tests compare against the files themselves.
    target_compile_definitions(contour_test PRIVATE
        CONTOUR_CONTROL_WIT="${PROJECT_SOURCE_DIR}/wit/control/world.wit"
        CONTOUR_CONTROL_API_DOC="${PROJECT_SOURCE_DIR}/docs/control-api.md"
        CONTOUR_CONFIG_TESTDATA="${CMAKE_CURRENT_SOURCE_DIR}/config/testdata"
        CONTOUR_AGENT_TRANSCRIPT_TESTDATA="${CMAKE_CURRENT_SOURCE_DIR}/cli/testdata/agent-transcript"
        # The pages an extension reads, printed by `contour agent transcript`: its goldens, read in place.
        CONTOUR_AGENT_TRANSCRIPT_CONTRACT="${PROJECT_SOURCE_DIR}/src/vtextension/contract/agent-transcript"
        CONTOUR_AGENT_STATS_TESTDATA="${CMAKE_CURRENT_SOURCE_DIR}/cli/testdata/agent-stats"
        # The reports an extension reads, printed by `contour agent stats`: its goldens, read in place.
        CONTOUR_AGENT_STATS_CONTRACT="${PROJECT_SOURCE_DIR}/src/vtextension/contract/agent-stats"
        # The records an extension hands `contour agent record`: each must append as the one compact line it is.
        CONTOUR_AGENT_RUNS_CONTRACT="${PROJECT_SOURCE_DIR}/src/vtextension/contract/agent-runs")
    # Real files: a directory (and, off Windows, a FIFO and a symbolic link) where a session log should be.
    target_sources(contour_test PRIVATE cli/SessionLogOpener_test.cpp)
    if(NOT WIN32)
        # Catch2's TEST_CASE expands __COUNTER__, which Clang flags as a C2y extension under -Werror.
        target_compile_options(contour_test PRIVATE -Wno-c2y-extensions)
    endif()
    if(CONTOUR_EXTENSIONS)
        target_sources(contour_test PRIVATE
            cli/DaemonExtensionWiring_test.cpp
            config/ExtensionDeclarations_test.cpp
        )
        # `contour daemon`'s extensions run in this process, on WAMR's backend: a test starts no extension host
        # process.
        target_link_libraries(contour_test PRIVATE contour_extensions vtextension_wamr)
    endif()
    add_test(NAME contour_test COMMAND contour_test)
    # The contour binary, for ShellIntegrationShells.profileLine: the profile line it tests asks that binary
    # for the script, as a user's profile asks the installed one. It links Qt, and a CI runner has no display
    # for it, so it runs offscreen.
    if(TARGET contour)
        set_property(TEST contour_test APPEND PROPERTY ENVIRONMENT
                     "CONTOUR_BINARY=$<TARGET_FILE:contour>" "QT_QPA_PLATFORM=offscreen")
    endif()
endif()
# }}}

# {{{ e2e: the CLI verb surface, in BOTH frontend configurations
# Deliberately outside the CONTOUR_FRONTEND_GUI block above: what this asserts is which verbs each
# configuration exposes, so it has to run in the configuration that has no GUI too -- that is the
# one where a missing guard shows up.
#
# A CMake script rather than a shell script (as the other e2e tests are), because it must also run
# on Windows, where `sh` is not available and where the daemon gets the least coverage otherwise.
if(CONTOUR_TESTING)
    # Registers one `cmake -P` end-to-end test against the built contour binary.
    #
    # The verdict is MARKER, not the exit code: `cmake -P` returns 0 even after message(FATAL_ERROR)
    # before CMake 3.31, so a failing assertion would otherwise pass silently. CONTOUR_BINARY is
    # passed for every such test, and QT_QPA_PLATFORM=offscreen set for every one: in a GUI build
    # these run the Qt-linked binary, and a CI runner has no display for it to fall back on.
    #
    # NAME   Test name, also naming test/e2e/<NAME>.cmake's sibling script via SCRIPT.
    # SCRIPT The script under test/e2e/ to run.
    # MARKER The success line the script prints last.
    # ARGS   Further `-D VAR=value` arguments, script-specific.
    function(contour_add_e2e_cmake_test)
        cmake_parse_arguments(E2E "" "NAME;SCRIPT;MARKER" "ARGS" ${ARGN})
        add_test(NAME ${E2E_NAME}
            COMMAND ${CMAKE_COMMAND}
                    -D "CONTOUR_BINARY=$<TARGET_FILE:contour>"
                    ${E2E_ARGS}
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/test/e2e/${E2E_SCRIPT})
        set_tests_properties(${E2E_NAME} PROPERTIES
            TIMEOUT 60
            LABELS e2e
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
            PASS_REGULAR_EXPRESSION "${E2E_MARKER}")
    endfunction()

    if(CONTOUR_FRONTEND_GUI)
        set(_frontend_kind "gui")
    else()
        set(_frontend_kind "headless")
    endif()
    contour_add_e2e_cmake_test(
        NAME contour_e2e_cli_verbs
        SCRIPT CliVerbs.cmake
        MARKER "cli-verbs: OK"
        ARGS -D "FRONTEND=${_frontend_kind}")

    # Registered outside the guard for the same reason: `generate integration` is a verb the GUI-less
    # build keeps, and its scripts are embedded by EmbedShellIntegration.cmake for both configurations.
    # The shells travel comma-separated: a ';' would split the list into arguments of its own on the
    # way through ARGS and add_test, leaving SHELLS the first shell alone.
    string(REPLACE ";" "," _shell_integration_shells "${CONTOUR_SHELL_INTEGRATION_SHELLS}")
    # What the Debian package carries, per configuration: the GUI one the desktop files, the GUI-less
    # one none of them and no Qt in its Depends. Read off the generated install rules and CPack config,
    # so it needs neither a package build nor dpkg; CI's daemon-package job installs the real .deb.
    if(UNIX AND NOT APPLE)
        # Which optional rules the install block emits, from the conditions that gate them there.
        set(_packaging_systemd OFF)
        if(LINUX AND CONTOUR_WITH_SYSTEMD AND NOT EXISTS "/.flatpak-info")
            set(_packaging_systemd ON)
        endif()
        set(_packaging_extensions OFF)
        if(CONTOUR_BUNDLED_EXTENSIONS)
            set(_packaging_extensions ON)
        endif()
        set(_packaging_terminfo OFF)
        if(CONTOUR_PACKAGE_TERMINFO)
            set(_packaging_terminfo ON)
        endif()
        add_test(NAME contour_e2e_packaging_rules
            COMMAND ${CMAKE_COMMAND}
                    -D "FRONTEND=${_frontend_kind}"
                    -D "WITH_SYSTEMD_UNITS=${_packaging_systemd}"
                    -D "WITH_EXTENSIONS=${_packaging_extensions}"
                    -D "WITH_TERMINFO=${_packaging_terminfo}"
                    -D "INSTALL_SCRIPT=${CMAKE_CURRENT_BINARY_DIR}/cmake_install.cmake"
                    -D "CPACK_CONFIG=${CMAKE_BINARY_DIR}/CPackConfig.cmake"
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/test/e2e/PackagingRules.cmake)
        set_tests_properties(contour_e2e_packaging_rules PROPERTIES
            TIMEOUT 60
            LABELS e2e
            PASS_REGULAR_EXPRESSION "packaging-rules: OK")
    endif()

    # The hook that lays signed files over CPack's staging directory, against hand-made staging trees. Pure CMake,
    # so it runs on every platform.
    add_test(NAME contour_e2e_signed_overlay
        COMMAND ${CMAKE_COMMAND}
                -D "HOOK=${PROJECT_SOURCE_DIR}/cmake/WindowsSignedOverlay.cmake"
                -D "WORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/signed-overlay-test"
                -P ${CMAKE_CURRENT_SOURCE_DIR}/test/e2e/SignedOverlay.cmake)
    set_tests_properties(contour_e2e_signed_overlay PROPERTIES
        TIMEOUT 60
        LABELS e2e
        PASS_REGULAR_EXPRESSION "signed-overlay: OK")

    contour_add_e2e_cmake_test(
        NAME contour_e2e_shell_integration
        SCRIPT ShellIntegration.cmake
        MARKER "shell-integration: OK"
        ARGS -D "SHELLS=${_shell_integration_shells}"
             -D "SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/cli"
             -D "WORK_DIR=${CMAKE_CURRENT_BINARY_DIR}")

    # The application manifest (packaging/contour.manifest), read back out of the built contour.exe as
    # Windows reads it. Its own executable, so that building the unit tests does not build the application.
    if(WIN32)
        add_executable(contour_manifest_test
            test/core_test_main.cpp test/ApplicationManifest_test.cpp test/VersionInfo_test.cpp)
        target_link_libraries(contour_manifest_test PRIVATE core::base core::testing Catch2::Catch2 contour_test_trace vtpty)
        target_link_libraries(contour_manifest_test PRIVATE version)
        target_compile_definitions(contour_manifest_test PRIVATE
            CONTOUR_BINARY="$<TARGET_FILE:contour>"
            CONTOUR_EXPECTED_FILE_VERSION="${CONTOUR_FILE_VERSION}"
            CONTOUR_EXPECTED_PRODUCT_VERSION="${CONTOUR_VERSION_STRING}")
        add_dependencies(contour_manifest_test contour)
        add_test(NAME contour_e2e_manifest COMMAND contour_manifest_test)
        set_tests_properties(contour_e2e_manifest PROPERTIES LABELS e2e)

        # The self-test of Windows code signing (scripts/windows-signing): the signer table's rules, which signer a
        # build uses, command lines, portable-executable detection, the manifest, signing and verifying with a
        # throwaway certificate (no key is left in the user's profile), and, where a timestamp server answers (always
        # on CI), the cases that need one and every pinned tool starting. PowerShell 7. Its fixtures go in this
        # directory, not beside contour.exe, whose directory is packaged whole.
        find_program(CONTOUR_PWSH_EXECUTABLE pwsh)
        if(CONTOUR_PWSH_EXECUTABLE)
            add_test(NAME contour_windows_signing
                COMMAND ${CONTOUR_PWSH_EXECUTABLE} -NoProfile -NonInteractive
                    -File ${PROJECT_SOURCE_DIR}/scripts/windows-signing/Test-WindowsSigning.ps1
                    -UnsignedPe $<TARGET_FILE:contour>
                    -WorkDirectory ${CMAKE_CURRENT_BINARY_DIR}/windows-signing-test)
            set_tests_properties(contour_windows_signing PROPERTIES
                TIMEOUT 300
                LABELS packaging
                PASS_REGULAR_EXPRESSION "windows-signing: OK")
        else()
            message(WARNING "pwsh (PowerShell 7) not found: the test contour_windows_signing is not registered")
        endif()

        # Needs the GUI frontend: it runs the application and waits for its window.
        if(CONTOUR_FRONTEND_GUI)
            # Restart Manager closing a running Contour and starting it again, as Windows Installer does to
            # replace it. Opens a real window briefly, so it needs the desktop and runs alone.
            add_executable(contour_restart_manager_test test/core_test_main.cpp test/RestartManager_test.cpp)
            target_link_libraries(contour_restart_manager_test PRIVATE
                core::base core::testing Catch2::Catch2 contour_test_trace rstrtmgr vtpty)
            target_compile_definitions(contour_restart_manager_test PRIVATE
                CONTOUR_BINARY="$<TARGET_FILE:contour>")
            add_dependencies(contour_restart_manager_test contour)
            add_test(NAME contour_e2e_restart_manager COMMAND contour_restart_manager_test)
            set_tests_properties(contour_e2e_restart_manager PROPERTIES LABELS e2e RUN_SERIAL TRUE TIMEOUT 120)
        endif()

        # The Windows installers' scope table: each row's upgrade code, package file and extra source, and
        # that a misspelt scope stops the packaging. Read off the generated CPack config, so it builds nothing.
        contour_add_e2e_cmake_test(
            NAME contour_e2e_wix_scope
            SCRIPT WixScope.cmake
            MARKER "wix-scope: OK"
            ARGS -D "CPACK_CONFIG=${CMAKE_BINARY_DIR}/CPackConfig.cmake"
                 -D "SCOPE_SCRIPT=${PROJECT_SOURCE_DIR}/cmake/CPackWixScope.cmake")
    endif()
endif()
# }}}

# {{{ Build terminfo file
if(NOT(WIN32) AND CONTOUR_PACKAGE_TERMINFO)
    set(terminfo_file "contour.terminfo")
    set(terminfo_basedir "${CMAKE_CURRENT_BINARY_DIR}/terminfo")
    set_source_files_properties("${terminfo_file}" PROPERTIES GENERATED TRUE)
    find_program(TIC tic REQUIRED)
    if(${TIC-NOTFOUND})
        message(FATAL_ERROR "Executable tic not found.")
    else()
        message(STATUS "Executable tic found (${TIC}).")
    endif()
    set(terminfo_generate contour generate terminfo to ${terminfo_file})
    if(CONTOUR_CODE_COVERAGE_ENABLED)
        # This step runs the instrumented contour, which on exit merges its counters into the build tree's .gcda
        # files. Once a source has changed they are stale, and the coverage runtime, which trusts a stale file's
        # layout, may read past its end: the step died of SIGSEGV and failed the build. Its counters go to a
        # directory of their own instead, emptied first; this run is no coverage anyone measures.
        set(terminfo_counters "${CMAKE_CURRENT_BINARY_DIR}/terminfo-gcov")
        set(terminfo_generate
            ${CMAKE_COMMAND} -E rm -rf "${terminfo_counters}" &&
            ${CMAKE_COMMAND} -E env "GCOV_PREFIX=${terminfo_counters}"
                $<TARGET_FILE:contour> generate terminfo to ${terminfo_file})
    endif()
    add_custom_command(
        TARGET contour POST_BUILD
        WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
        COMMAND ${terminfo_generate} && ${TIC} -x -o "${terminfo_basedir}" "${terminfo_file}"
        COMMENT "Compiling ${terminfo_file}"
        BYPRODUCTS "${terminfo_file}"
        VERBATIM
    )
endif()
# }}}

# ====================================================================================
# INSTALLER
# ====================================================================================

set(CMAKE_INSTALL_DEFAULT_COMPONENT_NAME "contour")

# {{{ macOS signing and notarization settings
# Declared here rather than next to their use in the install() rules below, because the
# CPack block needs them too and CMake reads this file top to bottom.
if(APPLE)
    # "-" is an ad-hoc signature: enough to run locally, not enough to distribute.
    # A release build passes the Developer ID; see cmake/presets/os-macos.json.
    #
    # Declared for every macOS build rather than only for bundle ones, because every macOS preset
    # sets it: a cache entry no target reads is merely unused, but one the project never declares is
    # reported back to the user as a variable they got wrong.
    set(CODE_SIGN_CERTIFICATE_ID "-" CACHE STRING "macOS code signing identity, or '-' for ad-hoc")
endif()

if(CONTOUR_MACOS_APP_BUNDLE)
    option(CONTOUR_MACOS_NOTARIZE "Submit the macOS disk image to Apple's notary service" OFF)
    # A second Apple round trip, so that the app dragged out of the image carries its own
    # ticket and launches offline. Worth its minute on something users download; not worth
    # paying on every push. @see cmake/MacOSNotarizeApp.cmake
    option(CONTOUR_MACOS_STAPLE_APP "Also notarize and staple the app inside the image" OFF)
    set(CONTOUR_MACOS_NOTARY_PROFILE "contour-notary" CACHE STRING
        "notarytool keychain profile (see `xcrun notarytool store-credentials`)")

    # The oldest macOS the produced .dmg promises to run on, checked against what the
    # bundled binaries actually demand. Empty means "report the floor, do not enforce it",
    # which is right for a dev machine -- the floor there is whatever the developer's
    # Homebrew bottles were built for and is nobody's promise. A release build sets it, so
    # that an artifact users cannot launch fails the build instead of reaching them.
    set(CONTOUR_MACOS_MIN_SUPPORTED "" CACHE STRING
        "Oldest macOS the package must run on, e.g. 15.0 (empty: report only)")

    # Notarizing an ad-hoc-signed app is rejected by Apple, but only after a multi-minute
    # wait -- so reject the combination here instead.
    if((CONTOUR_MACOS_NOTARIZE OR CONTOUR_MACOS_STAPLE_APP)
       AND CODE_SIGN_CERTIFICATE_ID STREQUAL "-")
        message(FATAL_ERROR
            "CONTOUR_MACOS_NOTARIZE requires a real CODE_SIGN_CERTIFICATE_ID; "
            "Apple rejects ad-hoc signatures. Set a Developer ID identity, or turn "
            "notarization off.")
    endif()

    set(CONTOUR_MACOS_BUNDLE_SCRIPT "${CMAKE_SOURCE_DIR}/scripts/macos-bundle.py")

    # REQUIRED, unlike the QUIET lookup at the top level: scripts/macos-bundle.py is what
    # verifies, signs and notarizes the bundle, so without an interpreter there is no way
    # to produce a distributable artifact at all. Failing at configure time beats failing
    # halfway through an install.
    if(CONTOUR_MACOS_DEPLOY)
        find_package(Python3 COMPONENTS Interpreter REQUIRED)
    endif()
endif()
# }}}

# {{{ CPACK variable definitions
if(NOT(CPACK_GENERATOR))
    # A disk image is a way to hand someone an app to drag into /Applications; without a bundle to
    # put in it there is nothing to drag, so a GUI-less macOS build falls through to CPack's own
    # default (a tarball) like any other Unix CLI tool.
    if(CONTOUR_MACOS_APP_BUNDLE AND CONTOUR_MACOS_DEPLOY)
        set(CPACK_GENERATOR DragNDrop)
    elseif(WIN32)
        set(CPACK_GENERATOR WIX ZIP)
    endif()
endif()

set(CPACK_PACKAGE_NAME "Contour")
# The publisher Add/Remove Programs shows (WiX's Manufacturer), and the name CPack's own registry key
# paths (Software\<vendor>\...) are built from.
set(CPACK_PACKAGE_VENDOR "Contour Terminal")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "`contour` is a modern terminal emulator, for everyday use.")
set(CPACK_PACKAGE_CONTACT "Christian Parpart <christian@parpart.family>")
if(WIN32)
    # XXX: WIX does only allow x.x.x.x patterns.
    set(CPACK_PACKAGE_VERSION "${CONTOUR_VERSION}")
else()
    set(CPACK_PACKAGE_VERSION "${CONTOUR_VERSION_STRING}")
endif()
# No CPACK_PACKAGE_EXECUTABLES: it would make CPack author the Start menu shortcut, with a component the two
# installers share; the scope source authors it (see wix_scope.wxs).
set(CPACK_PACKAGE_ICON "${CMAKE_CURRENT_SOURCE_DIR}/res/images/contour-logo.ico")
#TODO: set(CPACK_PACKAGE_DESCRIPTION_FILE "${CMAKE_SOURCE_DIR}/README.md")
#TODO: set(CPACK_WIX_UI_DIALOG "${CMAKE_CURRENT_SOURCE_DIR}/res/images/contour-logo-256.png")
#TODO: set(CPACK_WIX_UI_BANNER "${CMAKE_CURRENT_SOURCE_DIR}/res/images/contour-logo-256.png")
set(CPACK_RESOURCE_FILE_README "${CMAKE_SOURCE_DIR}/README.md")
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_SOURCE_DIR}/LICENSE.txt")
set(CPACK_WIX_VERSION 4)
if(WIN32)
    # The Windows installers, one per install scope, from one table. CPACK_CONTOUR_WIX_SCOPE (default
    # perMachine; the package preset msvc-release-user selects perUser) picks the row;
    # cmake/CPackWixScope.cmake, which CPack runs at package time, copies it into the CPACK_WIX_* variables
    # CPack reads. A new scope is a new row here, and a branch in the WiX source for what differs.
    #   UPGRADE_GUID  Must stay constant to allow upgrades from previous versions, and differ between scopes:
    #                 the two installers are different products. The ProductCode is deliberately left to CPack,
    #                 which generates a new one per package: every build, including two of the same release, is
    #                 then a major upgrade of the installed one. (Windows Installer ignores the fourth field of
    #                 the version, the CI run number, so the version cannot tell two builds of a release apart.)
    #   FILE_SUFFIX   Appended to the package's file name.
    #   INSTALL_DIRECTORY  Where the installation goes below the scope's base folder (Program Files, or the
    #                 user's Local AppData): a '/' nests. The per-user one is Programs/Contour, as other
    #                 per-user applications are, never the Local AppData folder itself, which holds Contour's
    #                 own state.
    # The WiX source all scopes share (wix_scope.wxs) takes the scope's name from the build, as ContourScope.
    set(CPACK_CONTOUR_WIX_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/packaging/wix_scope.wxs")
    set(CPACK_CONTOUR_WIX_SCOPES perMachine perUser)
    set(CPACK_CONTOUR_WIX_perMachine_UPGRADE_GUID "0E736497-2B72-4117-95E9-54EC6D000000")
    set(CPACK_CONTOUR_WIX_perMachine_FILE_SUFFIX "")
    set(CPACK_CONTOUR_WIX_perMachine_INSTALL_DIRECTORY "Contour")
    set(CPACK_CONTOUR_WIX_perUser_UPGRADE_GUID "AFF353C7-C33A-474C-B9C7-EDD160677BC9")
    set(CPACK_CONTOUR_WIX_perUser_FILE_SUFFIX "-user")
    set(CPACK_CONTOUR_WIX_perUser_INSTALL_DIRECTORY "Programs/Contour")
    set(CPACK_PROJECT_CONFIG_FILE "${PROJECT_SOURCE_DIR}/cmake/CPackWixScope.cmake")
    set(CPACK_WIX_PATCH_FILE "${CMAKE_CURRENT_SOURCE_DIR}/packaging/wix_patch.xml")
    # Lays the signed files over CPack's staging directory when the Windows job passes a signing manifest
    # (-D CPACK_CONTOUR_SIGNING_MANIFEST=...); without one the hook does nothing. See scripts/sign-windows.ps1 and
    # docs/internals/release-signing.md.
    list(APPEND CPACK_PRE_BUILD_SCRIPTS "${CMAKE_SOURCE_DIR}/cmake/WindowsSignedOverlay.cmake")
    set(CPACK_WIX_PROPERTY_WIXUI_EXITDIALOGOPTIONALCHECKBOXTEXT "Launch Contour")
    # What Add/Remove Programs shows for the entry: its icon and the links beside it.
    set(CPACK_WIX_PRODUCT_ICON "${CMAKE_CURRENT_SOURCE_DIR}/res/images/contour-logo.ico")
    set(CPACK_WIX_PROPERTY_ARPURLINFOABOUT "https://contour-terminal.org/")
    set(CPACK_WIX_PROPERTY_ARPHELPLINK "https://github.com/contour-terminal/contour/issues")
    set(CPACK_WIX_PROPERTY_ARPURLUPDATEINFO "https://github.com/contour-terminal/contour/releases")
endif()
if(CONTOUR_MACOS_APP_BUNDLE AND CONTOUR_MACOS_DEPLOY)
    set(CPACK_PACKAGE_ICON "${CMAKE_CURRENT_SOURCE_DIR}/res/images/contour-logo.icns")
    set(CPACK_DMG_VOLUME_NAME "Contour")

    # The disk image needs its own signature and its own notarization ticket: CPack
    # assembles it *after* install(), so the signature the install step applies to
    # contour.app does not cover the .dmg wrapping it. Both hooks read the settings
    # below out of the CPack config, hence the CPACK_-prefixed names.
    set(CPACK_CONTOUR_CODE_SIGN_IDENTITY "${CODE_SIGN_CERTIFICATE_ID}")
    set(CPACK_CONTOUR_NOTARIZE "${CONTOUR_MACOS_NOTARIZE}")
    set(CPACK_CONTOUR_STAPLE_APP "${CONTOUR_MACOS_STAPLE_APP}")
    set(CPACK_CONTOUR_NOTARY_PROFILE "${CONTOUR_MACOS_NOTARY_PROFILE}")
    set(CPACK_CONTOUR_BUNDLE_SCRIPT "${CONTOUR_MACOS_BUNDLE_SCRIPT}")
    set(CPACK_CONTOUR_PYTHON "${Python3_EXECUTABLE}")
    # Runs on the staged bundle before hdiutil, so the ticket ends up inside the image.
    set(CPACK_PRE_BUILD_SCRIPTS "${CMAKE_SOURCE_DIR}/cmake/MacOSNotarizeApp.cmake")
    # Runs on the finished .dmg.
    set(CPACK_POST_BUILD_SCRIPTS "${CMAKE_SOURCE_DIR}/cmake/MacOSSignDmg.cmake")
endif()
# }}}

# {{{ Bundled status-line extensions
# Installs each bundled extension as <destination>/<name>.wasm, which is where
# vtextension::bundledExtensionDirectories() looks for it on the platform. Nothing is loaded for being
# installed: a profile names the extensions it runs.
function(contour_install_bundled_extensions destination)
    foreach(_name _module IN ZIP_LISTS CONTOUR_BUNDLED_EXTENSIONS CONTOUR_BUNDLED_EXTENSION_MODULES)
        install(FILES "${_module}" DESTINATION "${destination}" RENAME "${_name}.wasm")
    endforeach()
endfunction()
if(TARGET contour_bundled_extensions)
    # Building contour builds what installing it installs, also when only the contour target is built.
    add_dependencies(contour contour_bundled_extensions)
endif()
# }}}

# {{{ Qt bundle installation helpers
set(INSTALLED_QT_VERSION 6)
function(_qt_get_plugin_name_with_version target out_var)
    string(REGEX REPLACE "^Qt::(.+)" "Qt${INSTALLED_QT_VERSION}::\\1" qt_plugin_with_version "${target}")
    if(TARGET "${qt_plugin_with_version}")
        set("${out_var}" "${qt_plugin_with_version}" PARENT_SCOPE)
    else()
        set("${out_var}" "" PARENT_SCOPE)
    endif()
endfunction()
# }}}

# The Nerd Fonts symbols font (cmake/NerdFontSymbols.cmake) and the emoji font (cmake/BundledEmojiFont.cmake)
# sit where bundledFontDirectories() looks for the fonts shipped with the application: beside the executable,
# in the same relative place they will be installed to. A build tree that was never installed is staged there
# too, so a developer build and the tests find them. The emoji font goes BESIDE the fonts directory, in
# emoji-font/, not into it: the startup registration hands the fonts directory to fontconfig, which scans it
# recursively, and only the emoji font's locator is to find it (text::bundledEmojiFontPath).
if(CONTOUR_MACOS_APP_BUNDLE)
    set(_contour_staged_fonts "$<TARGET_FILE_DIR:contour>/../Resources/fonts")
else()
    set(_contour_staged_fonts "$<TARGET_FILE_DIR:contour>/../share/contour/fonts")
endif()
if(CONTOUR_NERD_FONT_SYMBOLS_DIR)
    add_custom_command(TARGET contour POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CONTOUR_NERD_FONT_SYMBOLS_DIR}" "${_contour_staged_fonts}"
        COMMENT "Staging the Nerd Fonts symbols font")
endif()
if(CONTOUR_EMOJI_FONT_DIR)
    add_custom_command(TARGET contour POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CONTOUR_EMOJI_FONT_DIR}" "${_contour_staged_fonts}/../emoji-font"
        COMMENT "Staging the bundled emoji font")
endif()

if(WIN32)
    install(TARGETS contour DESTINATION bin)
    if(MSVC)
        # The toolset's redistributable runtime (vcruntime140, vcruntime140_1, msvcp140), app-local beside
        # contour.exe, so Contour starts on a machine that never installed the VC++ Redistributable. The
        # Universal CRT is left out: Windows 10 and later carry it. A GUI-less build needs it too, and the
        # daemon's staged image copies bin/ whole. Only on a Windows host: the module locates Visual Studio
        # through queries that fail elsewhere, as in a cross build from Linux, which installs nothing.
        if(CMAKE_HOST_WIN32)
            set(CMAKE_INSTALL_SYSTEM_RUNTIME_DESTINATION bin)
            set(CMAKE_INSTALL_UCRT_LIBRARIES OFF)
            include(InstallRequiredSystemLibraries)
        endif()
    endif()
    if(CONTOUR_NERD_FONT_SYMBOLS_DIR)
        install(DIRECTORY "${CONTOUR_NERD_FONT_SYMBOLS_DIR}/" DESTINATION "share/contour/fonts")
    endif()
    if(CONTOUR_EMOJI_FONT_DIR)
        install(DIRECTORY "${CONTOUR_EMOJI_FONT_DIR}/" DESTINATION "share/contour/emoji-font")
    endif()
    contour_install_bundled_extensions("share/contour/extensions")
    # windeployqt stages the Qt runtime beside the executable, and the directory install below exists
    # to pick that staging up. Both are gated, because a GUI-less build links no Qt: there would be
    # nothing to deploy, DeployQt.cmake's find_package(Qt6Core REQUIRED) would put Qt back in the way
    # of the one configuration whose point is not to need it, and what remains to install is the
    # single command-line executable already installed above. This is the Windows twin of the
    # app-bundle gate that CONTOUR_MACOS_APP_BUNDLE makes below.
    if(CONTOUR_FRONTEND_GUI)
        include(DeployQt)
        windeployqt(contour)
        # bin/ is every target's output directory, so beside windeployqt's staging it holds the test suites,
        # their helpers and the developer tools -- built there to run beside the staged conpty.dll -- and the
        # .ilk an incremental link leaves beside each. No executable is taken from it: the ones that ship are
        # installed by rules of their own (contour above, OpenConsole.exe in src/vtpty). This matters beyond
        # the package's size: the first daemon start copies the whole of bin/ (vthost::stagingPlan).
        install(
            DIRECTORY "$<TARGET_FILE_DIR:contour>/"
            DESTINATION "bin"
            USE_SOURCE_PERMISSIONS
            FILES_MATCHING
                PATTERN "CMakeFiles" EXCLUDE
                PATTERN "*_autogen" EXCLUDE
                PATTERN "*.h" EXCLUDE
                PATTERN "*.pdb" EXCLUDE
                PATTERN "*.exe" EXCLUDE
                PATTERN "*.ilk" EXCLUDE
                # Staged for contour_gui_test (contour_stage_runtime_dlls); contour links no Qt Test.
                PATTERN "Qt6Test.dll" EXCLUDE
                # Likewise the offscreen QPA plugin: only the tests select it.
                PATTERN "qoffscreen.dll" EXCLUDE
                PATTERN "*"
        )
    else()
        # A GUI-less contour.exe links no Qt, so there is nothing to deploy, but it still imports the DLLs vcpkg's
        # dynamic triplet builds its libraries as (yaml-cpp, OpenSSL, libssh2, zlib, libpng), staged beside it.
        # Only the DLLs of bin/ are installed: no test suite, helper or developer tool is.
        install(
            DIRECTORY "$<TARGET_FILE_DIR:contour>/"
            DESTINATION "bin"
            FILES_MATCHING
                PATTERN "*.dll"
        )
    endif()
elseif(CONTOUR_MACOS_APP_BUNDLE)
    # See: https://stackoverflow.com/questions/35612687/cmake-macos-x-bundle-with-bundleutiliies-for-qt-application/48035834#48035834
    set(APP_NAME contour)
    set(App_Contents "${APP_NAME}.app/Contents")
    set(INSTALL_RUNTIME_DIR "${App_Contents}/MacOS")
    set(INSTALL_CMAKE_DIR "${App_Contents}/Resources")

    # Install application icon
    install(FILES "res/images/contour-logo.icns" DESTINATION "${INSTALL_CMAKE_DIR}" RENAME "contour.icns")
    install(DIRECTORY "${terminfo_basedir}" DESTINATION "${INSTALL_CMAKE_DIR}")
    install(DIRECTORY "cli/shell-integration" DESTINATION "${INSTALL_CMAKE_DIR}")
    # JetBrains Mono (SIL OFL 1.1), registered with CoreText at startup. The file names contain brackets,
    # which install(DIRECTORY ... FILES_MATCHING) would read as globs, so the directory is copied whole.
    install(DIRECTORY "res/fonts/" DESTINATION "${INSTALL_CMAKE_DIR}/fonts" PATTERN "README.md" EXCLUDE)
    if(CONTOUR_NERD_FONT_SYMBOLS_DIR)
        install(DIRECTORY "${CONTOUR_NERD_FONT_SYMBOLS_DIR}/" DESTINATION "${INSTALL_CMAKE_DIR}/fonts")
    endif()
    if(CONTOUR_EMOJI_FONT_DIR)
        install(DIRECTORY "${CONTOUR_EMOJI_FONT_DIR}/" DESTINATION "${INSTALL_CMAKE_DIR}/emoji-font")
    endif()
    # Before the deployment step below, which signs the bundle with them inside.
    contour_install_bundled_extensions("${INSTALL_CMAKE_DIR}/extensions")

    # add_custom_target(Docs SOURCES README.md LICENSE.txt)
    # TODO: install(TARGETS Docs ...)

    # Destination paths below are relative to ${CMAKE_INSTALL_PREFIX}
    install(TARGETS ${APP_NAME}
        BUNDLE DESTINATION . COMPONENT Runtime
        RUNTIME DESTINATION "${INSTALL_RUNTIME_DIR}" COMPONENT Runtime
    )

    if(CONTOUR_MACOS_DEPLOY)
        include(DeployQt)
        get_filename_component(_macdeployqt_path "${MACDEPLOYQT_EXECUTABLE}" PATH)
        message(STATUS "macdeployqt location: ${MACDEPLOYQT_EXECUTABLE}")

        # Applied to contour.app only, never to nested code -- entitlements belong to the
        # outermost signature. Both keys it contains relax hardened-runtime restrictions:
        # allow-jit for the QML engine's V4 JIT (MAP_JIT), and disable-library-validation as
        # insurance for Qt plugin loading. The file itself carries no comments explaining
        # this, because the kernel's entitlements parser (AMFI) rejects XML comments outright;
        # docs/internals/macos-code-signing.md has the reasoning.
        set(_entitlements "${CMAKE_SOURCE_DIR}/support/macOS/entitlements.plist")
        # The bundled extension host is signed by the engine it runs on: on a compiling one with the one
        # entitlement its compiled code needs, on an interpreting one with none (NESTED_ENTITLEMENTS in
        # scripts/macos-bundle.py).
        set(_sign_helper_args)
        # The executables inside the bundle besides contour itself. macdeployqt deploys and rewrites the
        # libraries of the main executable alone; every helper must be named to it, or the helper keeps
        # resolving its @rpath libraries through the build machine's vcpkg tree.
        set(_bundle_helpers)
        if(TARGET contour-extension-host)
            set(_sign_helper_args --helper-engine "${CONTOUR_WASM_RUNTIME}")
            list(APPEND _bundle_helpers "Contents/Helpers/contour-extension-host")
        endif()

        # Deploy, drop the plugins that cannot load, prove the result is self-contained,
        # then sign it -- in that order, and with every step fatal on failure. macdeployqt
        # reports unresolvable frameworks on stderr but still exits 0, so without the verify
        # step a bundle missing half its Qt frameworks used to sail through the build and
        # fail on the user's machine.
        install(CODE "
        set(_app \"\${CMAKE_INSTALL_PREFIX}/contour.app\")
        set(_helpers \"${_bundle_helpers}\")
        set(_helper_args)
        foreach(_helper IN LISTS _helpers)
            list(APPEND _helper_args \"-executable=\${_app}/\${_helper}\")
        endforeach()

        execute_process(
            WORKING_DIRECTORY \"${_macdeployqt_path}/..\" # macdeployqt resolves its QML imports relative to this
            COMMAND ${MACDEPLOYQT_EXECUTABLE} \"\${_app}\"
                    -always-overwrite
                    -verbose=1
                    -no-strip
                    \"-qmldir=${CMAKE_CURRENT_SOURCE_DIR}/qml\"
                    \${_helper_args}
            COMMAND_ERROR_IS_FATAL ANY
        )

        # The deployment-only rpath from the top of this file has done its job; every
        # reference now points into the bundle. Leaving it would ship an absolute path to
        # the build machine's vcpkg tree inside the released binary. macdeployqt usually
        # strips the rpaths it consumed itself, so this only has to handle the case where
        # it did not -- hence the check rather than an unconditional delete, which fails
        # hard on a missing LC_RPATH.
        if(NOT \"${CONTOUR_MACOS_DEPLOY_RPATH}\" STREQUAL \"\")
            foreach(_executable IN ITEMS \"Contents/MacOS/contour\" LISTS _helpers)
                execute_process(
                    COMMAND otool -l \"\${_app}/\${_executable}\"
                    OUTPUT_VARIABLE _load_commands
                    COMMAND_ERROR_IS_FATAL ANY
                )
                string(FIND \"\${_load_commands}\" \"${CONTOUR_MACOS_DEPLOY_RPATH}\" _deploy_rpath_at)
                if(NOT _deploy_rpath_at EQUAL -1)
                    message(STATUS \"Removing deployment-only rpath from \${_executable}\")
                    execute_process(
                        COMMAND install_name_tool -delete_rpath \"${CONTOUR_MACOS_DEPLOY_RPATH}\"
                                \"\${_app}/\${_executable}\"
                        COMMAND_ERROR_IS_FATAL ANY
                    )
                endif()
            endforeach()
        endif()

        execute_process(
            COMMAND \"${Python3_EXECUTABLE}\" \"${CONTOUR_MACOS_BUNDLE_SCRIPT}\" prune \"\${_app}\"
            COMMAND_ERROR_IS_FATAL ANY
        )

        set(_verify_args)  # unset, not \"\": an empty string is a list element, and would
                           # reach the script as an empty argv entry
        if(NOT \"${CONTOUR_MACOS_MIN_SUPPORTED}\" STREQUAL \"\")
            list(APPEND _verify_args --max-minimum-os \"${CONTOUR_MACOS_MIN_SUPPORTED}\")
        endif()
        execute_process(
            COMMAND \"${Python3_EXECUTABLE}\" \"${CONTOUR_MACOS_BUNDLE_SCRIPT}\" verify \"\${_app}\"
                    \${_verify_args}
            COMMAND_ERROR_IS_FATAL ANY
        )

        execute_process(
            COMMAND \"${Python3_EXECUTABLE}\" \"${CONTOUR_MACOS_BUNDLE_SCRIPT}\" sign \"\${_app}\"
                    --identity \"${CODE_SIGN_CERTIFICATE_ID}\"
                    --entitlements \"${_entitlements}\"
                    ${_sign_helper_args}
            COMMAND_ERROR_IS_FATAL ANY
        )
    ")
    endif()
else()
    # Any other Unix -- and, since the branch above now takes only bundle builds, a GUI-less macOS
    # build too. That one produces a plain command-line binary, so it installs like any other Unix
    # CLI tool: the executable and the data every platform wants, first.
    include(GNUInstallDirs)
    # CMAKE_INSTALL_BINDIR: where contour finds contour-extension-host is relative to it (../CMakeLists.txt).
    install(TARGETS contour DESTINATION "${CMAKE_INSTALL_BINDIR}")
    install(DIRECTORY "cli/shell-integration" DESTINATION "${CMAKE_INSTALL_DATADIR}/contour")
    install(DIRECTORY "res/fonts/" DESTINATION "${CMAKE_INSTALL_DATADIR}/contour/fonts" PATTERN "README.md" EXCLUDE)
    if(CONTOUR_NERD_FONT_SYMBOLS_DIR)
        install(DIRECTORY "${CONTOUR_NERD_FONT_SYMBOLS_DIR}/" DESTINATION "${CMAKE_INSTALL_DATADIR}/contour/fonts")
    endif()
    if(CONTOUR_EMOJI_FONT_DIR)
        install(DIRECTORY "${CONTOUR_EMOJI_FONT_DIR}/" DESTINATION "${CMAKE_INSTALL_DATADIR}/contour/emoji-font")
    endif()
    contour_install_bundled_extensions("${CMAKE_INSTALL_DATADIR}/contour/extensions")
    install(FILES "${PROJECT_SOURCE_DIR}/LICENSE.txt" DESTINATION "${CMAKE_INSTALL_DATADIR}/contour")
    install(FILES "${PROJECT_SOURCE_DIR}/README.md" DESTINATION "${CMAKE_INSTALL_DATADIR}/contour")
    install(DIRECTORY "${terminfo_basedir}" DESTINATION "${CMAKE_INSTALL_DATADIR}")

    # What a macOS build must NOT pick up is everything addressed at a freedesktop desktop
    # environment (the .desktop entries, the KIO service menus, the hicolor icons, the AppStream
    # metainfo) or at Debian packaging: macOS reads none of it, and `lsb_release` is not there to
    # ask. Hence this one guard rather than a second, near-identical branch.
    if(NOT APPLE)
        find_program(LSB_RELEASE_EXEC lsb_release)
        execute_process(COMMAND ${LSB_RELEASE_EXEC} -rs
            OUTPUT_VARIABLE LSB_RELEASE_NUMBER
            OUTPUT_STRIP_TRAILING_WHITESPACE
        )

        # yaml-cpp's runtime library soname is tied to the distro release: 0.6 on 20.04, 0.7 on 22.04,
        # and 0.8 from 24.04 onward (24.04, 26.04, …). Newer releases keep 0.8, so it is the default.
        set(DEPENDS_EXTRA ", libyaml-cpp0.8")
        if("${LSB_RELEASE_NUMBER}" STREQUAL "20.04")
            set(DEPENDS_EXTRA ", libyaml-cpp0.6")
        endif()
        if("${LSB_RELEASE_NUMBER}" STREQUAL "22.04")
            set(DEPENDS_EXTRA ", libyaml-cpp0.7")
        endif()
        # libpng's runtime package took a t64 suffix in the 64-bit time_t transition: libpng16-16t64 from
        # Ubuntu 24.04 and Debian 13 on, libpng16-16 before. The alternative names both, for every release.
        set(DEPENDS_EXTRA "${DEPENDS_EXTRA}, libpng16-16t64 | libpng16-16")

        if(LINUX)
            set(DEPENDS_EXTRA "${DEPENDS_EXTRA}, libutempter0")
            if(CONTOUR_WITH_SYSTEMD)
                set(DEPENDS_EXTRA "${DEPENDS_EXTRA}, libsystemd0")
            endif()
        endif()

        # The runtime libraries the Qt-free part of the program links, in the order the GUI package has
        # always listed them. Cairo and Fontconfig are linked by the text shaper (contour_config ->
        # vtrasterizer -> text_shaper), so the GUI-less binary needs them without any Qt.
        set(DEPENDS_QT_FREE ", libcairo2, libfontconfig1, libssh2-1")

        # Generator: Debian
        # see https://cmake.org/cmake/help/v3.6/module/CPackDeb.html#variable:CPACK_DEBIAN_PACKAGE_DEPENDS
        set(CPACK_DEBIAN_PACKAGE_HOMEPAGE "https://github.com/contour-terminal/contour/")
        set(CPACK_DEB_COMPONENT_INSTALL ON)
        # Strip what goes into the package. CPackDeb strips only while it splits a -dbgsym package off,
        # and none is built any more; without this the .deb would ship the full symbol table. It applies
        # to CPack's own install tree, so the binaries the tests run keep their symbols.
        set(CPACK_STRIP_FILES ON)
        set(CPACK_COMPONENTS_ALL "contour")

        if(CONTOUR_FRONTEND_GUI)
            # Qt SVG's image plugin draws the header bar's bundled icons: in qt6-svg-plugins since Debian's
            # 6.7.2-5, in libqt6svg6 before it (Ubuntu 24.04).
            set(DEPENDS_EXTRA "${DEPENDS_EXTRA}, libqt6core6, libqt6multimedia6, libqt6opengl6, libqt6openglwidgets6, libqt6widgets6, libssh2-1, qml6-module-qt-labs-platform, qml6-module-qtmultimedia, qml6-module-qtqml-workerscript, qml6-module-qtquick-controls, qml6-module-qtquick-effects, qml6-module-qtquick-layouts, qml6-module-qtquick-templates, qml6-module-qtquick-window, qt6-qpa-plugins, qt6-svg-plugins | libqt6svg6 (<< 6.7.2-5)")
            set(CPACK_DEBIAN_PACKAGE_DEPENDS "libfreetype6, libharfbuzz0b, libxkbcommon0, libxkbcommon-x11-0${DEPENDS_EXTRA}")
            set(CPACK_DEBIAN_PACKAGE_SECTION "x11")
            set(CPACK_DEBIAN_PACKAGE_RECOMMENDS "xdg-open")
            # Override because component-based install would create "contour-contour".
            set(CPACK_DEBIAN_CONTOUR_PACKAGE_NAME "contour")
            # The GUI package and the daemon-only package ship the same binary and the same files.
            set(CPACK_DEBIAN_CONTOUR_PACKAGE_CONFLICTS "contour-daemon")
            set(CPACK_DEBIAN_CONTOUR_PACKAGE_REPLACES "contour-daemon")
        else()
            # A GUI-less build links no Qt, so neither does its package: the daemon for a headless
            # server, installed without a desktop stack. The package is named for what it is, and the
            # file follows it (contour-daemon_<version>_<arch>.deb) rather than CPack's
            # Contour-<version>-Linux-contour.deb.
            set(CPACK_DEBIAN_PACKAGE_DEPENDS "libfreetype6, libharfbuzz0b${DEPENDS_EXTRA}${DEPENDS_QT_FREE}")
            set(CPACK_DEBIAN_PACKAGE_SECTION "admin")
            set(CPACK_DEBIAN_CONTOUR_PACKAGE_NAME "contour-daemon")
            set(CPACK_DEBIAN_CONTOUR_FILE_NAME "DEB-DEFAULT")
            set(CPACK_DEBIAN_CONTOUR_PACKAGE_CONFLICTS "contour")
            set(CPACK_DEBIAN_CONTOUR_PACKAGE_REPLACES "contour")
            if(CPACK_DEBIAN_PACKAGE_DEPENDS MATCHES "[Qq][Tt]|qml")
                message(FATAL_ERROR "The contour-daemon package must not depend on Qt: ${CPACK_DEBIAN_PACKAGE_DEPENDS}")
            endif()
        endif()

        # Everything addressed at a desktop: launchers, service menus, icons, AppStream metadata, and
        # the OOM drop-ins for the `app-*` units a desktop launches Contour as. A daemon-only package
        # has no desktop to read any of it.
        if(CONTOUR_FRONTEND_GUI)
            install(FILES "packaging/contour.desktop" DESTINATION "${CMAKE_INSTALL_DATADIR}/applications" RENAME "${AppId}.desktop")
            install(FILES "packaging/${AppId}.Connect.desktop" DESTINATION "${CMAKE_INSTALL_DATADIR}/applications")
            install(FILES "packaging/contour-run.desktop" DESTINATION "${CMAKE_INSTALL_DATADIR}/kio/servicemenus" RENAME "${AppId}.RunIn.desktop")
            install(FILES "packaging/${AppId}.OpenHere.desktop" DESTINATION "${CMAKE_INSTALL_DATADIR}/kio/servicemenus")
            install(FILES "res/images/contour-logo-512.png" DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/icons/hicolor/512x512/apps" RENAME "${AppId}.png")
            install(FILES "res/images/contour-logo-256.png" DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/icons/hicolor/256x256/apps" RENAME "${AppId}.png")
            install(FILES "res/images/contour-logo-128.png" DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/icons/hicolor/128x128/apps" RENAME "${AppId}.png")
            install(FILES "res/images/contour-logo-64.png" DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/icons/hicolor/64x64/apps" RENAME "${AppId}.png")
            install(FILES "res/images/contour-logo-32.png" DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/icons/hicolor/32x32/apps" RENAME "${AppId}.png")
            install(FILES "${PROJECT_SOURCE_DIR}/metainfo.xml" DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/metainfo" RENAME "${AppId}.metainfo.xml")

        endif()

        # A desktop launches Contour as a systemd unit of its own, named after the application ID
        # (https://systemd.io/DESKTOP_ENVIRONMENTS/), with OOMPolicy=stop: an out-of-memory kill of anything
        # in it stops Contour. These drop-ins make the unit continue instead -- one per name pattern the
        # launchers use -- see docs/internals/session-oom-isolation.md. systemd looks for user units under
        # <prefix>/lib/systemd/user, never lib64, hence not CMAKE_INSTALL_LIBDIR. Not inside Flatpak, whose
        # sandbox launches its own scope and installs nothing on the host.
        if(LINUX AND CONTOUR_WITH_SYSTEMD AND NOT EXISTS "/.flatpak-info")
            set(_systemdUserUnitDir "lib/systemd/user")
            # KDE Plasma's KIO launcher (app-<id>@<random>.service), and XDG autostart (app-<id>@autostart.service).
            set(_oomPolicyServices "app-${AppId}@.service")
            # Launchers that start scopes: KDE's scope launcher (app-<id>-<random>.scope), GNOME Shell
            # (app-gnome-<id>-<pid>.scope), and GLib's GDesktopAppInfo (app-glib-<id>-<pid>.scope).
            set(_oomPolicyScopes "app-${AppId}-.scope" "app-gnome-${AppId}-.scope" "app-glib-${AppId}-.scope")
            if(CONTOUR_FRONTEND_GUI)
                foreach(_unit IN LISTS _oomPolicyServices)
                    install(FILES "packaging/systemd/oom-policy-service.conf"
                            DESTINATION "${_systemdUserUnitDir}/${_unit}.d" RENAME "50-oom-policy.conf")
                endforeach()
                foreach(_unit IN LISTS _oomPolicyScopes)
                    install(FILES "packaging/systemd/oom-policy-scope.conf"
                            DESTINATION "${_systemdUserUnitDir}/${_unit}.d" RENAME "50-oom-policy.conf")
                endforeach()
            endif()

            # The daemon that hosts persistent sessions, as a user service. Shipped, not enabled:
            # `contour daemon-service install` writes the user's own copy and enables it.
            configure_file("packaging/systemd/contour-daemon.service.in"
                           "${CMAKE_CURRENT_BINARY_DIR}/contour-daemon.service" @ONLY)
            install(FILES "${CMAKE_CURRENT_BINARY_DIR}/contour-daemon.service"
                    DESTINATION "${_systemdUserUnitDir}")
        endif()
    endif()
endif()



include(CPackComponent)

if(WIN32)
    cpack_add_component(contour_path
        DISPLAY_NAME "Add to PATH"
        DESCRIPTION "Adds Contour's bin folder to PATH."
    )
    set(CPACK_COMPONENTS_ALL Unspecified contour contour_path)

    # Workaround for WIX0091: Install a dummy file to ensure component is not empty
    # to avoid "Duplicate Component with identifier 'CM_C_EMPTY_INSTALL_ROOT'"
    install(FILES "${PROJECT_SOURCE_DIR}/LICENSE.txt"
        DESTINATION bin
        COMPONENT contour_path
        RENAME LICENSE.contour_path.txt
    )
endif()

if(UNIX)
    # The component names the .deb: with CPACK_DEB_COMPONENT_INSTALL, the package is
    # <name>-<version>-Linux-contour.deb, the name the workflow renames from.
    cpack_add_component(contour
        DISPLAY_NAME "${CPACK_PACKAGE_NAME}"
        REQUIRED
    )
endif()

include(CPack)

# {{{ Report what this build left out (see contour_note_excluded_feature above)
# GUI-only, because both halves of this report are claims about the GUI stack: every gated feature
# is one, and CONTOUR_QT_VALIDATED_VERSION names the Qt the frontend is tested against. The headless
# job builds against whatever Qt6::Core the distro ships -- deliberately, to prove that build needs
# nothing more -- so telling it that its Qt is older than the one CI covers would be simply untrue.
if(CONTOUR_FRONTEND_GUI)
    get_property(_contour_excluded_features GLOBAL PROPERTY CONTOUR_EXCLUDED_FEATURES)
    if(_contour_excluded_features)
        # A GLOBAL property accumulates for the whole configure run, and a gate may be evaluated more
        # than once (a re-processed subdirectory, a second find_package pass) — report each feature once.
        list(REMOVE_DUPLICATES _contour_excluded_features)
        # NB: string(CONCAT), not set() with several quoted arguments — the latter builds a LIST, and
        # expanding it back into the message would separate the pieces with a semicolon.
        list(JOIN _contour_excluded_features "\n  - " _contour_excluded_list)
        string(CONCAT _contour_notice "Some features are not built into this binary:"
                                      "\n  - ${_contour_excluded_list}")
    else()
        set(_contour_notice "")
    endif()

    if(Qt6_VERSION VERSION_LESS CONTOUR_QT_VALIDATED_VERSION)
        # Only the second branch may claim a feature was dropped. An older Qt does not by itself exclude
        # anything -- the gates above decide that, and each one records itself -- so a build that gated
        # nothing must say so, or the warning teaches the reader to distrust it.
        string(CONCAT _contour_qt_notice
               "Qt ${Qt6_VERSION} was detected, which is older than Qt ${CONTOUR_QT_VALIDATED_VERSION}"
               " — the version Contour is built and tested against.")
        if(_contour_notice)
            message(WARNING "${_contour_qt_notice}\n${_contour_notice}"
                            "\nInstall Qt ${CONTOUR_QT_VALIDATED_VERSION} or newer to include them.")
        else()
            message(WARNING "${_contour_qt_notice} Everything Contour offers is built into this binary,"
                            " but this combination is not one CI covers.")
        endif()
    elseif(_contour_notice)
        message(WARNING "${_contour_notice}")
    endif()
endif()
# }}}
