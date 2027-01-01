// SPDX-License-Identifier: Apache-2.0
//
// Unit tests for the kitty graphics protocol's control-data parser, and for the grid effect of the
// commands that place an image.

#include <vtbackend/graphics/KittyGraphics.hpp>
#include <vtbackend/testing/Deflate.hpp>
#include <vtbackend/testing/MockTerm.hpp>

#include <core/Base64.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <format>
#include <functional>
#include <new>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

using namespace std::string_literals;
using namespace std::string_view_literals;
using namespace vtbackend;
using namespace vtbackend::kitty_graphics;

namespace
{
/// The terminal these cases run on: its cells are 1x1 pixels, so an image's extent in pixels is its extent in
/// cells. Built in, so no case can forget it; one that wants other cells sets them itself.
class KittyTerm: public MockTerm<vtpty::MockPty>
{
  public:
    /// @param size The page.
    /// @param rest Whatever else MockTerm takes.
    template <typename... Rest>
    explicit KittyTerm(PageSize size, Rest&&... rest): MockTerm { size, std::forward<Rest>(rest)... }
    {
        terminal.setCellPixelSize(ImageSize { Width(1), Height(1) });
    }
};
} // namespace

TEST_CASE("KittyGraphics.parse.minimal_query", "[kitty]")
{
    // The exact probe blessed/ucs-detect sends to decide whether the protocol is supported.
    auto const command = parseCommand("i=31,s=1,v=1,a=q,t=d,f=24;AAAA"sv);
    REQUIRE(command.has_value());
    CHECK(command->imageId == 31);
    CHECK(command->pixelWidth == 1);
    CHECK(command->pixelHeight == 1);
    CHECK(command->action == Action::Query);
    CHECK(command->medium == Medium::Direct);
    CHECK(command->format == Format::Rgb);
    CHECK(command->payload == "AAAA");
}

TEST_CASE("KittyGraphics.parse.compose_keys_are_frames_and_origins", "[kitty]")
{
    auto const command = parseCommand("a=c,i=1,r=7,c=9,w=23,h=27,X=4,Y=8,x=1,y=3"sv);
    REQUIRE(command.has_value());
    CHECK(command->action == Action::Compose);
    CHECK(command->composeSourceFrame == 7);
    CHECK(command->composeDestinationFrame == 9);
    CHECK(command->sourceWidth == 23);
    CHECK(command->sourceHeight == 27);
    CHECK(command->composeSourceX == 4);
    CHECK(command->composeSourceY == 8);
    CHECK(command->composeDestinationX == 1);
    CHECK(command->composeDestinationY == 3);
    CHECK(command->compositionMode == CompositionMode::AlphaBlend);
    CHECK_FALSE(command->doNotMoveCursor);
    CHECK(command->columns == 0);
    CHECK(command->rows == 0);
}

TEST_CASE("KittyGraphics.parse.compose_C_selects_overwrite", "[kitty]")
{
    auto const command = parseCommand("a=c,i=1,r=7,c=9,w=23,h=27,X=4,Y=8,x=1,y=3,C=1"sv);
    REQUIRE(command.has_value());
    CHECK(command->compositionMode == CompositionMode::Replace);
    CHECK_FALSE(command->doNotMoveCursor);
}

TEST_CASE("KittyGraphics.parse.frame_X_and_Y_keep_their_meaning", "[kitty]")
{
    auto const command = parseCommand("a=f,i=1,X=1,Y=5,x=2,y=3"sv);
    REQUIRE(command.has_value());
    CHECK(command->compositionMode == CompositionMode::Replace);
    CHECK(command->frameBackground == 5);
    CHECK(command->sourceX == 2);
    CHECK(command->sourceY == 3);
}

TEST_CASE("KittyGraphics.parse.defaults", "[kitty]")
{
    auto const command = parseCommand("i=1,s=1,v=1"sv);
    REQUIRE(command.has_value());
    // Transmit, direct, RGBA are the protocol's defaults, not ours to invent.
    CHECK(command->action == Action::Transmit);
    CHECK(command->medium == Medium::Direct);
    CHECK(command->transmissionFormat() == Format::Rgba);
    CHECK_FALSE(command->format.has_value());
    CHECK(command->compression == Compression::None);
    CHECK(command->zIndex == 0);
    CHECK_FALSE(command->moreChunksFollow);
}

TEST_CASE("KittyGraphics.parse.unicode_placement", "[kitty][placeholder]")
{
    auto const command = parseCommand("a=T,U=1,i=5,c=4,r=2"sv);
    REQUIRE(command.has_value());
    CHECK(command->placementKind == PlacementKind::Virtual);
    CHECK(command->columns == 4);
    CHECK(command->rows == 2);

    CHECK(parseCommand("a=T,i=5"sv)->placementKind == PlacementKind::Cursor);
    CHECK(parseCommand("a=T,U=0,i=5"sv)->placementKind == PlacementKind::Cursor);
    // kitty takes any non-zero U as a virtual placement.
    CHECK(parseCommand("a=T,U=2,i=5"sv)->placementKind == PlacementKind::Virtual);
}

TEST_CASE("KittyGraphics.parse.feature_query", "[kitty][placeholder]")
{
    auto const command = parseCommand("a=q,i=31,e=T,U=1"sv);
    REQUIRE(command.has_value());
    CHECK(command->action == Action::Query);
    CHECK(command->queryFeature == 'T');
    CHECK(parseCommand("a=q,i=31"sv)->queryFeature == 0);
    CHECK_FALSE(parseCommand("a=q,i=31,e=TT"sv).has_value());
}

TEST_CASE("KittyGraphics.parse.payload_may_contain_semicolons", "[kitty]")
{
    // Only the FIRST semicolon separates control data from payload; base64 never contains one, but a
    // splitting parser would still corrupt anything that did.
    auto const command = parseCommand("a=T,s=1,v=1;AA;BB"sv);
    REQUIRE(command.has_value());
    CHECK(command->payload == "AA;BB");
}

TEST_CASE("KittyGraphics.parse.rejects_malformed", "[kitty]")
{
    CHECK_FALSE(parseCommand("i"sv).has_value());
    CHECK_FALSE(parseCommand("i=1,zz"sv).has_value());
    CHECK(parseCommand("a=X"sv).error() == Error::InvalidAction);
    CHECK(parseCommand("f=7"sv).error() == Error::InvalidFormat);
    CHECK(parseCommand("t=x"sv).error() == Error::InvalidMedium);

    // Missing dimensions are NOT a parse error: a continuation chunk legitimately carries none, and
    // only the terminal knows whether one is in flight. @see KittyGraphics.missing_dimensions_refused.
    CHECK(parseCommand("a=T,f=24;AAAA"sv).has_value());
}

TEST_CASE("KittyGraphics.missing_dimensions_refused", "[kitty]")
{
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=5;AAAA\033\\"sv);
    CHECK(mock.terminal.peekInput().contains("EINVAL"));
}

TEST_CASE("KittyGraphics.parse.ignores_unknown_keys", "[kitty]")
{
    // The protocol grows. Honouring the keys we know beats rejecting the whole command.
    auto const command = parseCommand("i=7,s=1,v=1,Q=9"sv);
    REQUIRE(command.has_value());
    CHECK(command->imageId == 7);
}

TEST_CASE("KittyGraphics.parse.quietness", "[kitty]")
{
    CHECK_FALSE(parseCommand("i=1,s=1,v=1")->quietOnSuccess);
    CHECK(parseCommand("i=1,s=1,v=1,q=1")->quietOnSuccess);
    CHECK_FALSE(parseCommand("i=1,s=1,v=1,q=1")->quietAlways);
    CHECK(parseCommand("i=1,s=1,v=1,q=2")->quietAlways);
}

TEST_CASE("KittyGraphics.query_is_answered", "[kitty]")
{
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Gi=31,s=1,v=1,a=q,t=d,f=24;AAAA\033\\"sv);
    // blessed matches on exactly this shape: ESC _ G i=31 ; ... ESC \ containing "OK".
    CHECK(mock.terminal.peekInput() == "\033_Gi=31;OK\033\\");
}

TEST_CASE("KittyGraphics.query_validates_what_a_transmission_would_reject", "[kitty]")
{
    // `a=q` exists so an application can discover what a transmission would do WITHOUT performing
    // one. Answering OK and then failing the real transmission leaves it with nothing to fall back
    // to: its feature probe already said yes.
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };

    SECTION("a file medium on a terminal that reads none")
    {
        mock.writeToScreen("\033_Gi=31,s=1,v=1,a=q,t=t,f=24;AAAA\033\\"sv);
        CHECK(mock.terminal.peekInput() == "\033_Gi=31;EBADF:file not readable\033\\");
    }

    SECTION("compressed payload is supported")
    {
        mock.writeToScreen("\033_Gi=32,s=1,v=1,a=q,t=d,o=z,f=24;AAAA\033\\"sv);
        CHECK(mock.terminal.peekInput() == "\033_Gi=32;OK\033\\");
    }

    SECTION("missing dimensions on a raw pixel format")
    {
        mock.writeToScreen("\033_Gi=33,a=q,t=d,f=24;AAAA\033\\"sv);
        CHECK(mock.terminal.peekInput().contains("EINVAL"));
    }
}

TEST_CASE("KittyGraphics.lower_case_delete_keeps_the_image_data", "[kitty]")
{
    // In the protocol the CASE of `d=` decides how far the delete reaches: lower case removes
    // placements and leaves the data resident. The standard redraw idiom is `a=d,d=a` followed by
    // `a=p,i=1` -- destroying the data on the first step makes the second answer ENOENT.
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    mock.terminal.setCellPixelSize(ImageSize { Width(2), Height(2) });

    auto pixels = std::string {};
    for (int i = 0; i < 4; ++i)
        pixels += "\xFF\x00\x00\xFF"sv;
    mock.writeToScreen(std::format("\033_Ga=T,f=32,s=2,v=2,i=1;{}\033\\", core::base64::encode(pixels)));
    REQUIRE(mock.terminal.primaryScreen().at(LineOffset(0), ColumnOffset(0)).imageFragment());

    mock.writeToScreen("\033_Ga=d,d=a,i=1\033\\"sv);
    // The placement is gone ...
    CHECK_FALSE(mock.terminal.primaryScreen().at(LineOffset(0), ColumnOffset(0)).imageFragment());

    // ... but the image can still be placed again without retransmitting its pixels. The cursor is
    // homed first: `a=T` moved it past the image it displayed, and `a=p` places at the cursor.
    mock.terminal.flushInput();
    mock.writeToScreen("\033[H\033_Ga=p,i=1\033\\"sv);
    CHECK(!mock.terminal.peekInput().contains("ENOENT"));
    CHECK(mock.terminal.primaryScreen().at(LineOffset(0), ColumnOffset(0)).imageFragment());
}

TEST_CASE("KittyGraphics.upper_case_delete_frees_the_image_data", "[kitty]")
{
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    mock.terminal.setCellPixelSize(ImageSize { Width(2), Height(2) });

    auto pixels = std::string {};
    for (int i = 0; i < 4; ++i)
        pixels += "\xFF\x00\x00\xFF"sv;
    mock.writeToScreen(std::format("\033_Ga=T,f=32,s=2,v=2,i=1;{}\033\\", core::base64::encode(pixels)));

    mock.writeToScreen("\033_Ga=d,d=A,i=1\033\\"sv);
    mock.terminal.flushInput();
    mock.writeToScreen("\033_Ga=p,i=1\033\\"sv);
    CHECK(mock.terminal.peekInput().contains("ENOENT"));
}

TEST_CASE("KittyGraphics.upper_case_delete_all_frees_only_the_images_it_unplaced", "[kitty]")
{
    // `d=A` frees the images whose placements it removed, as kitty's free_only_matched does -- not every
    // image stored. One merely transmitted (`a=t`) for a later `a=p` had no placement to remove.
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=1,s=2,v=1;/wAAAP8A\033\\"sv);
    mock.writeToScreen("\033_Ga=t,f=24,i=2,s=2,v=1;/wAAAP8A\033\\"sv);

    mock.writeToScreen("\033_Ga=d,d=A\033\\"sv);
    mock.terminal.flushInput();
    mock.writeToScreen("\033[H\033_Ga=p,i=1\033\\"sv);
    CHECK(mock.terminal.peekInput().contains("ENOENT"));

    mock.terminal.flushInput();
    mock.writeToScreen("\033[H\033_Ga=p,i=2\033\\"sv);
    CHECK(mock.terminal.peekInput() == "\033_Gi=2;OK\033\\");
}

TEST_CASE("KittyGraphics.a_delete_aborts_a_chunked_transmission", "[kitty]")
{
    // A delete arriving while a chunked transmission is in progress is no continuation chunk: kitty aborts
    // the transmission and carries the delete out.
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=1,s=2,v=1;/wAAAP8A\033\\"sv);
    REQUIRE(mock.terminal.primaryScreen().at(LineOffset(0), ColumnOffset(0)).imageFragment());

    mock.writeToScreen("\033_Ga=t,f=24,i=2,s=2,v=1,m=1;/wAA\033\\"sv);
    mock.writeToScreen("\033_Ga=d,d=a\033\\"sv);
    CHECK_FALSE(mock.terminal.primaryScreen().at(LineOffset(0), ColumnOffset(0)).imageFragment());

    // The aborted transmission stored nothing.
    mock.terminal.flushInput();
    mock.writeToScreen("\033[H\033_Ga=p,i=2\033\\"sv);
    CHECK(mock.terminal.peekInput().contains("ENOENT"));
}

TEST_CASE("KittyGraphics.a_command_naming_no_image_is_never_answered", "[kitty]")
{
    // kitty answers only a command carrying `i=` or `I=`. An application that named no image reads no
    // reply, so even an error would land in its input as typed keys.
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };

    SECTION("a transmission it cannot store")
    {
        mock.writeToScreen("\033_Ga=t,f=24;AAAA\033\\"sv);
        CHECK(mock.terminal.peekInput().empty());
    }

    SECTION("a put of nothing")
    {
        mock.writeToScreen("\033_Ga=p\033\\"sv);
        CHECK(mock.terminal.peekInput().empty());
    }

    SECTION("control data that does not parse")
    {
        mock.writeToScreen("\033_Ga=t,zz\033\\"sv);
        CHECK(mock.terminal.peekInput().empty());
    }
}

TEST_CASE("KittyGraphics.an_endless_chunk_stream_is_abandoned_not_accumulated", "[kitty]")
{
    // Every byte a remote host writes ends up in the reassembly buffer, and a stream that never
    // sends its terminating m=0 would otherwise grow until the process is killed -- taking every
    // pane in the window with it. The transmission is abandoned whole rather than truncated: a
    // partial payload decoded against its declared dimensions is not an image.
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };

    auto const chunk = std::string(4096, 'A');
    mock.writeToScreen(std::format("\033_Ga=T,f=32,s=4096,v=4096,i=1,m=1;{}\033\\", chunk));

    auto const chunksToOverrun = (kitty_graphics::MaxChunkedPayloadSize / chunk.size()) + 2;
    for ([[maybe_unused]] auto const i: std::views::iota(size_t { 0 }, chunksToOverrun))
        mock.writeToScreen(std::format("\033_Gm=1;{}\033\\", chunk));

    CHECK(mock.terminal.peekInput().contains("EINVAL"));

    // Abandoning drops the opener, so the chunks still arriving open a fresh transmission of their
    // own -- bounded in turn. Close it, and the next complete transmission is read on its own terms.
    mock.writeToScreen("\033_Gm=0;\033\\"sv);
    mock.terminal.flushInput();
    mock.terminal.setCellPixelSize(ImageSize { Width(2), Height(2) });
    auto pixels = std::string {};
    for (int i = 0; i < 4; ++i)
        pixels += "\xFF\x00\x00\xFF"sv;
    mock.writeToScreen(std::format("\033_Ga=T,f=32,s=2,v=2,i=2;{}\033\\", core::base64::encode(pixels)));
    CHECK(mock.terminal.primaryScreen().at(LineOffset(0), ColumnOffset(0)).imageFragment());
}

TEST_CASE("KittyGraphics.hard_reset_drops_a_half_open_transmission", "[kitty]")
{
    // A program that dies mid-transmission leaves the opener engaged. Surviving RIS, it would
    // swallow the NEXT program's first graphics command as a continuation chunk -- taking the dead
    // command's format and dimensions instead of its own.
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    mock.terminal.setCellPixelSize(ImageSize { Width(2), Height(2) });

    mock.writeToScreen("\033_Ga=T,f=32,s=64,v=64,i=1,m=1;AAAA\033\\"sv); // no terminating m=0
    mock.writeToScreen("\033c"sv);                                       // RIS

    // A complete, well-formed transmission now succeeds on its own terms.
    auto pixels = std::string {};
    for (int i = 0; i < 4; ++i)
        pixels += "\xFF\x00\x00\xFF"sv;
    mock.terminal.flushInput();
    mock.writeToScreen(std::format("\033_Ga=T,f=32,s=2,v=2,i=2;{}\033\\", core::base64::encode(pixels)));

    CHECK(!mock.terminal.peekInput().contains("EINVAL"));
    CHECK(mock.terminal.primaryScreen().at(LineOffset(0), ColumnOffset(0)).imageFragment());
}

TEST_CASE("KittyGraphics.transmit_and_display_puts_an_image_in_the_grid", "[kitty]")
{
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    mock.terminal.setCellPixelSize(ImageSize { Width(2), Height(2) });

    // A 2x2 RGBA image: exactly one cell at this cell size.
    auto pixels = std::string {};
    for (int i = 0; i < 4; ++i)
        pixels += "\xFF\x00\x00\xFF"sv; // opaque red
    auto const encoded = core::base64::encode(pixels);

    mock.writeToScreen(std::format("\033_Ga=T,f=32,s=2,v=2,i=1;{}\033\\", encoded));

    auto const& cell = mock.terminal.primaryScreen().at(LineOffset(0), ColumnOffset(0));
    auto const fragment = cell.imageFragment();
    REQUIRE(fragment);
    CHECK(fragment->rasterizedImage().image().width() == Width(2));
    CHECK(fragment->rasterizedImage().image().height() == Height(2));
}

TEST_CASE("KittyGraphics.mismatched_payload_size_is_refused", "[kitty]")
{
    // The renderer reads width*height*bytesPerPixel from the buffer, so a short payload would be a
    // read past the end. It must be refused rather than stored.
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    mock.terminal.setCellPixelSize(ImageSize { Width(2), Height(2) });

    mock.writeToScreen(std::format("\033_Ga=T,f=32,s=64,v=64,i=2;{}\033\\", core::base64::encode("AAAA"sv)));

    CHECK(mock.terminal.peekInput().contains("EINVAL"));
    CHECK_FALSE(mock.terminal.primaryScreen().at(LineOffset(0), ColumnOffset(0)).imageFragment());
}

