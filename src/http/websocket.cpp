#include <asyncio/http/websocket.h>
#include <asyncio/net/stream.h>
#include <asyncio/net/tls.h>
#include <asyncio/binary.h>
#include <asyncio/buffer.h>
#include <asyncio/thread.h>
#include <zero/defer.h>
#include <zero/utility.h>
#include <zero/encoding/base64.h>
#include <openssl/sha.h>
#include <zlib.h>
#include <random>

#ifdef __ANDROID__
#include <endian.h>
#endif

using namespace std::chrono_literals;

constexpr auto SwitchingProtocolsStatus = 101;
constexpr auto MaskingKeyLength = 4;

constexpr auto TwoBytePayloadLength = 126;
constexpr auto EightBytePayloadLength = 127;

constexpr auto MaxSingleBytePayloadLength = 125;
constexpr auto MaxTwoBytePayloadLength = std::numeric_limits<std::uint16_t>::max();

constexpr auto OpcodeMask = std::byte{0x0f};
constexpr auto RSV1Bit = std::byte{0x40};
constexpr auto RSV2Bit = std::byte{0x20};
constexpr auto RSV3Bit = std::byte{0x10};
constexpr auto FinalBit = std::byte{0x80};
constexpr auto LengthMask = std::byte{0x7f};
constexpr auto MaskBit = std::byte{0x80};

constexpr auto WebSocketScheme = "http";
constexpr auto WebSocketSecureScheme = "https";

constexpr auto WebSocketCompressionThreshold = 128;

constexpr asyncio::net::TCPStream::KeepaliveOptions DefaultTCPKeepaliveOptions = {
    .idle = 60s,
    .interval = 10s,
    .count = 3
};

Z_DEFINE_ERROR_TRANSFORMER(ZLIBError, "zlib", zError)
Z_DECLARE_ERROR_CODE(ZLIBError)

Z_DEFINE_ERROR_CATEGORY_INSTANCE(ZLIBError)

namespace {
    constexpr auto WebSocketMagic = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

    constexpr bool isControlOpcode(const asyncio::http::ws::Opcode opcode) {
        return std::to_underlying(opcode) & 0x8;
    }

    // RFC 6455 7.4: 1004, 1005, 1006 and 1015 are reserved and must not appear on the wire.
    constexpr bool isValidCloseCode(const std::uint16_t code) {
        return (code >= 1000 && code <= 1003) || (code >= 1007 && code <= 1014) || (code >= 3000 && code <= 4999);
    }

    // Strict UTF-8 validation (RFC 3629): rejects overlong encodings, surrogates and code points above U+10FFFF.
    bool isValidUTF8(const std::span<const std::byte> data) {
        std::size_t i{0};

        while (i < data.size()) {
            const auto lead = std::to_integer<std::uint8_t>(data[i]);

            std::size_t extra;
            std::uint8_t low{0x80};
            std::uint8_t high{0xbf};

            if (lead <= 0x7f) {
                ++i;
                continue;
            }

            if (lead >= 0xc2 && lead <= 0xdf) {
                extra = 1;
            }
            else if (lead >= 0xe0 && lead <= 0xef) {
                extra = 2;

                if (lead == 0xe0)
                    low = 0xa0;
                else if (lead == 0xed)
                    high = 0x9f;
            }
            else if (lead >= 0xf0 && lead <= 0xf4) {
                extra = 3;

                if (lead == 0xf0)
                    low = 0x90;
                else if (lead == 0xf4)
                    high = 0x8f;
            }
            else {
                return false;
            }

            if (i + extra >= data.size())
                return false;

            // Only the first continuation byte has a restricted range; the rest are 0x80-0xbf.
            for (std::size_t j{1}; j <= extra; ++j) {
                if (const auto byte = std::to_integer<std::uint8_t>(data[i + j]); byte < low || byte > high)
                    return false;

                low = 0x80;
                high = 0xbf;
            }

            i += extra + 1;
        }

        return true;
    }

    std::expected<void, std::error_code>
    validateWebSocketAccept(const std::map<std::string, std::string> &headers, const std::string &key) {
        const auto it = headers.find("sec-websocket-accept");

        if (it == headers.end())
            return std::unexpected{asyncio::http::ws::WebSocket::Error::NoAcceptHeader};

        std::array<std::byte, SHA_DIGEST_LENGTH> digest{};
        const auto data = key + WebSocketMagic;

        SHA1(
            reinterpret_cast<const unsigned char *>(data.data()),
            data.size(),
            reinterpret_cast<unsigned char *>(digest.data())
        );

        if (it->second != zero::encoding::base64::encode(digest))
            return std::unexpected{asyncio::http::ws::WebSocket::Error::HashMismatch};

        return {};
    }

