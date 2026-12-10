# vtextension: hosts WebAssembly status-line extensions on a runtime-neutral interface (wasm/WasmRuntime.hpp).
# Qt-free, so that both the GUI (src/contour) and the daemon (src/vthost) can link it. It links no WebAssembly
# runtime: each backend is its own target (wasm/<runtime>/, and wasm/remote/ for extension host processes),
# and a program links the one CONTOUR_EXTENSION_HOST selects through vtextension_runtime, defined at the bottom.

# The per-thread CPU clock a call's deadline is spent in (ThreadCpuClock.hpp): a target of its own, std- and
# OS-only, as the extension host process reads it too, to report what a guest call spent (proto::CallResult),
# and that process links nothing of vtextension but the wire.
add_library(vtextension_thread_cpu_clock STATIC ThreadCpuClock.cpp ThreadCpuClock.hpp CpuTimeConversion.hpp)
target_include_directories(vtextension_thread_cpu_clock PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/include>
)

set(vtextension_SOURCES
    BundledExtensions.cpp
    CanonicalAbi.cpp
    ChildEnvironment.cpp
    CommandLine.cpp
    CommandPolicy.cpp
    CompiledExtension.cpp
    ControlImports.cpp
    DaemonExtensionRunner.cpp
    DaemonExtensionRuntime.cpp
    DaemonImports.cpp
    DaemonInstance.cpp
    DeclaredArguments.cpp
    DeclaredPanes.cpp
    DeclaredProcesses.cpp
    Engine.cpp
    EnvironmentSets.cpp
    EventQueue.cpp
    ExtensionComposition.cpp
    ExtensionConsent.cpp
    ExtensionGrantStore.cpp
    ExtensionHost.cpp
    ExtensionRegistry.cpp
    ExtensionWorkerPool.cpp
    FileExtensionStore.cpp
    FileReadService.cpp
    GuestCall.cpp
    HostBindings.cpp
    HostBreaker.cpp
    HostState.cpp
    Instance.cpp
    Manifest.cpp
    PreparedLowering.cpp
    RootPathSyntax.cpp
    RootPointer.cpp
    RootResolution.cpp
    Runner.cpp
    SelfPrograms.cpp
    SessionExtensions.cpp
    SettableEnvironment.cpp
    StatusLineAdapter.cpp
    Surface.cpp
    UserSettableEnvironment.cpp
    wasm/wasi/Preview1Shim.cpp
    wasm/wasi/SystemEnvironment.cpp
)

set(vtextension_HEADERS
    ArgumentKind.hpp
    AtomicSharedPtr.hpp
    BundledExtensions.hpp
    CanonicalAbi.hpp
    ChildEnvironment.hpp
    CommandLine.hpp
    CommandPolicy.hpp
    CompiledExtension.hpp
    ControlCodec.hpp
    ControlImports.hpp
    DaemonExtensionRunner.hpp
    DaemonExtensionRuntime.hpp
    DaemonImports.hpp
    DaemonServing.hpp
    DaemonInstance.hpp
    DaemonLimits.hpp
    DaemonWorld.hpp
    DeadlineGuard.hpp
    DeclaredArguments.hpp
    DeclaredPanes.hpp
    DeclaredProcesses.hpp
    Engine.hpp
    EnvironmentSets.hpp
    Event.hpp
    LaneCore.hpp
    EventQueue.hpp
    ExtensionAutostart.hpp
    ExtensionComposition.hpp
    ExtensionConsent.hpp
    ExtensionError.hpp
    ExtensionGrantStore.hpp
    ExtensionHost.hpp
    ExtensionLimits.hpp
    ExtensionRegistry.hpp
    ExtensionPresence.hpp
    ExtensionScheduler.hpp
    ExtensionStore.hpp
    ExtensionWorkerPool.hpp
    GuestMemoryReads.hpp
    FileExtensionStore.hpp
    FileReadService.hpp
    GuestCall.hpp
    HostBindings.hpp
    HostBreaker.hpp
    HostState.hpp
    IDaemonHostServices.hpp
    IHostServices.hpp
    Instance.hpp
    Logging.hpp
    Manifest.hpp
    PaneService.hpp
    Placement.hpp
    PreparedLowering.hpp
    ProcessService.hpp
    RootPathSyntax.hpp
    RootPointer.hpp
    RootResolution.hpp
    Runner.hpp
    SelfPrograms.hpp
    SettableEnvironment.hpp
    ServedTabService.hpp
    SessionExtensions.hpp
    StatusLineAdapter.hpp
    StatuslineWorld.hpp
    Surface.hpp
    UserSettableEnvironment.hpp
    UserValueShape.hpp
    Utf8.hpp
    World.hpp
    wasm/BackendConfig.hpp
    wasm/DefaultBackend.hpp
    wasm/EngineFeatures.hpp
    wasm/InstantiationHooks.hpp
    wasm/WasiAllowList.hpp
    wasm/WasmBinary.hpp
    wasm/WasmFeatureModules.hpp
    wasm/WasmRuntime.hpp
    wasm/wasi/Preview1Shim.hpp
    wasm/wasi/Preview1Signatures.hpp
    wasm/wasi/SystemEnvironment.hpp
)

