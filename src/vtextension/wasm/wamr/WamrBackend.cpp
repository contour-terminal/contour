// SPDX-License-Identifier: Apache-2.0
#include <vtextension/wasm/wamr/WamrBackend.hpp>

#include <core/Utils.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <iterator>
#include <memory>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <wasm_export.h>

#include <vtextension/wasm/wamr/WamrGlobals.hpp>
#include <vtextension/wasm/wamr/WamrHandles.hpp>
#include <vtextension/wasm/wamr/WamrRuntime.hpp>
#include <vtextension/wasm/wamr/WamrThreadEnv.hpp>
#include <vtextension/wasm/wamr/WasiOverrides.hpp>

#ifdef _WIN32
    #include <Windows.h>
    #include <winioctl.h>
    #include <winternl.h>
#else
    #include <cerrno>

    #include <fcntl.h>
    #include <unistd.h>
#endif

namespace vtextension::wasm::wamr
{

namespace detail
{
    std::expected<int64_t, std::error_code> openNullDevice() noexcept
    {
#ifdef _WIN32
        auto* const handle = CreateFileW(L"NUL",
                                         GENERIC_READ | GENERIC_WRITE,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE,
                                         nullptr,
                                         OPEN_EXISTING,
                                         0,
                                         nullptr);
        if (handle == INVALID_HANDLE_VALUE)
            return std::unexpected(
                std::error_code { static_cast<int>(GetLastError()), std::system_category() });
        return static_cast<int64_t>(reinterpret_cast<intptr_t>(handle));
#else
        auto const fd = ::open("/dev/null", O_RDWR | O_CLOEXEC);
        if (fd < 0)
            return std::unexpected(std::error_code { errno, std::system_category() });
        return fd;
#endif
    }

#ifdef _WIN32
    namespace
    {
        /// FileFsDeviceInformation's record: the device a volume is on.
        struct FileFsDeviceInformation
        {
            ULONG deviceType;      ///< A FILE_DEVICE_* value.
            ULONG characteristics; ///< FILE_REMOVABLE_MEDIA and the like.
        };

        /// FS_INFORMATION_CLASS's FileFsDeviceInformation.
        constexpr auto FileFsDeviceInformationClass = 4;

        /// ntdll's NtQueryVolumeInformationFile(), which no import library of the SDK's names.
        using QueryVolumeInformationFile = NTSTATUS(NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, int);

        /// The ntdll functions the device type is asked through, looked up once; a missing one is null.
        struct DeviceFunctions
        {
            QueryVolumeInformationFile queryVolumeInformation = nullptr; ///< NtQueryVolumeInformationFile.
            decltype(&::RtlNtStatusToDosError) toWin32Error = nullptr;   ///< RtlNtStatusToDosError.
        };

        [[nodiscard]] DeviceFunctions const& deviceFunctions() noexcept
        {
            static auto const functions = [] {
                // Every Windows process has ntdll loaded; it is never unloaded.
                auto* const ntdll = GetModuleHandleW(L"ntdll.dll");
                if (ntdll == nullptr)
                    return DeviceFunctions {};
                return DeviceFunctions {
                    .queryVolumeInformation = reinterpret_cast<QueryVolumeInformationFile>(
                        GetProcAddress(ntdll, "NtQueryVolumeInformationFile")),
                    .toWin32Error = reinterpret_cast<decltype(&::RtlNtStatusToDosError)>(
                        GetProcAddress(ntdll, "RtlNtStatusToDosError")),
                };
            }();
            return functions;
        }

        [[nodiscard]] std::error_code win32Error(DWORD code) noexcept
        {
            return std::error_code { static_cast<int>(code), std::system_category() };
        }

        [[nodiscard]] std::expected<uint32_t, std::error_code> deviceTypeOf(void* handle) noexcept
        {
            auto const& functions = deviceFunctions();
            if (functions.queryVolumeInformation == nullptr || functions.toWin32Error == nullptr)
                return std::unexpected(win32Error(ERROR_PROC_NOT_FOUND));
            auto status = IO_STATUS_BLOCK {};
            auto information = FileFsDeviceInformation {};
            if (auto const result = functions.queryVolumeInformation(
                    handle, &status, &information, sizeof(information), FileFsDeviceInformationClass);
                result < 0)
                return std::unexpected(win32Error(functions.toWin32Error(result)));
            return information.deviceType;
        }
    } // namespace

