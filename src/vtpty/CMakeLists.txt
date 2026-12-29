if (CMAKE_SYSTEM_NAME MATCHES "Linux")
    set(LINUX TRUE)
endif()

# Platform suffix can be either _win32 or _unix.
if(WIN32)
    set(PLATFORM_SUFFIX "_win32")
else()
    set(PLATFORM_SUFFIX "_unix")
endif()

if(EXISTS "/.flatpak-info")
    set(CONTOUR_WITH_UTEMPTER OFF)
endif()

set(vtpty_LIBRARIES core::base core::fs core::log core::platform crispy::core Microsoft.GSL::GSL boxed-cpp::boxed-cpp core::async)

set(vtpty_SOURCES
    BeneathRead${PLATFORM_SUFFIX}.cpp
    ChannelPty.cpp
    CommandCapture.cpp
    CommandCapture${PLATFORM_SUFFIX}.cpp
    CommandCaptureStop.hpp # private: shared by the platform implementations only
    CommandLine.cpp
    DirectoryHandle${PLATFORM_SUFFIX}.cpp
    DurableWrite.cpp
    EnvironmentBlock.cpp
    ExecutablePath.cpp
    FileLocker${PLATFORM_SUFFIX}.cpp
    ForegroundProcess.cpp
    MockPty.cpp
    MockViewPty.cpp
    OwnedFd.cpp
    PathContainment.cpp
    Process${PLATFORM_SUFFIX}.cpp
    ProcessPlacement.cpp
    ProcessRunner.cpp
    ProcessRunner${PLATFORM_SUFFIX}.cpp
    ProcessRunnerReads.hpp # private: shared by the platform implementations only
    ProgramLookup.cpp
    Pty.cpp
    PtyAdoption.cpp
    SandboxInfo.cpp
    ProcessEnvironment.cpp
    SpawnLadder.cpp
    SpawnSpec.cpp
    SpawnTrampoline${PLATFORM_SUFFIX}.cpp
    SshFailureMessage.cpp
    StreamKeeper.cpp
    SshAgentIo.cpp
    SshSessionRules.cpp
    SshSocketWait.cpp
    SshTerminfoInstall.cpp
    WindowsBeneathRules.cpp
    WindowsCommandLine.cpp
    WindowsPathRules.cpp
    WindowsProcessRules.cpp
)

set(vtpty_HEADERS
    ProcessEnvironment.hpp
    AdoptedChild.hpp
    BeneathRead.hpp
    ChannelPty.hpp
    ChildProcess.hpp
    ChunkedWrite.hpp
    CommandCapture.hpp
    CommandLine.hpp
    ControllingTerminal.hpp
    CrossingHandle.hpp
    DetachedProcess.hpp # POSIX only; defined in Process_unix.cpp
    DirectoryHandle.hpp
    DurableWrite.hpp
    EnvironmentBlock.hpp
    ErrnoText.hpp
    ExecutablePath.hpp
    FileLocker.hpp
    ForegroundProcess.hpp
    ImageSize.hpp
    InputEcho.hpp
    MockPty.hpp
    MockViewPty.hpp
    OwnedFd.hpp
    PageSize.hpp
    PathContainment.hpp
    PathStyle.hpp
    PreparedSpawn.hpp
    PlacementBreaker.hpp
    Process.hpp
    ProcessPlacement.hpp
    ProcessRunner.hpp
    ProgramLookup.hpp
    ProgramName.hpp
    Pty.hpp
    PtyAdoption.hpp
    SandboxInfo.hpp
    ScopeBus.hpp
    SpawnLadder.hpp
    SpawnSpec.hpp
    SpawnTrampoline.hpp
    SshFailureMessage.hpp
    SshAgentIo.hpp
    SshSessionRules.hpp
    SshSocketWait.hpp
    SshTerminfoInstall.hpp
    StreamKeeper.hpp
    UniqueHandle.hpp
    WindowsBeneathRules.hpp
    WindowsCommandLine.hpp
    WindowsPathRules.hpp
    WindowsProcessRules.hpp
    Win32Handle.hpp
)

set(_include_SshSession_module FALSE)
if(WIN32)
    find_package(Libssh2 CONFIG REQUIRED)
    set(_include_SshSession_module TRUE)
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(LIBSSH2 libssh2)
    if(LIBSSH2_FOUND)
        set(_include_SshSession_module TRUE)
    endif()
endif()
if(_include_SshSession_module)
    add_compile_definitions(VTPTY_LIBSSH2)
    list(APPEND vtpty_SOURCES SshKnownHosts.cpp SshSession.cpp)
    list(APPEND vtpty_HEADERS SshKnownHosts.hpp SshSession.hpp)
    message(STATUS "[vtpty] Builtin-SSH support enabled")
else()
    message(STATUS "[vtpty] Builtin-SSH support disabled")