TEST_CASE("KittyGraphics.dimensions_whose_byte_size_wraps_are_refused", "[kitty]")
{
    // 2147549185 x 2147418113 is 2^62 + 1 pixels, so four bytes each wraps size_t to exactly 4: the
    // one-pixel payload below "matches" a geometry of some 2^62 pixels unless the product is checked.
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    auto const onePixel = core::base64::encode("\xFF\xFF\xFF\xFF"sv);

    mock.writeToScreen(std::format("\033_Ga=t,f=32,i=1,s=2147549185,v=2147418113;{}\033\\", onePixel));

    CHECK(mock.terminal.peekInput().contains("EINVAL"));
    CHECK_FALSE(mock.terminal.peekInput().contains("OK"));

    // Nothing was stored, so there is no image for a frame to be composited into -- with the image
    // stored, this command wrote its payload 4000 bytes past a 4-byte buffer.
    mock.discardPendingReplies();
    mock.writeToScreen(std::format("\033_Ga=f,i=1,r=1,X=1,x=1000,y=0,s=1,v=1;{}\033\\", onePixel));

    CHECK(mock.terminal.peekInput().contains("ENOENT"));
}

TEST_CASE("KittyGraphics.a_png_is_decoded_before_it_is_stored", "[kitty]")
{
    // `f=100` carries a PNG file, and `s=`/`v=` say nothing reliable about it. Stored as it arrived,
    // under the declared size, it is a few bytes of file header that the renderer uploads as a
    // 64x64 RGBA texture.
    auto const pageSize = PageSize { LineCount(4), ColumnCount(8) };
    auto const command =
        std::format("\033_Ga=T,f=100,i=1,s=64,v=64;{}\033\\", core::base64::encode("\x89PNG\r\n\x1a\n"sv));

    SECTION("decoded")
    {
        auto received = std::string {};
        auto mock = KittyTerm { pageSize,
                                ImageDecoder { [&](ImageFormat,
                                                   std::span<uint8_t const> data,
                                                   ImageSize& size) -> std::optional<Image::Data> {
                                    received.assign(data.begin(), data.end());
                                    size = ImageSize { Width(2), Height(2) };
                                    return Image::Data(2uz * 2uz * 4uz, uint8_t { 0x7F });
                                } } };
        auto const& screen = mock.terminal.primaryScreen();

        mock.writeToScreen(command);

        CHECK(received == "\x89PNG\r\n\x1a\n"sv);
        CHECK(mock.terminal.peekInput() == "\033_Gi=1;OK\033\\");
        auto const fragment = screen.at(LineOffset(0), ColumnOffset(0)).imageFragment();
        REQUIRE(fragment);
        auto const& image = fragment->rasterizedImage().image();
        CHECK(image.format() == ImageFormat::RGBA);
        CHECK(image.size() == ImageSize { Width(2), Height(2) });
        CHECK(image.data().size() == 2uz * 2uz * 4uz);
    }

    SECTION("with no decoder there is nothing to store")
    {
        auto mock = KittyTerm { pageSize };
        auto const& screen = mock.terminal.primaryScreen();
        mock.writeToScreen(command);

        CHECK(mock.terminal.peekInput().contains("EINVAL"));
        CHECK_FALSE(screen.at(LineOffset(0), ColumnOffset(0)).imageFragment());
    }

    SECTION("a file the decoder refuses is not stored either")
    {
        auto mock = KittyTerm { pageSize,
                                ImageDecoder { [](ImageFormat, std::span<uint8_t const>, ImageSize&)
                                                   -> std::optional<Image::Data> { return std::nullopt; } } };
        auto const& screen = mock.terminal.primaryScreen();

        mock.writeToScreen(command);

        CHECK(mock.terminal.peekInput().contains("EINVAL"));
        CHECK_FALSE(screen.at(LineOffset(0), ColumnOffset(0)).imageFragment());
    }
}

TEST_CASE("KittyGraphics.unsupported_media_are_refused_not_ignored", "[kitty]")
{
    // A terminal given no medium services reads no path the application names, and says so rather than
    // staying silent: the application then falls back to direct transmission.
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=32,s=1,v=1,t=f,i=3;L3RtcC94\033\\"sv);
    CHECK(mock.terminal.peekInput() == "\033_Gi=3;EBADF:file not readable\033\\");
}

TEST_CASE("KittyGraphics.chunked_transmission_is_reassembled", "[kitty]")
{
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    mock.terminal.setCellPixelSize(ImageSize { Width(2), Height(2) });

    auto pixels = std::string {};
    for (int i = 0; i < 4; ++i)
        pixels += "\x00\xFF\x00\xFF"sv;
    auto const encoded = core::base64::encode(pixels);
    auto const half = encoded.size() / 2;

    // Only the first chunk carries control data; the rest is payload.
    mock.writeToScreen(std::format("\033_Ga=T,f=32,s=2,v=2,i=4,m=1;{}\033\\", encoded.substr(0, half)));
    CHECK_FALSE(mock.terminal.primaryScreen().at(LineOffset(0), ColumnOffset(0)).imageFragment());

    mock.writeToScreen(std::format("\033_Gm=0;{}\033\\", encoded.substr(half)));
    CHECK(mock.terminal.primaryScreen().at(LineOffset(0), ColumnOffset(0)).imageFragment());
}

TEST_CASE("KittyGraphics.transmit_then_put_displays_the_stored_image", "[kitty]")
{
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    mock.terminal.setCellPixelSize(ImageSize { Width(2), Height(2) });

    auto pixels = std::string {};
    for (int i = 0; i < 4; ++i)
        pixels += "\x00\x00\xFF\xFF"sv;

    // a=t stores without displaying.
    mock.writeToScreen(std::format("\033_Ga=t,f=32,s=2,v=2,i=9;{}\033\\", core::base64::encode(pixels)));
    CHECK_FALSE(mock.terminal.primaryScreen().at(LineOffset(0), ColumnOffset(0)).imageFragment());

    // a=p displays what was stored.
    mock.writeToScreen("\033_Ga=p,i=9\033\\"sv);
    CHECK(mock.terminal.primaryScreen().at(LineOffset(0), ColumnOffset(0)).imageFragment());
}

TEST_CASE("KittyGraphics.put_of_an_unknown_image_reports_ENOENT", "[kitty]")
{
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=p,i=1234\033\\"sv);
    CHECK(mock.terminal.peekInput().contains("ENOENT"));
}

TEST_CASE("KittyGraphics.non_kitty_APC_is_ignored", "[kitty]")
{
    // APC carries several application-defined protocols. One that is not ours must not be answered.
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    // Introducer 'X' rather than 'G'; the body is separated from it so that the two do not read as
    // one token to a spell checker.
    mock.writeToScreen("\033_X payload\033\\"sv);
    CHECK(mock.terminal.peekInput().empty());
}

// -- iTerm2 (OSC 1337) --------------------------------------------------------------------------

TEST_CASE("ITerm2.capabilities_are_reported", "[iterm2]")
{
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033]1337;Capabilities\a"sv);

    auto const reply = mock.terminal.peekInput();
    REQUIRE(reply.starts_with("\033]1337;Capabilities="));

    // Every advertised capability must be one Contour actually has -- an application that believes
    // a false advertisement takes a path that then fails.
    CHECK(reply.contains("Sx")); // sixel
    CHECK(reply.contains("Sy")); // synchronized output, DEC mode 2026
    CHECK(reply.contains("H"));  // hyperlinks, OSC 8
    CHECK(reply.contains("Cw")); // clipboard writable, OSC 52
    CHECK(reply.contains("Lr")); // DECSLRM
    CHECK(reply.contains("No")); // notifications, OSC 99
}

TEST_CASE("ITerm2.a_download_is_not_drawn", "[iterm2]")
{
    // Without inline=1 the payload is a file transfer, not an image to display. Contour does not
    // save files an application sends, so nothing should reach the grid.
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    mock.terminal.setCellPixelSize(ImageSize { Width(2), Height(2) });
    mock.writeToScreen("\033]1337;File=name=eA==;size=4:AAAA\a"sv);
    CHECK_FALSE(mock.terminal.primaryScreen().at(LineOffset(0), ColumnOffset(0)).imageFragment());
}

TEST_CASE("ITerm2.an_absurd_height_does_not_scroll_the_screen_away", "[iterm2]")
{
    // `height=` is an application-supplied cell count that reaches renderImage with autoScroll set,
    // and that function's remainder loop performs one linefeed() per row it could not draw. Unclamped,
    // `height=1000` scrolls a thousand rows: at the scale an application can actually ask for
    // (`height=90000000`) the terminal wedges for minutes and the scrollback is shredded. The image
    // can never occupy more than the page, so the request is clamped to it.
    // The PNG decoder is an injected dependency and MockTerm has none by default, so without one the image
    // never decodes, renderImage returns before the scroll loop, and the test proves nothing.
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) },
                                           ImageDecoder { [](ImageFormat,
                                                             std::span<uint8_t const>,
                                                             ImageSize& size) -> std::optional<Image::Data> {
                                               size = ImageSize { Width(2), Height(2) };
                                               return Image::Data(2uz * 2uz * 4uz, uint8_t { 0xFF });
                                           } },
                                           HistoryLimits::plain(LineCount(20)) };
    auto const& screen = mock.terminal.primaryScreen();
    mock.terminal.setCellPixelSize(ImageSize { Width(2), Height(2) });

    mock.writeToScreen("marker"sv);
    mock.writeToScreen("\033]1337;File=inline=1;height=1000:AAAA\a"sv);

    // Reaching the placement at all is what makes the assertion below meaningful.
    auto placed = false;
    for (auto const line: std::views::iota(-20, 4))
        for (auto const column: std::views::iota(0, 8))
            if (screen.at(LineOffset(line), ColumnOffset(column)).imageFragment())
                placed = true;
    REQUIRE(placed);

    // A thousand linefeeds would push `marker` clean out of a twenty-line history; a page's worth
    // does not.
    auto found = false;
    for (auto const line: std::views::iota(-20, 4))
        if (screen.grid().lineAt(LineOffset(line)).toUtf8Trimmed().contains("marker"))
            found = true;
    CHECK(found);
}

TEST_CASE("ITerm2.unknown_OSC_1337_verbs_are_ignored", "[iterm2]")
{
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033]1337;SetBadgeFormat=eA==\a"sv);
    CHECK(mock.terminal.peekInput().empty());
}

TEST_CASE("KittyGraphics.a_row_count_above_INT_MAX_does_not_wedge_the_terminal", "[kitty]")
{
    // `r=`/`c=` are uint32_t on the wire but the counts they feed are signed, so anything above
    // INT_MAX narrows to a negative extent. A negative extent puts GridSize::end() before begin(),
    // and the placement loop counts upwards: it never terminates, and every iteration writes further
    // past the grid. One escape sequence from any process holding the tty is enough. Reaching the
    // assertions below at all is the substance of this test -- before the clamp it never returned.
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    auto const& screen = mock.terminal.primaryScreen();
    mock.terminal.setCellPixelSize(ImageSize { Width(2), Height(2) });

    auto pixels = std::string {};
    for (int i = 0; i < 4; ++i)
        pixels += "\xFF\x00\x00\xFF"sv;
    auto const encoded = core::base64::encode(pixels);

    mock.writeToScreen(std::format("\033_Ga=T,f=32,s=2,v=2,i=1,c=1,r=3000000000;{}\033\\", encoded));

    // Clamped to the page, so the image is placed rather than dropped -- and only within the page.
    CHECK(screen.at(LineOffset(0), ColumnOffset(0)).imageFragment());
    CHECK(!mock.terminal.peekInput().contains("EINVAL"));
}

TEST_CASE("KittyGraphics.a_column_count_above_INT_MAX_does_not_wedge_the_terminal", "[kitty]")
{
    // The column axis narrows the same way, and additionally drives GridSize::iterator's makeOffset(),
    // which divides by the column count.
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    auto const& screen = mock.terminal.primaryScreen();
    mock.terminal.setCellPixelSize(ImageSize { Width(2), Height(2) });

    auto pixels = std::string {};
    for (int i = 0; i < 4; ++i)
        pixels += "\x00\x00\xFF\xFF"sv;
    auto const encoded = core::base64::encode(pixels);

    mock.writeToScreen(std::format("\033_Ga=T,f=32,s=2,v=2,i=1,c=4000000000,r=1;{}\033\\", encoded));

    CHECK(screen.at(LineOffset(0), ColumnOffset(0)).imageFragment());
}

TEST_CASE("KittyGraphics.an_oversized_but_positive_cell_count_is_clamped_to_the_page", "[kitty]")
{
    // The ordinary in-range case of the same clamp: a request larger than the page places over the
    // page and stops there, rather than being refused outright.
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    auto const& screen = mock.terminal.primaryScreen();
    mock.terminal.setCellPixelSize(ImageSize { Width(2), Height(2) });

    auto pixels = std::string {};
    for (int i = 0; i < 4; ++i)
        pixels += "\x00\xFF\x00\xFF"sv;
    auto const encoded = core::base64::encode(pixels);

    // `C=1`: a page-filling placement otherwise advances the cursor past the bottom-right corner, which
    // wraps and scrolls the page by a line, as kitty does -- the clamp is what is under test here.
    mock.writeToScreen(std::format("\033_Ga=T,f=32,s=2,v=2,i=1,c=99,r=99,C=1;{}\033\\", encoded));

    CHECK(screen.at(LineOffset(0), ColumnOffset(0)).imageFragment());
    CHECK(screen.at(LineOffset(3), ColumnOffset(7)).imageFragment());
}

TEST_CASE("KittyGraphics.an_APC_body_past_the_cap_is_dropped_not_dispatched_truncated", "[kitty]")
{
    // An APC body is bounded, as OSC is, because it is attacker-controlled. What the bound must NOT
    // do is hand the front of an over-long body on as though it were whole: the kitty parser then
    // sees a well-formed command carrying base64 cut off mid-stream, so the image decodes to garbage
    // or not at all -- and because the truncation was silent, the terminal answered as if the
    // transmission had succeeded, leaving the client no reason to retry with chunking.
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    auto const& screen = mock.terminal.primaryScreen();
    mock.terminal.setCellPixelSize(ImageSize { Width(2), Height(2) });

    // 100x100 RGBA is 40000 bytes, whose base64 is 53336 -- past the 50 KiB cap.
    auto pixels = std::string(100uz * 100uz * 4uz, '\xFF');
    auto const encoded = core::base64::encode(pixels);
    REQUIRE(encoded.size() > static_cast<std::size_t>(1024 * 50));

    mock.writeToScreen(std::format("\033_Ga=T,f=32,s=100,v=100,i=7;{}\033\\", encoded));

    // Nothing was placed, and nothing claimed success.
    CHECK_FALSE(screen.at(LineOffset(0), ColumnOffset(0)).imageFragment());
    CHECK(!mock.terminal.peekInput().contains("OK"));
}

TEST_CASE("KittyGraphics.a_chunked_transmission_of_the_same_size_still_works", "[kitty]")
{
    // The counterpart to the cap: chunking (m=1) is the supported way to send a payload this large,
    // and each chunk stays well under the bound. Without this, the cap above would read as "images
    // over 50 KiB are unsupported" rather than "send them the way the protocol says to".
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    auto const& screen = mock.terminal.primaryScreen();
    mock.terminal.setCellPixelSize(ImageSize { Width(2), Height(2) });

    auto pixels = std::string(100uz * 100uz * 4uz, '\xFF');
    auto const encoded = core::base64::encode(pixels);

    auto constexpr ChunkSize = size_t { 4096 };
    auto first = true;
    for (size_t offset = 0; offset < encoded.size(); offset += ChunkSize)
    {
        auto const chunk = encoded.substr(offset, ChunkSize);
        auto const more = offset + ChunkSize < encoded.size() ? 1 : 0;
        if (first)
        {
            mock.writeToScreen(std::format("\033_Ga=T,f=32,s=100,v=100,i=8,m={};{}\033\\", more, chunk));
            first = false;
        }
        else
            mock.writeToScreen(std::format("\033_Gm={};{}\033\\", more, chunk));
    }

    CHECK(screen.at(LineOffset(0), ColumnOffset(0)).imageFragment());
}

// {{{ cursor movement
// The spec: "After placing an image on the screen the cursor must be moved to the right by the number of
// cols in the image placement rectangle and down by the number of rows" -- kitty's own graphics.c moves
// it down by rows - 1, so it ends on the image's last row, immediately right of it. `C=1` opts out.

TEST_CASE("KittyGraphics.cursor.a_placement_advances_past_the_image", "[kitty]")
{
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(6), ColumnCount(10) } };
    mock.writeToScreen("\033[1;3H\033_Ga=T,f=24,i=7,s=2,v=1,c=2,r=1;/wAAAP8A\033\\"sv);
    CHECK(mock.terminal.primaryScreen().at(LineOffset(0), ColumnOffset(3)).imageFragment());
    CHECK(mock.terminal.primaryScreen().cursor().position
          == CellLocation { .line = LineOffset(0), .column = ColumnOffset(4) });
}

TEST_CASE("KittyGraphics.cursor.a_tall_placement_leaves_the_cursor_on_its_last_row", "[kitty]")
{
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(6), ColumnCount(10) } };
    mock.writeToScreen("\033[2;3H\033_Ga=T,f=24,i=7,s=2,v=1,c=2,r=3;/wAAAP8A\033\\"sv);
    CHECK(mock.terminal.primaryScreen().cursor().position
          == CellLocation { .line = LineOffset(3), .column = ColumnOffset(4) });
}

TEST_CASE("KittyGraphics.cursor.a_put_advances_like_a_transmit_and_display", "[kitty]")
{
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(6), ColumnCount(10) } };
    mock.writeToScreen("\033_Ga=t,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);
    mock.writeToScreen("\033[3;2H\033_Ga=p,i=7,c=3,r=2\033\\"sv);
    CHECK(mock.terminal.primaryScreen().cursor().position
          == CellLocation { .line = LineOffset(3), .column = ColumnOffset(4) });
}

TEST_CASE("KittyGraphics.cursor.C_1_keeps_the_cursor_where_it_was", "[kitty]")
{
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(6), ColumnCount(10) } };
    mock.writeToScreen("\033[2;3H\033_Ga=T,f=24,i=7,s=2,v=1,c=2,r=3,C=1;/wAAAP8A\033\\"sv);
    CHECK(mock.terminal.primaryScreen().at(LineOffset(1), ColumnOffset(2)).imageFragment());
    CHECK(mock.terminal.primaryScreen().cursor().position
          == CellLocation { .line = LineOffset(1), .column = ColumnOffset(2) });
}

