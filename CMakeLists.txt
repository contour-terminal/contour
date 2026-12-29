cmake_minimum_required(VERSION 3.25 FATAL_ERROR)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

include(Version)
GetVersionInformation(CONTOUR_VERSION CONTOUR_VERSION_STRING)
file(WRITE "${CMAKE_BINARY_DIR}/version.txt" "${CONTOUR_VERSION_STRING}")

# Before project(), which is where CMake consumes it. This is a property of the code, not
# of any one build configuration, so it lives here rather than being restated in every
# preset and CI job: 13.3 is the first macOS whose libc++ exports the floating-point
# std::to_chars that <format> needs, and we use std::format throughout. Building against
# an older target fails to compile with "'to_chars' has been explicitly marked unavailable".
if(APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "13.3" CACHE STRING "Minimum macOS version to build for")
endif()

project(contour VERSION "${CONTOUR_VERSION}" LANGUAGES CXX C)

# setting defaults
if (NOT(CMAKE_CXX_STANDARD))
    set(CMAKE_CXX_STANDARD 23)
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_COLOR_DIAGNOSTICS ON)

# Ninja starts as many link steps as there are cores, and the tail of this build is a dozen test
# executables that each pull the whole tree in with debug info. Four of those linking at once
# exhausted the 16 GB x86_64 GitHub runner: the kernel took the runner agent with it, and the job
# reported "The runner has received a shutdown signal" and exit 143 -- a message that reads like
# infrastructure and is not. It struck four times out of five, always between ninja steps 608 and
# 610 of 623, i.e. always in the concurrent-link phase, while the arm64 GCC and x86_64 Clang jobs
# of the very same runs passed (Clang's debug info is smaller, and it never tipped over).
#
# The cap is on LINK steps only, which is where the memory goes; compiling still uses every core,
# and that is where the build actually spends its time. CONTOUR_LINK_JOBS raises or lowers it for
# a machine that wants something else.
set(CONTOUR_LINK_JOBS "2" CACHE STRING "Maximum number of concurrent link steps (Ninja generators)")
if(CMAKE_GENERATOR MATCHES "Ninja")
    set_property(GLOBAL APPEND PROPERTY JOB_POOLS contour_link_pool=${CONTOUR_LINK_JOBS})
    # Read when each target is created, so it must be set before any add_subdirectory() below.
    set(CMAKE_JOB_POOL_LINK contour_link_pool)
endif()

# The same for a handful of COMPILE steps: the test sources a recent GCC needed 3 to 4 GB for at -O2 -g (measured before CI moved to Release). Two of
# them compiling at once, beside the other jobs, ran the 16 GB arm64 GCC runner out of memory. They compile in a pool of
# their own, one at a time by default, while every other source still uses every core;
# src/contour/CMakeLists.txt names them, and how they were chosen.
# CONTOUR_HEAVY_COMPILE_JOBS raises or lowers the pool's depth for a machine that wants something else.
set(CONTOUR_HEAVY_COMPILE_JOBS "1"
    CACHE STRING "Maximum number of concurrent compiles of the heaviest test sources (Ninja generators)")
if(CMAKE_GENERATOR MATCHES "Ninja")
    set_property(GLOBAL APPEND PROPERTY JOB_POOLS contour_heavy_compile_pool=${CONTOUR_HEAVY_COMPILE_JOBS})
endif()

if((CMAKE_CXX_COMPILER_ID STREQUAL "Clang") OR (CMAKE_CXX_COMPILER_ID STREQUAL "GNU"))
    set(CMAKE_CXX_FLAGS_DEBUG "-Og -g")
endif()

# Enable parallel building if CL.exe is used
if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /MP")
endif()

# Compiler caching. Loaded before any compiler invocation so that CPM-fetched dependencies
# get cached too. CompileCache.cmake prefers the pace-cc launcher (when installed and
# PACE_ADDR names a daemon), falls back to sccache and then ccache, and no-ops when none
# is usable. It also declares the USE_COMPILER_CACHE option that gates all of it.
include(CompileCache)
include(ClangTidy)

if(NOT WIN32 AND NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    # A production build is a Release build (cmake/ProductionBuildRefusals.cmake), so asking for one
    # without naming a build type gets that one rather than a refusal.
    if(CONTOUR_PRODUCTION_BUILD)
        set(CMAKE_BUILD_TYPE Release CACHE STRING "Choose the build mode." FORCE)
    else()
        set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Choose the build mode." FORCE)
    endif()
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release MinSizeRel RelWithDebInfo)
endif()

# Setting intermediate output directories for Windows
if(WIN32)
    get_property(_isMultiConfig GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
    if(_isMultiConfig)
        set(_base_suffix "/$<CONFIG>")
    else()
        set(_base_suffix "")
    endif()
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}${_base_suffix}/bin")
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}${_base_suffix}/lib")
    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}${_base_suffix}/lib")
endif()

find_package(Threads)

