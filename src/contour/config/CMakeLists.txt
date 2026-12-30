# The configuration model: what contour.yml can say, how it is parsed, and how the parts of it
# the GUI owns are written back.
#
# Qt-free by construction, and the build says so: this target links no Qt at all, which is what
# lets a CONTOUR_FRONTEND_GUI=OFF build read the very configuration whose point is not to render.
# Anything here that needs a QObject, a QML property or a widget belongs a layer up.
add_library(contour_config STATIC
    AccessibilityPreferences.hpp
    ActionCopy.cpp
    ActionMove.cpp
    Actions.cpp Actions.hpp
    AtomicFileWrite.cpp AtomicFileWrite.hpp
    BlockActionEnums.hpp
    ChromeTokenGroups.hpp
    ChromeTokenRows.hpp
    HighlightPair.hpp
    BellConfig.hpp
    Config.cpp Config.hpp
    ConfigFwd.hpp
    ConfigDocumentation.hpp
    ConfigDocumentationTags.hpp
    ConfigEnum.hpp
    ConfigEnumInfo.hpp
    ConfigEnumReader.hpp
    ConfigReader.hpp
    ConfigSaveSettler.cpp ConfigSaveSettler.hpp
    ControlsStyle.hpp
    DaemonExtensionConfig.cpp DaemonExtensionConfig.hpp
    DefaultBindings.cpp DefaultBindings.hpp
    DefaultsEdition.hpp
    DesktopButtonLayout.cpp DesktopButtonLayout.hpp
    FileOpenerTemplate.cpp FileOpenerTemplate.hpp
    FinishNotificationConfig.hpp
    GeneratedProfile.cpp GeneratedProfile.hpp
    GlobalOverrides.cpp GlobalOverrides.hpp
    GpuSelector.cpp GpuSelector.hpp
    GuiConfigStore.cpp GuiConfigStore.hpp
    GuiStateStore.cpp GuiStateStore.hpp
    HostSideFile.cpp HostSideFile.hpp
    HostUrl.cpp HostUrl.hpp
    HotkeyChord.hpp
    KeyboardPlatformKind.hpp
    LaunchTarget.cpp LaunchTarget.hpp
    LayoutBuilder.cpp LayoutBuilder.hpp
    LayoutStore.cpp LayoutStore.hpp
    MaterialSupport.hpp
    ModifierNames.hpp
    PortableSpelling.hpp
    NewDefaultsOffer.hpp
    OptionAsAlt.hpp
    QuickTerminalConfig.hpp
    ScrollBarMode.hpp
    Confirm.hpp
    SecureInputMode.hpp
    SettingsEditSession.cpp SettingsEditSession.hpp
    ShellKind.hpp
    SingleQuoted.hpp
    TabBarMode.hpp
    TabStyle.hpp
    UiStyle.hpp
    WindowControlLook.hpp
    WindowControlStyle.cpp WindowControlStyle.hpp
)

# Config.cpp's writers walk every Config member through Reflection::CallOnMembers, which unrolls one call per
# member into a single function per writer. At the Debug build's -Og, clang's inliner and InstCombine spend
# minutes on those two functions (over 7 minutes for the file, 14 under ASan); at -O0 the file compiles in
# under a minute. The code only runs while a configuration is loaded or written, so nothing measurable is lost.
set_source_files_properties(Config.cpp PROPERTIES
    COMPILE_OPTIONS "$<$<AND:$<CONFIG:Debug>,$<CXX_COMPILER_ID:Clang,GNU>>:-O0>")

# yaml-cpp is PUBLIC because Config.hpp exposes it in its own interface, so every consumer of the
# configuration model compiles against yaml-cpp's headers whether it names them or not.
target_link_libraries(contour_config PUBLIC
    core::base
    core::log
    core::platform
    crispy::core
    reflection-cpp::reflection-cpp
    vtbackend
    vtpty
    vtrasterizer
    vtworkspace
    ${YAML_CPP_LIBRARIES}
)
# Only for its glaze-free JSON string literal (vtcontrol/JsonString.hpp), in DaemonExtensionConfig.cpp.
target_link_libraries(contour_config PRIVATE vtcontrol)

target_include_directories(contour_config PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/include>
)