add_library(vtextension STATIC ${vtextension_SOURCES} ${vtextension_HEADERS})
target_compile_definitions(vtextension PUBLIC CONTOUR_EXTENSIONS=1)
# DaemonLimits.hpp widens the daemon's deadlines for a cl-compiled WAMR; see cmake/ContourThirdParties.cmake.
if(CONTOUR_WAMR_SLOW_INTERPRETER)
    target_compile_definitions(vtextension PUBLIC CONTOUR_WAMR_SLOW_INTERPRETER=1)
endif()
target_include_directories(vtextension PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/include>
)
# vtpty for PageSize, the render call's surface size, and the CommandCapture extensions run commands through;
# vtbackend for the Surface's private terminal; core::async for the thread a session's modules are loaded on.
target_link_libraries(vtextension PUBLIC vtbackend vtcontrol vtpty vtextension_thread_cpu_clock core::async core::base core::log core::platform)
# Private, as in vtcontrol: ControlCodec.hpp reflects the control vocabulary through glaze, and it is included
# from vtextension's .cpp files only. vtextension_public_headers_test below pins that no public header leaks it.
target_link_libraries(vtextension PRIVATE glaze::glaze)
if(WIN32)
    # BCryptGenRandom: the random source of the WASI shim's system environment (wasm/wasi/SystemEnvironment.cpp).
    target_link_libraries(vtextension PRIVATE bcrypt)
endif()

option(VTEXTENSION_TESTING "Enables building of unittests for vtextension [default: ON]" ${CONTOUR_TESTING})

# vtextension_add_daemon_probe(<target>)
#
# Runs Contour's own daemon-world guest (extensions/testing/daemon-probe) in <target>'s daemon-world cases,
# where guests are built: the probe's own suite, and the module and fixtures the others read. Where guests are
# not built (CONTOUR_WASM_GUESTS=OFF), those cases are compiled out.
function(vtextension_add_daemon_probe target)
    if(TARGET daemon-probe_wasm)
        target_sources(${target} PRIVATE ${PROJECT_SOURCE_DIR}/src/vtextension/DaemonProbe_test.cpp)
        add_dependencies(${target} daemon-probe_wasm)
        target_compile_definitions(${target} PRIVATE
            CONTOUR_DAEMON_PROBE_WASM="${VTEXTENSION_TEST_MODULE_DIR}/daemon_probe.wasm"
            CONTOUR_DAEMON_PROBE_TESTDATA="${PROJECT_SOURCE_DIR}/extensions/testing/daemon-probe/testdata")
    endif()
endfunction()

# vtextension_add_daemon_world_suites(<target>)
#
# The engine-agnostic suites of the daemon world, which run real guests on whatever backend <target>'s
# makeDefaultBackend() composes: the world check, the daemon-probe guest end to end, and the WebAssembly
# features extensions are compiled with. vtextension_test runs them in this process on WAMR; the remote and
# helper test binaries run them again through the extension host (wasm/remote/CMakeLists.txt).
function(vtextension_add_daemon_world_suites target)
    target_sources(${target} PRIVATE
        ${PROJECT_SOURCE_DIR}/src/vtextension/DaemonGuest_test.cpp
        ${PROJECT_SOURCE_DIR}/src/vtextension/WorldCheck_test.cpp
        ${PROJECT_SOURCE_DIR}/src/vtextension/wasm/WasmFeatures_test.cpp)
    if(CONTOUR_WASM_GUESTS)
        vtextension_add_daemon_probe(${target})
    endif()