endif()

if(CONTOUR_WITH_SYSTEMD)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(LIBSYSTEMD libsystemd)
    if(NOT LIBSYSTEMD_FOUND)
        message(FATAL_ERROR "[vtpty] CONTOUR_WITH_SYSTEMD is ON, but libsystemd was not found. "
                            "Install its development package (libsystemd-dev, systemd-devel), "
                            "or configure with -DCONTOUR_WITH_SYSTEMD=OFF.")
    endif()
    list(APPEND vtpty_SOURCES SdBusScopeBus.cpp)
    list(APPEND vtpty_HEADERS SdBusScopeBus.hpp)
    message(STATUS "[vtpty] systemd session scopes enabled")
else()
    message(STATUS "[vtpty] systemd session scopes disabled")
endif()

if(LINUX)
    if(CONTOUR_WITH_UTEMPTER)
        set(vtpty_LIBRARIES ${vtpty_LIBRARIES} utempter)
    endif()
endif()

if(UNIX)
    include(CheckFunctionExists)
    check_function_exists(close_range HAVE_CLOSE_RANGE)
    # The process runner enters a working directory by its descriptor, and closes every inherited one.
    include(CheckSymbolExists)
    set(CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE)
    check_symbol_exists(posix_spawn_file_actions_addfchdir_np spawn.h HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDFCHDIR_NP)
    check_symbol_exists(posix_spawn_file_actions_addclosefrom_np spawn.h HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCLOSEFROM_NP)
    unset(CMAKE_REQUIRED_DEFINITIONS)

    list(APPEND vtpty_LIBRARIES util)
    list(APPEND vtpty_SOURCES ProcessCgroup.cpp ScopeRequestEncoding.cpp SystemdScopePlacement.cpp UnixPty.cpp UnixUtils.cpp)
    list(APPEND vtpty_SOURCES ProcessCgroup.hpp PosixSpawn.hpp ScopeRequestEncoding.hpp SystemdScopePlacement.hpp UnixPty.hpp UnixUtils.hpp)
else()
    list(APPEND vtpty_SOURCES ConPty.cpp OverlappedPipe_win32.cpp UniqueHandle.cpp Win32BeneathSystem.cpp
        Win32HeldDirectory.cpp Win32OpenBeneath.cpp Win32Token.cpp)
    list(APPEND vtpty_HEADERS ConPty.hpp OverlappedPipe.hpp Win32BeneathRead.hpp Win32HeldDirectory.hpp Win32HeldSpawn.hpp
        Win32OpenBeneath.hpp Win32Token.hpp)
    #TODO: list(APPEND vtpty_SOURCES WinPty.cpp)
endif()

add_library(vtpty STATIC ${vtpty_SOURCES} ${vtpty_HEADERS})
if(CONTOUR_WITH_UTEMPTER)
    target_compile_definitions(vtpty PRIVATE UTEMPTER=1)
endif()
if(HAVE_CLOSE_RANGE)
    target_compile_definitions(vtpty PRIVATE HAVE_CLOSE_RANGE)
endif()
if(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDFCHDIR_NP)
    target_compile_definitions(vtpty PRIVATE HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDFCHDIR_NP)
endif()
if(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCLOSEFROM_NP)
    target_compile_definitions(vtpty PRIVATE HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCLOSEFROM_NP)
endif()
if(CONTOUR_WITH_SYSTEMD)
    target_compile_definitions(vtpty PRIVATE VTPTY_SYSTEMD=1)
    target_include_directories(vtpty PRIVATE ${LIBSYSTEMD_INCLUDE_DIRS})
    target_link_libraries(vtpty PRIVATE ${LIBSYSTEMD_LINK_LIBRARIES})
endif()
if(_include_SshSession_module)
    target_compile_definitions(vtpty PUBLIC VTPTY_LIBSSH2=1)
endif()
if(LIBSSH2_FOUND)
    target_compile_options(vtpty PRIVATE ${LIBSSH2_CFLAGS_OTHER})
    target_include_directories(vtpty PRIVATE ${LIBSSH2_INCLUDE_DIRS})
    target_link_libraries(vtpty PRIVATE ${LIBSSH2_LINK_LIBRARIES})
elseif(WIN32)
    target_link_libraries(vtpty PRIVATE Libssh2::libssh2)
endif()
target_include_directories(vtpty PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/include>
)
target_link_libraries(vtpty PUBLIC ${vtpty_LIBRARIES})
target_link_libraries(vtpty PUBLIC contour::tracy)
if(WIN32)
    # The process token and SIDs (Win32Token.cpp).
    target_link_libraries(vtpty PRIVATE advapi32)
endif()

