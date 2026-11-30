// SPDX-License-Identifier: Apache-2.0
//
// The WAMR engine an extension host process drives: how it shares memory, the one null device its runtimes
// share, and how it prepares a thread.
#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef __linux__
    #include <filesystem>
#endif

#ifdef _WIN32
    #define WIN32_LEAN_AND_MEAN
    #include <Windows.h>
    #include <winioctl.h>
#endif

#include <vtextension/wasm/WasmRuntime.hpp>
#include <vtextension/wasm/remote/proto/Pdu.hpp>
#include <vtextension/wasm/testing/BackendContract.hpp>
#include <vtextension/wasm/testing/DecoratedEngine.hpp>
#include <vtextension/wasm/wamr/WamrBackend.hpp>
#include <vtextension/wasm/wamr/WamrEngine.hpp>
#include <vtextension/wasm/wamr/WamrHandles.hpp>
#include <vtextension/wasm/wamr/WamrThreadEnv.hpp>

namespace contract = vtextension::wasm::testing::contract;
using vtextension::wasm::IWasmRuntime;
using vtextension::wasm::host::GuestCode;
using vtextension::wasm::remote::proto::MemoryMode;
using vtextension::wasm::wamr::firstNullDeviceOf;
using vtextension::wasm::wamr::linkedNativeCompilation;
using vtextension::wasm::wamr::makeWamrEngine;
using vtextension::wasm::wamr::NativeCompilation;
using vtextension::wasm::wamr::NullDeviceOpener;
using vtextension::wasm::wamr::NullDeviceRefusal;
using vtextension::wasm::wamr::systemNullDeviceOpener;
using vtextension::wasm::wamr::ThreadEnv;
using vtextension::wasm::wamr::WamrEngineConfig;
using vtextension::wasm::wamr::WamrEngineError;
using vtextension::wasm::wamr::wamrEngineErrorText;
using vtextension::wasm::wamr::WamrEngineFailure;
using vtextension::wasm::wamr::wamrEngineFailureText;

namespace
{

/// @return An opener of the system's null device that counts its calls in @p opened.
[[nodiscard]] NullDeviceOpener countingOpener(std::size_t& opened)
{
    return [&opened, open = systemNullDeviceOpener()] {
        ++opened;
        return open();
    };
}

/// @return How many descriptors this process holds open; nothing where the system does not say.
[[nodiscard]] std::optional<std::ptrdiff_t> openDescriptors()
{
#ifdef __linux__
    auto const entries = std::filesystem::directory_iterator { "/proc/self/fd" };
    return std::distance(std::filesystem::begin(entries), std::filesystem::end(entries));
#else
    return std::nullopt;
#endif
}

} // namespace

TEST_CASE("WamrEngine.copiesMemory", "[vtextension][wamr]")
{
    auto const made = makeWamrEngine();
    REQUIRE(made.has_value());
    auto const& engine = *made;
    CHECK(engine->memoryMode() == MemoryMode::Copy);
    CHECK(engine->memoryGuardBytes() == 0);
    CHECK(engine->guestCode() == GuestCode::Interpreted);
}

TEST_CASE("WamrEngine.keepsNoArtifacts", "[vtextension][wamr]")
{
    // The interpreter compiles nothing worth keeping: no runtime of it hands out artifacts.
    auto const made = makeWamrEngine();
    REQUIRE(made.has_value());
    auto const& engine = *made;
    auto const runtime = contract::createRuntime(*engine);
    CHECK(engine->artifactsOf(*runtime) == nullptr);
}

TEST_CASE("WamrEngine.decoratedKeepsNoArtifacts", "[vtextension][wamr]")
{
    // Nor does a decorated engine over it: the decorated runtime has no artifacts to forward to.
    auto made = makeWamrEngine();
    REQUIRE(made.has_value());
    auto decorated = vtextension::wasm::testing::DecoratedEngine {
        std::move(*made), [](std::unique_ptr<vtextension::wasm::IWasmInstance> instance) { return instance; }
    };
    auto const runtime = contract::createRuntime(decorated);
    CHECK(decorated.artifactsOf(*runtime) == nullptr);
}

TEST_CASE("WamrEngine.runtimesShareOneNullDevice", "[vtextension][wamr]")
{
    auto const before = openDescriptors();
    auto opened = std::size_t { 0 };
    {
        auto const made = makeWamrEngine(WamrEngineConfig { .openNullDevice = countingOpener(opened) });
        REQUIRE(made.has_value());
        auto const& engine = *made;
        CHECK(opened == 1);
        auto const afterEngine = openDescriptors();

        // Three runtimes, each instantiating a module that imports WASI, which binds the device: none opens
        // another, so a host that can no longer open one still runs them.
        auto runtimes = std::vector<std::shared_ptr<IWasmRuntime>> {};
        auto context = contract::RecordingHostContext {};
        for ([[maybe_unused]] auto const index: { 0, 1, 2 })
        {
            auto const& runtime = runtimes.emplace_back(contract::createRuntime(*engine));
            auto const module = contract::load(*runtime, contract::DescribedModule);
            CHECK(module->instantiate(context).has_value());
        }
        CHECK(opened == 1);
        CHECK(openDescriptors() == afterEngine);
    }
    // ... and it is closed with the engine and the last runtime.
    CHECK(openDescriptors() == before);
}