TEST_CASE("KittyGraphics.cursor.a_placement_at_the_bottom_scrolls_all_its_rows_into_view", "[kitty]")
{
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033[4;1H\033_Ga=T,f=24,i=7,s=2,v=1,c=2,r=3;/wAAAP8A\033\\X"sv);
    auto const& screen = mock.terminal.primaryScreen();
    for (auto const line: std::views::iota(0, 3))
    {
        auto const fragment = screen.at(LineOffset(line + 1), ColumnOffset(0)).imageFragment();
        REQUIRE(fragment);
        CHECK(fragment->offset().line == LineOffset(line));
    }
    CHECK(screen.at(LineOffset(3), ColumnOffset(2)).toUtf8() == "X");
}

TEST_CASE("KittyGraphics.cursor.C_1_at_the_bottom_does_not_scroll", "[kitty]")
{
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033[4;1H\033_Ga=T,f=24,i=7,s=2,v=1,c=2,r=3,C=1;/wAAAP8A\033\\"sv);
    auto const& screen = mock.terminal.primaryScreen();
    CHECK(screen.cursor().position == CellLocation { .line = LineOffset(3), .column = ColumnOffset(0) });
    CHECK_FALSE(screen.at(LineOffset(2), ColumnOffset(0)).imageFragment());
    auto const fragment = screen.at(LineOffset(3), ColumnOffset(0)).imageFragment();
    REQUIRE(fragment);
    CHECK(fragment->offset().line == LineOffset(0));
}

TEST_CASE("KittyGraphics.cursor.bottom_overflow_preserves_the_visible_row_when_scrolling_is_blocked",
          "[kitty]")
{
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    SECTION("outside horizontal margins")
    {
        mock.writeToScreen("\033[?69h\033[3;6s"sv);
    }
    SECTION("below the vertical scroll region")
    {
        mock.writeToScreen("\033[1;3r"sv);
    }
    mock.writeToScreen("\033[4;1H\033_Ga=T,f=24,i=7,s=2,v=1,c=2,r=3;/wAAAP8A\033\\"sv);
    auto const& screen = mock.terminal.primaryScreen();
    CHECK_FALSE(screen.at(LineOffset(2), ColumnOffset(0)).imageFragment());
    auto const fragment = screen.at(LineOffset(3), ColumnOffset(0)).imageFragment();
    REQUIRE(fragment);
    CHECK(fragment->offset().line == LineOffset(0));
    CHECK(screen.cursor().position == CellLocation { .line = LineOffset(3), .column = ColumnOffset(2) });
}

TEST_CASE("KittyGraphics.cursor.scrolling_placement_stays_within_horizontal_margins", "[kitty]")
{
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(10) } };
    mock.writeToScreen("\033[?69h\033[3;6s\033[4;5H\033_Ga=T,f=24,i=7,s=2,v=1,c=3,r=2;/wAAAP8A\033\\"sv);
    auto const& screen = mock.terminal.primaryScreen();
    auto const first = screen.at(LineOffset(1), ColumnOffset(4)).imageFragment();
    auto const second = screen.at(LineOffset(2), ColumnOffset(4)).imageFragment();
    REQUIRE(first);
    REQUIRE(second);
    CHECK(first->offset().line == LineOffset(0));
    CHECK(second->offset().line == LineOffset(1));
    CHECK_FALSE(screen.at(LineOffset(3), ColumnOffset(6)).imageFragment());
    CHECK(screen.cursor().position == CellLocation { .line = LineOffset(3), .column = ColumnOffset(2) });
}

TEST_CASE("KittyGraphics.cursor.scrolling_uses_the_placement_origin_for_wrapping", "[kitty]")
{
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(6), ColumnCount(10) } };
    mock.writeToScreen(
        "\033[2;3r\033[?69h\033[3;6s\033[1;5H\033_Ga=T,f=24,i=7,s=2,v=1,c=2,r=4;/wAAAP8A\033\\"sv);
    CHECK(mock.terminal.primaryScreen().cursor().position
          == CellLocation { .line = LineOffset(2), .column = ColumnOffset(6) });
}

TEST_CASE("KittyGraphics.cursor.implicit_height_is_bounded_to_the_page", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033[4;1H\033_Ga=T,f=24,i=7,s=1,v=6;/wAA/wAA/wAA/wAA/wAA/wAA\033\\"sv);
    auto const& screen = mock.terminal.primaryScreen();
    for (auto const line: std::views::iota(0, 4))
    {
        auto const fragment = screen.at(LineOffset(line), ColumnOffset(0)).imageFragment();
        REQUIRE(fragment);
        CHECK(fragment->offset().line == LineOffset(line));
        CHECK(fragment->rasterizedImage().cellSpan().lines == LineCount(6));
        CHECK(fragment->rasterizedImage().fragmentPlacement(fragment->offset()).hasImage);
    }
    CHECK(screen.cursor().position == CellLocation { .line = LineOffset(3), .column = ColumnOffset(1) });
}

TEST_CASE("KittyGraphics.cursor.text_after_a_placement_continues_beside_it", "[kitty]")
{
    // What the advance is for: `icat`-style output writes the caption right after the image.
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(6), ColumnCount(10) } };
    mock.writeToScreen("AB\033_Ga=T,f=24,i=7,s=2,v=1,c=2,r=1;/wAAAP8A\033\\CD"sv);
    CHECK(mock.terminal.primaryScreen().at(LineOffset(0), ColumnOffset(2)).imageFragment());
    CHECK(mock.terminal.primaryScreen().at(LineOffset(0), ColumnOffset(4)).toUtf8() == "C");
    CHECK(mock.terminal.primaryScreen().at(LineOffset(0), ColumnOffset(5)).toUtf8() == "D");
}

TEST_CASE("KittyGraphics.cursor.reaching_the_right_edge_wraps_once", "[kitty]")
{
    // Leaving the screen is implementation-defined; Contour does what kitty's screen.c and ghostty do:
    // a cursor pushed to or past the right edge moves to the first column of the next line.
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(6), ColumnCount(10) } };
    mock.writeToScreen("\033[2;9H\033_Ga=T,f=24,i=7,s=2,v=1,c=2,r=2;/wAAAP8A\033\\"sv);
    CHECK(mock.terminal.primaryScreen().cursor().position
          == CellLocation { .line = LineOffset(3), .column = ColumnOffset(0) });
}

TEST_CASE("KittyGraphics.cursor.wrapping_off_the_bottom_margin_scrolls", "[kitty]")
{
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033[4;7H\033_Ga=T,f=24,i=7,s=2,v=1,c=2,r=1;/wAAAP8A\033\\"sv);
    CHECK(mock.terminal.primaryScreen().cursor().position
          == CellLocation { .line = LineOffset(3), .column = ColumnOffset(0) });
    // The image scrolled up with the page, as kitty scrolls for the wrapped cursor.
    CHECK(mock.terminal.primaryScreen().at(LineOffset(2), ColumnOffset(6)).imageFragment());
    CHECK_FALSE(mock.terminal.primaryScreen().at(LineOffset(3), ColumnOffset(6)).imageFragment());
}

TEST_CASE("KittyGraphics.cursor.without_autowrap_the_right_edge_clamps", "[kitty]")
{
    // DECAWM reset: a cursor never wraps, so it stops at the last column -- no wrap row, no scroll.
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033[?7l\033[4;1H\033_Ga=T,f=24,i=7,s=2,v=1,c=8,r=1;/wAAAP8A\033\\"sv);
    auto const& screen = mock.terminal.primaryScreen();
    CHECK(screen.cursor().position == CellLocation { .line = LineOffset(3), .column = ColumnOffset(7) });
    CHECK_FALSE(screen.cursor().wrapPending);
    CHECK(screen.at(LineOffset(3), ColumnOffset(0)).imageFragment());
    CHECK(screen.at(LineOffset(3), ColumnOffset(7)).imageFragment());
}

TEST_CASE("KittyGraphics.cursor.the_right_margin_is_the_edge_inside_DECLRMM", "[kitty]")
{
    // Left/right margins 3..6 (1-based): the image reaching the right margin wraps to the LEFT margin.
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(6), ColumnCount(10) } };
    mock.writeToScreen("\033[?69h\033[3;6s\033[2;5H\033_Ga=T,f=24,i=7,s=2,v=1,c=2,r=1;/wAAAP8A\033\\"sv);
    CHECK(mock.terminal.primaryScreen().cursor().position
          == CellLocation { .line = LineOffset(2), .column = ColumnOffset(2) });
}

TEST_CASE("KittyGraphics.cursor.without_autowrap_DECLRMM_clamps_to_the_right_margin", "[kitty]")
{
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(6), ColumnCount(10) } };
    mock.writeToScreen(
        "\033[?7l\033[?69h\033[3;6s\033[2;5H\033_Ga=T,f=24,i=7,s=2,v=1,c=3,r=1;/wAAAP8A\033\\"sv);
    CHECK(mock.terminal.primaryScreen().cursor().position
          == CellLocation { .line = LineOffset(1), .column = ColumnOffset(5) });
}

TEST_CASE("KittyGraphics.cursor.a_pending_wrap_start_wraps_once", "[kitty]")
{
    // Text filled the line, leaving the cursor on the last column with a wrap pending. The image is
    // placed there, and pushing past the edge wraps once -- the pending wrap is consumed, not doubled.
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("ABCDEFGH"sv);
    REQUIRE(mock.terminal.primaryScreen().cursor().wrapPending);
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1,c=2,r=1;/wAAAP8A\033\\"sv);
    auto const& screen = mock.terminal.primaryScreen();
    CHECK(screen.at(LineOffset(0), ColumnOffset(7)).imageFragment());
    CHECK(screen.cursor().position == CellLocation { .line = LineOffset(1), .column = ColumnOffset(0) });
    CHECK_FALSE(screen.cursor().wrapPending);
}

TEST_CASE("KittyGraphics.cursor.moving_down_scrolls_inside_a_DECSTBM_region", "[kitty]")
{
    // Region rows 1..3 (1-based), cursor on its second row, a three-row image: the cursor walks down by
    // index, so reaching the bottom margin scrolls the region -- as kitty and ghostty do -- and the
    // row below the region is left alone.
    auto mock = MockTerm<vtpty::MockPty> { PageSize { LineCount(6), ColumnCount(10) } };
    mock.writeToScreen("\033[1;3r\033[2;1H\033_Ga=T,f=24,i=7,s=2,v=1,c=2,r=3;/wAAAP8A\033\\"sv);
    auto const& screen = mock.terminal.primaryScreen();
    CHECK(screen.cursor().position == CellLocation { .line = LineOffset(2), .column = ColumnOffset(2) });
    auto const rowAt = [&](int line) -> int {
        auto const fragment = screen.at(LineOffset(line), ColumnOffset(0)).imageFragment();
        return fragment ? unbox(fragment->offset().line) : -1;
    };
    CHECK(rowAt(0) == 0);  // scrolled up from line 1
    CHECK(rowAt(1) == 1);  // scrolled up from line 2
    CHECK(rowAt(2) == 2);  // the last image row was drawn after scrolling
    CHECK(rowAt(3) == -1); // outside the region: untouched
}
// }}}

// {{{ animation
TEST_CASE("KittyGraphics.parse.frame_transmit_reinterprets_cell_keys", "[kitty]")
{
    // In an animation command the protocol reuses three keys that mean something else everywhere
    // else: `c` is the frame to copy from, `r` the frame to edit, and `z` the gap in milliseconds --
    // not columns, rows and z-index. Decoding them as cell geometry would silently place a frame at
    // the wrong index and give it no delay.
    auto const command = parseCommand("a=f,i=7,c=2,r=3,z=75,x=4,y=5,s=6,v=8;QUJD"sv);
    REQUIRE(command.has_value());
    CHECK(command->action == Action::Frame);
    CHECK(command->imageId == 7);
    CHECK(command->baseFrame == 2);
    CHECK(command->targetFrame == 3);
    CHECK(command->frameGapMilliseconds == 75);
    // The rectangle this frame's pixels cover, which keeps its ordinary meaning.
    CHECK(command->sourceX == 4);
    CHECK(command->sourceY == 5);
    CHECK(command->pixelWidth == 6);
    CHECK(command->pixelHeight == 8);
    // The cell-geometry fields must be left alone, so nothing downstream reads a frame number as a
    // column count.
    CHECK(command->columns == 0);
    CHECK(command->rows == 0);
    CHECK(command->zIndex == 0);
}

TEST_CASE("KittyGraphics.parse.animate_reinterprets_size_keys", "[kitty]")
{
    // Animation control overloads two more keys than frame transmission does: `s` is the play state
    // and `v` the loop count, where everywhere else they are the pixel width and height. Reading
    // them as dimensions would treat "loop three times" as a 3-pixel-tall image.
    auto const command = parseCommand("a=a,i=7,s=3,v=4,c=2,r=5,z=60"sv);
    REQUIRE(command.has_value());
    CHECK(command->action == Action::Animate);
    CHECK(command->imageId == 7);
    CHECK(command->animationState == AnimationState::Loop);
    CHECK(command->loopCount == 4);
    CHECK(command->currentFrame == 2);
    CHECK(command->targetFrame == 5);
    CHECK(command->frameGapMilliseconds == 60);
    // Nothing may leak into the geometry fields.
    CHECK(command->pixelWidth == 0);
    CHECK(command->pixelHeight == 0);
    CHECK(command->columns == 0);
    CHECK(command->rows == 0);
    CHECK(command->zIndex == 0);
}

TEST_CASE("KittyGraphics.parse.animate_states", "[kitty]")
{
    // s=1 stop, s=2 run but wait for more frames at the end, s=3 run and loop. Absent means unset,
    // which must not be confused with "stop".
    CHECK(parseCommand("a=a,i=1,s=1"sv)->animationState == AnimationState::Stop);
    CHECK(parseCommand("a=a,i=1,s=2"sv)->animationState == AnimationState::RunAwaitingFrames);
    CHECK(parseCommand("a=a,i=1,s=3"sv)->animationState == AnimationState::Loop);
    CHECK(parseCommand("a=a,i=1"sv)->animationState == AnimationState::Unset);
}

namespace
{
/// The pixels a placed image is actually showing, read back out of the grid.
[[nodiscard]] std::vector<uint8_t> placedPixels(MockTerm<vtpty::MockPty>& mock)
{
    auto const& cell = mock.terminal.primaryScreen().at(LineOffset(0), ColumnOffset(0));
    auto const fragment = cell.imageFragment();
    if (!fragment)
        return {};
    auto const& data = fragment->rasterizedImage().image().data();
    return { data.begin(), data.end() };
}

/// Sends @p sequence and returns the reply it alone produced.
[[nodiscard]] std::string replyTo(MockTerm<vtpty::MockPty>& mock, std::string_view sequence)
{
    mock.discardPendingReplies();
    mock.writeToScreen(sequence);
    return mock.terminal.peekInput();
}
} // namespace

TEST_CASE("KittyGraphics.animation.frame_transmit_is_accepted", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    // A 2x1 RGB image: red, green.
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);
    (void) mock.terminal.peekInput();
    mock.terminal.flushInput();

    // Frame 2, copied from frame 1, overwriting the second pixel with blue. Asserting on OK rather
    // than merely "not ENOTSUP", which would also pass for EINVAL, ENOENT and ENOSPC.
    mock.writeToScreen("\033_Ga=f,i=7,r=2,c=1,X=1,x=1,y=0,s=1,v=1;AAD/\033\\"sv);
    CHECK(mock.terminal.peekInput().contains("OK"));
}

TEST_CASE("KittyGraphics.animation.a_frame_is_composited_over_its_base", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);
    REQUIRE(placedPixels(mock) == std::vector<uint8_t> { 255, 0, 0, 0, 255, 0 });

    mock.writeToScreen("\033_Ga=f,i=7,r=2,c=1,X=1,x=1,y=0,s=1,v=1;AAD/\033\\"sv);
    // Building a frame must not disturb what is on screen; only a=a changes that.
    CHECK(placedPixels(mock) == std::vector<uint8_t> { 255, 0, 0, 0, 255, 0 });

    // Frame 2 is frame 1 with the second pixel replaced: red, blue.
    mock.writeToScreen("\033_Ga=a,i=7,c=2\033\\"sv);
    CHECK(placedPixels(mock) == std::vector<uint8_t> { 255, 0, 0, 0, 0, 255 });
}

TEST_CASE("KittyGraphics.animation.alpha_blends_over_the_base_frame", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    // RGBA this time, because the blend path only runs for four-byte pixels.
    mock.writeToScreen("\033_Ga=T,f=32,i=7,s=2,v=1;/wAA/wD/AP8=\033\\"sv);

    // Half-transparent blue over the opaque green pixel, with no X=1, so it must be composited
    // rather than copied. Read through a signed char an opaque alpha becomes 4294967295 and the
    // arithmetic collapses, so this is the case that catches it.
    mock.writeToScreen("\033_Ga=f,i=7,r=2,c=1,x=1,y=0,s=1,v=1;AAD/gA==\033\\"sv);
    mock.writeToScreen("\033_Ga=a,i=7,c=2\033\\"sv);
    CHECK(placedPixels(mock) == std::vector<uint8_t> { 255, 0, 0, 255, 0, 127, 128, 255 });
}

namespace
{
/// A 2x1 RGBA image under id 7 whose frame 1 is opaque red, opaque green and whose frame 2 is
/// 50%-alpha blue (0,0,255,128), fully transparent (0,0,0,0). Frame 1 is the one on display.
void seedComposableFrames(MockTerm<vtpty::MockPty>& mock)
{
    mock.writeToScreen("\033_Ga=T,f=32,i=7,s=2,v=1;/wAA/wD/AP8=\033\\"sv);
    mock.writeToScreen("\033_Ga=f,i=7,r=2,c=1,X=1,f=32,s=2,v=1;AAD/gAAAAAA=\033\\"sv);
    mock.discardPendingReplies();
}
} // namespace

// The expected pixels below follow the source-over arithmetic of the graphics-protocol text
// (https://sw.kovidgoyal.net/kitty/graphics-protocol/#composing-animation-frames) and are the same
// numbers the a=f tests above pin down. They could not be measured against kitty 0.49.2 itself: that
// needs a GUI session, and this environment has none to drive it.
TEST_CASE("KittyGraphics.compose.matches_the_blend_a_f_uses", "[kitty]")
{
    // The same source pixel over the same destination pixel, once through a=c and once as an a=f
    // payload: one blend implementation, so the bytes must agree.
    auto viaCompose = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    seedComposableFrames(viaCompose);
    // Frame 2's first pixel (0,0,255,128) over frame 1's second pixel, opaque green (0,255,0,255):
    //   alpha = 128 + 255*(255-128)/255 = 255
    //   G = (0*128 + 255*255*127/255) / 255 = 127,  B = (255*128 + 0) / 255 = 128
    CHECK(replyTo(viaCompose, "\033_Ga=c,i=7,r=2,c=1,X=0,Y=0,x=1,y=0,w=1,h=1\033\\"sv)
          == "\033_Gi=7;OK\033\\");

    auto viaFrame = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    viaFrame.writeToScreen("\033_Ga=T,f=32,i=7,s=2,v=1;/wAA/wD/AP8=\033\\"sv);
    viaFrame.writeToScreen("\033_Ga=f,i=7,r=1,c=1,x=1,y=0,s=1,v=1;AAD/gA==\033\\"sv);

    REQUIRE(placedPixels(viaFrame) == std::vector<uint8_t> { 255, 0, 0, 255, 0, 127, 128, 255 });
    // Frame 1 is the one on display, so the composition shows at once.
    CHECK(placedPixels(viaCompose) == placedPixels(viaFrame));
}

TEST_CASE("KittyGraphics.compose.C1_overwrites", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    seedComposableFrames(mock);

    // C=1 copies the source pixel verbatim, alpha included: (0,0,255,128).
    CHECK(replyTo(mock, "\033_Ga=c,i=7,r=2,c=1,X=0,Y=0,x=1,y=0,w=1,h=1,C=1\033\\"sv) == "\033_Gi=7;OK\033\\");
    CHECK(placedPixels(mock) == std::vector<uint8_t> { 255, 0, 0, 255, 0, 0, 255, 128 });
}

TEST_CASE("KittyGraphics.compose.defaults_to_the_whole_image", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    seedComposableFrames(mock);

    // No w=/h=: both pixels. Blue 50% over red: alpha 255, R = 255*255*127/255/255 = 127, B = 128.
    // The transparent second source pixel leaves green as it was.
    CHECK(replyTo(mock, "\033_Ga=c,i=7,r=2,c=1\033\\"sv) == "\033_Gi=7;OK\033\\");
    CHECK(placedPixels(mock) == std::vector<uint8_t> { 127, 0, 128, 255, 0, 255, 0, 255 });
}