option(VTPTY_TESTING "Enables building of unittests for vtpty [default: ON]" ${CONTOUR_TESTING})
if(VTPTY_TESTING)
    enable_testing()
    add_executable(vtpty_test
        test_main.cpp
        BeneathRead_test.cpp
        ChannelPty_test.cpp
        ChildProcess_test.cpp
        ChunkedWrite_test.cpp
        DurableWrite_test.cpp
        NameGrammar_test.cpp
        FileLocker_test.cpp
        CommandCapture_test.cpp
        CommandLine_test.cpp
        CrossingHandle_test.cpp
        DirectoryHandle_test.cpp
        EnvironmentBlock_test.cpp
        ErrnoText_test.cpp
        ForegroundProcess_test.cpp
        ImageSize_test.cpp
        MockPty_test.cpp
        PathContainment_test.cpp
        PlacementBreaker_test.cpp
        Process_test.cpp
        ProcessRunner_test.cpp
        PtyAdoption_test.cpp
        SandboxInfo_test.cpp
        SpawnLadder_test.cpp
        ProcessEnvironment_test.cpp
        SpawnSpec_test.cpp
        SpawnTrampoline_test.cpp
        SshAgentIo_test.cpp
        SshSessionRules_test.cpp
        SshSocketWait_test.cpp
        SshTerminfoInstall_test.cpp
        StreamKeeper_test.cpp
        ThreadedProcessRunner_test.cpp
        WindowsBeneathRules_test.cpp
        WindowsCommandLine_test.cpp
        WindowsPathRules_test.cpp
        WindowsProcessRules_test.cpp
        test/PtyReading_test.cpp
        testing/FakeFileLocker.hpp
    )
    if(WIN32)
        # ConPty is the Windows-only PTY backend.
        target_sources(vtpty_test PRIVATE BeneathRead_win32_test.cpp ConPty_test.cpp ProcessRunner_win32_test.cpp
            Win32BeneathSystem_test.cpp Win32HeldDirectory_test.cpp testing/Junction.hpp testing/LegacyRemove.hpp testing/LongDirectory.hpp
            testing/ShortPath.hpp)

        # The child half of the ConPty tests that run a program: a console program printing the arguments
        # it received, then writing OSC 133 marks the way a shell integration does, then a sentinel, so a
        # test can see what arrives and what survives the pseudoconsole.
        add_executable(conpty_osc133_probe test/conpty_osc133_probe.cpp)
        target_link_libraries(conpty_osc133_probe PRIVATE core::base)
        add_dependencies(vtpty_test conpty_osc133_probe)
        target_compile_definitions(vtpty_test PRIVATE
            VTPTY_CONPTY_OSC133_PROBE="$<TARGET_FILE:conpty_osc133_probe>")

        # The two processes a pseudoconsole is handed between in a live upgrade: the program on it, and the
        # process that adopts it from the handles it inherited. Beside the bundled conpty.dll, as the daemon
        # is: only that one's pseudoconsole can be adopted.
        add_executable(conpty_handover_probe test/conpty_handover_probe.cpp)
        target_link_libraries(conpty_handover_probe PRIVATE vtpty)
        add_dependencies(vtpty_test conpty_handover_probe)
        target_compile_definitions(vtpty_test PRIVATE
            VTPTY_CONPTY_HANDOVER_PROBE="$<TARGET_FILE:conpty_handover_probe>")

        # A GUI-subsystem program that attaches to its parent's console, as a release build of contour.exe does,
        # and writes its arguments: what ProgramCommandCapture must read, where under cmd.exe they would go to
        # cmd.exe's console.
        add_executable(gui_subsystem_echo WIN32 test/gui_subsystem_echo.cpp)
        target_link_libraries(gui_subsystem_echo PRIVATE core::base)
        add_dependencies(vtpty_test gui_subsystem_echo)
        target_compile_definitions(vtpty_test PRIVATE
            VTPTY_GUI_SUBSYSTEM_ECHO="$<TARGET_FILE:gui_subsystem_echo>")

        # The process runner's child: a console program that runs its arguments as a sequence of verbs (write,
        # exit, sleep, spawn a grandchild, print its environment and directory), for the runner's tests.
        add_executable(process_runner_probe test/process_runner_probe.cpp)
        target_link_libraries(process_runner_probe PRIVATE core::base)
        add_dependencies(vtpty_test process_runner_probe)
        target_compile_definitions(vtpty_test PRIVATE
            VTPTY_PROCESS_RUNNER_PROBE="$<TARGET_FILE:process_runner_probe>")

        # A process that dies holding a runner, its destructor never run: what must still end the runner's
        # children.
        add_executable(process_runner_host test/process_runner_host.cpp)
        target_link_libraries(process_runner_host PRIVATE vtpty)
        add_dependencies(vtpty_test process_runner_host)
        target_compile_definitions(vtpty_test PRIVATE
            VTPTY_PROCESS_RUNNER_HOST="$<TARGET_FILE:process_runner_host>")
    else()
        target_sources(vtpty_test PRIVATE ProcessCgroup_test.cpp ProcessPlacement_test.cpp ScopeRequestEncoding_test.cpp SystemdScopePlacement_test.cpp UnixPty_test.cpp UnixUtils_test.cpp
            testing/ProcessDeath.hpp)
    endif()
    if(_include_SshSession_module)
        target_sources(vtpty_test PRIVATE SshKnownHosts_test.cpp SshSession_test.cpp)
        # SshKnownHosts speaks libssh2's types, so its test includes libssh2's header.
        if(LIBSSH2_FOUND)
            target_include_directories(vtpty_test PRIVATE ${LIBSSH2_INCLUDE_DIRS})
        else()
            target_link_libraries(vtpty_test Libssh2::libssh2)
        endif()
    endif()
    target_link_libraries(vtpty_test vtpty core::testing Catch2::Catch2 contour_test_trace)
    add_test(NAME vtpty_test COMMAND vtpty_test)

    if(CONTOUR_WITH_SYSTEMD)
        # Needs a systemd user manager; SKIPs (77) without one. CI runs it under a lingering user
        # session with CONTOUR_REQUIRE_SYSTEMD_TESTS=1, so a skip there is a failure.
        add_executable(session_oom_driver test/session_oom_driver.cpp)
        target_link_libraries(session_oom_driver vtpty)
        find_package(Python3 COMPONENTS Interpreter REQUIRED)
        add_test(NAME vtpty_session_oom_isolation
                 COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/session-oom-isolation.py
                         $<TARGET_FILE:session_oom_driver>)
        set_tests_properties(vtpty_session_oom_isolation PROPERTIES
                             LABELS "systemd" SKIP_RETURN_CODE 77 TIMEOUT 400)
    endif()

    if(NOT WIN32)
        # Catch2's TEST_CASE expands __COUNTER__, which Clang flags as a C2y extension under -Werror.
        target_compile_options(vtpty_test PRIVATE -Wno-c2y-extensions)
    endif()