    std::expected<std::optional<asyncio::http::ws::DeflateConfig>, std::error_code>
    parseExtensionConfig(const std::map<std::string, std::string> &headers) {
        const auto it = headers.find("sec-websocket-extensions");

        if (it == headers.end())
            return std::nullopt;

        const auto items = zero::strings::split(it->second, ";")
            | std::views::transform(zero::strings::trim)
            | std::ranges::to<std::vector>();

        if (std::ranges::find(items, "permessage-deflate") == items.end())
            return std::nullopt;

        asyncio::http::ws::DeflateConfig config;

        for (const auto &item: items) {
            if (item == "server_no_context_takeover") {
                config.serverNoContextTakeover = true;
            }
            else if (item == "client_no_context_takeover") {
                config.clientNoContextTakeover = true;
            }
            else if (item.starts_with("server_max_window_bits=")) {
                const auto windowBits = zero::strings::toNumber<int>(item.substr(23));
                Z_EXPECT(windowBits);

                const auto bits = *windowBits;

                // RFC 7692 7.1.2: the window bits are between 8 and 15. A value outside that range fails the
                // connection; it would otherwise reach zlib, and negating INT_MIN there is undefined.
                if (bits < 8 || bits > 15)
                    return std::unexpected{asyncio::http::ws::WebSocket::Error::InvalidExtension};

                config.serverMaxWindowBits = bits;
            }
            else if (item.starts_with("client_max_window_bits=")) {
                const auto windowBits = zero::strings::toNumber<int>(item.substr(23));
                Z_EXPECT(windowBits);

                const auto bits = *windowBits;

                if (bits < 8 || bits > 15)
                    return std::unexpected{asyncio::http::ws::WebSocket::Error::InvalidExtension};

                config.clientMaxWindowBits = bits;
            }
        }

        return config;
    }
}

asyncio::http::ws::Opcode asyncio::http::ws::Header::opcode() const {
    return static_cast<Opcode>(mBytes[0] & OpcodeMask);
}

bool asyncio::http::ws::Header::rsv1() const {
    return std::to_integer<int>(mBytes[0] & RSV1Bit);
}

bool asyncio::http::ws::Header::rsv2() const {
    return std::to_integer<int>(mBytes[0] & RSV2Bit);
}

bool asyncio::http::ws::Header::rsv3() const {
    return std::to_integer<int>(mBytes[0] & RSV3Bit);
}

bool asyncio::http::ws::Header::final() const {
    return std::to_integer<int>(mBytes[0] & FinalBit);
}

std::size_t asyncio::http::ws::Header::length() const {
    return std::to_integer<int>(mBytes[1] & LengthMask);
}

bool asyncio::http::ws::Header::mask() const {
    return std::to_integer<int>(mBytes[1] & MaskBit);
}

void asyncio::http::ws::Header::opcode(const Opcode opcode) {
    mBytes[0] &= ~OpcodeMask;
    mBytes[0] |= static_cast<std::byte>(opcode) & OpcodeMask;
}

void asyncio::http::ws::Header::rsv1(const bool rsv1) {
    if (!rsv1) {
        mBytes[0] &= ~RSV1Bit;
        return;
    }

    mBytes[0] |= RSV1Bit;
}

void asyncio::http::ws::Header::final(const bool final) {
    if (!final) {
        mBytes[0] &= ~FinalBit;
        return;
    }

    mBytes[0] |= FinalBit;
}

void asyncio::http::ws::Header::length(const std::size_t length) {
    mBytes[1] &= ~LengthMask;
    mBytes[1] |= static_cast<std::byte>(length) & LengthMask;
}

void asyncio::http::ws::Header::mask(const bool mask) {
    if (!mask) {
        mBytes[1] &= ~MaskBit;
        return;
    }

    mBytes[1] |= MaskBit;
}

struct asyncio::http::ws::Compressor::Core {
    std::unique_ptr<z_stream, void (*)(z_stream *)> stream;
};

asyncio::http::ws::Compressor::Compressor(std::unique_ptr<Core> core) : mCore{std::move(core)} {
}