endfunction()
if(VTEXTENSION_TESTING)
    enable_testing()

    add_executable(vtextension_test
        test_main.cpp
        ArgumentKind_test.cpp
        Bundled_test.cpp
        BundledExtensions_test.cpp
        CanonicalAbi_test.cpp
        ChildEnvironment_test.cpp
        CommandLine_test.cpp
        CommandPolicy_test.cpp
        ControlCodec_test.cpp
        ControlImports_test.cpp
        DaemonExtensionRunner_test.cpp
        DaemonExtensionRuntime_test.cpp
        DaemonGuest_test.cpp
        DaemonGuestModule_test.cpp
        DaemonInstance_test.cpp
        DaemonWorld_test.cpp
        DeadlineGuard_test.cpp
        DeclaredCleanup_test.cpp
        DeclaredPanes_test.cpp
        DeclaredProcesses_test.cpp
        Engine_test.cpp
        EnvironmentSets_test.cpp
        EventQueue_test.cpp
        ExtensionComposition_test.cpp
        ExtensionConsent_test.cpp
        ExtensionError_test.cpp
        ExtensionGrantStore_test.cpp
        ExtensionHost_test.cpp
        ExtensionRegistry_test.cpp
        ExtensionWorkerPool_test.cpp
        FileExtensionStore_test.cpp
        FileReadService_test.cpp
        HostState_test.cpp
        Instance_test.cpp
        LaneCore_test.cpp
        Isolation_test.cpp
        Manifest_test.cpp
        RootPathSyntax_test.cpp
        RootPointer_test.cpp
        RootResolution_test.cpp
        Runner_test.cpp
        SelfPrograms_test.cpp
        SessionExtensions_test.cpp
        SettableEnvironment_test.cpp
        StatusLineAdapter_test.cpp
        Surface_test.cpp
        UserSettableEnvironment_test.cpp
        Wit_test.cpp
        WorldCheck_test.cpp
        wasm/WasmBinary_test.cpp
        wasm/WasmFeatures_test.cpp
        wasm/remote/CompileCache_test.cpp
        wasm/remote/CopyPathMemory_test.cpp
        wasm/remote/proto/Codec_test.cpp
        wasm/remote/transport/Channel_test.cpp
        wasm/remote/transport/PduStream_test.cpp
        wasm/wasi/Preview1Shim_test.cpp
        testing/BundledExtensions.hpp
        testing/DaemonRunnerHarness.hpp
        testing/FailingFileSystem.hpp
        testing/FakeBeneathReader.hpp
        testing/FakeDaemonHostServices.hpp
        testing/FakeFileReadService.hpp
        testing/FakePaneService.hpp
        testing/FakeDirectoryOpener.hpp
        testing/FakeGrantStore.hpp
        testing/FakeGuestMemory.hpp
        testing/FakeProcessRunner.hpp
        testing/FakeServedTabService.hpp
        testing/FakeWasmBackend.hpp
        testing/ForwardingFileSystem.hpp
        testing/FixtureProcessRunner.hpp
        testing/GitSandbox.hpp
        testing/GuestModuleCheck.hpp
        testing/GuestSlowdown.hpp
        testing/Harness.hpp
        testing/LaneReport.hpp
        testing/ProbeManifest.hpp
        testing/ManualScheduler.hpp
        testing/QueuedOwner.hpp
        testing/RunnerHarness.hpp
        testing/StandardStreamsCapture.hpp
        testing/TestModules.hpp
        wasm/testing/BackendContract.hpp
        wasm/testing/FeatureModules.hpp
        wasm/testing/PreparedGeneration.hpp
        wasm/testing/RenderMeasurement.hpp
    )
    # The WIT package is the normative spec of the extension ABI; the tests read it from the source tree.
    target_compile_definitions(vtextension_test PRIVATE VTEXTENSION_WIT_DIR="${PROJECT_SOURCE_DIR}/wit/statusline")
    target_compile_definitions(vtextension_test PRIVATE VTEXTENSION_DAEMON_WIT_DIR="${PROJECT_SOURCE_DIR}/wit/daemon")
    # Manifest version 2 is checked against the conformance corpus an extension tests against too.
    target_compile_definitions(vtextension_test PRIVATE
        VTEXTENSION_MANIFEST_CORPUS_DIR="${PROJECT_SOURCE_DIR}/src/vtextension/contract/manifest-v2"
        VTEXTENSION_CONTRACT_DIR="${PROJECT_SOURCE_DIR}/src/vtextension/contract")
    # What the host keeps of a command's output, which an extension's tests simulate.
    target_compile_definitions(vtextension_test PRIVATE
        VTEXTENSION_HOST_LIMITS_DIR="${PROJECT_SOURCE_DIR}/src/vtextension/contract/host-limits")
    # The Windows path grammar is checked against the corpus an extension's guest-side copy is tested with.
    target_compile_definitions(vtextension_test PRIVATE
        VTEXTENSION_WINDOWS_PATHS_CORPUS_DIR="${PROJECT_SOURCE_DIR}/src/vtextension/contract/windows-paths")
    # The golden texts the tests compare against.
    target_compile_definitions(vtextension_test PRIVATE VTEXTENSION_TESTDATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/testdata")
    if(CONTOUR_WASM_GUESTS)
        # The test cases that run a Rust guest exist only when the guests can be built.
        foreach(_guest IN ITEMS echo hostile sleeper spawner daemon-probe)
            set(_guest_inputs "")
            if(_guest STREQUAL "daemon-probe")
                # The probe embeds the corpus's manifest (include_str!): a change to it rebuilds the guest.
                set(_guest_inputs "${PROJECT_SOURCE_DIR}/src/vtextension/contract/manifest-v2/valid/daemon-probe.manifest")
            endif()
            contour_add_wasm_module(NAME ${_guest} CRATE ${PROJECT_SOURCE_DIR}/extensions/testing/${_guest}
                                    OUTPUT_VAR _guest_wasm DEPENDS ${_guest_inputs})
            add_dependencies(vtextension_test ${_guest}_wasm)
        endforeach()
        # The bundled extensions are built into the same directory, and tested from there.
        add_dependencies(vtextension_test contour_bundled_extensions)
        get_filename_component(VTEXTENSION_TEST_MODULE_DIR "${_guest_wasm}" DIRECTORY)
        target_compile_definitions(vtextension_test PRIVATE VTEXTENSION_TEST_MODULE_DIR="${VTEXTENSION_TEST_MODULE_DIR}")
        vtextension_add_daemon_probe(vtextension_test)
        if(TARGET bench-headless)
            # The throughput benchmark with a well-behaved and a spinning extension beside its terminal: a crash
            # in its extension rig fails the suite. What it measures is reported, not asserted.
            add_test(NAME bench_headless_throughput_extensions_smoke
                     COMMAND bench-headless throughput size 1 runs 1 kinds ascii screens primary indicator
                             extensions "${VTEXTENSION_TEST_MODULE_DIR}/echo.wasm,${VTEXTENSION_TEST_MODULE_DIR}/hostile.wasm"
                             extension-config mode=spin)
            # The daemon-extension rig (`--daemon-extension`): the probe is started granted, runs beside the
            # terminal and reports its phase at the end. The exit code is the verdict, a crash after the report
            # included: the tool exits non-zero when the extension does not stand in its Running phase.
            add_test(NAME bench_headless_throughput_daemon_extension_smoke
                     COMMAND bench-headless throughput size 1 runs 1 kinds ascii screens primary
                             daemon-extension "${VTEXTENSION_TEST_MODULE_DIR}/daemon_probe.wasm"
                             daemon-extension-config
                             "{\"worktree_root\":\"${CMAKE_CURRENT_BINARY_DIR}/bench-worktrees\",\"repos\":[{\"path\":\"${CMAKE_CURRENT_BINARY_DIR}\"}]}")
            set_tests_properties(bench_headless_throughput_daemon_extension_smoke PROPERTIES
                                 FAIL_REGULAR_EXPRESSION "not running" LABELS bench TIMEOUT 60)
            if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
                add_test(NAME bench_headless_memory_extensions_smoke
                         COMMAND bench-headless memory panes 2 seconds 0
                                 extensions "${VTEXTENSION_TEST_MODULE_DIR}/echo.wasm")
            endif()
        endif()
    else()
        message(STATUS "[vtextension] CONTOUR_EXTENSIONS_BUNDLED is OFF: the Rust-guest test cases are compiled out, and SKIP.")
    endif()
    # The tests run real guests in this process, on WAMR's backend, named rather than the program's selection:
    # they start no extension host process. Its own tests are added by its directory.
    target_link_libraries(vtextension_test PRIVATE vtextension_wamr vtextension_remote vtextension_remote_wire glaze::glaze core::testing Catch2::Catch2 contour_test_trace)

    # Compiles the headers other modules include (the GUI, vthost) without glaze on the include path: a public
    # header that pulled in ControlCodec.hpp, or anything else naming glaze, fails to build here, as it would in
    # the GUI. Built with vtextension_test, so that its suite cannot pass with such a leak.
    add_library(vtextension_public_headers_test OBJECT testing/PublicHeaders.cpp)
    target_link_libraries(vtextension_public_headers_test PRIVATE vtextension)
    add_dependencies(vtextension_test vtextension_public_headers_test)
    add_test(NAME vtextension_test COMMAND vtextension_test)

    if(NOT WIN32)
        # Catch2's TEST_CASE expands __COUNTER__, which Clang flags as a C2y extension under -Werror.
        target_compile_options(vtextension_test PRIVATE -Wno-c2y-extensions)
    endif()
endif()

# The engines' backends: WAMR's always, as the tests run guests in this process on it; Wasmtime's wherever one
# was found (../../cmake/ContourThirdParties.cmake).
add_subdirectory(wasm/wamr)
if(CONTOUR_HAVE_WASMTIME)
    add_subdirectory(wasm/wasmtime)
endif()

# Whether the extension host locks itself down with the Linux sandbox (wasm/host/Sandbox_linux.cpp): Linux, on the
# architectures whose system calls its filter numbers (host/linux/SystemCallRows.cpp). Keyed on those alone, as
# FreeBSD's and macOS's are on their systems, and not on _CONTOUR_SANDBOXED_PLATFORMS (../../CMakeLists.txt): taking
# a row out of that table changes where extensions run by default, and must never compile a sandbox out. Read by
# both directories below.
set(VTEXTENSION_LINUX_SANDBOX OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|aarch64|arm64)$")
    set(VTEXTENSION_LINUX_SANDBOX ON)
endif()
# Whether it locks itself down with FreeBSD's (wasm/host/Sandbox_freebsd.cpp): on FreeBSD, on every architecture,
# as Capsicum names no system call by number. Built, tested and run by the extension host on all of them, although
# only amd64, the one FreeBSD's CI runs the sandbox's tests on, is a row of _CONTOUR_SANDBOXED_PLATFORMS, which
# makes extensions run out of process by default.
set(VTEXTENSION_FREEBSD_SANDBOX OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
    set(VTEXTENSION_FREEBSD_SANDBOX ON)
    # That sandbox runs no Wasmtime: a row of _CONTOUR_SANDBOXES_WITHOUT_WASMTIME (../../CMakeLists.txt).
endif()
# Whether it locks itself down with macOS's (wasm/host/Sandbox_macos.cpp): a Seatbelt profile, on every
# architecture, both of macOS's being rows of _CONTOUR_SANDBOXED_PLATFORMS.
set(VTEXTENSION_MACOS_SANDBOX OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    set(VTEXTENSION_MACOS_SANDBOX ON)
endif()

# The protocol and channels between Contour and its extension host process, and the host's server; no engine,
# always built. After the backends: the host's tests run on Wasmtime's engine, where there is one.
add_subdirectory(wasm/remote)
add_subdirectory(wasm/host)

# The backend a program runs its extensions on, and the one name every program that composes one links: the
# GUI and `contour daemon` (../contour/CMakeLists.txt) and bench-headless. vtextension, vthost and the test
# executables do not; a test names the backend it runs on. Its target defines
# vtextension::wasm::makeDefaultBackend(): out of process, the remote backend over extension host processes
# (vtextension_out_of_process, wasm/remote/), which links no engine; in process, the engine
# CONTOUR_WASM_RUNTIME names.
add_library(vtextension_runtime INTERFACE)
if(CONTOUR_EXTENSION_HOST STREQUAL "out-of-process")
    target_link_libraries(vtextension_runtime INTERFACE vtextension_out_of_process)
else()
    target_link_libraries(vtextension_runtime INTERFACE vtextension_${CONTOUR_WASM_RUNTIME})
endif()