TEST_CASE("KittyGraphics.compose.missing_image_or_frame_is_ENOENT", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    seedComposableFrames(mock);

    CHECK(replyTo(mock, "\033_Ga=c,i=99,r=2,c=1\033\\"sv).contains("ENOENT"));
    CHECK(replyTo(mock, "\033_Ga=c,i=7,r=5,c=1\033\\"sv).contains("ENOENT"));
    CHECK(replyTo(mock, "\033_Ga=c,i=7,r=2,c=5\033\\"sv).contains("ENOENT"));
    // Frames are 1-based: an absent r=/c= names none.
    CHECK(replyTo(mock, "\033_Ga=c,i=7,c=1\033\\"sv).contains("ENOENT"));
    CHECK(replyTo(mock, "\033_Ga=c,i=7,r=2\033\\"sv).contains("ENOENT"));
    CHECK(placedPixels(mock) == std::vector<uint8_t> { 255, 0, 0, 255, 0, 255, 0, 255 });
}

TEST_CASE("KittyGraphics.compose.out_of_bounds_is_EINVAL", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    seedComposableFrames(mock);

    // Destination runs past the right edge.
    CHECK(replyTo(mock, "\033_Ga=c,i=7,r=2,c=1,x=1,w=2,h=1\033\\"sv).contains("EINVAL"));
    // Source runs past the right edge.
    CHECK(replyTo(mock, "\033_Ga=c,i=7,r=2,c=1,X=1,w=2,h=1\033\\"sv).contains("EINVAL"));
    // Taller than the image.
    CHECK(replyTo(mock, "\033_Ga=c,i=7,r=2,c=1,w=1,h=2\033\\"sv).contains("EINVAL"));
    // 32-bit origins that would wrap a 32-bit sum.
    CHECK(replyTo(mock, "\033_Ga=c,i=7,r=2,c=1,x=4294967295,w=2,h=1\033\\"sv).contains("EINVAL"));
    CHECK(placedPixels(mock) == std::vector<uint8_t> { 255, 0, 0, 255, 0, 255, 0, 255 });
}

TEST_CASE("KittyGraphics.compose.same_frame_overlap_is_EINVAL", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    seedComposableFrames(mock);

    // The very same pixel, and the whole image onto itself.
    CHECK(replyTo(mock, "\033_Ga=c,i=7,r=1,c=1,w=1,h=1\033\\"sv).contains("EINVAL"));
    CHECK(replyTo(mock, "\033_Ga=c,i=7,r=1,c=1\033\\"sv).contains("EINVAL"));
    CHECK(placedPixels(mock) == std::vector<uint8_t> { 255, 0, 0, 255, 0, 255, 0, 255 });
}

TEST_CASE("KittyGraphics.compose.same_frame_disjoint_is_allowed", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    seedComposableFrames(mock);

    // Opaque red over the green pixel of the same frame: the rectangles do not touch.
    CHECK(replyTo(mock, "\033_Ga=c,i=7,r=1,c=1,X=0,x=1,w=1,h=1\033\\"sv) == "\033_Gi=7;OK\033\\");
    CHECK(placedPixels(mock) == std::vector<uint8_t> { 255, 0, 0, 255, 255, 0, 0, 255 });
}

TEST_CASE("KittyGraphics.compose.current_frame_refreshes_the_placement", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    seedComposableFrames(mock);

    // Frame 2 is not on display: composing onto it changes nothing on screen ...
    CHECK(replyTo(mock, "\033_Ga=c,i=7,r=1,c=2,X=0,x=0,w=1,h=1,C=1\033\\"sv) == "\033_Gi=7;OK\033\\");
    CHECK(placedPixels(mock) == std::vector<uint8_t> { 255, 0, 0, 255, 0, 255, 0, 255 });

    // ... until it becomes the current frame, which then shows the composition (opaque red, then the
    // untouched transparent pixel).
    mock.writeToScreen("\033_Ga=a,i=7,c=2\033\\"sv);
    CHECK(placedPixels(mock) == std::vector<uint8_t> { 255, 0, 0, 255, 0, 0, 0, 0 });

    // Composing onto the frame that IS on display updates it in place.
    CHECK(replyTo(mock, "\033_Ga=c,i=7,r=1,c=2,X=1,x=1,w=1,h=1,C=1\033\\"sv) == "\033_Gi=7;OK\033\\");
    CHECK(placedPixels(mock) == std::vector<uint8_t> { 255, 0, 0, 255, 0, 255, 0, 255 });
}

TEST_CASE("KittyGraphics.animation.self_running_playback_is_accepted", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);
    mock.writeToScreen("\033_Ga=f,i=7,r=2,c=1,X=1,x=1,y=0,s=1,v=1;AAD/\033\\"sv);

    // Frames now advance on the terminal's own clock (@see KittyGraphics.playback.*), so both playing
    // states are honoured -- and answered as such, not with the ENOTSUP they used to get.
    CHECK(replyTo(mock, "\033_Ga=a,i=7,s=3\033\\"sv) == "\033_Gi=7;OK\033\\");
    CHECK(replyTo(mock, "\033_Ga=a,i=7,s=2\033\\"sv) == "\033_Gi=7;OK\033\\");
}

TEST_CASE("KittyGraphics.animation.control_is_legal_before_any_frame", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);
    mock.terminal.flushInput();

    // Every transmitted image already has a root frame -- the protocol has no command to send frame 1
    // separately -- so animation control is legal before any a=f. The spec relies on exactly this to
    // set the root frame's gap. Answering ENOENT tells a client its image is gone and provokes the
    // full re-transmission this feature exists to avoid.
    mock.writeToScreen("\033_Ga=a,i=7,c=1\033\\"sv);
    CHECK(mock.terminal.peekInput().contains("OK"));
    mock.terminal.flushInput();

    // An id that was never transmitted is the real ENOENT.
    mock.writeToScreen("\033_Ga=a,i=99,c=1\033\\"sv);
    CHECK(mock.terminal.peekInput().contains("ENOENT"));
}

TEST_CASE("KittyGraphics.animation.retransmitting_an_id_drops_its_frames", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);
    mock.writeToScreen("\033_Ga=f,i=7,r=2,c=1,X=1,x=1,y=0,s=1,v=1;AAD/\033\\"sv);

    // A new image under the same id: the frames composited from the old one describe nothing, and
    // their geometry need not even match.
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=1,v=1;AP8A\033\\"sv);
    mock.terminal.flushInput();

    // Only the new image's root frame remains, so frame 2 is gone rather than stale.
    mock.writeToScreen("\033_Ga=a,i=7,c=2\033\\"sv);
    CHECK(mock.terminal.peekInput().contains("ENOENT"));
}

TEST_CASE("KittyGraphics.animation.a_frame_may_omit_its_dimensions", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);
    mock.terminal.flushInput();

    // Absent s=/v= means the whole image, which is the natural spelling for a frame that replaces
    // everything -- refusing it would reject the common case.
    mock.writeToScreen("\033_Ga=f,i=7,r=2,c=1,X=1;AAD//wAA\033\\"sv);
    CHECK(mock.terminal.peekInput().contains("OK"));
}

TEST_CASE("KittyGraphics.animation.a_faint_source_does_not_wrap_the_blend", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    // A nearly-white, mostly-transparent base pixel.
    mock.writeToScreen("\033_Ga=T,f=32,i=7,s=1,v=1;////Sg==\033\\"sv);

    // A barely-there source over it. The two roundings in the blend disagree, so the quotient reaches
    // 256 and wraps a near-white result to black -- and a low source alpha is exactly what a fade-in
    // animation is made of, so this is the common case rather than a corner.
    mock.writeToScreen("\033_Ga=f,i=7,r=2,c=1,x=0,y=0,s=1,v=1;2traAQ==\033\\"sv);
    mock.writeToScreen("\033_Ga=a,i=7,c=2\033\\"sv);
    auto const pixels = placedPixels(mock);
    REQUIRE(pixels.size() == 4);
    CHECK(pixels[0] >= 250); // white, not black
}

TEST_CASE("KittyGraphics.animation.a_rejected_frame_creates_no_animation", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);

    // A rectangle far larger than the image: rejected. Seeding frame 1 before that check would leave
    // an animation entry behind, and "has frames" is exactly how a=a decides one exists.
    mock.writeToScreen("\033_Ga=f,i=7,r=2,c=1,x=0,y=0,s=99,v=99;AAD/\033\\"sv);
    mock.terminal.flushInput();

    // The root frame is always there, but the rejected frame 2 must not be.
    mock.writeToScreen("\033_Ga=a,i=7,c=2\033\\"sv);
    CHECK(mock.terminal.peekInput().contains("ENOENT"));
}

TEST_CASE("KittyGraphics.animation.naming_a_frame_that_does_not_exist_is_refused", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);
    mock.writeToScreen("\033_Ga=f,i=7,r=2,c=1,X=1,x=1,y=0,s=1,v=1;AAD/\033\\"sv);
    mock.terminal.flushInput();

    // Answering OK would leave the client believing frame 5 is on screen.
    mock.writeToScreen("\033_Ga=a,i=7,c=5\033\\"sv);
    CHECK(mock.terminal.peekInput().contains("ENOENT"));
    mock.terminal.flushInput();

    // Likewise for a frame composited over a base that does not exist.
    mock.writeToScreen("\033_Ga=f,i=7,r=3,c=99,X=1,x=0,y=0,s=1,v=1;AAD/\033\\"sv);
    CHECK(mock.terminal.peekInput().contains("ENOENT"));
}

TEST_CASE("KittyGraphics.animation.a_frame_without_r_appends", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);

    // The protocol's normal streaming spelling: no r=, meaning "create a new frame". It must APPEND,
    // not overwrite the base -- and it must behave the same whether the image was displayed (a=T,
    // which records a placement) or merely stored (a=t, which does not).
    mock.writeToScreen("\033_Ga=f,i=7,c=1,X=1,x=1,y=0,s=1,v=1;AAD/\033\\"sv);
    mock.terminal.flushInput();

    mock.writeToScreen("\033_Ga=a,i=7,c=2\033\\"sv);
    CHECK(mock.terminal.peekInput().contains("OK"));
    CHECK(placedPixels(mock) == std::vector<uint8_t> { 255, 0, 0, 0, 0, 255 });
}

TEST_CASE("KittyGraphics.animation.deleting_frames_keeps_other_images", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=t,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);
    mock.writeToScreen("\033_Ga=t,f=24,i=9,s=2,v=1;/wAAAP8A\033\\"sv);
    mock.writeToScreen("\033_Ga=f,i=7,r=2,c=1,X=1,x=1,y=0,s=1,v=1;AAD/\033\\"sv);
    mock.terminal.flushInput();

    // d=F means "delete image 7's animation frames". Before frames existed it fell into the
    // catch-all that cleared every image in the terminal -- and still answered OK.
    mock.writeToScreen("\033_Ga=d,d=F,i=7\033\\"sv);
    mock.terminal.flushInput();
    mock.writeToScreen("\033_Ga=p,i=9\033\\"sv);
    CHECK(mock.terminal.peekInput().contains("OK"));
}

TEST_CASE("KittyGraphics.animation.an_unimplemented_delete_target_destroys_nothing", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=t,f=24,i=9,s=2,v=1;/wAAAP8A\033\\"sv);
    mock.terminal.flushInput();

    // A positional target Contour does not implement must do nothing, not clear the terminal -- and
    // say so, rather than answer OK for a delete that did not happen. But only to a command that
    // identified itself: one naming no image reads no reply, and an unsolicited one is typed keys.
    CHECK(replyTo(mock, "\033_Ga=d,d=Z\033\\"sv).empty());
    CHECK(replyTo(mock, "\033_Ga=d,d=Z,i=9\033\\"sv).contains("ENOTSUP"));
    CHECK(replyTo(mock, "\033_Ga=p,i=9\033\\"sv).contains("OK"));
}

TEST_CASE("KittyGraphics.animation.editing_the_live_frame_shows", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);
    mock.writeToScreen("\033_Ga=f,i=7,r=2,c=1,X=1,x=1,y=0,s=1,v=1;AAD/\033\\"sv);
    mock.writeToScreen("\033_Ga=a,i=7,c=2\033\\"sv);
    REQUIRE(placedPixels(mock) == std::vector<uint8_t> { 255, 0, 0, 0, 0, 255 });

    // The lowest-bandwidth loop the protocol offers: keep editing the frame already on screen, never
    // send a=a again. Without a redraw the animation freezes and every later delta is invisible.
    mock.writeToScreen("\033_Ga=f,i=7,r=2,X=1,x=0,y=0,s=1,v=1;AP8A\033\\"sv);
    CHECK(placedPixels(mock) == std::vector<uint8_t> { 0, 255, 0, 0, 0, 255 });
}

TEST_CASE("KittyGraphics.animation.a_deleted_placement_leaves_no_frame_on_screen", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);
    mock.writeToScreen("\033_Ga=f,i=7,r=2,c=1,X=1,x=1,y=0,s=1,v=1;AAD/\033\\"sv);
    mock.writeToScreen("\033_Ga=a,i=7,c=2\033\\"sv);
    REQUIRE_FALSE(placedPixels(mock).empty());

    // The cells now hold a FRAME, not the base image, so a delete matching only the base would leave
    // the image visible -- and for d=I would strand the frame in the grid, outside every quota.
    mock.writeToScreen("\033_Ga=d,d=i,i=7\033\\"sv);
    CHECK(placedPixels(mock).empty());
}

TEST_CASE("KittyGraphics.animation.a_frame_number_beyond_the_next_is_refused", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=t,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);
    mock.terminal.flushInput();

    // r=128 on a one-frame image would otherwise fabricate 126 aliases of frame 1 in a single escape,
    // exhausting MaxAnimationFrames while the byte quota sees nothing, and then report frames the
    // client never sent as displayable.
    mock.writeToScreen("\033_Ga=f,i=7,r=128,X=1,x=0,y=0,s=1,v=1;AAD/\033\\"sv);
    CHECK(mock.terminal.peekInput().contains("ENOENT"));
}

TEST_CASE("KittyGraphics.animation.editing_frame_one_is_seen_by_later_reads", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);

    // Two edits of the root frame, the spec's multi-block idiom. If a read of frame 1 short-circuits
    // to the stored image, the second edit re-bases on the untouched original and the first is lost.
    mock.writeToScreen("\033_Ga=f,i=7,r=1,X=1,x=0,y=0,s=1,v=1;AAD/\033\\"sv);
    mock.writeToScreen("\033_Ga=f,i=7,r=1,X=1,x=1,y=0,s=1,v=1;AP8A\033\\"sv);
    mock.writeToScreen("\033_Ga=a,i=7,c=1\033\\"sv);
    CHECK(placedPixels(mock) == std::vector<uint8_t> { 0, 0, 255, 0, 255, 0 });
}

TEST_CASE("KittyGraphics.animation.repeating_c_does_not_discard_earlier_blocks", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);

    // A frame composed from two rectangles, with c= repeated on both because they come from one
    // template. `c` is the source only when CREATING a frame; once r= names an existing one, that
    // frame is the canvas -- preferring c would silently drop the first block.
    mock.writeToScreen("\033_Ga=f,i=7,r=2,c=1,X=1,x=0,y=0,s=1,v=1;AAD/\033\\"sv);
    mock.writeToScreen("\033_Ga=f,i=7,r=2,c=1,X=1,x=1,y=0,s=1,v=1;AP8A\033\\"sv);
    mock.writeToScreen("\033_Ga=a,i=7,c=2\033\\"sv);
    CHECK(placedPixels(mock) == std::vector<uint8_t> { 0, 0, 255, 0, 255, 0 });
}

TEST_CASE("KittyGraphics.animation.a_frame_in_another_format_is_refused", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=t,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);
    mock.terminal.flushInput();

    // f= is a claim about the payload's layout. Four-byte pixels composited as three-byte ones, or a
    // PNG file's header blended in as pixels, is the reinterpretation the medium and compression
    // checks already refuse.
    mock.writeToScreen("\033_Ga=f,f=32,i=7,r=2,c=1,X=1,x=0,y=0,s=1,v=1;AAD/AA==\033\\"sv);
    CHECK(mock.terminal.peekInput().contains("EINVAL"));
}

TEST_CASE("KittyGraphics.animation.selecting_a_frame_together_with_playback_shows_it", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);
    mock.writeToScreen("\033_Ga=f,i=7,r=2,c=1,X=1,x=1,y=0,s=1,v=1;AAD/\033\\"sv);

    // The keys are independent and nothing makes a client split them: starting playback must not
    // discard the frame selection that came with it.
    mock.writeToScreen("\033_Ga=a,i=7,c=2,s=3\033\\"sv);
    CHECK(placedPixels(mock) == std::vector<uint8_t> { 255, 0, 0, 0, 0, 255 });
}

TEST_CASE("KittyGraphics.animation.a_frame_advance_follows_the_cells_when_the_screen_scrolls", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);
    mock.writeToScreen("\033_Ga=f,i=7,r=2,c=1,X=1,x=1,y=0,s=1,v=1;AAD/\033\\"sv);

    // Scroll the image down a row. A frame advance must find it where it now IS -- tracking a
    // coordinate alongside meant every path that moves cells had to remember to keep it in step.
    mock.writeToScreen("\033[H\033[1L"sv);
    mock.writeToScreen("\033_Ga=a,i=7,c=2\033\\"sv);

    auto const& cell = mock.terminal.primaryScreen().at(LineOffset(1), ColumnOffset(0));
    auto const fragment = cell.imageFragment();
    REQUIRE(fragment != nullptr);
    auto const& data = fragment->rasterizedImage().image().data();
    CHECK(std::vector<uint8_t>(data.begin(), data.end()) == std::vector<uint8_t> { 255, 0, 0, 0, 0, 255 });
    // ... and nothing was stamped at the row it used to occupy.
    CHECK(mock.terminal.primaryScreen().at(LineOffset(0), ColumnOffset(0)).imageFragment() == nullptr);
}

TEST_CASE("KittyGraphics.animation.an_erased_image_is_not_resurrected", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);
    mock.writeToScreen("\033_Ga=f,i=7,r=2,c=1,X=1,x=1,y=0,s=1,v=1;AAD/\033\\"sv);
    mock.writeToScreen("\033[2J"sv);
    REQUIRE(placedPixels(mock).empty());

    // The cells were cleared, so there is nothing to advance. A recorded coordinate would have
    // repainted the image over whatever occupies those cells now.
    mock.writeToScreen("\033_Ga=a,i=7,c=2\033\\"sv);
    CHECK(placedPixels(mock).empty());
}

TEST_CASE("KittyGraphics.animation.deleting_frames_keeps_the_picture_on_screen", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);
    mock.writeToScreen("\033_Ga=f,i=7,r=2,c=1,X=1,x=1,y=0,s=1,v=1;AAD/\033\\"sv);
    mock.writeToScreen("\033_Ga=a,i=7,c=2\033\\"sv);
    REQUIRE(placedPixels(mock) == std::vector<uint8_t> { 255, 0, 0, 0, 0, 255 });

    // d=f reclaims frame memory and keeps the image displayed -- clearing the cells would force the
    // re-transmission the verb exists to avoid. What was showing was a frame, so the base goes back.
    mock.writeToScreen("\033_Ga=d,d=f,i=7\033\\"sv);
    CHECK(placedPixels(mock) == std::vector<uint8_t> { 255, 0, 0, 0, 255, 0 });
}