asyncio::http::ws::Compressor::Compressor(Compressor &&) noexcept = default;
asyncio::http::ws::Compressor &asyncio::http::ws::Compressor::operator=(Compressor &&) noexcept = default;
asyncio::http::ws::Compressor::~Compressor() = default;

std::expected<asyncio::http::ws::Compressor, std::error_code>
asyncio::http::ws::Compressor::make(const int windowBits) {
    auto stream = std::make_unique<z_stream>();

    // Raw deflate rejects a window of 8 bits, which RFC 7692 lets the server ask for. zlib never emits a distance
    // beyond the window minus 262 bytes, so a 9-bit window stays within 250 bytes and a peer inflating with 8 bits can
    // still decompress it, as Chromium and Boost.Beast do.
    if (const auto result = deflateInit2(
        stream.get(),
        Z_DEFAULT_COMPRESSION,
        Z_DEFLATED,
        -std::max(windowBits, 9),
        8,
        Z_DEFAULT_STRATEGY
    ); result != Z_OK)
        return std::unexpected{static_cast<ZLIBError>(result)};

    return Compressor{
        std::make_unique<Core>(
            std::unique_ptr<z_stream, void (*)(z_stream *)>{
                stream.release(),
                [](auto *s) {
                    deflateEnd(s);
                    delete s;
                }
            }
        )
    };
}

// ReSharper disable once CppMemberFunctionMayBeConst
asyncio::task::Task<std::vector<std::byte>, std::error_code>
asyncio::http::ws::Compressor::compress(const std::span<const std::byte> data) {
    co_return co_await toThreadPool([&] {
        std::vector<std::byte> output;

        mCore->stream->avail_in = data.size();
        mCore->stream->next_in = reinterpret_cast<Bytef *>(const_cast<std::byte *>(data.data()));

        do {
            std::array<std::byte, 16384> buffer; // NOLINT(*-pro-type-member-init)

            mCore->stream->avail_out = buffer.size();
            mCore->stream->next_out = reinterpret_cast<Bytef *>(buffer.data());

            if (const auto result = deflate(mCore->stream.get(), Z_SYNC_FLUSH); result != Z_OK && result != Z_BUF_ERROR)
                throw zero::error::StacktraceError<std::system_error>{static_cast<ZLIBError>(result)};

            output.append_range(std::span{buffer.data(), buffer.size() - mCore->stream->avail_out});
        }
        while (mCore->stream->avail_out == 0);
        assert(mCore->stream->avail_in == 0);

        return output;
    });
}

// ReSharper disable once CppMemberFunctionMayBeConst
void asyncio::http::ws::Compressor::reset() {
    if (const auto result = deflateReset(mCore->stream.get()); result != Z_OK)
        throw zero::error::StacktraceError<std::system_error>{static_cast<ZLIBError>(result)};
}

struct asyncio::http::ws::Decompressor::Core {
    std::unique_ptr<z_stream, void (*)(z_stream *)> stream;
};

asyncio::http::ws::Decompressor::Decompressor(std::unique_ptr<Core> core) : mCore{std::move(core)} {
}

asyncio::http::ws::Decompressor::Decompressor(Decompressor &&) noexcept = default;
asyncio::http::ws::Decompressor &asyncio::http::ws::Decompressor::operator=(Decompressor &&) noexcept = default;
asyncio::http::ws::Decompressor::~Decompressor() = default;

std::expected<asyncio::http::ws::Decompressor, std::error_code>
asyncio::http::ws::Decompressor::make(const int windowBits) {
    auto stream = std::make_unique<z_stream>();

    if (const auto result = inflateInit2(stream.get(), -windowBits); result != Z_OK)
        return std::unexpected{static_cast<ZLIBError>(result)};

    return Decompressor{
        std::make_unique<Core>(
            std::unique_ptr<z_stream, void (*)(z_stream *)>{
                stream.release(),
                [](auto *s) {
                    inflateEnd(s);
                    delete s;
                }
            }
        )
    };
}