if(DEFINED MSVC)
    add_definitions(-D_USE_MATH_DEFINES)
    add_definitions(-DNOMINMAX)
    add_compile_options(/utf-8)
    add_compile_options(/nologo)
    add_compile_options(/bigobj)
endif()

# libc++ before 20 -- Xcode 16's, and the one FreeBSD 15 ships in its base system -- declares std::jthread and
# std::stop_token only behind -fexperimental-library. core-cpp's StopToken uses them when __cpp_lib_jthread says
# they exist, and the threaded tests use std::jthread outright. libc++ 20 (Xcode 26), libstdc++ and Microsoft's
# library declare them without the flag, so it is passed only where std::jthread needs it.
#
# The probe starts a thread, so it links the thread library: FreeBSD's libc has no pthread_create, and without
# Threads::Threads the probe fails to link there whether std::jthread is declared or not.
include(CheckCXXSourceCompiles)
include(CMakePushCheckState)
set(_jthreadProbe "#include <thread>\nint main() { auto thread = std::jthread { [] {} }; }")
cmake_push_check_state(RESET)
set(CMAKE_REQUIRED_LIBRARIES Threads::Threads)
check_cxx_source_compiles("${_jthreadProbe}" CONTOUR_STD_HAS_JTHREAD)
if(NOT CONTOUR_STD_HAS_JTHREAD)
    set(CMAKE_REQUIRED_FLAGS "-fexperimental-library")
    check_cxx_source_compiles("${_jthreadProbe}" CONTOUR_STD_HAS_EXPERIMENTAL_JTHREAD)
    if(CONTOUR_STD_HAS_EXPERIMENTAL_JTHREAD)
        set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fexperimental-library")
        # Objective-C++ sources (the Cocoa adapters and their tests) include the same headers, so they need it too.
        set(CMAKE_OBJCXX_FLAGS "${CMAKE_OBJCXX_FLAGS} -fexperimental-library")
    endif()
endif()
cmake_pop_check_state()

if (CONTOUR_BUILD_WITH_MIMALLOC)
    add_definitions(-DCONTOUR_BUILD_WITH_MIMALLOC)
endif()

# Enables STL container checker if not building a release.
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    add_definitions(-D_GLIBCXX_ASSERTIONS)
endif()

find_program(ADDR2LINE NAMES addr2line llvm-addr2line)
set(ADDR2LINE_DEFAULT OFF)
if(NOT("${ADDR2LINE}" STREQUAL ""))
    set(ADDR2LINE_DEFAULT ON)
endif()
message(STATUS "addr2line: ${ADDR2LINE}")

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(MAINTAINER_MODE ON)
else()
    set(MAINTAINER_MODE OFF)
endif()

option(CONTOUR_TESTING "Enables building of unittests for libterminal [default: ${MAINTAINER_MODE}]" ${MAINTAINER_MODE})
option(CONTOUR_TESTING_CORE_CPP "Builds the unit tests of the vendored core-cpp (vendor/core-cpp); needs core-cpp v0.2.1 or later [default: OFF]" OFF)
option(CONTOUR_VERIFY_STATE "Enables expensive internal terminal-state invariant checks (Grid/Terminal verifyState) [default: ${MAINTAINER_MODE}]" ${MAINTAINER_MODE})
option(CONTOUR_FRONTEND_GUI "Enables GUI frontend." ON)
option(CONTOUR_COVERAGE "Builds with codecov [default: OFF]" OFF)
option(CONTOUR_SANITIZE "Builds with Address sanitizer enabled [default: OFF]" "OFF")
option(CONTOUR_PRODUCTION_BUILD "Builds Contour's own code with link-time optimization and the platform's exploit mitigations, as the packages are built [default: OFF]" OFF)
option(CONTOUR_STACKTRACE_ADDR2LINE "Uses addr2line to pretty-print SEGV stacktrace." ${ADDR2LINE_DEFAULT})
option(CONTOUR_BUILD_WITH_MIMALLOC "Builds with mimalloc [default: OFF]" OFF)
option(CONTOUR_INSTALL_TOOLS "Installs tools, if built [default: OFF]" OFF)
option(CONTOUR_PACKAGE_TERMINFO "Package terminfo files" ON)
option(CONTOUR_WITH_UTEMPTER "Build with utempter support [default: ON]" ON)
option(CONTOUR_WITH_SYSTEMD "Build with systemd support: each session runs in a systemd scope of its own, so an out-of-memory kill inside one cannot stop Contour [default: ON]" ON)
option(CONTOUR_USE_CPM "Use CPM to fetch dependencies [default: ON]" ON)
option(CONTOUR_BUILD_STATIC "Link to static libraries [default: OFF]" OFF)
option(CONTOUR_BUILD_NATIVE "Build for native architecture [default: OFF]" OFF)
option(CONTOUR_EXTENSIONS "Enables WebAssembly status-line extensions [default: ON]" ON)
include(CMakeDependentOption)
cmake_dependent_option(CONTOUR_EXTENSIONS_BUNDLED "Builds the bundled status-line extensions; needs cargo and the wasm32-wasip1 Rust target [default: ON]" ON "CONTOUR_EXTENSIONS" OFF)
# Where status-line extensions run: out-of-process, in contour-extension-host processes Contour starts, one
# per extension, each locked in the platform's sandbox; or in-process, inside Contour itself. Out of process
# by default where Contour has a sandbox for the extension host, a row of _CONTOUR_SANDBOXED_PLATFORMS each:
# <CMAKE_SYSTEM_NAME>:<regular expression matching CMAKE_SYSTEM_PROCESSOR>. Elsewhere a helper would be
# refused for running unconfined, and extensions would not run at all.
set(_CONTOUR_SANDBOXED_PLATFORMS
    "Linux:^(x86_64|AMD64|aarch64|arm64)$"
    "Windows:^(AMD64|x86_64)$"
    "FreeBSD:^(amd64|x86_64)$"
    "Darwin:^(arm64|x86_64)$"
)
set(CONTOUR_SANDBOXED_PLATFORM OFF)
foreach(_platform IN LISTS _CONTOUR_SANDBOXED_PLATFORMS)
    string(FIND "${_platform}" ":" _platform_separator)
    string(SUBSTRING "${_platform}" 0 ${_platform_separator} _platform_system)
    math(EXPR _platform_separator "${_platform_separator} + 1")
    string(SUBSTRING "${_platform}" ${_platform_separator} -1 _platform_processors)
    if(CMAKE_SYSTEM_NAME STREQUAL _platform_system AND CMAKE_SYSTEM_PROCESSOR MATCHES "${_platform_processors}")
        set(CONTOUR_SANDBOXED_PLATFORM ON)
    endif()