TEST_CASE("WamrEngine.holdsTheNullDeviceItOpened", "[vtextension][wamr]")
{
    // The one device the engine keeps is the one a sandbox that limits descriptor by descriptor must leave
    // it, and it is what the opener returned.
    auto opened = std::optional<int64_t> {};
    auto const made =
        makeWamrEngine(WamrEngineConfig { .openNullDevice = [&opened, open = systemNullDeviceOpener()] {
            auto handle = open();
            if (handle)
                opened = *handle;
            return handle;
        } });
    REQUIRE(made.has_value());
    REQUIRE(opened.has_value());
    auto const held = (*made)->heldDevices();
    REQUIRE(held.size() == 1);
#ifndef _WIN32
    CHECK(held.front() == static_cast<int>(*opened));
#endif
}

TEST_CASE("WamrEngine.prepareThreadIsIdempotent", "[vtextension][wamr]")
{
    auto const made = makeWamrEngine();
    REQUIRE(made.has_value());
    auto const& engine = *made;
    // Before any runtime exists, as a host prepares its threads before it locks itself down: on a thread
    // that did not bring the runtime up, and on the one that did.
    auto prepared = std::vector<bool> {};
    auto worker = std::thread { [&] {
        for ([[maybe_unused]] auto const index: { 0, 1 })
        {
            auto const result = engine->prepareThread();
            prepared.push_back(result.has_value() && engine->isCurrentThreadPrepared());
        }
        prepared.push_back(ThreadEnv::preparedGeneration() == engine->runtimeGeneration());
    } };
    worker.join();
    CHECK(prepared == std::vector { true, true, true });
    CHECK(engine->prepareThread().has_value());
    CHECK(engine->prepareThread().has_value());
    CHECK(engine->isCurrentThreadPrepared());
}

TEST_CASE("WamrEngine.refusesAWamrThatCompiles", "[vtextension][wamr]")
{
    // The build's WAMR interprets only; one that could compile is refused before anything is opened, as its
    // host's sandbox would otherwise kill it, or leave its code cache executable.
    CHECK(linkedNativeCompilation() == NativeCompilation::Absent);
    auto opened = std::size_t { 0 };
    // Counts without opening anything: refused first, it must not be called at all.
    auto const made = makeWamrEngine(
        WamrEngineConfig { .openNullDevice = [&opened]() -> std::expected<int64_t, NullDeviceRefusal> {
                              ++opened;
                              return std::unexpected(NullDeviceRefusal {
                                  .causes = { std::make_error_code(std::errc::no_such_device) } });
                          },
                           .nativeCompilation = [] { return NativeCompilation::Present; } });
    REQUIRE_FALSE(made.has_value());
    CHECK(made.error() == WamrEngineFailure { WamrEngineError::CompilesNativeCode });
    CHECK(opened == 0);
    CHECK_FALSE(wamrEngineErrorText(made.error().error).empty());
}

TEST_CASE("WamrEngine.nullDeviceRefusalNamesTheSystemsErrors", "[vtextension][wamr]")
{
    // A host that cannot open its null device says why, in the system's words, for every way it tried: what a
    // failing run needs, where a fallback's refusal is not the first one's.
    auto const first = std::error_code { 5, std::system_category() };
    auto const fallback = std::error_code { 1200, std::system_category() };
    auto const made = makeWamrEngine(WamrEngineConfig {
        .openNullDevice = [first, fallback]() -> std::expected<int64_t, NullDeviceRefusal> {
            return std::unexpected(NullDeviceRefusal { .causes = { first, fallback } });
        } });
    REQUIRE_FALSE(made.has_value());
    CHECK(made.error()
          == WamrEngineFailure { WamrEngineError::NullDeviceUnavailable, std::vector { first, fallback } });
    auto const text = wamrEngineFailureText(made.error());
    INFO(text);
    CHECK(text.starts_with("the null device could not be opened (error 5: "));
    CHECK(text.contains("; then error 1200: "));
    CHECK(text.ends_with(")"));
    CHECK_FALSE(text.contains('\n'));
}