// ReSharper disable once CppMemberFunctionMayBeConst
asyncio::task::Task<std::vector<std::byte>, std::error_code>
asyncio::http::ws::Decompressor::decompress(const std::span<const std::byte> data, const std::size_t maxSize) {
    co_return zero::flattenWith<std::error_code>(
        co_await toThreadPool([&]() -> std::expected<std::vector<std::byte>, std::error_code> {
            std::vector<std::byte> output;
            output.reserve(std::min(data.size() * 2, maxSize));

            mCore->stream->avail_in = data.size();
            mCore->stream->next_in = reinterpret_cast<Bytef *>(const_cast<std::byte *>(data.data()));

            do {
                std::array<std::byte, 16384> buffer; // NOLINT(*-pro-type-member-init)

                mCore->stream->avail_out = buffer.size();
                mCore->stream->next_out = reinterpret_cast<Bytef *>(buffer.data());

                const auto result = inflate(mCore->stream.get(), Z_SYNC_FLUSH);

                // A BFINAL block ends the DEFLATE stream, after which inflate consumes no more input and every later
                // message would decompress to nothing. RFC 7692 7.2.1 allows it, but no mainstream peer sends one, so
                // reject it instead of supporting it.
                if (result == Z_STREAM_END)
                    return std::unexpected{Error::UnsupportedFinalBlock};

                if (result != Z_OK && result != Z_BUF_ERROR)
                    return std::unexpected{static_cast<ZLIBError>(result)};

                const auto produced = buffer.size() - mCore->stream->avail_out;

                if (produced > maxSize - output.size())
                    return std::unexpected{Error::OutputTooLarge};

                output.append_range(std::span{buffer.data(), produced});
            }
            while (mCore->stream->avail_out == 0);

            return output;
        })
    );
}

// ReSharper disable once CppMemberFunctionMayBeConst
void asyncio::http::ws::Decompressor::reset() {
    if (const auto result = inflateReset(mCore->stream.get()); result != Z_OK)
        throw zero::error::StacktraceError<std::system_error>{static_cast<ZLIBError>(result)};
}

asyncio::http::ws::WebSocket::WebSocket(
    std::shared_ptr<IReader> reader,
    std::shared_ptr<IWriter> writer,
    std::shared_ptr<ICloseable> closeable,
    std::optional<DeflateExtension> deflateExtension,
    const std::size_t maxMessageSize
) : mState{State::Connected}, mReader{std::move(reader)}, mWriter{std::move(writer)}, mCloseable{std::move(closeable)},
    mDeflateExtension{std::move(deflateExtension)}, mMaxMessageSize{maxMessageSize} {
}