endforeach()
set(_CONTOUR_EXTENSION_HOSTS out-of-process in-process)
if(CONTOUR_SANDBOXED_PLATFORM)
    set(_CONTOUR_EXTENSION_HOST_DEFAULT out-of-process)
else()
    set(_CONTOUR_EXTENSION_HOST_DEFAULT in-process)
endif()
set(CONTOUR_EXTENSION_HOST "${_CONTOUR_EXTENSION_HOST_DEFAULT}" CACHE STRING
    "Where status-line extensions run: out-of-process or in-process [default: out-of-process where the extension host has a sandbox]")
set_property(CACHE CONTOUR_EXTENSION_HOST PROPERTY STRINGS ${_CONTOUR_EXTENSION_HOSTS})
if(CONTOUR_EXTENSIONS AND NOT CONTOUR_EXTENSION_HOST IN_LIST _CONTOUR_EXTENSION_HOSTS)
    message(FATAL_ERROR "CONTOUR_EXTENSION_HOST is \"${CONTOUR_EXTENSION_HOST}\", which is not where extensions can "
                        "run. Known: ${_CONTOUR_EXTENSION_HOSTS}.")
endif()
# The WebAssembly engine that runs the extensions: in the extension host where they run out of process, in
# Contour itself where they run in process. Each value names a backend directory, src/vtextension/wasm/<value>/;
# adding an engine is adding that directory and a value here. Empty, the default, picks once the third parties
# are resolved (below): wasmtime, which compiles guests to native code, where a Wasmtime was found and
# extensions run out of process, on a system whose sandbox can run it; wamr, which interprets them, otherwise.
# Wasmtime runs only in the extension host, whose sandbox lets it make the code it compiled executable; Contour
# itself never may. Checked only when extensions are built: nothing reads it otherwise.
set(CONTOUR_WASM_RUNTIME "" CACHE STRING
    "WebAssembly engine running status-line extensions: wasmtime or wamr [default: wasmtime where one is found and extensions run out of process, else wamr]")
set(_CONTOUR_WASM_RUNTIMES wamr wasmtime)
# The systems whose extension-host sandbox cannot run wasmtime, a CMAKE_SYSTEM_NAME each: the default picks wamr
# there, and wasmtime chosen explicitly is refused. FreeBSD's caps the host's whole address space (RLIMIT_AS) at
# twice the memory its guests may hold and some headroom (src/vtextension/wasm/host/HostBootstrap.hpp,
# addressSpaceCap()), which fits WAMR; Wasmtime reserves gigabytes of address space for each guest memory and its
# guard, which no such cap leaves it.
set(_CONTOUR_SANDBOXES_WITHOUT_WASMTIME FreeBSD)
set_property(CACHE CONTOUR_WASM_RUNTIME PROPERTY STRINGS ${_CONTOUR_WASM_RUNTIMES})
if(CONTOUR_EXTENSIONS AND CONTOUR_WASM_RUNTIME)
    if(NOT CONTOUR_WASM_RUNTIME IN_LIST _CONTOUR_WASM_RUNTIMES)
        message(FATAL_ERROR "CONTOUR_WASM_RUNTIME is \"${CONTOUR_WASM_RUNTIME}\", which is not a WebAssembly "
                            "engine Contour has a backend for. Known: ${_CONTOUR_WASM_RUNTIMES}.")
    endif()
    if(CONTOUR_WASM_RUNTIME STREQUAL "wasmtime" AND CONTOUR_EXTENSION_HOST STREQUAL "in-process")
        message(FATAL_ERROR "CONTOUR_WASM_RUNTIME is wasmtime, which runs extensions only in the extension host, "
                            "but CONTOUR_EXTENSION_HOST is in-process. Choose CONTOUR_EXTENSION_HOST=out-of-process, "
                            "or CONTOUR_WASM_RUNTIME=wamr.")
    endif()
    if(CONTOUR_WASM_RUNTIME STREQUAL "wasmtime" AND CMAKE_SYSTEM_NAME IN_LIST _CONTOUR_SANDBOXES_WITHOUT_WASMTIME)
        message(FATAL_ERROR "CONTOUR_WASM_RUNTIME is wasmtime, which the extension host's ${CMAKE_SYSTEM_NAME} "
                            "sandbox cannot run: it caps the host's address space below what Wasmtime reserves "
                            "for guest memory. Configure with CONTOUR_WASM_RUNTIME=wamr.")
    endif()
