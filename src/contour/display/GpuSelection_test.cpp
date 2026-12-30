// SPDX-License-Identifier: Apache-2.0
#include <contour/display/GpuSelection.hpp>

#include <catch2/catch_test_macros.hpp>

#include <optional>
#include <string_view>
#include <vector>

using namespace contour;
using namespace contour::display;

namespace
{
// Listed discrete-first on purpose: the ranking, not the listing order, must decide.
[[nodiscard]] std::vector<GpuCandidate> hybrid()
{
    return {
        { .title = "NVIDIA GeForce RTX 4070",
          .id = { 0x10de, 0x2820 },
          .kind = GpuKind::Discrete,
          .output = GpuOutput::Offscreen,
          .driver = "nouveau" },
        { .title = "llvmpipe",
          .id = { 0x0000, 0x0000 },
          .kind = GpuKind::Cpu,
          .output = GpuOutput::Offscreen,
          .driver = {} },
        { .title = "Intel integrated GPU",
          .id = { 0x8086, 0xa788 },
          .kind = GpuKind::Integrated,
          .output = GpuOutput::DrivesDisplay,
          .driver = "i915" },
    };
}

[[nodiscard]] config::GpuSelector selector(config::GpuPreference preference)
{
    return config::GpuSelector { .preference = preference, .id = std::nullopt };
}
} // namespace

TEST_CASE("chooseGpu: each preference follows its ranking row", "[gpu]")
{
    CHECK(chooseGpu(hybrid(), selector(config::GpuPreference::Auto))->index == 2);
    CHECK(chooseGpu(hybrid(), selector(config::GpuPreference::Integrated))->index == 2);
    CHECK(chooseGpu(hybrid(), selector(config::GpuPreference::Discrete))->index == 0);
}

TEST_CASE("chooseGpu: integrated falls back to discrete, never to the CPU rasterizer", "[gpu]")
{
    auto const dgpuOnly = std::vector<GpuCandidate> { hybrid()[1], hybrid()[0] };
    CHECK(chooseGpu(dgpuOnly, selector(config::GpuPreference::Integrated))->index == 1);
}

TEST_CASE("chooseGpu: discrete without a discrete GPU takes the integrated one", "[gpu]")
{
    auto const igpuOnly = std::vector<GpuCandidate> { hybrid()[1], hybrid()[2] }; // llvmpipe, Intel
    auto const choice = chooseGpu(igpuOnly, selector(config::GpuPreference::Discrete));
    REQUIRE(choice.has_value());
    CHECK(choice->index == 1);
    CHECK(choice->outcome == RequestOutcome::Satisfied);
}

TEST_CASE("chooseGpu: a specific id is honoured; a missing one falls back to auto and says so", "[gpu]")
{
    auto const hit = chooseGpu(
        hybrid(), { .preference = config::GpuPreference::Specific, .id = config::PciId { 0x10de, 0x2820 } });
    REQUIRE(hit.has_value());
    CHECK(hit->index == 0);
    CHECK(hit->outcome == RequestOutcome::Satisfied);

    auto const miss = chooseGpu(
        hybrid(), { .preference = config::GpuPreference::Specific, .id = config::PciId { 0x1002, 0x7340 } });
    REQUIRE(miss.has_value());
    CHECK(miss->index == 2);
    CHECK(miss->outcome == RequestOutcome::FellBack);
}

TEST_CASE("chooseGpu: no candidates means no choice", "[gpu]")
{
    CHECK_FALSE(chooseGpu({}, selector(config::GpuPreference::Auto)).has_value());
}