TEST_CASE("KittyGraphics.animation.a_delete_by_id_without_an_id_destroys_nothing", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);
    REQUIRE_FALSE(placedPixels(mock).empty());

    // `d=I` names id 0, which no image can have, so it must delete nothing -- not fall through to
    // the branch that clears every image in the terminal.
    mock.writeToScreen("\033_Ga=d,d=I\033\\"sv);
    CHECK_FALSE(placedPixels(mock).empty());
}

TEST_CASE("KittyGraphics.animation.a_frame_advance_keeps_the_cursor_out_of_it", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);
    mock.writeToScreen("\033_Ga=f,i=7,r=2,c=1,X=1,x=1,y=0,s=1,v=1;AAD/\033\\"sv);

    // A hyperlink opened after the placement must not be stamped across the image's cells by a frame
    // advance: the redraw belongs to the placement, not to whatever the cursor carries now.
    mock.writeToScreen("\033]8;;http://example.com\033\\"sv);
    mock.writeToScreen("\033_Ga=a,i=7,c=2\033\\"sv);
    CHECK(mock.terminal.primaryScreen().at(LineOffset(0), ColumnOffset(0)).hyperlink() == HyperlinkId(0));
}

TEST_CASE("KittyGraphics.animation.each_placement_keeps_its_geometry_across_a_frame_advance", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(6), ColumnCount(10) } };
    // The same image placed twice at different sizes: a 2x1 cell placement and a 6x2 one below it.
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1,c=2,r=1;/wAAAP8A\033\\"sv);
    mock.writeToScreen("\033[4;1H\033_Ga=p,i=7,c=6,r=2\033\\"sv);
    mock.writeToScreen("\033_Ga=f,i=7,r=2,c=1,X=1,x=1,y=0,s=1,v=1;AAD/\033\\"sv);

    auto const spanAt = [&](int line) -> std::pair<int, int> {
        auto const fragment =
            mock.terminal.primaryScreen().at(LineOffset(line), ColumnOffset(0)).imageFragment();
        if (!fragment)
            return {};
        auto const span = fragment->rasterizedImage().cellSpan();
        return { unbox(span.lines), unbox(span.columns) };
    };
    REQUIRE(spanAt(0) == std::pair { 1, 2 });
    REQUIRE(spanAt(3) == std::pair { 2, 6 });

    // Building the new frame's raster once and sharing it would give the second placement the
    // first one's span, so it would be drawn at the wrong size.
    mock.writeToScreen("\033_Ga=a,i=7,c=2\033\\"sv);
    CHECK(spanAt(0) == std::pair { 1, 2 });
    CHECK(spanAt(3) == std::pair { 2, 6 });
}

TEST_CASE("KittyGraphics.storage.the_quota_is_a_terminal_setting", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.terminal.settings().kittyImageStorageQuota = 6; // Room for exactly one 2x1 RGB image.

    CHECK(replyTo(mock, "\033_Ga=t,f=24,i=1,s=2,v=1;/wAAAP8A\033\\"sv).contains("OK"));
    CHECK(replyTo(mock, "\033_Ga=t,f=24,i=2,s=2,v=1;/wAAAP8A\033\\"sv).contains("ENOSPC"));
    // Replacing the image under the same id is billed net of the bytes it frees.
    CHECK(replyTo(mock, "\033_Ga=t,f=24,i=1,s=2,v=1;AP8A/wAA\033\\"sv).contains("OK"));
}

TEST_CASE("KittyGraphics.storage.a_refused_retransmission_keeps_the_frames", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    // Three 2x1 RGB images' worth: another image, image 1, and one frame of image 1.
    mock.terminal.settings().kittyImageStorageQuota = 18;
    REQUIRE(replyTo(mock, "\033_Ga=t,f=24,i=2,s=2,v=1;/wAAAP8A\033\\"sv).contains("OK"));
    REQUIRE(replyTo(mock, "\033_Ga=t,f=24,i=1,s=2,v=1;/wAAAP8A\033\\"sv).contains("OK"));
    REQUIRE(replyTo(mock, "\033_Ga=f,i=1,c=1,X=1,x=1,y=0,s=1,v=1;AAD/\033\\"sv).contains("OK"));

    // 15 bytes do not fit beside image 2's 6 even with image 1 and its frame discounted, so this is
    // refused -- and a refusal must leave image 1 exactly as it was, frames included.
    REQUIRE(replyTo(mock, "\033_Ga=t,f=24,i=1,s=5,v=1;AAAAAAAAAAAAAAAAAAAA\033\\"sv).contains("ENOSPC"));
    CHECK(replyTo(mock, "\033_Ga=a,i=1,c=2\033\\"sv).contains("OK"));
}

TEST_CASE("KittyGraphics.storage.a_retransmission_is_not_billed_for_the_frames_it_replaces", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.terminal.settings().kittyImageStorageQuota = 18;
    REQUIRE(replyTo(mock, "\033_Ga=t,f=24,i=2,s=2,v=1;/wAAAP8A\033\\"sv).contains("OK"));
    REQUIRE(replyTo(mock, "\033_Ga=t,f=24,i=1,s=2,v=1;/wAAAP8A\033\\"sv).contains("OK"));
    REQUIRE(replyTo(mock, "\033_Ga=f,i=1,c=1,X=1,x=1,y=0,s=1,v=1;AAD/\033\\"sv).contains("OK"));

    // 12 bytes fit beside image 2 once image 1 and its frame -- both about to be freed -- are not
    // counted against them.
    CHECK(replyTo(mock, "\033_Ga=t,f=24,i=1,s=4,v=1;AAAAAAAAAAAAAAAA\033\\"sv).contains("OK"));
}

TEST_CASE("KittyGraphics.storage.editing_the_root_frame_is_billed_once", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.terminal.settings().kittyImageStorageQuota = 6; // Exactly one 2x1 RGB image.
    REQUIRE(replyTo(mock, "\033_Ga=t,f=24,i=1,s=2,v=1;/wAAAP8A\033\\"sv).contains("OK"));

    // Editing frame 1 replaces the stored image rather than adding to it, so it must fit.
    CHECK(replyTo(mock, "\033_Ga=f,i=1,r=1,X=1,x=1,y=0,s=1,v=1;AAD/\033\\"sv).contains("OK"));
    // A second frame, by contrast, really is a second copy.
    CHECK(replyTo(mock, "\033_Ga=f,i=1,c=1,X=1,x=1,y=0,s=1,v=1;AAD/\033\\"sv).contains("ENOSPC"));
}

TEST_CASE("KittyGraphics.animation.the_frame_count_is_capped", "[kitty]")
{
    using kitty_graphics::MaxAnimationFrames;
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    REQUIRE(replyTo(mock, "\033_Ga=t,f=24,i=1,s=1,v=1;AAAA\033\\"sv).contains("OK"));

    // Frame 1 is the image itself, so MaxAnimationFrames - 1 frames can be appended to it.
    for ([[maybe_unused]] auto const frame: std::views::iota(1u, MaxAnimationFrames))
        REQUIRE(replyTo(mock, "\033_Ga=f,i=1,s=1,v=1;AAAA\033\\"sv).contains("OK"));
    CHECK(replyTo(mock, "\033_Ga=f,i=1,s=1,v=1;AAAA\033\\"sv).contains("ENOSPC"));
}

TEST_CASE("KittyGraphics.animation.a_new_frame_without_c_starts_from_the_background", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=32,i=7,s=2,v=1;/wAA/wD/AP8=\033\\"sv);

    // No `c=`, so the canvas is `Y=`, an RGBA literal: 65535 is opaque blue. Only the first pixel is
    // transmitted (opaque red); the second must be the background, not the base image's green.
    mock.writeToScreen("\033_Ga=f,i=7,Y=65535,X=1,x=0,y=0,s=1,v=1;/wAA/w==\033\\"sv);
    mock.writeToScreen("\033_Ga=a,i=7,c=2\033\\"sv);
    CHECK(placedPixels(mock) == std::vector<uint8_t> { 255, 0, 0, 255, 0, 0, 255, 255 });
}

/// Pins the decided #2108 acceptance: the `a=f` delta path transmits only the changed rectangle. It counts
/// the bytes of the test's own payload strings, so it measures nothing about the terminal; what it guards
/// is that a delta composes onto its base frame from a rectangle-sized payload alone, which the
/// frame-equality assertion catches if the terminal ever rejects or misplaces it.
TEST_CASE("KittyGraphics.frames.a_delta_frame_transmits_only_its_rectangle", "[kitty]")
{
    auto constexpr ImageSide = size_t { 64 };
    auto constexpr PatchSide = size_t { 8 };
    auto constexpr PatchOrigin = size_t { 16 };
    auto constexpr FrameCount = size_t { 30 };
    auto constexpr BytesPerPixel = size_t { 4 };

    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    auto const base = std::string(ImageSide * ImageSide * BytesPerPixel, '\x20');
    auto const patch = std::string(PatchSide * PatchSide * BytesPerPixel, '\xE0');
    auto const patchBase64 = core::base64::encode(patch);

    REQUIRE(replyTo(mock,
                    std::format("\033_Ga=T,f=32,s={0},v={0},i=7,c=1,r=1;{1}\033\\",
                                ImageSide,
                                core::base64::encode(base)))
                .contains("OK"));

    // Every payload byte the terminal is sent for the deltas; the base image is the one-off cost.
    auto accepted = size_t { 0 };
    for (auto const frame: std::views::iota(size_t { 2 }, FrameCount + 2))
    {
        auto const command = std::format("\033_Ga=f,i=7,r={},c=1,f=32,X=1,x={},y={},s={},v={};{}\033\\",
                                         frame,
                                         PatchOrigin,
                                         PatchOrigin,
                                         PatchSide,
                                         PatchSide,
                                         patchBase64);
        REQUIRE(replyTo(mock, command).contains("OK"));
        accepted += core::base64::decode(patchBase64).size();
    }

    // Each delta carries exactly its rectangle, and all of them together cost a small fraction of
    // re-sending the whole image per frame (#2108 reports far more than a twentyfold saving).
    CHECK(core::base64::decode(patchBase64).size() == PatchSide * PatchSide * BytesPerPixel);
    CHECK(accepted < (FrameCount * ImageSide * ImageSide * BytesPerPixel) / 20);

    // The last delta's frame is the base with the rectangle replaced.
    auto expected = std::vector<uint8_t>(base.begin(), base.end());
    for (auto const row: std::views::iota(PatchOrigin, PatchOrigin + PatchSide))
        for (auto const column: std::views::iota(PatchOrigin, PatchOrigin + PatchSide))
            for (auto const channel: std::views::iota(size_t { 0 }, BytesPerPixel))
                expected[(((row * ImageSide) + column) * BytesPerPixel) + channel] = 0xE0;
    mock.writeToScreen(std::format("\033_Ga=a,i=7,c={}\033\\", FrameCount + 1));
    CHECK(placedPixels(mock) == expected);
}

TEST_CASE("KittyGraphics.storage.freeing_an_image_frees_its_frames", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.terminal.settings().kittyImageStorageQuota = 12; // Two 2x1 RGB images' worth.
    REQUIRE(replyTo(mock, "\033_Ga=t,f=24,i=1,s=2,v=1;/wAAAP8A\033\\"sv).contains("OK"));
    REQUIRE(replyTo(mock, "\033_Ga=f,i=1,c=1,X=1,x=1,y=0,s=1,v=1;AAD/\033\\"sv).contains("OK"));
    REQUIRE(replyTo(mock, "\033_Ga=t,f=24,i=2,s=2,v=1;/wAAAP8A\033\\"sv).contains("ENOSPC"));

    // `d=I` frees the image's data, and its frames are copies of it: leaving them behind would keep
    // the quota full with memory no verb can reach any more.
    mock.writeToScreen("\033_Ga=d,d=I,i=1\033\\"sv);
    CHECK(replyTo(mock, "\033_Ga=t,f=24,i=2,s=2,v=1;/wAAAP8A\033\\"sv).contains("OK"));
    CHECK(replyTo(mock, "\033_Ga=t,f=24,i=3,s=2,v=1;/wAAAP8A\033\\"sv).contains("OK"));
}
// }}}

using vtbackend::test::zlibBase64;

TEST_CASE("KittyGraphics.compression.transmit_with_o_z_displays_the_image", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    // A 2x2 RGBA image.
    auto const pixels = "\xFF\x00\x00\xFF\x00\xFF\x00\xFF\x00\x00\xFF\xFF\xFF\xFF\xFF\xFF"s;
    CHECK(replyTo(mock, std::format("\033_Ga=T,f=32,s=2,v=2,i=3,o=z;{}\033\\", zlibBase64(pixels)))
          == "\033_Gi=3;OK\033\\");
    CHECK(placedPixels(mock) == std::vector<uint8_t> { pixels.begin(), pixels.end() });
}

TEST_CASE("KittyGraphics.compression.frame_with_o_z_is_composited", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);

    // Frame 2: the second pixel replaced by blue.
    auto const blue = "\x00\x00\xFF"s;
    CHECK(
        replyTo(mock, std::format("\033_Ga=f,i=7,r=2,c=1,X=1,x=1,y=0,s=1,v=1,o=z;{}\033\\", zlibBase64(blue)))
            .contains("OK"));
    mock.writeToScreen("\033_Ga=a,i=7,c=2\033\\"sv);
    CHECK(placedPixels(mock) == std::vector<uint8_t> { 255, 0, 0, 0, 0, 255 });
}

TEST_CASE("KittyGraphics.compression.refused_payloads_answer_why", "[kitty]")
{
    // Inflates to 4 MiB: a bomb, whichever size the command declares.
    auto const bomb = zlibBase64(std::string(size_t { 4 } << 20, '\0'));
    struct Case
    {
        std::string_view name;
        std::function<void(MockTerm<vtpty::MockPty>&)> setup;
        std::string command;
        std::string_view reply;
    };
    auto const noSetup = [](MockTerm<vtpty::MockPty>&) {
    };
    auto const cases = std::vector<Case> {
        // Declares 1x1 RGBA (4 bytes): refused at the declared size, not inflated.
        { .name = "raw_bomb_answers_EINVAL",
          .setup = noSetup,
          .command = std::format("\033_Ga=T,f=32,s=1,v=1,i=3,o=z;{}\033\\", bomb),
          .reply = "\033_Gi=3;EINVAL:payload size does not match dimensions\033\\" },
        // A PNG states its size only once decoded, so it is bounded by the quota.
        { .name = "png_bomb_answers_ENOSPC",
          .setup =
              [](MockTerm<vtpty::MockPty>& mock) { mock.terminal.settings().kittyImageStorageQuota = 4096; },
          .command = std::format("\033_Ga=T,f=100,i=3,o=z;{}\033\\", bomb),
          .reply = "\033_Gi=3;ENOSPC:image storage quota exceeded\033\\" },
        // Valid base64, but not a zlib stream.
        { .name = "corrupt_answers_EINVAL",
          .setup = noSetup,
          .command = "\033_Ga=T,f=32,s=1,v=1,i=3,o=z;AAAAAAAAAA==\033\\",
          .reply = "\033_Gi=3;EINVAL:corrupt compressed payload\033\\" },
        // One RGB pixel declared for a frame.
        { .name = "frame_bomb_answers_EINVAL",
          .setup =
              [](MockTerm<vtpty::MockPty>& mock) {
                  mock.writeToScreen("\033_Ga=T,f=24,i=7,s=2,v=1;/wAAAP8A\033\\"sv);
              },
          .command = std::format("\033_Ga=f,i=7,r=2,c=1,X=1,x=1,y=0,s=1,v=1,o=z;{}\033\\", bomb),
          .reply = "\033_Gi=7;EINVAL:payload size does not match dimensions\033\\" },
    };
    for (auto const& testCase: cases)
    {
        DYNAMIC_SECTION(testCase.name)
        {
            auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
            testCase.setup(mock);
            CHECK(replyTo(mock, testCase.command) == testCase.reply);
        }
    }
}

TEST_CASE("KittyGraphics.compression.dimensions_that_overflow_are_refused_before_inflating", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    // The payload is a valid stream for one pixel: it is the declared size that is the problem, and a
    // refusal that came from inflating (or from the size check after it) would not name that.
    auto const pixel = zlibBase64("\x01\x02\x03\x04"sv);

    // 2^32-1 squared times four wraps size_t.
    CHECK(replyTo(mock, std::format("\033_Ga=T,f=32,s=4294967295,v=4294967295,i=3,o=z;{}\033\\", pixel))
          == "\033_Gi=3;EINVAL:image dimensions too large\033\\");
    // 65536x65536 RGBA is exactly 16 GiB: representable, and far over the 128 MiB quota.
    CHECK(replyTo(mock, std::format("\033_Ga=T,f=32,s=65536,v=65536,i=3,o=z;{}\033\\", pixel))
          == "\033_Gi=3;EINVAL:image dimensions too large\033\\");
}

TEST_CASE("KittyGraphics.compression.chunked_transmission_is_inflated_once_reassembled", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    auto const pixels = "\xFF\x00\x00\xFF\x00\xFF\x00\xFF\x00\x00\xFF\xFF\xFF\xFF\xFF\xFF"s;
    auto const encoded = zlibBase64(pixels);
    // Split on a 4-character boundary so each chunk is valid base64 on its own.
    auto const split = (encoded.size() / 2) / 4 * 4;
    REQUIRE(split > 0);

    mock.writeToScreen(std::format("\033_Ga=T,f=32,s=2,v=2,i=3,o=z,m=1;{}\033\\", encoded.substr(0, split)));
    mock.terminal.flushInput();
    CHECK(replyTo(mock, std::format("\033_Gm=0;{}\033\\", encoded.substr(split))).contains("OK"));
    CHECK(placedPixels(mock) == std::vector<uint8_t> { pixels.begin(), pixels.end() });
}

// {{{ playback
namespace
{
using namespace std::chrono_literals;

/// The single pixel of each frame placeThreeFrames() builds, as placedPixels() reads it back.
/// Functions rather than namespace-scope vectors, whose initialisation could throw before main().
[[nodiscard]] std::vector<uint8_t> red()
{
    return { 255, 0, 0 };
}
[[nodiscard]] std::vector<uint8_t> green()
{
    return { 0, 255, 0 };
}
[[nodiscard]] std::vector<uint8_t> blue()
{
    return { 0, 0, 255 };
}
[[nodiscard]] std::vector<uint8_t> white()
{
    return { 255, 255, 255 };
}

/// Places a one-pixel image under id 7 at the top left with three frames -- red, green, blue -- each shown
/// for the matching gap in milliseconds (`z=`: zero leaves the default, negative makes the frame gapless).
void placeThreeFrames(MockTerm<vtpty::MockPty>& mock, int first, int second, int third)
{
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=1,v=1;/wAA\033\\"sv);
    mock.writeToScreen(std::format("\033_Ga=a,i=7,r=1,z={}\033\\", first));
    mock.writeToScreen(std::format("\033_Ga=f,i=7,X=1,s=1,v=1,z={};AP8A\033\\", second));
    mock.writeToScreen(std::format("\033_Ga=f,i=7,X=1,s=1,v=1,z={};AAD/\033\\", third));
    mock.discardPendingReplies();
}

/// Moves the test's clock on by @p delta and lets the display tick at the new time, as it does each frame.
void tickAfter(MockTerm<vtpty::MockPty>& mock, std::chrono::milliseconds delta)
{
    mock.steadyClock.advance(delta);
    mock.terminal.tick(mock.steadyClock.now());
}

/// The playback deadline the terminal published, relative to the test's clock.
[[nodiscard]] std::optional<std::chrono::steady_clock::duration> dueIn(MockTerm<vtpty::MockPty>& mock)
{
    auto const due = mock.terminal.kittyAnimationDue();
    if (!due)
        return std::nullopt;
    return *due - mock.steadyClock.now();
}
} // namespace