TEST_CASE("NullDevice.firstOpenerThatOpensIsUsed", "[vtextension][wamr]")
{
    // Each opener is tried in turn; the first that opens wins, and when none does, every refusal is said.
    using Result = std::expected<int64_t, NullDeviceRefusal>;
    auto const errorOf = [](int code) {
        return std::error_code { code, std::system_category() };
    };
    auto const refusing = [errorOf](int code) {
        return NullDeviceOpener { [code, errorOf]() -> Result {
            return std::unexpected(NullDeviceRefusal { .causes = { errorOf(code) } });
        } };
    };
    auto const opening = [](int64_t handle) {
        return NullDeviceOpener { [handle]() -> Result { return handle; } };
    };
    struct Row
    {
        std::string_view what;
        std::vector<NullDeviceOpener> openers;
        Result expected;
    };
    auto const rows = std::vector<Row> {
        { .what = "the first opens", .openers = { opening(7), opening(8) }, .expected = 7 },
        { .what = "the second opens after the first is refused",
          .openers = { refusing(5), opening(8) },
          .expected = 8 },
        { .what = "none opens: every refusal, in order",
          .openers = { refusing(5), refusing(1200) },
          .expected = std::unexpected(NullDeviceRefusal { .causes = { errorOf(5), errorOf(1200) } }) },
        { .what = "nothing to try",
          .openers = {},
          .expected = std::unexpected(
              NullDeviceRefusal { .causes = { std::make_error_code(std::errc::no_such_device) } }) },
    };
    for (auto const& row: rows)
    {
        INFO(row.what);
        CHECK(firstNullDeviceOf(row.openers)() == row.expected);
    }
}

#ifdef _WIN32
namespace
{
/// Closes a handle the test opened.
struct HandleCloser
{
    void operator()(void* handle) const noexcept { CloseHandle(handle); }
};

/// A handle the test owns, closed however the case ends.
using OwnedHandle = std::unique_ptr<void, HandleCloser>;
} // namespace

TEST_CASE("NullDevice.copiesOnlyTheNullDevice", "[vtextension][wamr]")
{
    // A contained helper may not open NUL itself, so it copies the one its launcher made its standard input,
    // for reading and writing; a handle on any other device - a pipe, a console, a serial port - is refused.
    using vtextension::wasm::wamr::detail::copyNullDeviceOf;
    using vtextension::wasm::wamr::detail::DeviceTypeQuery;
    using vtextension::wasm::wamr::detail::systemDeviceTypeQuery;
    auto const errorOf = [](DWORD code) {
        return std::error_code { static_cast<int>(code), std::system_category() };
    };
    auto const deviceOf = [](uint32_t type) {
        return DeviceTypeQuery { [type](void* /*handle*/) -> std::expected<uint32_t, std::error_code> {
            return type;
        } };
    };
    auto const nul = OwnedHandle { CreateFileW(L"NUL",
                                               GENERIC_READ | GENERIC_WRITE,
                                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                                               nullptr,
                                               OPEN_EXISTING,
                                               0,
                                               nullptr) };
    REQUIRE(nul.get() != INVALID_HANDLE_VALUE);

    SECTION("the null device, as the system names it")
    {
        auto const copied = copyNullDeviceOf(nul.get(), systemDeviceTypeQuery());
        REQUIRE(copied.has_value());
        auto const copy = OwnedHandle { reinterpret_cast<HANDLE>(static_cast<intptr_t>(*copied)) };
        CHECK(copy.get() != nul.get());
        CHECK(systemDeviceTypeQuery()(copy.get()) == uint32_t { FILE_DEVICE_NULL });
        // Copied for writing: a guest's output reaches nobody, and fails nothing.
        auto written = DWORD { 0 };
        CHECK(WriteFile(copy.get(), "x", 1, &written, nullptr));
    }
    SECTION("another device")
    {
        CHECK(copyNullDeviceOf(nul.get(), deviceOf(FILE_DEVICE_SERIAL_PORT))
              == std::unexpected(errorOf(ERROR_BAD_DEVICE)));
        CHECK(copyNullDeviceOf(nul.get(), deviceOf(FILE_DEVICE_CONSOLE))
              == std::unexpected(errorOf(ERROR_BAD_DEVICE)));
    }
    SECTION("a device the system cannot name")
    {
        auto const refusing =
            DeviceTypeQuery { [errorOf](void* /*handle*/) -> std::expected<uint32_t, std::error_code> {
                return std::unexpected(errorOf(ERROR_ACCESS_DENIED));
            } };
        CHECK(copyNullDeviceOf(nul.get(), refusing) == std::unexpected(errorOf(ERROR_ACCESS_DENIED)));
    }
    SECTION("no handle at all")
    {
        CHECK(copyNullDeviceOf(nullptr, deviceOf(FILE_DEVICE_NULL))
              == std::unexpected(errorOf(ERROR_INVALID_HANDLE)));
        CHECK(copyNullDeviceOf(INVALID_HANDLE_VALUE, deviceOf(FILE_DEVICE_NULL))
              == std::unexpected(errorOf(ERROR_INVALID_HANDLE)));
    }
}
#endif