endif()
# Whether the extension host can run Wasmtime: set ON by cmake/ContourThirdParties.cmake once a Wasmtime
# resolves (the pinned prebuilt archive, or an installed one), never by the user.
set(CONTOUR_HAVE_WASMTIME OFF)
option(CONTOUR_CARGO_OFFLINE "Runs cargo with --offline, for builds from vendored crates [default: OFF]" OFF)
option(CONTOUR_TRACY "Compiles Tracy profiler instrumentation into contour [default: OFF]" OFF)
option(CONTOUR_TRACY_TOOLS "Builds Tracy's capture and csvexport CLI tools [default: OFF]" OFF)
option(CONTOUR_TRACY_GUI "Builds the Tracy profiler GUI [default: OFF]" OFF)
option(CONTOUR_TRACY_GUI_X11 "Builds the Tracy GUI against X11 instead of Wayland [default: OFF]" OFF)
option(CONTOUR_TRACY_SAMPLING "Tracy captures call stacks of every thread [default: ON]" ON)
option(CONTOUR_TRACY_CELL_ZONES "Tracy records a zone per cell per renderer; makes traces very large [default: OFF]" OFF)
if(CONTOUR_BUILD_STATIC)
    set(BUILD_SHARED_LIBS OFF)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
    set(CMAKE_LINK_SEARCH_END_STATIC ON)
    set(CMAKE_EXE_LINKER_FLAGS "-static-libgcc -static-libstdc++")
endif()

if(NOT WIN32 AND NOT CONTOUR_SANITIZE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CONTOUR_SANITIZE "OFF" CACHE STRING "Choose the sanitizer mode." FORCE)
    set_property(CACHE CONTOUR_SANITIZE PROPERTY STRINGS OFF address thread)
endif()

if(CONTOUR_BUILD_NATIVE)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -march=native")
endif()

# ----------------------------------------------------------------------------
# code coverage

if(CONTOUR_COVERAGE AND NOT MSVC)
    # Linked into every executable, compiled into the first-party code only: src/CMakeLists.txt instruments it.
    set(CMAKE_EXE_LINKER_FLAGS "--coverage ${CMAKE_EXE_LINKER_FLAGS}")
    set(CONTOUR_CODE_COVERAGE_ENABLED ON)
else()
    set(CONTOUR_CODE_COVERAGE_ENABLED OFF)
endif()

if(NOT(CONTOUR_SANITIZE STREQUAL "OFF"))
    # Map the selected sanitizer mode to its -fsanitize set. "address" also enables UndefinedBehaviorSanitizer
    # (ASan+UBSan compose; ASan+TSan do not). Keep the flags in one variable so both the compile and the link
    # step receive them — a sanitizer runtime must be linked in, not only compiled against.
    if(CONTOUR_SANITIZE STREQUAL "address")
        set(CONTOUR_SANITIZE_FLAGS "-fsanitize=address,undefined -fsanitize-address-use-after-scope")
    elseif(CONTOUR_SANITIZE STREQUAL "thread")
        set(CONTOUR_SANITIZE_FLAGS "-fsanitize=thread")
    else()
        set(CONTOUR_SANITIZE_FLAGS "-fsanitize=${CONTOUR_SANITIZE}")
    endif()
    message(STATUS "Enabling ${CONTOUR_SANITIZE} sanitizer (flags: ${CONTOUR_SANITIZE_FLAGS}).")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fno-omit-frame-pointer ${CONTOUR_SANITIZE_FLAGS}")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -fno-omit-frame-pointer ${CONTOUR_SANITIZE_FLAGS}")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} ${CONTOUR_SANITIZE_FLAGS}")
    set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} ${CONTOUR_SANITIZE_FLAGS}")
else()
    message(STATUS "No sanitizer enabled.")
endif()

# A production build refuses the configurations that are not the shipped one now, before the dependencies
# are fetched.
if(CONTOUR_PRODUCTION_BUILD)
    include(ProductionBuildRefusals)