asyncio::task::Task<asyncio::http::ws::WebSocket, std::error_code>
asyncio::http::ws::WebSocket::connect(
    const URL url,
    std::optional<net::tls::Context> context,
    const std::size_t maxMessageSize
) {
    const auto scheme = url.scheme();
    const auto host = url.host();
    const auto port = url.port();

    if (!host || !port)
        co_return std::unexpected{Error::InvalidURL};

    // `host` is in URI syntax, so an IPv6 literal keeps its brackets. That is what the `Host` and `Origin` headers
    // need, but connecting and verifying the certificate need the bare address.
    std::string address;

    if (host->size() > 2 && host->front() == '[' && host->back() == ']')
        address = host->substr(1, host->size() - 2);
    else
        address = *host;

    std::shared_ptr<IReader> reader;
    std::shared_ptr<IWriter> writer;
    std::shared_ptr<ICloseable> closeable;

    if (scheme == WebSocketScheme) {
        auto stream = co_await net::TCPStream::connect(address, *port)
            .transform([](net::TCPStream &&value) {
                return std::make_shared<net::TCPStream>(std::move(value));
            });
        Z_CO_EXPECT(stream);
        Z_CO_EXPECT(stream.value()->keepaliveEx(DefaultTCPKeepaliveOptions));
        reader = *stream;
        writer = *stream;
        closeable = *std::move(stream);
    }
    else if (scheme == WebSocketSecureScheme) {
        auto stream = co_await net::TCPStream::connect(address, *port);
        Z_CO_EXPECT(stream);
        Z_CO_EXPECT(stream->keepaliveEx(DefaultTCPKeepaliveOptions));

        if (!context) {
            auto ctx = net::tls::ClientConfig{}.build();
            Z_CO_EXPECT(ctx);
            context = *std::move(ctx);
        }

        auto tls = co_await net::tls::connect(*std::move(stream), *std::move(context), address)
            .transform([](net::tls::TLS<net::TCPStream> &&value) {
                return std::make_shared<net::tls::TLS<net::TCPStream>>(std::move(value));
            });
        Z_CO_EXPECT(tls);
        reader = *tls;
        writer = *tls;
        closeable = *std::move(tls);
    }
    else {
        co_return std::unexpected{Error::UnsupportedScheme};
    }

    BufReader bufReader{reader};

    std::random_device rd;
    std::mt19937 gen{rd()};
    std::uniform_int_distribution dist{0, 255};

    std::array<std::byte, 16> secret{};
    std::ranges::generate(secret, [&] { return static_cast<std::byte>(dist(gen)); });

    const auto key = zero::encoding::base64::encode(secret);
    const auto path = url.rawPath();
    const auto query = url.rawQuery();

    const auto header = fmt::format(
        "GET {} HTTP/1.1\r\n"
        "Host: {}:{}\r\n"
        "Upgrade: websocket\r\n"
        "Connection: upgrade\r\n"
        "Sec-WebSocket-Key: {}\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "Sec-WebSocket-Extensions: permessage-deflate; client_max_window_bits\r\n"
        "Origin: {}://{}:{}\r\n\r\n",
        !query ? path : path + "?" + *query,
        *host, *port,
        key,
        scheme, *host, *port
    );

    Z_CO_EXPECT(co_await writer->writeAll(std::as_bytes(std::span{header})));

    {
        const auto line = co_await bufReader.readLine();
        Z_CO_EXPECT(line);

        const auto tokens = zero::strings::split(*line);

        if (tokens.size() < 2)
            co_return std::unexpected{Error::InvalidResponse};

        const auto code = zero::strings::toNumber<int>(tokens[1]);
        Z_CO_EXPECT(code);

        if (code != SwitchingProtocolsStatus)
            co_return std::unexpected{Error::UnexpectedStatusCode};
    }

    std::map<std::string, std::string> headers;

    while (true) {
        const auto line = co_await bufReader.readLine();
        Z_CO_EXPECT(line);

        if (line->empty())
            break;

        const auto tokens = zero::strings::split(*line, ":", 1);

        if (tokens.size() != 2)
            co_return std::unexpected{Error::InvalidHTTPHeader};

        headers[zero::strings::tolower(tokens[0])] = zero::strings::trim(tokens[1]);
    }

    Z_CO_EXPECT(validateWebSocketAccept(headers, key));

    const auto config = parseExtensionConfig(headers);
    Z_CO_EXPECT(config);

    std::optional<DeflateExtension> deflateExtension;

    if (const auto &deflateConfig = *config) {
        auto compressor = Compressor::make(deflateConfig->clientMaxWindowBits);
        Z_CO_EXPECT(compressor);

        auto decompressor = Decompressor::make(deflateConfig->serverMaxWindowBits);
        Z_CO_EXPECT(decompressor);

        deflateExtension.emplace(*deflateConfig, *std::move(compressor), *std::move(decompressor));
    }

    co_return WebSocket{
        std::make_shared<BufReader<std::shared_ptr<IReader>>>(std::move(bufReader)),
        std::move(writer),
        std::move(closeable),
        std::move(deflateExtension),
        maxMessageSize
    };
}

asyncio::task::Task<asyncio::http::ws::Frame, std::error_code>
asyncio::http::ws::WebSocket::readFrame(const std::size_t limit) {
    Header header;

    Z_CO_EXPECT(co_await mReader->readExactly({reinterpret_cast<std::byte *>(&header), sizeof(Header)}));

    if (header.mask())
        co_return std::unexpected{Error::UnsupportedMaskedFrame};

    // RFC 6455 5.2: RSV2 and RSV3 must be 0 because no extension defining their meaning is ever negotiated.
    if (header.rsv2() || header.rsv3())
        co_return std::unexpected{Error::InvalidFrame};

    // RFC 6455 5.5: control frames must not be fragmented, must not be compressed and carry at most 125 bytes.
    const auto control = isControlOpcode(header.opcode());

    if (control && (!header.final() || header.rsv1() || header.length() > MaxSingleBytePayloadLength))
        co_return std::unexpected{Error::InvalidFrame};

    std::uint64_t size{};

    if (const auto length = header.length(); length == EightBytePayloadLength) {
        const auto n = co_await binary::readBE<std::uint64_t>(mReader);
        Z_CO_EXPECT(n);
        size = *n;
    }
    else if (length == TwoBytePayloadLength) {
        const auto n = co_await binary::readBE<std::uint16_t>(mReader);
        Z_CO_EXPECT(n);
        size = *n;
    }
    else {
        size = length;
    }

    if (!control && size > limit)
        co_return std::unexpected{Error::MessageTooBig};

    std::vector<std::byte> data(size);

    Z_CO_EXPECT(co_await mReader->readExactly(data));
    co_return Frame{.header = header, .data = std::move(data)};
}