TEST_CASE("KittyGraphics.playback.s3_advances_frames_by_their_gaps", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    placeThreeFrames(mock, 10, 20, 30);
    CHECK(replyTo(mock, "\033_Ga=a,i=7,s=3\033\\"sv) == "\033_Gi=7;OK\033\\");
    REQUIRE(placedPixels(mock) == red());

    // Each frame is shown for its own gap, measured from when it came up -- not a moment less.
    tickAfter(mock, 9ms);
    CHECK(placedPixels(mock) == red());
    tickAfter(mock, 1ms);
    CHECK(placedPixels(mock) == green());
    tickAfter(mock, 19ms);
    CHECK(placedPixels(mock) == green());
    tickAfter(mock, 1ms);
    CHECK(placedPixels(mock) == blue());
}

TEST_CASE("KittyGraphics.playback.s3_wraps_to_frame_1", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    placeThreeFrames(mock, 10, 20, 30);
    mock.writeToScreen("\033_Ga=a,i=7,s=3\033\\"sv);

    tickAfter(mock, 10ms);
    tickAfter(mock, 20ms);
    REQUIRE(placedPixels(mock) == blue());
    tickAfter(mock, 30ms);
    CHECK(placedPixels(mock) == red());
    tickAfter(mock, 10ms);
    CHECK(placedPixels(mock) == green());
    CHECK(dueIn(mock) == 20ms);
}

TEST_CASE("KittyGraphics.playback.v_n_stops_after_n_minus_1_loops", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    placeThreeFrames(mock, 10, 20, 30);
    // v=3: two loops, then rest on the last frame.
    mock.writeToScreen("\033_Ga=a,i=7,s=3,v=3\033\\"sv);

    tickAfter(mock, 10ms);
    tickAfter(mock, 20ms);
    REQUIRE(placedPixels(mock) == blue());
    tickAfter(mock, 30ms);
    REQUIRE(placedPixels(mock) == red());
    tickAfter(mock, 10ms);
    tickAfter(mock, 20ms);
    REQUIRE(placedPixels(mock) == blue());

    tickAfter(mock, 30ms);
    CHECK(placedPixels(mock) == blue());
    CHECK_FALSE(mock.terminal.kittyAnimationDue().has_value());
    tickAfter(mock, 1000ms);
    CHECK(placedPixels(mock) == blue());
}

TEST_CASE("KittyGraphics.playback.s2_holds_at_last_frame_then_continues_on_new_frame", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    placeThreeFrames(mock, 10, 20, 30);
    CHECK(replyTo(mock, "\033_Ga=a,i=7,s=2\033\\"sv) == "\033_Gi=7;OK\033\\");

    tickAfter(mock, 10ms);
    tickAfter(mock, 20ms);
    tickAfter(mock, 30ms);
    // Out of frames: it waits on the last one, and nothing need wake the display for it meanwhile.
    CHECK(placedPixels(mock) == blue());
    CHECK_FALSE(mock.terminal.kittyAnimationDue().has_value());

    // A new frame ends the wait at once: the last one has had its gap already.
    CHECK(replyTo(mock, "\033_Ga=f,i=7,X=1,s=1,v=1,z=10;////\033\\"sv) == "\033_Gi=7;OK\033\\");
    CHECK(dueIn(mock) == 0ms);
    tickAfter(mock, 0ms);
    CHECK(placedPixels(mock) == white());
    tickAfter(mock, 10ms);
    CHECK(placedPixels(mock) == white());
    CHECK_FALSE(mock.terminal.kittyAnimationDue().has_value());
}

TEST_CASE("KittyGraphics.playback.s1_stops_on_current_frame", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    placeThreeFrames(mock, 10, 20, 30);
    mock.writeToScreen("\033_Ga=a,i=7,s=3\033\\"sv);
    tickAfter(mock, 10ms);
    REQUIRE(placedPixels(mock) == green());

    CHECK(replyTo(mock, "\033_Ga=a,i=7,s=1\033\\"sv) == "\033_Gi=7;OK\033\\");
    CHECK_FALSE(mock.terminal.kittyAnimationDue().has_value());
    tickAfter(mock, 1000ms);
    CHECK(placedPixels(mock) == green());
}

TEST_CASE("KittyGraphics.playback.gapless_frames_are_skipped", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    placeThreeFrames(mock, 10, -1, 30);
    mock.writeToScreen("\033_Ga=a,i=7,s=3\033\\"sv);

    tickAfter(mock, 10ms);
    CHECK(placedPixels(mock) == blue());
    tickAfter(mock, 30ms);
    CHECK(placedPixels(mock) == red());
}

TEST_CASE("KittyGraphics.playback.zero_gap_uses_the_default", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    // The root frame's gap is never set, so it has the protocol's default.
    placeThreeFrames(mock, 0, 20, 30);
    mock.writeToScreen("\033_Ga=a,i=7,s=3\033\\"sv);

    auto const defaultGap = std::chrono::milliseconds(DefaultFrameGapMilliseconds);
    tickAfter(mock, defaultGap - 1ms);
    CHECK(placedPixels(mock) == red());
    tickAfter(mock, 1ms);
    CHECK(placedPixels(mock) == green());
}

TEST_CASE("KittyGraphics.playback.all_gapless_holds_without_a_deadline", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    placeThreeFrames(mock, -1, -1, -1);
    CHECK(replyTo(mock, "\033_Ga=a,i=7,s=3\033\\"sv) == "\033_Gi=7;OK\033\\");

    // Nothing to show for any time at all: a deadline would spin the display for no frame.
    CHECK_FALSE(mock.terminal.kittyAnimationDue().has_value());
    tickAfter(mock, 1000ms);
    CHECK(placedPixels(mock) == red());
}

TEST_CASE("KittyGraphics.playback.explicit_frame_selection_works_while_playing", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    placeThreeFrames(mock, 10, 20, 30);
    mock.writeToScreen("\033_Ga=a,i=7,s=3\033\\"sv);
    tickAfter(mock, 10ms);
    REQUIRE(placedPixels(mock) == green());

    mock.writeToScreen("\033_Ga=a,i=7,c=3\033\\"sv);
    CHECK(placedPixels(mock) == blue());
    mock.writeToScreen("\033_Ga=a,i=7,c=1\033\\"sv);
    CHECK(placedPixels(mock) == red());

    // ... and playback goes on from the frame selected, for that frame's whole gap.
    CHECK(dueIn(mock) == 10ms);
    tickAfter(mock, 10ms);
    CHECK(placedPixels(mock) == green());
}

TEST_CASE("KittyGraphics.playback.deleted_image_drops_deadline", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    placeThreeFrames(mock, 10, 20, 30);
    mock.writeToScreen("\033_Ga=a,i=7,s=3\033\\"sv);
    REQUIRE(mock.terminal.kittyAnimationDue().has_value());

    mock.writeToScreen("\033_Ga=d,d=I,i=7\033\\"sv);
    CHECK_FALSE(mock.terminal.kittyAnimationDue().has_value());
    CHECK_FALSE(mock.terminal.nextRender().has_value());
}

TEST_CASE("KittyGraphics.playback.scrolled_off_placement_holds_no_deadline", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    placeThreeFrames(mock, 10, 20, 30);
    mock.writeToScreen("\033_Ga=a,i=7,s=3\033\\"sv);

    // Off the page and into the history: nothing on display to advance, so nothing to wake up for.
    mock.writeToScreen("\033[4;1H\n\n\n\n"sv);
    REQUIRE(placedPixels(mock).empty());
    tickAfter(mock, 10ms);
    CHECK_FALSE(mock.terminal.kittyAnimationDue().has_value());

    // A placement on the page plays again.
    mock.writeToScreen("\033_Ga=p,i=7\033\\"sv);
    CHECK(mock.terminal.kittyAnimationDue().has_value());
}

TEST_CASE("KittyGraphics.playback.nextRender_reports_time_to_next_frame", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    placeThreeFrames(mock, 10, 20, 30);
    mock.writeToScreen("\033_Ga=a,i=7,s=3\033\\"sv);

    CHECK(mock.terminal.nextRender() == 10ms);
    // Measured against the steady clock as well: in the daemon, nothing moves the terminal's own clock.
    mock.steadyClock.advance(10ms);
    CHECK(mock.terminal.nextRender() == 0ms);
}

TEST_CASE("KittyGraphics.playback.alternate_screen_switch_pauses_and_resumes", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    placeThreeFrames(mock, 10, 20, 30);
    mock.writeToScreen("\033_Ga=a,i=7,s=3\033\\"sv);

    // The primary screen's animation is not on display behind the alternate screen.
    mock.writeToScreen("\033[?1049h"sv);
    CHECK_FALSE(mock.terminal.kittyAnimationDue().has_value());
    tickAfter(mock, 10ms);
    CHECK(placedPixels(mock) == red());

    mock.writeToScreen("\033[?1049l"sv);
    CHECK(mock.terminal.kittyAnimationDue().has_value());
    tickAfter(mock, 0ms);
    CHECK(placedPixels(mock) == green());
}

TEST_CASE("KittyGraphics.playback.a_late_tick_lands_on_the_frame_its_time_shows", "[kitty]")
{
    // A tick late by more than a loop -- a minimised window, the daemon's throttle -- lands on the frame its
    // time shows, not on the one it started from, and keeps playing from there.
    struct Step
    {
        std::chrono::milliseconds advance;
        std::vector<uint8_t> pixel;
        std::optional<std::chrono::milliseconds> dueIn; ///< nullopt: no deadline left.
    };
    struct Case
    {
        std::string_view name;
        std::array<int, 3> gaps;
        std::string_view start;
        std::vector<Step> steps;
    };
    auto const cases = std::vector<Case> {
        // 1000 ms is 40 ms into the 60 ms loop: the third frame's.
        { .name = "a_display_asleep_for_more_than_a_loop_resumes",
          .gaps = { 10, 20, 30 },
          .start = "\033_Ga=a,i=7,s=3\033\\",
          .steps = { { 1000ms, blue(), 20ms }, { 20ms, red(), 10ms } } },
        // 100 ms is 10 ms into the 30 ms loop: the second frame, shown until 110 ms.
        { .name = "a_tick_late_by_more_than_a_loop_lands_on_the_frame_by_time",
          .gaps = { 10, 10, 10 },
          .start = "\033_Ga=a,i=7,s=3\033\\",
          .steps = { { 100ms, green(), 10ms }, { 100ms, blue(), 10ms } } },
        // Ten 60 ms loops to the millisecond: the first frame again, with its whole gap ahead.
        { .name = "a_tick_on_an_exact_multiple_of_the_loop_lands_on_its_start",
          .gaps = { 10, 20, 30 },
          .start = "\033_Ga=a,i=7,s=3\033\\",
          .steps = { { 600ms, red(), 10ms }, { 10ms, green(), 20ms } } },
        // The loops a long tick skips count towards `v=`: v=3 plays two 30 ms loops, so one tick a second
        // later rests on the last frame rather than playing on.
        { .name = "v_n_stops_on_the_last_frame_after_a_long_sleep",
          .gaps = { 10, 10, 10 },
          .start = "\033_Ga=a,i=7,s=3,v=3\033\\",
          .steps = { { 1000ms, blue(), std::nullopt } } },
    };
    for (auto const& testCase: cases)
    {
        DYNAMIC_SECTION(testCase.name)
        {
            auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
            placeThreeFrames(mock, testCase.gaps[0], testCase.gaps[1], testCase.gaps[2]);
            mock.writeToScreen(testCase.start);
            for (auto const& step: testCase.steps)
            {
                tickAfter(mock, step.advance);
                CHECK(placedPixels(mock) == step.pixel);
                CHECK(dueIn(mock) == step.dueIn);
            }
        }
    }
}

TEST_CASE("KittyGraphics.playback.s3_with_one_frame_plays_once_frames_arrive", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=1,v=1;/wAA\033\\"sv);
    mock.writeToScreen("\033_Ga=a,i=7,r=1,z=10\033\\"sv);
    // One frame: nowhere to go, so no deadline yet.
    CHECK(replyTo(mock, "\033_Ga=a,i=7,s=3\033\\"sv) == "\033_Gi=7;OK\033\\");
    CHECK_FALSE(mock.terminal.kittyAnimationDue().has_value());

    // The application streams its frames after starting playback, as it may: they play without another a=a.
    mock.writeToScreen("\033_Ga=f,i=7,X=1,s=1,v=1,z=20;AP8A\033\\"sv);
    REQUIRE(mock.terminal.kittyAnimationDue().has_value());
    tickAfter(mock, 0ms);
    CHECK(placedPixels(mock) == green());
    mock.writeToScreen("\033_Ga=f,i=7,X=1,s=1,v=1,z=30;AAD/\033\\"sv);
    tickAfter(mock, 20ms);
    CHECK(placedPixels(mock) == blue());
    tickAfter(mock, 30ms);
    CHECK(placedPixels(mock) == red());
}

TEST_CASE("KittyGraphics.playback.s2_resumes_past_appended_gapless_frames", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=1,v=1;/wAA\033\\"sv);
    mock.writeToScreen("\033_Ga=a,i=7,r=1,z=10\033\\"sv);
    mock.writeToScreen("\033_Ga=a,i=7,s=2\033\\"sv);
    CHECK_FALSE(mock.terminal.kittyAnimationDue().has_value());

    // A gapless frame gives playback nowhere to go yet; the gapped one after it does.
    mock.writeToScreen("\033_Ga=f,i=7,X=1,s=1,v=1,z=-1;AP8A\033\\"sv);
    CHECK_FALSE(mock.terminal.kittyAnimationDue().has_value());
    mock.writeToScreen("\033_Ga=f,i=7,X=1,s=1,v=1,z=10;AAD/\033\\"sv);
    REQUIRE(mock.terminal.kittyAnimationDue().has_value());
    tickAfter(mock, 0ms);
    CHECK(placedPixels(mock) == blue());
}

namespace
{
/// One pixel buffer per placed cell.
using Cells = std::vector<std::vector<uint8_t>>;

/// The pixels of the image fragment at each cell of the page that holds one, row by row.
[[nodiscard]] Cells placedCells(MockTerm<vtpty::MockPty>& mock)
{
    auto cells = Cells {};
    auto const& screen = mock.terminal.primaryScreen();
    for (auto const line: std::views::iota(0, *screen.pageSize().lines))
        for (auto const column: std::views::iota(0, *screen.pageSize().columns))
            if (auto const fragment = screen.at(LineOffset(line), ColumnOffset(column)).imageFragment())
            {
                auto const& data = fragment->rasterizedImage().image().data();
                cells.emplace_back(data.begin(), data.end());
            }
    return cells;
}

/// Adds frames 2 (green) and 3 (blue) to image 7, gaps 10, 20 and 30 ms, and starts it looping.
void playThreeFrames(MockTerm<vtpty::MockPty>& mock)
{
    mock.writeToScreen("\033_Ga=a,i=7,r=1,z=10\033\\"sv);
    mock.writeToScreen("\033_Ga=f,i=7,X=1,s=1,v=1,z=20;AP8A\033\\"sv);
    mock.writeToScreen("\033_Ga=f,i=7,X=1,s=1,v=1,z=30;AAD/\033\\"sv);
    mock.writeToScreen("\033_Ga=a,i=7,s=3\033\\"sv);
    mock.discardPendingReplies();
}
} // namespace

TEST_CASE("KittyGraphics.playback.rows_back_from_the_history_show_the_current_frame", "[kitty]")
{
    // A three-row placement at the bottom of the page; the page shrinks so its top row goes into the
    // history, a frame advances on the rows left, and the page grows back.
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033[2;1H\033_Ga=T,f=24,i=7,s=1,v=1,c=1,r=3,C=1;/wAA\033\\\033[4;1H"sv);
    playThreeFrames(mock);
    REQUIRE(placedCells(mock) == Cells { red(), red(), red() });

    mock.terminal.resizeScreen(PageSize { LineCount(2), ColumnCount(8) });
    REQUIRE(placedCells(mock).size() == 2);
    tickAfter(mock, 10ms);
    REQUIRE(placedCells(mock) == Cells { green(), green() });

    // The returning row left with red: it comes back showing the frame the others show, not torn.
    mock.terminal.resizeScreen(PageSize { LineCount(4), ColumnCount(8) });
    CHECK(placedCells(mock) == Cells { green(), green(), green() });
    tickAfter(mock, 20ms);
    CHECK(placedCells(mock) == Cells { blue(), blue(), blue() });
}

TEST_CASE("KittyGraphics.playback.an_image_back_on_the_page_plays_on", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=1,v=1,C=1;/wAA\033\\\033[4;1H"sv);
    playThreeFrames(mock);

    // All of it in the history: the frame advances, finds no placement, and holds.
    mock.terminal.resizeScreen(PageSize { LineCount(1), ColumnCount(8) });
    REQUIRE(placedCells(mock).empty());
    tickAfter(mock, 10ms);
    CHECK_FALSE(mock.terminal.kittyAnimationDue().has_value());

    // Back on the page: it shows the frame playback is on, and plays on from there.
    mock.terminal.resizeScreen(PageSize { LineCount(4), ColumnCount(8) });
    CHECK(placedCells(mock) == Cells { green() });
    CHECK(dueIn(mock) == 20ms);
    tickAfter(mock, 20ms);
    CHECK(placedCells(mock) == Cells { blue() });
}

TEST_CASE("KittyGraphics.playback.a_a_c_finds_a_placement_left_on_an_earlier_frame", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) }, HistoryLimits::plain(LineCount(10)) };
    mock.writeToScreen("\033_Ga=T,f=24,i=7,s=1,v=1,C=1;/wAA\033\\"sv);
    playThreeFrames(mock);

    // Into the history, where the tick moves playback on to green without finding the placement.
    mock.writeToScreen("\033[4;1H\n\n\n\n"sv);
    REQUIRE(placedCells(mock).empty());
    tickAfter(mock, 10ms);

    // Unscroll (kitty's CSI + T) brings the row back as it left: on red, which is no longer the current
    // frame.
    mock.writeToScreen("\033[4+T"sv);
    REQUIRE(placedCells(mock) == Cells { red() });

    // Selecting a frame finds the placement whichever of the image's frames it shows.
    mock.writeToScreen("\033_Ga=a,i=7,c=3\033\\"sv);
    CHECK(placedCells(mock) == Cells { blue() });
}