endif()

if(CONTOUR_TESTING)
    enable_testing()

    # A lint gate registered here is Python, not shell, so that it runs on every platform this
    # project supports. These two used to be bash, guarded by `if(NOT WIN32)`, which left Windows
    # developers — and the Windows CI job, the one job that invokes `ctest` directly — with no spell
    # check and no workflow check at all. The other scripts/check-*.sh remain bash because CI is
    # their only caller; the rule is that anything ctest runs has to be portable. Both gates fetch
    # their tool on demand and skip gracefully when it cannot be obtained, so neither is gated on a
    # build target and both run in a fresh tree.
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        # One line per gate. The label and timeout are applied to whatever this registers, so a new
        # gate cannot land outside `ctest -L lint` by someone forgetting a second edit — which is
        # the same silently-skipped-check problem these gates exist to catch.
        set(CONTOUR_LINT_GATES "")
        macro(contour_add_lint_gate name script)
            add_test(NAME ${name}
                     COMMAND ${Python3_EXECUTABLE}
                             "${CMAKE_CURRENT_SOURCE_DIR}/scripts/${script}" ${ARGN})
            list(APPEND CONTOUR_LINT_GATES ${name})
        endmacro()

        # Lint the GitHub Actions workflows locally so a workflow-file error (which silently breaks
        # CI dispatch on GitHub — a check-suite with zero jobs failing at 0s) is caught before it is
        # pushed.
        contour_add_lint_gate(check_workflows check-workflows.py)

        # The workflow rules (required checks stay runnable on pull requests; only release-tag jobs write
        # releases), tested against inline fixtures; it needs neither the network nor actionlint.
        contour_add_lint_gate(check_workflows_selftest check-workflows.py --self-test)

        # Which compiler-cache generations the prune after a master build deletes (the newest of each key
        # stays, nothing but a ccache entry is touched), against inline fixtures; no network.
        contour_add_lint_gate(prune_cache_generations_selftest prune-cache-generations.py --self-test)

        # What the Windows and macOS CI jobs hand vcpkg to fetch archives gitlab.freedesktop.org refuses
        # them. Skips nothing: git is there wherever the lint gates run.
        contour_add_lint_gate(fetch_gitlab_archive_selftest fetch-gitlab-archive.py --self-test)

        # Which of vcpkg's packages the Windows and macOS CI jobs keep between runs, and under which key.
        contour_add_lint_gate(vcpkg_package_cache_selftest vcpkg-package-cache.py --self-test)

        # What a nightly run's outcome does to the issue that stands for it (open, comment, close), and what
        # the issue says, against inline fixtures; no network.
        contour_add_lint_gate(report_nightly_failure_selftest report-nightly-failure.py --self-test)

        # The Windows installer's WiX patch file fails only at `cpack` time on a Windows runner, after a
        # full build; the rule CPack enforces (each fragment Id once) is checked here on every platform.
        contour_add_lint_gate(check_wix_patch check-wix-patch.py)
        contour_add_lint_gate(check_wix_patch_selftest check-wix-patch.py --self-test)

        # The executables of ours a Windows package ships, as its package check lists them, are signed: each is in
        # the signers' OwnBinaries and in the SignPath artifact configuration, which nothing else compares.
        contour_add_lint_gate(check_windows_signing_lists check-windows-signing-lists.py)
        contour_add_lint_gate(check_windows_signing_lists_selftest check-windows-signing-lists.py --self-test)

        # metainfo.xml and the application .desktop files, held to what Flathub's build accepts: its markup,
        # caption and dating rules in Python, then appstreamcli and desktop-file-validate where installed
        # (CI sets CHECK_APPSTREAM_REQUIRE_TOOL so a missing validator fails there instead of skipping).
        contour_add_lint_gate(check_appstream check-appstream.py)
        contour_add_lint_gate(check_appstream_selftest check-appstream.py --self-test)

        # The release/tag rules of scripts/check-release.py (CI's check_release job), against inline samples.
        contour_add_lint_gate(check_release_selftest check-release.py --self-test)

        # .github/release.json lists the files a release attaches; its patterns must be well formed, and
        # the selection rules (one file per pattern, in order) are checked against inline samples.
        contour_add_lint_gate(check_release_assets release-assets.py)
        contour_add_lint_gate(check_release_assets_selftest release-assets.py --self-test)

        # The winget submission of a release: the UpgradeCodes its manifest rows expect must be declared in the
        # packaging sources, and the rules that plan a release and check Komac's manifest are tested inline.
        contour_add_lint_gate(check_winget_upgrade_codes winget-release.py)
        contour_add_lint_gate(check_winget_upgrade_codes_selftest winget-release.py --self-test)

        # The production-build check, tested against inline fixtures; the real check, which reads a
        # build's compile database and binary, is registered beside the binary it reads.
        contour_add_lint_gate(check_production_build_selftest check-production-build.py --self-test)

        # How a macOS bundle is signed (scripts/macos-bundle.py sign): the extension host alone carries its
        # entitlement, and only on a compiling engine, signed before the bundle, which alone carries the app's.
        # Checked against a stand-in
        # bundle, on every platform, without codesign.
        contour_add_lint_gate(check_macos_bundle_selftest macos-bundle.py --self-test)

        # How a fetched dependency's patch is applied (cmake/ApplyPatchOnce.cmake): an unpatched tree is patched,
        # a patched one left alone, a half-patched one refused, without a terminal to answer any question.
        find_package(Git QUIET)
        if(GIT_EXECUTABLE)
            add_test(NAME check_apply_patch_once_selftest
                     COMMAND "${CMAKE_COMMAND}" -D "GIT_EXECUTABLE=${GIT_EXECUTABLE}"
                             -D "WORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/apply-patch-once-test"
                             -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/ApplyPatchOnceTest.cmake")
            list(APPEND CONTOUR_LINT_GATES check_apply_patch_once_selftest)
        endif()

        # Spell-check the tree. CI runs this very script, so a local `ctest` run and the CI gate
        # cannot disagree — that is what stops a spelling failure from costing an extra push. CI
        # sets CHECK_SPELLING_REQUIRE_TOOL so the skip cannot turn into a false green there.
        contour_add_lint_gate(check_spelling check-spelling.py)

        # The justification rule in `_typos.toml` is the only thing keeping the exception list from
        # growing back into the 2,237-entry allow-list it replaced, and its parser has been wrong
        # before. This case needs no network, so it stays meaningful on an offline clone where the
        # gate above skips.
        contour_add_lint_gate(check_spelling_selftest check-spelling.py --self-test)

        # Each WebAssembly runtime is reached only from its backend: no WAMR or Wasmtime C header outside
        # src/vtextension/wasm/wamr/ or wasmtime/, no backend header outside it either, no contour::wamr or
        # contour::wasmtime in vtextension's or vthost's build, and no executable linking both. The extension
        # host's headers (src/vtextension/wasm/host/) stay with the backends, the helper and the tests. The
        # self-test checks the patterns themselves, so a pattern that matches nothing cannot pass as a clean tree.
        contour_add_lint_gate(check_wasm_runtime_containment check-wasm-runtime-containment.py)
        contour_add_lint_gate(check_wasm_runtime_containment_selftest check-wasm-runtime-containment.py --self-test)

        # Fixtures recorded from real tools (a Claude Code session log, a forge CLI's JSON) hold no address,
        # account, home directory, real UUID or token: the scrubber's allowlist drops them, and this gate checks
        # that it held. Its self-test, and the scrubber's, hold both to planted samples.
        contour_add_lint_gate(check_fixture_privacy check-fixture-privacy.py)
        contour_add_lint_gate(check_fixture_privacy_selftest check-fixture-privacy.py --self-test)
        contour_add_lint_gate(scrub_session_log_selftest scrub-session-log.py --self-test)

        # No platform test below the keyboard normalizer: the router, the default-binding table and the
        # session's key path are platform-neutral, so a platform macro or BuildKeyboardPlatformKind there
        # fails this gate. The self-test keeps the scanner itself honest.
        contour_add_lint_gate(check_input_platform_neutral check-input-platform-neutral.py)
        contour_add_lint_gate(check_input_platform_neutral_selftest check-input-platform-neutral.py --self-test)

        # No fork() or forkpty() in a threaded process: every first-party spawn is a posix_spawn of this
        # executable in trampoline mode, and only the single-threaded trampoline forks (an allowlist in the
        # script names it and the crash-path addr2line). Test code is exempt; the self-test keeps the scanner honest.
        contour_add_lint_gate(check_no_threaded_fork check-no-threaded-fork.py)
        contour_add_lint_gate(check_no_threaded_fork_selftest check-no-threaded-fork.py --self-test)

        # No identifier named after one of the Windows SDK's lowercase object-like macros (near, far, pascal,
        # cdecl, small, hyper): <windows.h> rewrites it in any translation unit that sees the SDK, so the build
        # breaks only on Windows. Test code included; the self-test keeps the scanner itself honest.
        contour_add_lint_gate(check_windows_macro_identifiers check-windows-macro-identifiers.py)
        contour_add_lint_gate(check_windows_macro_identifiers_selftest check-windows-macro-identifiers.py --self-test)

        # The PTY keeper includes nothing of the terminal engine: no vtbackend, vtparser or vtworkspace header,
        # and of vthost only its own and proto/Wire.hpp. The self-test keeps the scanner itself honest.
        contour_add_lint_gate(check_keeper_includes check-keeper-includes.py)
        contour_add_lint_gate(check_keeper_includes_selftest check-keeper-includes.py --self-test)

        # The chrome QML takes every colour from the palette or from chromeStyle. This gate fails on a hex
        # literal or an all-numeric Qt.rgba( in src/contour/qml and src/contour/styles, so a hardcoded
        # colour cannot return; the self-test keeps the scanner itself honest.
        contour_add_lint_gate(check_qml_colors check-qml-colors.py)
        contour_add_lint_gate(check_qml_colors_selftest check-qml-colors.py --self-test)

        # The same QML takes its sizes from chromeStyle. This gate counts numeric size literals per file
        # against scripts/qml-size-literal-baseline.txt, which only shrinks: a new literal fails, and so
        # does a file below its baseline.
        contour_add_lint_gate(check_qml_sizes check-qml-sizes.py)
        contour_add_lint_gate(check_qml_sizes_selftest check-qml-sizes.py --self-test)

        # ...and its faces from chromeStyle.type or the session: a family named in QML ("monospace") is one
        # the platform may not have, and macOS and Windows substitute a proportional face for it.
        contour_add_lint_gate(check_qml_fonts check-qml-fonts.py)
        contour_add_lint_gate(check_qml_fonts_selftest check-qml-fonts.py --self-test)

        # The compile-time measurement script's aggregator, checked on embedded fixture traces in both
        # Source event shapes Clang emits; the measurement itself is run by hand (docs/internals/build-times.md).
        contour_add_lint_gate(measure_compile_times_selftest measure-compile-times.py --self-test)

        # The planner behind scripts/clang-tidy-diff.sh (clang-tidy on a PR's changed lines): which TU lints
        # which changed header line. Fixture-only, no compiler; a header that no TU includes must fail the
        # plan rather than be skipped.
        contour_add_lint_gate(tidy_diff_plan_selftest tidy-diff-plan.py --self-test)

        # The headers kept light stay light: scripts/include-budget.txt rows say which header must not
        # transitively include which, and a failure prints the include chain. A row naming a header that
        # no longer exists fails too, so a rename cannot make a row pass vacuously.
        contour_add_lint_gate(check_include_budget check-include-budget.py)
        contour_add_lint_gate(check_include_budget_selftest check-include-budget.py --self-test)

        # 300s, not the 120s these had as shell scripts: a cold cache now downloads the tool on
        # Windows too, and a CI runner's first run pays for both.
        set_tests_properties(${CONTOUR_LINT_GATES} PROPERTIES LABELS "lint" TIMEOUT 300)
    else()
        # A warning, not a status line: losing both lint gates is exactly the silent gap this
        # change set out to close, and it must not scroll past in a wall of configure output.
        message(WARNING "Python 3 not found: the lint gates (every contour_add_lint_gate "
                        "entry above) are not registered.")
    endif()
endif()
# ----------------------------------------------------------------------------

if(CONTOUR_USE_CPM)
    # download CPM.cmake
    file(
        DOWNLOAD
        https://github.com/cpm-cmake/CPM.cmake/releases/download/v0.43.1/CPM.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/cmake/CPM.cmake
        EXPECTED_HASH SHA256=1c40fc102ce9625d7de7eb14f541cab30cc3138dca627f0b0ec40293ce6c2934
    )
    include(${CMAKE_CURRENT_BINARY_DIR}/cmake/CPM.cmake)
endif()


# A search-path hint, not a requirement: cmake/FindQt.cmake returns immediately on Linux and the
# BSDs, and on Windows and macOS only appends whatever Qt it discovers to CMAKE_PREFIX_PATH, saying
# so in a status line when it finds none.
#
# Guarded all the same, because a hint that finds nothing still prints as though something were
# missing. Without the GUI frontend nothing in the build asks for Qt at all -- src/contour looks it
# up only inside the same guard -- so a machine with no Qt installed should hear nothing about it.
if(CONTOUR_FRONTEND_GUI)
    include(FindQt)
endif()

# Only Linux has systemd, and inside Flatpak the sandbox may not create units. Decided here, before
# the dependencies, because core-cpp's sleep/wake monitor follows this option too (see
# cmake/ContourThirdParties.cmake) and must see the final value, as vtpty's session scopes do.
if(NOT LINUX OR EXISTS "/.flatpak-info")
    set(CONTOUR_WITH_SYSTEMD OFF)
endif()

# The vendored third-party code (fetched via CPM/FetchContent) must NOT be run through clang-tidy: it
# has no .clang-tidy config (clang-tidy then aborts with "no checks enabled") and is not ours to lint.
# CMAKE_CXX_CLANG_TIDY is inherited by every target created after it is set, so stash it across the
# dependency fetch and restore it only for our own first-party src/ tree.
set(_CONTOUR_SAVED_CLANG_TIDY "${CMAKE_CXX_CLANG_TIDY}")
unset(CMAKE_CXX_CLANG_TIDY)
include(ContourThirdParties)
include(Tracy)
if(CONTOUR_EXTENSIONS)
    include(ContourCargo)
    # The engine, now that it is known whether a Wasmtime was found (CONTOUR_WASM_RUNTIME, above).
    if(NOT CONTOUR_WASM_RUNTIME)
        if(CONTOUR_HAVE_WASMTIME AND CONTOUR_EXTENSION_HOST STREQUAL "out-of-process"
           AND NOT CMAKE_SYSTEM_NAME IN_LIST _CONTOUR_SANDBOXES_WITHOUT_WASMTIME)
            set(CONTOUR_WASM_RUNTIME wasmtime)
        else()
            set(CONTOUR_WASM_RUNTIME wamr)
        endif()
    elseif(CONTOUR_WASM_RUNTIME STREQUAL "wasmtime" AND NOT CONTOUR_HAVE_WASMTIME)
        message(FATAL_ERROR "CONTOUR_WASM_RUNTIME is wasmtime, but no Wasmtime can be used: "
                            "${CONTOUR_WASMTIME_STRING}.")
    endif()
endif()
# Only the GUI draws text, so only the GUI has any use for a font to fall back to.
if(CONTOUR_FRONTEND_GUI)
    include(NerdFontSymbols)
    include(BundledEmojiFont)
endif()
set(CMAKE_CXX_CLANG_TIDY "${_CONTOUR_SAVED_CLANG_TIDY}")
# Everything added below is first-party: the production flags (LTO, hardening) reach only these targets.
include(ProductionBuild)
# Where extensions run out of process, contour links no engine: checked once every target exists.
include(ContourEngineFreeProgram)
if(CONTOUR_WASM_GUESTS)
    add_subdirectory(extensions)
endif()
add_subdirectory(src)
add_subdirectory(examples)
# LeakSanitizer's built-in suppressions (cmake/lsan-suppressions.txt), into every executable defined above;
# after them, since it walks the targets they define.
include(LeakSanitizerSuppressions)
contour_add_lsan_suppressions()

# ----------------------------------------------------------------------------
# Summary

if("${CMAKE_CXX_COMPILER_LAUNCHER}" STREQUAL "")
    set(USING_COMPILER_CACHE_STRING "OFF")
else()
    # The launcher may be a `cmake -E env NAME=VALUE ... <program>` wrapper; the program that
    # identifies the cache is always the last element. Report that rather than ${CCACHE}, which
    # CompileCache.cmake fills in from PATH even when another launcher was chosen.
    list(GET CMAKE_CXX_COMPILER_LAUNCHER -1 USING_COMPILER_CACHE_STRING)
endif()

if("${CMAKE_CXX_CLANG_TIDY}" STREQUAL "")
    set(USING_TIDY_STRING "OFF")
else()
    set(USING_TIDY_STRING "ON (${CMAKE_CXX_CLANG_TIDY})")
endif()

add_custom_target(package-verbose
    COMMAND ${CMAKE_CPACK_COMMAND} --config CPackConfig.cmake --verbose
    COMMENT "Build package with verbose output"
    VERBATIM
    USES_TERMINAL
)

macro(ContourConfigurationSummary)
    message(STATUS "==============================================================================")
    message(STATUS "    Contour (${CONTOUR_VERSION_STRING})")
    message(STATUS "------------------------------------------------------------------------------")
    message(STATUS "System:                                             ${CMAKE_SYSTEM_PROCESSOR} (${CMAKE_SYSTEM_NAME})")
    message(STATUS "Build type:                                         ${CMAKE_BUILD_TYPE}")
    message(STATUS "C++ standard:                                       C++${CMAKE_CXX_STANDARD} (${CMAKE_CXX_COMPILER_ID})")
    message(STATUS "Compiler cache:                                     ${USING_COMPILER_CACHE_STRING}")
    message(STATUS "Build with sanitizer:                               ${CONTOUR_SANITIZE}")
    message(STATUS "Production build (LTO, hardening):                  ${CONTOUR_PRODUCTION_BUILD}")
    message(STATUS "Build unit tests:                                   ${CONTOUR_TESTING}")
    message(STATUS "Verify terminal state invariants:                   ${CONTOUR_VERIFY_STATE}")
    message(STATUS "Enable with code coverage:                          ${CONTOUR_CODE_COVERAGE_ENABLED}")
    message(STATUS "Build contour frontend GUI:                         ${CONTOUR_FRONTEND_GUI}")
    message(STATUS "WebAssembly status-line extensions:                 ${CONTOUR_EXTENSIONS}")
    if(CONTOUR_EXTENSIONS)
        message(STATUS "|> Where extensions run:                            ${CONTOUR_EXTENSION_HOST}")
        message(STATUS "|> WebAssembly runtime:                             ${CONTOUR_WASM_RUNTIME}")
        message(STATUS "|> Wasmtime:                                        ${CONTOUR_WASMTIME_STRING}")
    endif()
    message(STATUS "Build contour using mimalloc:                       ${CONTOUR_BUILD_WITH_MIMALLOC}")
    message(STATUS "Clang Tidy:                                         ${USING_TIDY_STRING}")
    message(STATUS "|> Enable performance metrics:                      ${CONTOUR_PERF_STATS}")
    message(STATUS "------------------------------------------------------------------------------")
endmacro()

ContourThirdPartiesSummary2()
ContourConfigurationSummary()