asyncio::task::Task<asyncio::http::ws::InternalMessage, std::error_code>
asyncio::http::ws::WebSocket::readInternalMessage() {
    assert(mState != State::Closed);

    while (true) {
        auto frame = co_await readFrame(mFragment ? mMaxMessageSize - mFragment->data.size() : mMaxMessageSize);
        Z_CO_EXPECT(frame);

        const auto opcode = frame->header.opcode();

        // RFC 6455 5.4: control frames may be interleaved between the fragments of a message.
        // The fragments received so far stay in `mFragment` until the message is complete.
        if (isControlOpcode(opcode))
            co_return InternalMessage{.opcode = opcode, .data = std::move(frame->data)};

        const auto final = frame->header.final();

        if (!mFragment) {
            if (opcode == Opcode::Continuation)
                co_return std::unexpected{Error::InvalidFrame};

            mFragment = *std::move(frame);
        }
        else {
            if (opcode != Opcode::Continuation || frame->header.rsv1())
                co_return std::unexpected{Error::InvalidFrame};

            mFragment->data.append_range(frame->data);
        }

        if (final)
            break;
    }

    auto [header, data] = *std::exchange(mFragment, std::nullopt);

    if (header.rsv1()) {
        if (!mDeflateExtension)
            co_return std::unexpected{Error::UnexpectedCompressedMessage};

        data.append_range(std::array{std::byte{0x00}, std::byte{0x00}, std::byte{0xff}, std::byte{0xff}});

        auto &[config, compressor, decompressor] = *mDeflateExtension;
        auto decompressed = co_await decompressor.decompress(data, mMaxMessageSize);
        Z_CO_EXPECT(decompressed);

        data = *std::move(decompressed);

        if (config.serverNoContextTakeover)
            decompressor.reset();
    }

    co_return InternalMessage{.opcode = header.opcode(), .data = std::move(data)};
}

asyncio::task::Task<void, std::error_code> asyncio::http::ws::WebSocket::writeFrame(InternalMessage message) {
    assert(mMutex.locked());

    Header header;

    header.opcode(message.opcode);
    header.final(true);
    header.mask(true);

    if (mDeflateExtension && (message.opcode == Opcode::Text || message.opcode == Opcode::Binary)
        && message.data.size() >= WebSocketCompressionThreshold) {
        auto &[config, compressor, decompressor] = *mDeflateExtension;
        auto compressed = co_await compressor.compress(message.data);
        Z_CO_EXPECT(compressed);

        assert(compressed->size() > 4);
        compressed->resize(compressed->size() - 4);

        message.data = *std::move(compressed);
        header.rsv1(true);

        if (config.clientNoContextTakeover)
            compressor.reset();
    }

    std::size_t extendedBytes{};
    const auto length = message.data.size();

    if (length > MaxTwoBytePayloadLength) {
        extendedBytes = 8;
        header.length(EightBytePayloadLength);
    }
    else if (length > MaxSingleBytePayloadLength) {
        extendedBytes = 2;
        header.length(TwoBytePayloadLength);
    }
    else {
        header.length(length);
    }

    Z_CO_EXPECT(co_await mWriter->writeAll({reinterpret_cast<const std::byte *>(&header), sizeof(Header)}));

    if (extendedBytes == 2) {
        Z_CO_EXPECT(co_await binary::writeBE(mWriter, static_cast<std::uint16_t>(length)));
    }
    else if (extendedBytes == 8) {
        Z_CO_EXPECT(co_await binary::writeBE<std::uint64_t>(mWriter, length));
    }

    std::random_device rd;
    std::mt19937 gen{rd()};
    std::uniform_int_distribution dist{0, 255};

    std::array<std::byte, MaskingKeyLength> key{};
    std::ranges::generate(key, [&] { return static_cast<std::byte>(dist(gen)); });

    Z_CO_EXPECT(co_await mWriter->writeAll(key));

    for (std::size_t i{0}; i < length; ++i)
        message.data[i] ^= key[i % 4];

    co_return co_await mWriter->writeAll(message.data);
}

// Sends the Pong left by `writePong`. The caller must hold `mMutex`. A Ping can arrive while the Pong is being
// written, so loop until none is left.
asyncio::task::Task<void, std::error_code> asyncio::http::ws::WebSocket::flushPendingPong() {
    assert(mMutex.locked());

    while (auto data = std::exchange(mPendingPong, std::nullopt)) {
        Z_CO_EXPECT(co_await writeFrame({.opcode = Opcode::Pong, .data = *std::move(data)}));
    }

    co_return {};
}