TEST_CASE("inventoryKindOf: an adapter of unknown kind takes the inventory's kind for its id", "[gpu]")
{
    // Qt's Direct3D adapters report every hardware adapter as UnknownDevice.
    auto const unknown = [](config::PciId id) {
        return GpuCandidate {
            .title = "x", .id = id, .kind = GpuKind::Other, .output = GpuOutput::Offscreen, .driver = {}
        };
    };
    CHECK(inventoryKindOf(unknown({ 0x8086, 0xa788 }), hybrid()) == GpuKind::Integrated);
    CHECK(inventoryKindOf(unknown({ 0x10de, 0x2820 }), hybrid()) == GpuKind::Discrete);
    CHECK(inventoryKindOf(unknown({ 0x1002, 0x7340 }), hybrid()) == GpuKind::Other); // not in the inventory

    // A kind the adapter does report is kept: the API knows better than a heuristic.
    auto warp = unknown({ 0x1414, 0x008c });
    warp.kind = GpuKind::Cpu;
    CHECK(inventoryKindOf(warp, hybrid()) == GpuKind::Cpu);
}

TEST_CASE("reportedRenderingDevice: a software rasterizer is told by its kind or its name", "[gpu]")
{
    using config::RenderingDevice;
    struct Row
    {
        std::string_view deviceName;
        GpuKind kind;
        std::optional<RenderingDevice> expected;
    };
    for (auto const& row: {
             // OpenGL reports "<vendor> <renderer> <version>" and no kind.
             Row { "Mesa llvmpipe (LLVM 19.1.7, 256 bits) 4.5 (Core Profile) Mesa 25.0.7",
                   GpuKind::Other,
                   RenderingDevice::Software },
             Row {
                 "Mesa softpipe 3.3 (Core Profile) Mesa 25.0.7", GpuKind::Other, RenderingDevice::Software },
             Row { "Microsoft Corporation GDI Generic 1.1.0", GpuKind::Other, RenderingDevice::Software },
             // Direct3D on WARP.
             Row { "Microsoft Basic Render Driver", GpuKind::Other, RenderingDevice::Software },
             // Vulkan says so itself, whatever the name.
             Row { "some CPU device", GpuKind::Cpu, RenderingDevice::Software },
             Row { "", GpuKind::Cpu, RenderingDevice::Software },
             Row { "Intel Mesa Intel(R) Graphics (RPL-S) 4.6", GpuKind::Other, RenderingDevice::Hardware },
             Row { "NVIDIA GeForce RTX 4070 Laptop GPU", GpuKind::Other, RenderingDevice::Hardware },
             Row { "AMD Radeon RX 7600", GpuKind::Discrete, RenderingDevice::Hardware },
             Row { "Apple M3", GpuKind::Other, RenderingDevice::Hardware },
             // Nothing reported: the setting decides.
             Row { "", GpuKind::Other, std::nullopt },
         })
    {
        INFO("device: '" << row.deviceName << "'");
        CHECK(reportedRenderingDevice(row.deviceName, row.kind) == row.expected);
    }
}

TEST_CASE("expectedRenderingDevice: only the software backend lets expect a software renderer", "[gpu]")
{
    using config::RenderingBackend;
    using config::RenderingDevice;
    CHECK(expectedRenderingDevice(RenderingBackend::Software) == RenderingDevice::Software);
    for (auto const backend: { RenderingBackend::Auto,
                               RenderingBackend::OpenGL,
                               RenderingBackend::Vulkan,
                               RenderingBackend::Direct3D11,
                               RenderingBackend::Direct3D12,
                               RenderingBackend::Metal })
        CHECK(expectedRenderingDevice(backend) == RenderingDevice::Hardware);
}

TEST_CASE("gpuInUseLine: names the GPU the scene graph runs on", "[gpu]")
{
    auto const discrete = selector(config::GpuPreference::Discrete);
    CHECK(gpuInUseLine("NVIDIA GeForce RTX 4070 Laptop GPU", { 0x10de, 0x2820 }, "Vulkan", discrete)
          == "GPU: 'NVIDIA GeForce RTX 4070 Laptop GPU' 10de:2820 via Vulkan (requested: discrete)");
    // OpenGL reports no PCI id; a 0000:0000 would only mislead.
    CHECK(gpuInUseLine(
              "Intel Mesa Intel(R) Graphics (RPL-S)", {}, "OpenGL", selector(config::GpuPreference::Auto))
          == "GPU: 'Intel Mesa Intel(R) Graphics (RPL-S)' via OpenGL (requested: auto)");
}