endif()

if(WIN32)
    option(CONTOUR_EMBED_OPENCONSOLE "Embed OpenConsole" ON)
    if(NOT CONTOUR_EMBED_OPENCONSOLE)
        message(STATUS "[vtpty] OpenConsole embedding disabled")
    else()
        message(STATUS "[vtpty] OpenConsole embedding enabled")

        set(OPENCONSOLE_VERSION "1.25.2733.0")
        set(OPENCONSOLE_VERSION_ALT "1.25.260930003")

        set(OPENCONSOLE_URL "https://github.com/microsoft/terminal/releases/download/v${OPENCONSOLE_VERSION}/Microsoft.Windows.Console.ConPTY.${OPENCONSOLE_VERSION_ALT}.nupkg")
        set(OPENCONSOLE_DEST "${CMAKE_BINARY_DIR}/_deps/OpenConsole-${OPENCONSOLE_VERSION}")
        set(OPENCONSOLE_ZIP "${OPENCONSOLE_DEST}/OpenConsole.zip")

        set(nuget_arch "x64")
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64" OR CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64")
            set(nuget_arch "arm64")
        elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "ARM")
            set(nuget_arch "arm")
        endif()
        set(OPENCONSOLE_EXE "${OPENCONSOLE_DEST}/build/native/runtimes/${nuget_arch}/OpenConsole.exe")
        set(CONPTY_DLL "${OPENCONSOLE_DEST}/runtimes/win-${nuget_arch}/native/conpty.dll")

        if(NOT EXISTS "${OPENCONSOLE_EXE}")
            file(MAKE_DIRECTORY "${OPENCONSOLE_DEST}")
            message(STATUS "[vtpty] Downloading OpenConsole ConPTY v${OPENCONSOLE_VERSION}...")
            file(DOWNLOAD "${OPENCONSOLE_URL}" "${OPENCONSOLE_ZIP}" SHOW_PROGRESS)
            message(STATUS "[vtpty] Extracting OpenConsole ConPTY...")
            execute_process(COMMAND ${CMAKE_COMMAND} -E tar xf "${OPENCONSOLE_ZIP}" WORKING_DIRECTORY "${OPENCONSOLE_DEST}")
        endif()

        if(NOT DEFINED CMAKE_INSTALL_BINDIR)
            set(CMAKE_INSTALL_BINDIR bin)
        endif()

        install(FILES "${OPENCONSOLE_EXE}" DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT contour)
        install(FILES "${CONPTY_DLL}" DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT contour)

        if(CMAKE_RUNTIME_OUTPUT_DIRECTORY)
            add_custom_command(TARGET vtpty POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${OPENCONSOLE_EXE}"
                "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/"
            )
            add_custom_command(TARGET vtpty POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CONPTY_DLL}"
                "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/"
            )
        endif()
    endif()
endif()