asyncio::task::Task<void, std::error_code>
asyncio::http::ws::WebSocket::writeInternalMessage(InternalMessage message) {
    Z_CO_EXPECT(co_await mMutex.lock());
    Z_DEFER(mMutex.unlock());

    if (mState == State::Closing && message.opcode != Opcode::Close && message.opcode != Opcode::Pong)
        co_return std::unexpected{Error::ConnectionClosed};

    if (mState == State::Closed && message.opcode != Opcode::Close)
        co_return std::unexpected{Error::ConnectionClosed};

    Z_CO_EXPECT(co_await writeFrame(std::move(message)));
    co_return co_await flushPendingPong();
}

// Do not wait for a concurrent write: it may be blocked until the peer reads, while the peer waits for us to read.
// The writer sends the Pong before it unlocks. RFC 6455 5.5.3 allows answering only the most recent Ping, so a newer
// Pong replaces one still pending.
asyncio::task::Task<void, std::error_code> asyncio::http::ws::WebSocket::writePong(std::vector<std::byte> data) {
    mPendingPong = std::move(data);

    if (!mMutex.tryLock())
        co_return {};

    Z_DEFER(mMutex.unlock());
    co_return co_await flushPendingPong();
}

asyncio::task::Task<std::expected<asyncio::http::ws::Message, asyncio::http::ws::CloseCode>, std::error_code>
asyncio::http::ws::WebSocket::readMessage() {
    assert(mState == State::Connected || mState == State::Closing);

    while (true) {
        auto message = co_await readInternalMessage();
        Z_CO_EXPECT(message);

        if (const auto opcode = message->opcode; opcode == Opcode::Text) {
            if (!isValidUTF8(message->data))
                co_return std::unexpected{Error::InvalidUTF8};

            co_return Message{
                .opcode = message->opcode,
                .data = std::string{reinterpret_cast<const char *>(message->data.data()), message->data.size()}
            };
        }
        else if (opcode == Opcode::Binary) {
            co_return Message{.opcode = message->opcode, .data = std::move(message->data)};
        }
        else if (opcode == Opcode::Ping) {
            Z_CO_EXPECT(co_await writePong(std::move(message->data)));
        }
        else if (opcode == Opcode::Close) {
            // Validate before touching `mState`, so the caller can still answer the rejected frame with `shutdown`.
            auto code{CloseCode::NormalClosure};

            if (message->data.size() == 1)
                co_return std::unexpected{Error::InvalidFrame};

            if (message->data.size() >= 2) {
                const auto value = ntohs(*reinterpret_cast<const std::uint16_t *>(message->data.data()));

                if (!isValidCloseCode(value))
                    co_return std::unexpected{Error::InvalidFrame};

                if (!isValidUTF8(std::span{message->data}.subspan(2)))
                    co_return std::unexpected{Error::InvalidUTF8};

                code = static_cast<CloseCode>(value);
            }

            if (mState == State::Connected)
                mState = State::PeerClosing;
            else if (mState == State::Closing)
                mState = State::Closed;
            else
                throw co_await error::StacktraceError<std::runtime_error>::make(
                    fmt::format("Unexpected WebSocket state: {}", std::to_underlying(mState))
                );

            co_return std::expected<Message, CloseCode>{std::unexpect, code};
        }
        // RFC 6455 5.5.3: an unsolicited Pong is not an error and must be ignored.
        else if (opcode != Opcode::Pong) {
            co_return std::unexpected{Error::UnsupportedOpcode};
        }
    }
}

asyncio::task::Task<void, std::error_code> asyncio::http::ws::WebSocket::writeMessage(Message message) {
    assert(message.opcode == Opcode::Text || message.opcode == Opcode::Binary);

    if (message.opcode == Opcode::Text) {
        const auto &text = std::get<std::string>(message.data);
        co_return co_await writeInternalMessage({
                .opcode = message.opcode,
                .data = {
                    reinterpret_cast<const std::byte *>(text.data()),
                    reinterpret_cast<const std::byte *>(text.data()) + text.size()
                }
            }
        );
    }

    co_return co_await writeInternalMessage({
        .opcode = message.opcode,
        .data = std::move(std::get<std::vector<std::byte>>(message.data))
    });
}