    DeviceTypeQuery systemDeviceTypeQuery()
    {
        return &deviceTypeOf;
    }

    std::expected<int64_t, std::error_code> copyNullDeviceOf(void* handle,
                                                             DeviceTypeQuery const& deviceTypeOf)
    {
        if (handle == nullptr || handle == INVALID_HANDLE_VALUE)
            return std::unexpected(win32Error(ERROR_INVALID_HANDLE));
        // A character device with no console mode may as well be a serial or a parallel port: the device
        // type is what tells NUL apart.
        return deviceTypeOf(handle).and_then(
            [handle](uint32_t type) -> std::expected<int64_t, std::error_code> {
                if (type != FILE_DEVICE_NULL)
                    return std::unexpected(win32Error(ERROR_BAD_DEVICE));
                // Asked for explicitly rather than the source's own: a copy lacking either access fails here,
                // at startup, saying so, and not at a guest's first write. The launcher opens it with exactly
                // these generic rights, which the system maps to the file's specific ones as it copies.
                auto copy = HANDLE { nullptr };
                if (!DuplicateHandle(GetCurrentProcess(),
                                     handle,
                                     GetCurrentProcess(),
                                     &copy,
                                     GENERIC_READ | GENERIC_WRITE,
                                     FALSE,
                                     0))
                    return std::unexpected(win32Error(GetLastError()));
                return static_cast<int64_t>(reinterpret_cast<intptr_t>(copy));
            });
    }

    std::expected<int64_t, std::error_code> copyInheritedNullDevice()
    {
        return copyNullDeviceOf(GetStdHandle(STD_INPUT_HANDLE), systemDeviceTypeQuery());
    }
#endif

    void closeNullDevice(int64_t handle) noexcept
    {
#ifdef _WIN32
        CloseHandle(reinterpret_cast<HANDLE>(static_cast<intptr_t>(handle)));
#else
        ::close(static_cast<int>(handle));
#endif
    }
} // namespace detail

namespace
{
    /// @return An opener that opens with @p open, and says what the system said as a refusal of one cause.
    [[nodiscard]] NullDeviceOpener openerOf(std::expected<int64_t, std::error_code> (*open)())
    {
        return [open]() -> std::expected<int64_t, NullDeviceRefusal> {
            return open().transform_error(
                [](std::error_code cause) { return NullDeviceRefusal { .causes = { cause } }; });
        };
    }
} // namespace

NullDeviceOpener systemNullDeviceOpener()
{
    return openerOf(&detail::openNullDevice);
}

NullDeviceOpener firstNullDeviceOf(std::vector<NullDeviceOpener> openers)
{
    return [openers = std::move(openers)]() -> std::expected<int64_t, NullDeviceRefusal> {
        auto refusal = NullDeviceRefusal {};
        for (auto const& open: openers)
        {
            auto opened = open();
            if (opened)
                return opened;
            std::ranges::copy(opened.error().causes, std::back_inserter(refusal.causes));
        }
        if (refusal.causes.empty())
            refusal.causes.push_back(std::make_error_code(std::errc::no_such_device));
        return std::unexpected(std::move(refusal));
    };
}

NullDeviceOpener hostNullDeviceOpener()
{
#ifdef _WIN32
    return firstNullDeviceOf({ systemNullDeviceOpener(), openerOf(&detail::copyInheritedNullDevice) });
#else
    return systemNullDeviceOpener();
#endif
}

OpenNullDevice::~OpenNullDevice()
{
    detail::closeNullDevice(_handle);
}

NullDevice NullDevice::openPerRuntime(NullDeviceOpener open)
{
    return NullDevice { std::move(open), nullptr };
}

std::expected<NullDevice, NullDeviceRefusal> NullDevice::openShared(NullDeviceOpener const& open)
{
    return open().transform(
        [](int64_t handle) { return NullDevice { {}, std::make_shared<OpenNullDevice const>(handle) }; });
}

std::expected<std::shared_ptr<OpenNullDevice const>, ExtensionError> NullDevice::forRuntime() const
{
    if (_shared)
        return _shared;
    auto const handle = _open();
    if (!handle)
        return std::unexpected(ExtensionError::RuntimeUnavailable);
    return std::make_shared<OpenNullDevice const>(*handle);
}

/// The host functions of one runtime, as registered with WAMR: one native-symbol array per import
/// module. WAMR keeps (and sorts) the very arrays, and the names they point to, until they are
/// unregistered, so each group owns its own and never moves them. What a module links to (trampoline,
/// signature, attachment) lives as long as the process (@see HostNative).
class HostRegistrations
{
  public:
    /// Registers @p hostFunctions with the running runtime.
    /// @return The registrations; `RuntimeUnavailable` if WAMR refused one, or there is no trampoline
    ///         for one (more than MaxHostFunctions, or one taking more than MaxHostParameters).
    [[nodiscard]] static std::expected<std::unique_ptr<HostRegistrations>, ExtensionError> create(
        std::span<HostFunction const> hostFunctions)
    {
        auto registrations = std::make_unique<HostRegistrations>();
        for (auto const [index, function]: core::views::enumerate(hostFunctions))
        {
            auto const native = hostNative(function.parameterCount, index);
            if (!native)
                return std::unexpected(ExtensionError::RuntimeUnavailable);
            registrations->groupOf(function.module)
                .entries.push_back(Entry { .name = std::string { function.name }, .native = *native });
        }
        auto const registered =
            std::ranges::all_of(registrations->_groups, [](std::unique_ptr<Group> const& group) {
                return group->publish().has_value();
            });
        if (!registered)
            return std::unexpected(ExtensionError::RuntimeUnavailable);
        return registrations;
    }