TEST_CASE("KittyGraphics.playback.a_tick_walks_the_page_once", "[kitty]")
{
    // Hundreds of tiny animations, one per cell: a walk of the page for each would make every frame cost
    // cells times images, under the lock.
    auto constexpr Lines = 10;
    auto constexpr Columns = 20;
    auto mock = KittyTerm { PageSize { LineCount(Lines), ColumnCount(Columns) } };
    for (auto const line: std::views::iota(0, Lines))
        for (auto const column: std::views::iota(0, Columns))
        {
            auto const id = (line * Columns) + column + 1;
            mock.writeToScreen(std::format(
                "\033[{};{}H\033_Ga=T,f=24,i={},s=1,v=1,C=1,q=2;/wAA\033\\", line + 1, column + 1, id));
            mock.writeToScreen(std::format("\033_Ga=a,i={},r=1,z=10,q=2\033\\", id));
            mock.writeToScreen(std::format("\033_Ga=f,i={},X=1,s=1,v=1,z=10,q=2;AP8A\033\\", id));
            mock.writeToScreen(std::format("\033_Ga=a,i={},s=3,q=2\033\\", id));
        }
    REQUIRE(placedCells(mock).size() == static_cast<size_t>(Lines * Columns));

    auto const walksBefore = mock.terminal.primaryScreen().kittyFragmentWalks();
    tickAfter(mock, 10ms);
    CHECK(mock.terminal.primaryScreen().kittyFragmentWalks() == walksBefore + 1);
    auto const cells = placedCells(mock);
    CHECK(std::ranges::all_of(cells, [](auto const& pixel) { return pixel == green(); }));
}

TEST_CASE("KittyGraphics.playback.RIS_drops_deadline", "[kitty]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    placeThreeFrames(mock, 10, 20, 30);
    mock.writeToScreen("\033_Ga=a,i=7,s=3\033\\"sv);
    REQUIRE(mock.terminal.kittyAnimationDue().has_value());

    mock.writeToScreen("\033c"sv);
    CHECK_FALSE(mock.terminal.kittyAnimationDue().has_value());
}

namespace
{
/// Counts what the terminal tells its display, for the tests that assert on the notifications themselves.
struct CountingTerm final: KittyTerm
{
    using KittyTerm::KittyTerm;
    int screenUpdates = 0;
    int renderBufferUpdates = 0;
    int framesAdvanced = 0;
    void screenUpdated() override { ++screenUpdates; }
    void renderBufferUpdated() override { ++renderBufferUpdates; }
    void kittyFrameAdvanced() override { ++framesAdvanced; }
};

/// How a FailingListenerTerm's notifications fail, as the daemon's post to its loop can.
enum class ListenerFailure : uint8_t
{
    None,
    OutOfMemory, ///< std::bad_alloc: the post allocates.
    SystemError, ///< std::system_error: the post takes a mutex.
};

/// A listener whose kitty notifications throw once failure is set.
struct FailingListenerTerm final: KittyTerm
{
    using KittyTerm::KittyTerm;
    ListenerFailure failure = ListenerFailure::None;
    int framesAdvanced = 0;
    void kittyFrameAdvanced() override
    {
        fail();
        ++framesAdvanced;
    }
    void kittyAnimationDeadlineMoved() override { fail(); }

  private:
    void fail() const
    {
        switch (failure)
        {
            case ListenerFailure::None: return;
            case ListenerFailure::OutOfMemory: throw std::bad_alloc();
            case ListenerFailure::SystemError:
                throw std::system_error(std::make_error_code(std::errc::resource_deadlock_would_occur));
        }
    }
};

/// Hears only screenUpdated(), as a listener that leaves kittyFrameAdvanced() to its default does.
struct ScreenCountingTerm final: KittyTerm
{
    using KittyTerm::KittyTerm;
    int screenUpdates = 0;
    void screenUpdated() override { ++screenUpdates; }
};
} // namespace

TEST_CASE("KittyGraphics.playback.tick_raises_kittyFrameAdvanced_when_a_frame_advanced", "[kitty]")
{
    // A frame is news of its own, not output: a display only redraws for it.
    auto mock = CountingTerm { PageSize { LineCount(4), ColumnCount(8) } };
    placeThreeFrames(mock, 10, 20, 30);
    mock.writeToScreen("\033_Ga=a,i=7,s=3\033\\"sv);
    mock.screenUpdates = 0;

    tickAfter(mock, 5ms);
    CHECK(mock.framesAdvanced == 0);
    tickAfter(mock, 5ms);
    CHECK(mock.framesAdvanced == 1);
    CHECK(mock.screenUpdates == 0);
}

TEST_CASE("KittyGraphics.playback.kittyFrameAdvanced_is_screenUpdated_by_default", "[kitty]")
{
    // The daemon hears of a frame through screenUpdated() alone: it never asks nextRender().
    auto mock = ScreenCountingTerm { PageSize { LineCount(4), ColumnCount(8) } };
    placeThreeFrames(mock, 10, 20, 30);
    mock.writeToScreen("\033_Ga=a,i=7,s=3\033\\"sv);
    mock.screenUpdates = 0;

    tickAfter(mock, 5ms);
    CHECK(mock.screenUpdates == 0);
    tickAfter(mock, 5ms);
    CHECK(mock.screenUpdates == 1);
}

TEST_CASE("KittyGraphics.playback.a_tick_that_shows_no_new_frame_raises_no_notification", "[kitty]")
{
    // A due deadline that only ends a wait changed nothing on screen: the daemon would send a Delta for it.
    auto mock = CountingTerm { PageSize { LineCount(4), ColumnCount(8) } };
    placeThreeFrames(mock, 10, 20, 30);

    SECTION("s=2 out of frames")
    {
        mock.writeToScreen("\033_Ga=a,i=7,s=2\033\\"sv);
        tickAfter(mock, 10ms);
        tickAfter(mock, 20ms);
        REQUIRE(placedPixels(mock) == blue());
        mock.screenUpdates = 0;
        mock.framesAdvanced = 0;
        tickAfter(mock, 30ms);
        CHECK_FALSE(mock.terminal.kittyAnimationDue().has_value());
    }
    SECTION("no placement on the page")
    {
        mock.writeToScreen("\033_Ga=a,i=7,s=3\033\\"sv);
        mock.writeToScreen("\033[4;1H\n\n\n\n"sv);
        REQUIRE(placedPixels(mock).empty());
        mock.screenUpdates = 0;
        mock.framesAdvanced = 0;
        tickAfter(mock, 10ms);
        CHECK_FALSE(mock.terminal.kittyAnimationDue().has_value());
    }
    SECTION("whole loops landing on the frame they started from")
    {
        mock.writeToScreen("\033_Ga=a,i=7,s=3\033\\"sv);
        mock.screenUpdates = 0;
        mock.framesAdvanced = 0;
        tickAfter(mock, 600ms);
        REQUIRE(placedPixels(mock) == red());
        CHECK(dueIn(mock) == 10ms);
    }
    CHECK(mock.framesAdvanced == 0);
    CHECK(mock.screenUpdates == 0);
}

TEST_CASE("KittyGraphics.playback.a_failing_listener_does_not_end_the_tick", "[kitty]")
{
    // tick() is noexcept: a notification that cannot be delivered is dropped, not let terminate.
    for (auto const failure: { ListenerFailure::OutOfMemory, ListenerFailure::SystemError })
    {
        DYNAMIC_SECTION((failure == ListenerFailure::OutOfMemory ? "std::bad_alloc" : "std::system_error"))
        {
            auto mock = FailingListenerTerm { PageSize { LineCount(4), ColumnCount(8) } };
            placeThreeFrames(mock, 10, 20, 30);
            mock.writeToScreen("\033_Ga=a,i=7,s=3\033\\"sv);
            mock.failure = failure;

            tickAfter(mock, 10ms);
            CHECK(placedPixels(mock) == green());
            // The deadline was stored before its notification failed.
            CHECK(dueIn(mock) == 20ms);
            CHECK(mock.framesAdvanced == 0);

            // Nothing was left half-done: once the listener recovers, playback goes on as before.
            mock.failure = ListenerFailure::None;
            tickAfter(mock, 20ms);
            CHECK(placedPixels(mock) == blue());
            CHECK(dueIn(mock) == 30ms);
            CHECK(mock.framesAdvanced == 1);
        }
    }
}

TEST_CASE("KittyGraphics.playback.a_deadline_is_announced_only_when_it_moves", "[kitty]")
{
    // An idle display re-reads nextRender() when told to. Not telling it would leave it asleep past the
    // first frame; telling it on every command would wake it for nothing.
    auto mock = CountingTerm { PageSize { LineCount(4), ColumnCount(8) } };
    placeThreeFrames(mock, 10, 20, 30);

    auto const before = mock.renderBufferUpdates;
    mock.writeToScreen("\033_Ga=a,i=7,s=3\033\\"sv);
    auto const afterStart = mock.renderBufferUpdates;
    CHECK(afterStart > before);

    // The same deadline again: nothing for the display to re-read.
    mock.writeToScreen("\033_Ga=a,i=7,v=1\033\\"sv);
    CHECK(mock.renderBufferUpdates == afterStart);
}

TEST_CASE("KittyGraphics.playback.tick_and_parser_do_not_race", "[kitty][threading]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };
    placeThreeFrames(mock, 1, 1, 1);
    // Playing first: tick() takes the state lock only while a frame is due, so a stopped animation would
    // race nothing.
    mock.writeToScreen("\033_Ga=a,i=7,s=3\033\\"sv);
    REQUIRE(mock.terminal.kittyAnimationDue().has_value());

    auto stop = std::atomic<bool> { false };
    auto ticker = std::thread { [&]() {
        while (!stop.load(std::memory_order_acquire))
            tickAfter(mock, 1ms);
    } };

    for (auto const round: std::views::iota(0, 200))
    {
        mock.writeToScreen("\033_Ga=f,i=7,r=2,X=1,s=1,v=1;////\033\\"sv);
        mock.writeToScreen(std::format("\033_Ga=a,i=7,c={}\033\\", (round % 3) + 1));
        mock.discardPendingReplies();
    }

    stop.store(true, std::memory_order_release);
    ticker.join();
    CHECK(mock.terminal.kittyAnimationDue().has_value());
}
// }}}

namespace
{
/// A 2x2 pixel image occupies exactly one 2x2-pixel cell, so a placement is one cell on the page.
struct PlacementFixture
{
    MockTerm<vtpty::MockPty> mock { PageSize { LineCount(4), ColumnCount(8) },
                                    HistoryLimits::plain(LineCount(10)) };

    PlacementFixture() { mock.terminal.setCellPixelSize(ImageSize { Width(2), Height(2) }); }

    /// Transmits (without displaying) a 2x2 image under @p imageId.
    void transmit(uint32_t imageId)
    {
        auto pixels = std::string {};
        for ([[maybe_unused]] auto const _: std::views::iota(0, 4))
            pixels += "\xFF\x00\x00\xFF"sv;
        mock.writeToScreen(
            std::format("\033_Ga=t,f=32,s=2,v=2,i={};{}\033\\", imageId, core::base64::encode(pixels)));
    }

    /// Sends `a=p` with @p keys at the 0-based @p column of the 0-based @p line of the page.
    void placeAt(std::string_view keys, int line, int column)
    {
        mock.writeToScreen(std::format("\033[{};{}H\033_Ga=p,C=1,{}\033\\", line + 1, column + 1, keys));
    }

    /// Sends `a=p` with @p keys at the 0-based @p column of the first line.
    void place(std::string_view keys, int column) { placeAt(keys, 0, column); }

    /// Scrolls the page up by @p lines, which carries the top rows into the scrollback.
    void scrollUp(int lines)
    {
        mock.writeToScreen(std::format("\033[4;1H{}", std::string(static_cast<size_t>(lines), '\n')));
    }

    /// Sends `a=d` with @p keys.
    void remove(std::string_view keys) { mock.writeToScreen(std::format("\033_Ga=d,{}\033\\", keys)); }

    /// @param line 0-based page line; negative reaches into the scrollback.
    [[nodiscard]] bool isPlacedAt(int line, int column)
    {
        return mock.terminal.primaryScreen().at(LineOffset(line), ColumnOffset(column)).imageFragment()
               != nullptr;
    }

    [[nodiscard]] bool isPlacedAt(int column) { return isPlacedAt(0, column); }

    /// @return the pixels the placement at the cell shows, or nothing when there is none.
    [[nodiscard]] std::vector<uint8_t> pixelsAt(int line, int column)
    {
        auto const fragment =
            mock.terminal.primaryScreen().at(LineOffset(line), ColumnOffset(column)).imageFragment();
        if (!fragment)
            return {};
        auto const& data = fragment->rasterizedImage().image().data();
        return { data.begin(), data.end() };
    }

    /// @return whether placing image @p imageId still works, i.e. its data is resident.
    [[nodiscard]] bool isResident(uint32_t imageId)
    {
        mock.terminal.flushInput();
        // The probe is itself a placement; give it an id of its own and take it away again so it
        // neither disturbs nor keeps alive what the test is looking at.
        place(std::format("i={},p=999", imageId), 7);
        auto const resident = !mock.terminal.peekInput().contains("ENOENT") && isPlacedAt(7);
        remove(std::format("d=i,i={},p=999", imageId));
        return resident;
    }
};
} // namespace

TEST_CASE("KittyGraphics.placement_id.same_pair_replaces_the_placement", "[kitty]")
{
    auto f = PlacementFixture {};
    f.transmit(1);
    f.place("i=1,p=5", 0);
    REQUIRE(f.isPlacedAt(0));

    f.place("i=1,p=5", 3);
    CHECK_FALSE(f.isPlacedAt(0));
    CHECK(f.isPlacedAt(3));
}

TEST_CASE("KittyGraphics.placement_id.transmit_and_display_replaces_too", "[kitty]")
{
    auto f = PlacementFixture {};
    f.transmit(1);
    f.place("i=1,p=5", 0);
    REQUIRE(f.isPlacedAt(0));

    auto pixels = std::string {};
    for ([[maybe_unused]] auto const _: std::views::iota(0, 4))
        pixels += "\x00\xFF\x00\xFF"sv;
    f.mock.writeToScreen(
        std::format("\033[1;5H\033_Ga=T,C=1,f=32,s=2,v=2,i=1,p=5;{}\033\\", core::base64::encode(pixels)));
    CHECK_FALSE(f.isPlacedAt(0));
    CHECK(f.isPlacedAt(4));
}

TEST_CASE("KittyGraphics.placement_id.distinct_pairs_coexist", "[kitty]")
{
    auto f = PlacementFixture {};
    f.transmit(1);
    f.transmit(2);
    f.place("i=1,p=5", 0);
    f.place("i=1,p=6", 1); // other placement id
    f.place("i=2,p=5", 2); // other image id
    CHECK(f.isPlacedAt(0));
    CHECK(f.isPlacedAt(1));
    CHECK(f.isPlacedAt(2));
}

TEST_CASE("KittyGraphics.placement_id.without_p_every_placement_is_distinct", "[kitty]")
{
    auto f = PlacementFixture {};
    f.transmit(1);
    f.place("i=1", 0);
    f.place("i=1", 1);
    f.place("i=1,p=5", 2);
    f.place("i=1", 3);
    CHECK(f.isPlacedAt(0));
    CHECK(f.isPlacedAt(1));
    CHECK(f.isPlacedAt(2));
    CHECK(f.isPlacedAt(3));
}

TEST_CASE("KittyGraphics.placement_id.delete_by_image_and_placement", "[kitty]")
{
    auto f = PlacementFixture {};
    f.transmit(1);
    f.transmit(2);
    f.place("i=1,p=5", 0);
    f.place("i=1,p=6", 1);
    f.place("i=2,p=5", 2);
    f.place("i=1", 3);

    f.remove("d=i,i=1,p=5");
    CHECK_FALSE(f.isPlacedAt(0));
    CHECK(f.isPlacedAt(1));
    CHECK(f.isPlacedAt(2));
    CHECK(f.isPlacedAt(3));
}

TEST_CASE("KittyGraphics.placement_id.delete_by_image_alone_removes_every_placement", "[kitty]")
{
    auto f = PlacementFixture {};
    f.transmit(1);
    f.transmit(2);
    f.place("i=1,p=5", 0);
    f.place("i=1,p=6", 1);
    f.place("i=2,p=5", 2);

    f.remove("d=i,i=1");
    CHECK_FALSE(f.isPlacedAt(0));
    CHECK_FALSE(f.isPlacedAt(1));
    CHECK(f.isPlacedAt(2));
}

TEST_CASE("KittyGraphics.placement_id.upper_case_delete_frees_data_when_unreferenced", "[kitty]")
{
    auto f = PlacementFixture {};
    f.transmit(1);
    f.place("i=1,p=5", 0);
    f.place("i=1,p=6", 1);

    // Another placement remains, so the data stays ...
    f.remove("d=I,i=1,p=5");
    CHECK_FALSE(f.isPlacedAt(0));
    CHECK(f.isPlacedAt(1));
    CHECK(f.isResident(1));

    // ... and goes with the last one.
    f.remove("d=I,i=1,p=6");
    CHECK_FALSE(f.isPlacedAt(1));
    CHECK_FALSE(f.isResident(1));
}

TEST_CASE("KittyGraphics.placement_id.is_ignored_without_an_image_id", "[kitty]")
{
    // kitty stores no placement id for an anonymous image, so two such placements never replace
    // one another.
    auto f = PlacementFixture {};
    auto pixels = std::string {};
    for ([[maybe_unused]] auto const _: std::views::iota(0, 4))
        pixels += "\xFF\x00\x00\xFF"sv;
    auto const payload = core::base64::encode(pixels);
    f.mock.writeToScreen(std::format("\033[1;1H\033_Ga=T,C=1,f=32,s=2,v=2,p=5;{}\033\\", payload));
    f.mock.writeToScreen(std::format("\033[1;3H\033_Ga=T,C=1,f=32,s=2,v=2,p=5;{}\033\\", payload));
    CHECK(f.isPlacedAt(0));
    CHECK(f.isPlacedAt(2));
}

TEST_CASE("KittyGraphics.placement_id.scrollback_placement_keeps_the_data_alive", "[kitty]")
{
    auto f = PlacementFixture {};
    f.transmit(1);
    f.place("i=1,p=6", 0);
    f.placeAt("i=1,p=5", 3, 1);
    f.scrollUp(1);
    REQUIRE(f.isPlacedAt(-1, 0)); // p=6 is in the scrollback now
    REQUIRE(f.isPlacedAt(2, 1));

    // p=5 goes; p=6, out of sight, still references the image.
    f.remove("d=I,i=1,p=5");
    CHECK_FALSE(f.isPlacedAt(2, 1));
    CHECK(f.isPlacedAt(-1, 0));
    CHECK(f.isResident(1));

    // And with the last one the data goes, scrolled away or not.
    f.remove("d=I,i=1,p=6");
    CHECK_FALSE(f.isPlacedAt(-1, 0));
    CHECK_FALSE(f.isResident(1));
}

TEST_CASE("KittyGraphics.placement_id.replace_finds_the_placement_in_the_scrollback", "[kitty]")
{
    auto f = PlacementFixture {};
    f.transmit(1);
    f.place("i=1,p=6", 0);
    f.scrollUp(1);
    REQUIRE(f.isPlacedAt(-1, 0));

    f.placeAt("i=1,p=6", 1, 2);
    CHECK_FALSE(f.isPlacedAt(-1, 0));
    CHECK(f.isPlacedAt(1, 2));
}