asyncio::task::Task<void, std::error_code> asyncio::http::ws::WebSocket::sendText(std::string text) {
    return writeMessage({.opcode = Opcode::Text, .data = std::move(text)});
}

asyncio::task::Task<void, std::error_code>
asyncio::http::ws::WebSocket::sendBinary(const std::span<const std::byte> data) {
    return writeMessage({.opcode = Opcode::Binary, .data = std::vector<std::byte>{data.begin(), data.end()}});
}

asyncio::task::Task<void, std::error_code> asyncio::http::ws::WebSocket::shutdown(const CloseCode code) {
    if (mState == State::Connected)
        mState = State::Closing;
    else if (mState == State::PeerClosing)
        mState = State::Closed;
    else
        throw co_await error::StacktraceError<std::runtime_error>::make(
            fmt::format("Unexpected WebSocket state: {}", std::to_underlying(mState))
        );

    const auto c = htons(static_cast<std::uint16_t>(code));

    co_return co_await writeInternalMessage({
        .opcode = Opcode::Close,
        .data = {reinterpret_cast<const std::byte *>(&c), reinterpret_cast<const std::byte *>(&c) + sizeof(c)}
    });
}

asyncio::task::Task<void, std::error_code> asyncio::http::ws::WebSocket::close(const CloseCode code) {
    Z_CO_EXPECT(co_await shutdown(code));

    if (mState == State::Closed)
        co_return {};

    assert(mState == State::Closing);

    while (true) {
        const auto message = co_await readInternalMessage();
        Z_CO_EXPECT(message);

        if (message->opcode == Opcode::Ping) {
            Z_CO_EXPECT(co_await writeInternalMessage({.opcode = Opcode::Pong, .data = message->data}));
            continue;
        }

        if (message->opcode == Opcode::Close) {
            mState = State::Closed;
            break;
        }
    }

    co_return {};
}

// ReSharper disable once CppMemberFunctionMayBeConst
asyncio::task::Task<void, std::error_code> asyncio::http::ws::WebSocket::closeUnderlying() {
    co_return co_await mCloseable->close();
}

asyncio::http::ws::WebSocket::StreamAdapter::StreamAdapter(WebSocket websocket)
    : mWebSocket{std::move(websocket)}, mPendingOffset{0} {
}

void asyncio::http::ws::WebSocket::StreamAdapter::onText(TextHandler textHandler) {
    mTextHandler = std::move(textHandler);
}

asyncio::task::Task<std::size_t, std::error_code>
asyncio::http::ws::WebSocket::StreamAdapter::read(const std::span<std::byte> data) {
    if (mPendingOffset == mPending.size()) {
        while (true) {
            auto message = zero::flatten(co_await mWebSocket.readMessage());

            if (!message) {
                if (const auto &error = message.error(); error != CloseCode::NormalClosure)
                    co_return std::unexpected{error};

                co_return 0;
            }

            if (message->opcode == Opcode::Binary) {
                mPending = std::move(std::get<std::vector<std::byte>>(message->data));
                mPendingOffset = 0;
                break;
            }

            if (!mTextHandler)
                co_return std::unexpected{Error::UnexpectedTextMessage};

            Z_CO_EXPECT(co_await mTextHandler(std::move(std::get<std::string>(message->data))));
        }
    }

    const auto n = std::min(data.size(), mPending.size() - mPendingOffset);
    std::ranges::copy(std::span{mPending}.subspan(mPendingOffset, n), data.data());
    mPendingOffset += n;
    co_return n;
}

asyncio::task::Task<std::size_t, std::error_code>
asyncio::http::ws::WebSocket::StreamAdapter::write(const std::span<const std::byte> data) {
    Z_CO_EXPECT(co_await mWebSocket.sendBinary(data));
    co_return data.size();
}

asyncio::task::Task<void, std::error_code> asyncio::http::ws::WebSocket::StreamAdapter::close() {
    co_return co_await mWebSocket.close();
}

asyncio::task::Task<void, std::error_code> asyncio::http::ws::WebSocket::StreamAdapter::shutdown() {
    co_return co_await mWebSocket.shutdown();
}

Z_DEFINE_ERROR_CATEGORY_INSTANCES(
    asyncio::http::ws::Decompressor::Error,
    asyncio::http::ws::WebSocket::Error,
    asyncio::http::ws::CloseCode,
    asyncio::http::ws::WebSocket::StreamAdapter::Error
)