    HostRegistrations() = default;
    HostRegistrations(HostRegistrations const&) = delete;
    HostRegistrations(HostRegistrations&&) = delete;
    HostRegistrations& operator=(HostRegistrations const&) = delete;
    HostRegistrations& operator=(HostRegistrations&&) = delete;
    ~HostRegistrations() = default;

  private:
    /// One host function's name and what it is registered as.
    struct Entry
    {
        std::string name;  ///< The import's field name.
        HostNative native; ///< Its trampoline, signature and attachment.
    };

    /// The host functions of one import module.
    struct Group
    {
        std::string module;                ///< The import module name.
        std::vector<Entry> entries;        ///< Complete before publish(), never changed after.
        std::vector<NativeSymbol> symbols; ///< What WAMR holds while registered; points into entries.

        Group() = default;
        Group(Group const&) = delete;
        Group(Group&&) = delete;
        Group& operator=(Group const&) = delete;
        Group& operator=(Group&&) = delete;

        ~Group()
        {
            if (!symbols.empty())
                detail::unregisterNatives(module.c_str(), symbols.data());
        }

        /// Registers the group with WAMR.
        /// @return Nothing once WAMR holds it; `RuntimeUnavailable` if WAMR refused it.
        [[nodiscard]] std::expected<void, ExtensionError> publish()
        {
            auto table = std::vector<NativeSymbol> {};
            table.reserve(entries.size());
            for (auto const& entry: entries)
                table.push_back(NativeSymbol { .symbol = entry.name.c_str(),
                                               .func_ptr = entry.native.function,
                                               .signature = entry.native.signature,
                                               .attachment = entry.native.attachment });
            if (auto registered = detail::registerNativesRaw(module.c_str(), table); !registered)
                return registered;
            symbols = std::move(table); // moving a vector keeps its buffer, which WAMR now holds
            return {};
        }
    };

    /// @return The group of @p module, added if there is none yet.
    [[nodiscard]] Group& groupOf(std::string_view module)
    {
        auto const existing = std::ranges::find_if(
            _groups, [&](std::unique_ptr<Group> const& group) { return group->module == module; });
        if (existing != _groups.end())
            return **existing;
        auto& group = *_groups.emplace_back(std::make_unique<Group>());
        group.module = std::string { module };
        return group;
    }