TEST_CASE("KittyGraphics.placement_id.survives_a_frame_advance", "[kitty]")
{
    auto f = PlacementFixture {};
    f.mock.terminal.setCellPixelSize(ImageSize { Width(1), Height(1) });
    f.mock.writeToScreen("\033_Ga=T,f=24,i=7,s=1,v=1,p=5,C=1;/wAA\033\\"sv);
    f.mock.writeToScreen("\033_Ga=f,i=7,X=1,s=1,v=1,z=20;AP8A\033\\"sv);
    f.mock.writeToScreen("\033_Ga=a,i=7,c=2\033\\"sv);
    f.mock.discardPendingReplies();
    REQUIRE(f.pixelsAt(0, 0) == green()); // the cell holds frame 2 now

    // The advanced placement is still the one named (7, 5): placing it again replaces it ...
    f.place("i=7,p=5", 3);
    CHECK_FALSE(f.isPlacedAt(0));
    CHECK(f.isPlacedAt(3));
    f.place("i=7,p=5", 4);
    CHECK_FALSE(f.isPlacedAt(3));
    CHECK(f.isPlacedAt(4));

    // ... and deleting it finds it.
    f.remove("d=i,i=7,p=5");
    CHECK_FALSE(f.isPlacedAt(4));
}

TEST_CASE("KittyGraphics.placement_id.delete_of_something_absent_changes_nothing", "[kitty]")
{
    auto f = PlacementFixture {};
    f.transmit(1);
    f.place("i=1,p=5", 0);

    f.remove("d=i,i=1,p=77"); // no such placement of a real image
    CHECK(f.isPlacedAt(0));
    f.remove("d=I,i=1,p=77"); // upper case: nothing matched, so nothing is freed either
    CHECK(f.isPlacedAt(0));
    CHECK(f.isResident(1));
    f.remove("d=I,i=99,p=5"); // an image that was never transmitted
    CHECK(f.isPlacedAt(0));
    CHECK(f.isResident(1));
}

TEST_CASE("KittyGraphics.placement_id.placing_an_unknown_image_leaves_the_placement_alone", "[kitty]")
{
    auto f = PlacementFixture {};
    f.transmit(1);
    f.place("i=1,p=5", 0);

    f.mock.terminal.flushInput();
    f.place("i=42,p=5", 3);
    CHECK(f.mock.terminal.peekInput().contains("ENOENT"));
    CHECK(f.isPlacedAt(0));
    CHECK_FALSE(f.isPlacedAt(3));
}

TEST_CASE("KittyGraphics.placement_id.transmit_and_display_replacement_shows_the_new_pixels", "[kitty]")
{
    auto f = PlacementFixture {};
    f.transmit(1);
    f.place("i=1,p=5", 0);
    REQUIRE(f.pixelsAt(0, 0).front() == 0xFF);
    REQUIRE(f.pixelsAt(0, 0)[1] == 0x00);

    auto pixels = std::string {};
    for ([[maybe_unused]] auto const _: std::views::iota(0, 4))
        pixels += "\x00\xFF\x00\xFF"sv;
    f.mock.writeToScreen(
        std::format("\033[1;5H\033_Ga=T,C=1,f=32,s=2,v=2,i=1,p=5;{}\033\\", core::base64::encode(pixels)));
    CHECK_FALSE(f.isPlacedAt(0));
    auto const shown = f.pixelsAt(0, 4);
    REQUIRE_FALSE(shown.empty());
    CHECK(shown[0] == 0x00);
    CHECK(shown[1] == 0xFF);
}

TEST_CASE("KittyGraphics.laid_out_on_the_given_cell", "[kitty]")
{
    auto const pageSize = PageSize { LineCount(10), ColumnCount(20) };
    auto mock = MockTerm<vtpty::MockPty> { pageSize };
    mock.terminal.setCellPixelSize(ImageSize { Width(10), Height(20) });

    auto const pixels = std::string(std::size_t { 20 } * 40 * 4, '\xFF');
    mock.writeToScreen(std::format("\033_Ga=T,f=32,s=20,v=40,i=1;{}\033\\", core::base64::encode(pixels)));

    for (auto const line: std::views::iota(0, unbox<int>(pageSize.lines)))
        for (auto const column: std::views::iota(0, unbox<int>(pageSize.columns)))
        {
            auto const& cell = mock.terminal.primaryScreen().at(LineOffset(line), ColumnOffset(column));
            CHECK((cell.imageFragment() != nullptr) == (line <= 1 && column <= 1));
        }
}

TEST_CASE("KittyGraphics.unknown_cell_size_is_dropped_unless_c_and_r_are_given", "[kitty]")
{
    auto const pageSize = PageSize { LineCount(10), ColumnCount(20) };
    auto const pixels = core::base64::encode(std::string(std::size_t { 20 } * 40 * 4, '\xFF'));
    auto const countFragments = [&](auto& mock) {
        auto count = 0;
        for (auto const line: std::views::iota(0, unbox<int>(pageSize.lines)))
            for (auto const column: std::views::iota(0, unbox<int>(pageSize.columns)))
                if (mock.terminal.primaryScreen().at(LineOffset(line), ColumnOffset(column)).imageFragment())
                    ++count;
        return count;
    };

    SECTION("without c= and r=")
    {
        auto mock = MockTerm<vtpty::MockPty> { pageSize };
        mock.writeToScreen(std::format("\033_Ga=T,f=32,s=20,v=40,i=1;{}\033\\", pixels));
        CHECK(countFragments(mock) == 0);
    }

    SECTION("with c= and r=")
    {
        auto mock = MockTerm<vtpty::MockPty> { pageSize };
        mock.writeToScreen(std::format("\033_Ga=T,f=32,s=20,v=40,i=1,c=2,r=2;{}\033\\", pixels));
        CHECK(countFragments(mock) == 4);
    }
}

namespace
{
/// A 2x2 RGB image (`f=24,s=2,v=2`), base64-encoded.
[[nodiscard]] std::string rgbPixels2x2()
{
    return core::base64::encode(std::string(12, '\x7F'));
}

/// @return How many cells of @p screen's page carry an image fragment.
[[nodiscard]] int countImageCells(Screen const& screen)
{
    auto count = 0;
    for (auto const line: std::views::iota(0, *screen.pageSize().lines))
        for (auto const column: std::views::iota(0, *screen.pageSize().columns))
            if (screen.at(LineOffset(line), ColumnOffset(column)).imageFragment())
                ++count;
    return count;
}
} // namespace

TEST_CASE("KittyGraphics.virtual_placement_writes_no_cells", "[kitty][placeholder]")
{
    auto mock = KittyTerm { PageSize { LineCount(10), ColumnCount(20) } };
    mock.writeToScreen("\033[3;5H"sv);
    auto const cursorBefore = mock.terminal.primaryScreen().cursor().position;

    mock.writeToScreen(std::format("\033_Ga=T,U=1,i=7,c=4,r=2,f=24,s=2,v=2;{}\033\\", rgbPixels2x2()));

    CHECK(mock.terminal.peekInput() == "\033_Gi=7;OK\033\\");
    CHECK(mock.terminal.primaryScreen().cursor().position == cursorBefore);
    CHECK(countImageCells(mock.terminal.primaryScreen()) == 0);

    auto const* const placement =
        mock.terminal.primaryScreen().findKittyVirtualPlacement(7, KittyPlacementId {});
    REQUIRE(placement != nullptr);
    CHECK(placement->raster->origin() == ImageOrigin::Placeholder);
    CHECK(placement->raster->cellSpan().lines == LineCount(2));
    CHECK(placement->raster->cellSpan().columns == ColumnCount(4));
    CHECK(placement->raster->resizePolicy() == ImageResize::ResizeToFit);
    CHECK(placement->raster->alignmentPolicy() == ImageAlignment::MiddleCenter);
}

TEST_CASE("KittyGraphics.virtual_placement_by_put", "[kitty][placeholder]")
{
    auto mock = KittyTerm { PageSize { LineCount(10), ColumnCount(20) } };
    auto const& screen = mock.terminal.primaryScreen();
    mock.writeToScreen(std::format("\033_Ga=t,i=7,f=24,s=2,v=2;{}\033\\", rgbPixels2x2()));

    SECTION("a=p,U=1 creates one, without cells")
    {
        mock.writeToScreen("\033_Ga=p,U=1,i=7,p=3,c=6,r=3\033\\"sv);
        auto const* const placement = screen.findKittyVirtualPlacement(7, KittyPlacementId { 3 });
        REQUIRE(placement != nullptr);
        CHECK(placement->raster->cellSpan().lines == LineCount(3));
        CHECK(placement->raster->cellSpan().columns == ColumnCount(6));
        CHECK(countImageCells(screen) == 0);
        CHECK(screen.cursor().position == CellLocation {});
    }

    SECTION("placement id 0 finds the first one")
    {
        mock.writeToScreen("\033_Ga=p,U=1,i=7,p=3,c=6,r=3\033\\"sv);
        mock.writeToScreen("\033_Ga=p,U=1,i=7,p=4,c=2,r=1\033\\"sv);
        auto const* const first = screen.findKittyVirtualPlacement(7, KittyPlacementId {});
        REQUIRE(first != nullptr);
        CHECK(first->placementId == KittyPlacementId { 3 });
    }

    SECTION("the same (i, p) replaces")
    {
        mock.writeToScreen("\033_Ga=p,U=1,i=7,p=3,c=6,r=3\033\\"sv);
        mock.writeToScreen("\033_Ga=p,U=1,i=7,p=3,c=2,r=1\033\\"sv);
        auto const* const placement = screen.findKittyVirtualPlacement(7, KittyPlacementId { 3 });
        REQUIRE(placement != nullptr);
        CHECK(placement->raster->cellSpan().lines == LineCount(1));
        CHECK(placement->raster->cellSpan().columns == ColumnCount(2));
    }

    SECTION("the span follows the pixel size without c= and r=")
    {
        mock.writeToScreen("\033_Ga=p,U=1,i=7\033\\"sv);
        auto const* const placement = screen.findKittyVirtualPlacement(7, KittyPlacementId {});
        REQUIRE(placement != nullptr);
        CHECK(placement->raster->cellSpan().lines == LineCount(2));
        CHECK(placement->raster->cellSpan().columns == ColumnCount(2));
    }

    SECTION("re-transmission drops the image's virtual placements")
    {
        mock.writeToScreen("\033_Ga=p,U=1,i=7,c=6,r=3\033\\"sv);
        mock.writeToScreen(std::format("\033_Ga=t,i=7,f=24,s=2,v=2;{}\033\\", rgbPixels2x2()));
        CHECK(screen.findKittyVirtualPlacement(7, KittyPlacementId {}) == nullptr);
    }

    SECTION("RIS drops them")
    {
        mock.writeToScreen("\033_Ga=p,U=1,i=7,c=6,r=3\033\\"sv);
        mock.writeToScreen("\033c"sv);
        CHECK(mock.terminal.primaryScreen().findKittyVirtualPlacement(7, KittyPlacementId {}) == nullptr);
    }

    SECTION("one with a parent is refused")
    {
        // A virtual placement can be neither the parent nor the child of a relative placement.
        mock.terminal.flushInput();
        mock.writeToScreen("\033_Ga=p,U=1,i=7,P=3,c=2,r=1\033\\"sv);
        CHECK(mock.terminal.peekInput().starts_with("\033_Gi=7;EINVAL"));
        CHECK(screen.findKittyVirtualPlacement(7, KittyPlacementId {}) == nullptr);
    }

    SECTION("a refused one leaves the placement of its (i, p) alone")
    {
        // Validated before anything changes: the placement at the cursor the pair names is still shown.
        mock.writeToScreen("\033_Ga=p,i=7,p=3,q=2\033\\"sv);
        REQUIRE(countImageCells(screen) != 0);
        mock.terminal.flushInput();

        mock.writeToScreen("\033_Ga=p,U=1,i=7,p=3,P=5\033\\"sv);
        CHECK(mock.terminal.peekInput().starts_with("\033_Gi=7;EINVAL"));
        CHECK(countImageCells(screen) != 0);

        mock.terminal.flushInput();
        mock.writeToScreen(std::format("\033_Ga=T,U=1,i=7,p=3,P=5,f=24,s=2,v=2;{}\033\\", rgbPixels2x2()));
        CHECK(mock.terminal.peekInput().starts_with("\033_Gi=7"));
        CHECK(mock.terminal.peekInput().contains("EINVAL"));
        CHECK(countImageCells(screen) != 0);
    }

    SECTION("one of an anonymous image is refused without an answer")
    {
        mock.terminal.flushInput();
        mock.writeToScreen(std::format("\033_Ga=T,U=1,f=24,s=2,v=2;{}\033\\", rgbPixels2x2()));
        CHECK(mock.terminal.peekInput().empty());
    }
}

TEST_CASE("KittyGraphics.virtual_placements_are_per_screen", "[kitty][placeholder]")
{
    auto mock = KittyTerm { PageSize { LineCount(10), ColumnCount(20) } };
    mock.writeToScreen("\033[?1049h"sv);
    mock.writeToScreen(std::format("\033_Ga=T,U=1,i=7,c=4,r=2,f=24,s=2,v=2;{}\033\\", rgbPixels2x2()));
    CHECK(mock.terminal.alternateScreen().findKittyVirtualPlacement(7, KittyPlacementId {}) != nullptr);
    mock.writeToScreen("\033[?1049l"sv);
    CHECK(mock.terminal.primaryScreen().findKittyVirtualPlacement(7, KittyPlacementId {}) == nullptr);
}

TEST_CASE("KittyGraphics.feature_query", "[kitty][placeholder]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };

    SECTION("Unicode placeholders, as kitty documents the probe")
    {
        mock.writeToScreen("\033_Ga=q,i=31,e=T,U=1\033\\"sv);
        CHECK(mock.terminal.peekInput() == "\033_Gi=31,e=T,U=1;OK\033\\");
    }

    SECTION("several supported keys")
    {
        mock.writeToScreen("\033_Ga=q,i=31,e=T,U=1,C=1\033\\"sv);
        CHECK(mock.terminal.peekInput() == "\033_Gi=31,e=T,C=1,U=1;OK\033\\");
    }

    SECTION("an unsupported key is left out")
    {
        mock.writeToScreen("\033_Ga=q,i=31,e=T,U=1,P=4\033\\"sv);
        CHECK(mock.terminal.peekInput() == "\033_Gi=31,e=T,U=1;OK\033\\");
    }

    SECTION("an unknown action is not echoed")
    {
        mock.writeToScreen("\033_Ga=q,i=31,e=Z\033\\"sv);
        CHECK(mock.terminal.peekInput() == "\033_Gi=31;OK\033\\");
    }

    SECTION("no reply without an id")
    {
        mock.writeToScreen("\033_Ga=q,e=T,U=1\033\\"sv);
        CHECK(mock.terminal.peekInput().empty());
    }

    SECTION("it leaves a chunked transmission alone")
    {
        mock.writeToScreen("\033_Ga=t,i=9,f=24,s=2,v=2,m=1;AAAA\033\\"sv);
        mock.writeToScreen("\033_Ga=q,i=31,e=T,U=1\033\\"sv);
        CHECK(mock.terminal.peekInput() == "\033_Gi=31,e=T,U=1;OK\033\\");
        mock.terminal.flushInput();
        mock.writeToScreen("\033_Gm=0;AAAAAAAAAAAA\033\\"sv);
        CHECK(mock.terminal.peekInput() == "\033_Gi=9;OK\033\\");
    }
}

TEST_CASE("KittyGraphics.image_number", "[kitty][placeholder]")
{
    auto mock = KittyTerm { PageSize { LineCount(4), ColumnCount(8) } };

    SECTION("a transmission by number is given the next free id")
    {
        mock.writeToScreen(std::format("\033_Ga=t,i=1,f=24,s=2,v=2,q=2;{}\033\\", rgbPixels2x2()));
        mock.writeToScreen(std::format("\033_Ga=t,I=13,f=24,s=2,v=2;{}\033\\", rgbPixels2x2()));
        CHECK(mock.terminal.peekInput() == "\033_Gi=2,I=13;OK\033\\");
        CHECK(mock.terminal.primaryScreen().kittyImage(2) != nullptr);
    }

    SECTION("a put by number places its newest image")
    {
        mock.writeToScreen(std::format("\033_Ga=t,I=13,f=24,s=2,v=2,q=2;{}\033\\", rgbPixels2x2()));
        mock.writeToScreen("\033_Ga=p,U=1,I=13,c=2,r=1\033\\"sv);
        CHECK(mock.terminal.peekInput() == "\033_Gi=1,I=13;OK\033\\");
        CHECK(mock.terminal.primaryScreen().findKittyVirtualPlacement(1, KittyPlacementId {}) != nullptr);
    }

    SECTION("an id and a number together are refused")
    {
        mock.writeToScreen(std::format("\033_Ga=t,i=4,I=13,f=24,s=2,v=2;{}\033\\", rgbPixels2x2()));
        CHECK(mock.terminal.peekInput().starts_with("\033_Gi=4,I=13;EINVAL"));
        CHECK(mock.terminal.primaryScreen().kittyImage(4) == nullptr);
    }

    SECTION("the feature query echoes an explicit d=a")
    {
        mock.writeToScreen("\033_Ga=q,i=31,e=d,d=a\033\\"sv);
        CHECK(mock.terminal.peekInput() == "\033_Gi=31,e=d,d=a;OK\033\\");
    }

    SECTION("a feature query without d= echoes no d= key")
    {
        mock.writeToScreen("\033_Ga=q,i=31,e=d\033\\"sv);
        CHECK(mock.terminal.peekInput() == "\033_Gi=31,e=d;OK\033\\");
    }

    SECTION("a feature query naming an id and a number is refused, as kitty checks that first")
    {
        mock.writeToScreen("\033_Ga=q,i=31,I=3,e=T\033\\"sv);
        CHECK(mock.terminal.peekInput().starts_with("\033_Gi=31,I=3;EINVAL"));
    }

    SECTION("the feature query names the new delete targets")
    {
        mock.writeToScreen("\033_Ga=q,i=31,e=d,d=N\033\\"sv);
        CHECK(mock.terminal.peekInput() == "\033_Gi=31,e=d,d=N;OK\033\\");
    }

    SECTION("frames, playback and composition reach an image by its number")
    {
        mock.writeToScreen(std::format("\033_Ga=t,I=13,f=24,s=2,v=2,q=2;{}\033\\", rgbPixels2x2()));
        CHECK(replyTo(mock, std::format("\033_Ga=f,I=13,f=24,s=2,v=2;{}\033\\", rgbPixels2x2()))
              == "\033_Gi=1,I=13;OK\033\\");
        CHECK(replyTo(mock, "\033_Ga=a,I=13,c=2\033\\"sv) == "\033_Gi=1,I=13;OK\033\\");
        CHECK(replyTo(mock, "\033_Ga=c,I=13,r=2,c=1\033\\"sv) == "\033_Gi=1,I=13;OK\033\\");
    }

    SECTION("a re-transmission under the id a number named takes the number away")
    {
        // As in kitty, where the image under that id is replaced, its number with it.
        mock.writeToScreen(std::format("\033_Ga=t,I=13,f=24,s=2,v=2,q=2;{}\033\\", rgbPixels2x2()));
        mock.writeToScreen(std::format("\033_Ga=t,i=1,f=24,s=2,v=2,q=2;{}\033\\", rgbPixels2x2()));
        CHECK(replyTo(mock, "\033_Ga=p,I=13\033\\"sv).contains("ENOENT"));
    }
}