    std::vector<std::unique_ptr<Group>> _groups;
};

std::expected<std::shared_ptr<WamrRuntime>, ExtensionError> WamrRuntime::create(
    RuntimeLimits limits, std::span<HostFunction const> hostFunctions, NullDevice const& nullDevice)
{
    // WAMR caps a table at MaxTableElements at the least (TableCaps.hpp): a higher cap it would not keep.
    if (limits.tableElements > MaxTableElements)
        return std::unexpected(ExtensionError::RuntimeUnavailable);
    auto device = nullDevice.forRuntime();
    if (!device)
        return std::unexpected(device.error());
    if (auto acquired = acquireRuntime(); !acquired)
        return std::unexpected(acquired.error());

    detail::installMemoryGrowthHandler();
    if (!detail::registerWasiOverrides())
    {
        releaseRuntime();
        return std::unexpected(ExtensionError::RuntimeUnavailable);
    }
    auto hostRegistrations = HostRegistrations::create(hostFunctions);
    if (!hostRegistrations)
    {
        releaseRuntime();
        return std::unexpected(ExtensionError::RuntimeUnavailable);
    }

    try
    {
        return std::make_shared<WamrRuntime>(
            PrivateTag {}, limits, std::move(*device), std::move(*hostRegistrations));
    }
    catch (...)
    {
        // The runtime's constructor did not complete, so what it was to be handed is released here,
        // the registrations while the runtime they are registered with is still up.
        hostRegistrations->reset();
        releaseRuntime();
        throw;
    }
}

WamrRuntime::WamrRuntime(PrivateTag /*unused*/,
                         RuntimeLimits limits,
                         std::shared_ptr<OpenNullDevice const> nullDevice,
                         std::unique_ptr<HostRegistrations> hostRegistrations) noexcept:
    _limits { limits },
    _nullDevice { std::move(nullDevice) },
    _hostRegistrations { std::move(hostRegistrations) }
{
}

WamrRuntime::~WamrRuntime()
{
    _hostRegistrations.reset();
    _nullDevice.reset();
    releaseRuntime();
}

std::expected<std::shared_ptr<IWasmModule>, ExtensionError> WamrRuntime::load(ModuleIdentity /*identity*/,
                                                                              std::vector<std::byte> bytes)
{
    return loadModule(shared_from_this(), std::move(bytes));
}

namespace
{
    /// A thread's WAMR environment, held for as long as the guard lives.
    class WamrThreadGuard final: public IThreadGuard
    {
      public:
        explicit WamrThreadGuard(ThreadEnv threadEnv) noexcept: _threadEnv { std::move(threadEnv) } {}

        [[nodiscard]] uint64_t generation() const noexcept override { return _threadEnv.generation(); }

      private:
        ThreadEnv _threadEnv;
    };

    /// The facade over WAMR's process-wide state.
    class WamrBackend final: public IWasmBackend
    {
      public:
        explicit WamrBackend(WamrConfig config) noexcept: _config { std::move(config) } {}

        [[nodiscard]] std::expected<std::shared_ptr<IWasmRuntime>, ExtensionError> createRuntime(
            RuntimeLimits limits, std::span<HostFunction const> hostFunctions) override
        {
            return WamrRuntime::create(limits, hostFunctions, _config.nullDevice)
                .transform([](std::shared_ptr<WamrRuntime> runtime) -> std::shared_ptr<IWasmRuntime> {
                    return runtime;
                });
        }

        [[nodiscard]] std::expected<std::unique_ptr<IThreadGuard>, ExtensionError> enterThread() override
        {
            return ThreadEnv::enter().transform([](ThreadEnv threadEnv) -> std::unique_ptr<IThreadGuard> {
                return std::make_unique<WamrThreadGuard>(std::move(threadEnv));
            });
        }

        [[nodiscard]] bool isCurrentThreadPrepared() const override
        {
            return ThreadEnv::isCurrentThreadPrepared();
        }

        [[nodiscard]] uint64_t runtimeGeneration() const noexcept override
        {
            return wamr::runtimeGeneration();
        }

        [[nodiscard]] BackendCapabilities capabilities() const noexcept override
        {
            return BackendCapabilities { .memoryGrowth = MemoryGrowthReporting::Reported };
        }

      private:
        WamrConfig _config;
    };
} // namespace

std::unique_ptr<IWasmBackend> makeWamrBackend(WamrConfig config)
{
    return std::make_unique<WamrBackend>(std::move(config));
}

} // namespace vtextension::wasm::wamr
