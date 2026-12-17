#ifndef ASYNCIO_TLS_H
#define ASYNCIO_TLS_H

#include <filesystem>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <zero/defer.h>
#include <zero/os/net.h>
#include <asyncio/io.h>
#include <asyncio/error.h>
#include <asyncio/sync/mutex.h>

namespace asyncio::net::tls {
    Z_DEFINE_ERROR_TRANSFORMER(
        OpenSSLError,
        "asyncio::net::tls::openssl",
        ([](const int value) -> std::string {
            std::array<char, 1024> buffer{};
            ERR_error_string_n(static_cast<unsigned long>(value), buffer.data(), buffer.size());
            return buffer.data();
        })
    )

    // The result codes of `SSL_get_error` (`SSL_ERROR_*`). Unlike `OpenSSLError`, these are not error queue codes,
    // and OpenSSL has no function that describes them.
    Z_DEFINE_ERROR_TRANSFORMER(
        SSLError,
        "asyncio::net::tls::openssl::ssl",
        [](const int value) {
            switch (value) {
            case SSL_ERROR_SSL:
                return "SSL library error";

            case SSL_ERROR_WANT_READ:
                return "Operation needs more data to read";

            case SSL_ERROR_WANT_WRITE:
                return "Operation needs to write data";

            case SSL_ERROR_WANT_X509_LOOKUP:
                return "Operation needs the certificate callback to be called again";

            case SSL_ERROR_SYSCALL:
                return "System call error";

            case SSL_ERROR_ZERO_RETURN:
                return "Connection closed by peer";

            case SSL_ERROR_WANT_CONNECT:
                return "Operation needs the underlying connect to complete";

            case SSL_ERROR_WANT_ACCEPT:
                return "Operation needs the underlying accept to complete";

            case SSL_ERROR_WANT_ASYNC:
                return "Operation needs an asynchronous engine operation to complete";

            case SSL_ERROR_WANT_ASYNC_JOB:
                return "No asynchronous job is available";

            case SSL_ERROR_WANT_CLIENT_HELLO_CB:
                return "Operation needs the client hello callback to be called again";

            case SSL_ERROR_WANT_RETRY_VERIFY:
                return "Operation needs the certificate verification callback to be called again";

            default:
                return "Unknown SSL error";
            }
        }
    )

    std::error_code openSSLError();

#ifdef __linux__
    std::optional<std::filesystem::path> systemCABundle();
#endif

    template<typename F>
        requires requires(F &&f) { { std::invoke(std::forward<F>(f)) } -> std::same_as<int>; } ||
        requires(F &&f) { { std::invoke(std::forward<F>(f)) } -> std::same_as<long>; }
    std::expected<void, std::error_code> expected(F &&f) {
        const auto result = std::invoke(std::forward<F>(f));

        if (result != 1)
            return std::unexpected{openSSLError()};

        return {};
    }

    enum class Version {
        TLSVersion1 = TLS1_VERSION,
        TLSVersion1_1 = TLS1_1_VERSION,
        TLSVersion1_2 = TLS1_2_VERSION,
        TLSVersion1_3 = TLS1_3_VERSION,
        TLSVersion3 = SSL3_VERSION
    };

    struct Certificate {
        std::shared_ptr<X509> inner;

        // Loads every certificate in the PEM content, in order. Content without any certificate yields an empty list.
        static std::expected<std::list<Certificate>, std::error_code> load(std::string_view content);
        static task::Task<std::list<Certificate>, std::error_code> loadFile(std::filesystem::path path);
    };

    struct PrivateKey {
        std::shared_ptr<EVP_PKEY> inner;

        // `password` decrypts an encrypted key. Loading an encrypted key without it fails.
        static std::expected<PrivateKey, std::error_code>
        load(std::string_view content, const std::optional<std::string> &password = std::nullopt);

        static task::Task<PrivateKey, std::error_code>
        loadFile(std::filesystem::path path, std::optional<std::string> password = std::nullopt);
    };

    struct CertKeyPair {
        // The certificate first, followed by the intermediate certificates that issued it, as in a `fullchain.pem`.
        std::list<Certificate> chain;
        PrivateKey key;
    };

    using Context = std::shared_ptr<SSL_CTX>;

    class ClientConfig;
    class ServerConfig;

    class Config {
#ifdef ASYNCIO_EMBED_CA_CERT
        static std::expected<void, std::error_code> loadEmbeddedCA(X509_STORE *store);
#endif

#ifdef _WIN32
        static std::expected<void, std::error_code> loadSystemCerts(X509_STORE *store, const std::string &name);
#endif

    public:
        Z_DEFINE_ERROR_CODE_INNER_EX(
            Error,
            "asyncio::net::tls::Config",
            MissingClientCA, "Client verification requires root CAs", std::errc::invalid_argument
        )

        template<zero::meta::Mutable Self>
        Self &&minVersion(this Self &&self, const Version version) {
            self.mMinVersion = version;
            return std::forward<Self>(self);
        }

        template<zero::meta::Mutable Self>
        Self &&maxVersion(this Self &&self, const Version version) {
            self.mMaxVersion = version;
            return std::forward<Self>(self);
        }

        template<zero::meta::Mutable Self>
        Self &&rootCAs(this Self &&self, std::list<Certificate> certificates) {
            self.mRootCAs = std::move(certificates);
            return std::forward<Self>(self);
        }

        template<zero::meta::Mutable Self>
        Self &&certKeyPairs(this Self &&self, std::list<CertKeyPair> pairs) {
            self.mCertKeyPairs = std::move(pairs);
            return std::forward<Self>(self);
        }

        template<typename Self>
        std::expected<Context, std::error_code> build(this const Self &self) {
            Context context{SSL_CTX_new(TLS_method()), SSL_CTX_free};

            if (!context)
                throw zero::error::StacktraceError<std::system_error>{openSSLError()};

            zero::error::guard(expected([&] {
                return SSL_CTX_set_min_proto_version(context.get(), std::to_underlying(self.mMinVersion));
            }));

            zero::error::guard(expected([&] {
                return SSL_CTX_set_max_proto_version(context.get(), std::to_underlying(self.mMaxVersion));
            }));

            // The public CAs are only a sensible default for a client verifying a server. A server that verifies its
            // clients must be told which CAs to trust, otherwise any certificate from a public CA would be accepted.
            if constexpr (std::is_same_v<Self, ServerConfig>) {
                if (!self.mInsecure && self.mRootCAs.empty())
                    return std::unexpected{make_error_code(Error::MissingClientCA)};
            }

            if (self.mRootCAs.empty()) {
#ifdef ASYNCIO_EMBED_CA_CERT
                const auto store = SSL_CTX_get_cert_store(context.get());
                assert(store);

                zero::error::guard(loadEmbeddedCA(store));
#else
#ifdef _WIN32
                const auto store = SSL_CTX_get_cert_store(context.get());
                assert(store);

                Z_EXPECT(loadSystemCerts(store, "CA"));
                Z_EXPECT(loadSystemCerts(store, "AuthRoot"));
                Z_EXPECT(loadSystemCerts(store, "ROOT"));
#else
                Z_EXPECT(expected([&] {
                    return SSL_CTX_set_default_verify_paths(context.get());
                }));
#ifdef __linux__
                if (const auto bundle = systemCABundle()) {
                    Z_EXPECT(expected([&] {
                        return SSL_CTX_load_verify_locations(context.get(), bundle->c_str(), nullptr);
                    }));
                }
#endif
#endif
#endif
            }
            else {
                const auto store = SSL_CTX_get_cert_store(context.get());
                assert(store);

                for (const auto &[cert]: self.mRootCAs) {
                    Z_EXPECT(expected([&] {
                        return X509_STORE_add_cert(store, cert.get());
                    }));
                }
            }

            for (const auto &[chain, key]: self.mCertKeyPairs) {
                assert(!chain.empty());

                Z_EXPECT(expected([&] {
                    return SSL_CTX_use_certificate(context.get(), chain.front().inner.get());
                }));

                // Each chain certificate is added to the certificate set just above, so every pair keeps its own chain.
                for (const auto &[cert]: chain | std::views::drop(1)) {
                    Z_EXPECT(expected([&] {
                        return SSL_CTX_add1_chain_cert(context.get(), cert.get());
                    }));
                }

                Z_EXPECT(expected([&] {
                    return SSL_CTX_use_PrivateKey(context.get(), key.inner.get());
                }));
            }

            if constexpr (std::is_same_v<Self, ClientConfig>) {
                SSL_CTX_set_verify(context.get(), self.mInsecure ? SSL_VERIFY_NONE : SSL_VERIFY_PEER, nullptr);
            }
            else {
                // OpenSSL rejects a resumed session when the peer is verified and no session id context is set,
                // instead of treating it as a cache miss. Each context has its own session cache, so a fixed value is
                // enough.
                constexpr std::string_view sessionIDContext{"asyncio"};

                zero::error::guard(expected([&] {
                    return SSL_CTX_set_session_id_context(
                        context.get(),
                        reinterpret_cast<const unsigned char *>(sessionIDContext.data()),
                        sessionIDContext.size()
                    );
                }));

                SSL_CTX_set_verify(
                    context.get(),
                    self.mInsecure ? SSL_VERIFY_NONE : SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT,
                    nullptr
                );
            }

            return context;
        }

    protected:
        Version mMinVersion{Version::TLSVersion1_2};
        Version mMaxVersion{Version::TLSVersion1_3};
        bool mInsecure{false};
        std::list<Certificate> mRootCAs;
        std::list<CertKeyPair> mCertKeyPairs;
    };

    class ClientConfig : public Config {
    public:
        template<zero::meta::Mutable Self>
        Self &&insecure(this Self &&self, const bool enable) {
            self.mInsecure = enable;
            return std::forward<Self>(self);
        }
    };

    class ServerConfig : public Config {
    public:
        ServerConfig();

        template<zero::meta::Mutable Self>
        Self &&verifyClient(this Self &&self, const bool enable) {
            self.mInsecure = !enable;
            return std::forward<Self>(self);
        }
    };

    Z_DEFINE_ERROR_CODE_EX(
        TLSError,
        "asyncio::net::tls",
        UnexpectedEOF, "Unexpected end of file", IOError::UnexpectedEOF
    )

    // Once handshake, read, write, shutdown or close fails or is cancelled, the TLS state can no longer be trusted:
    // ciphertext already taken from OpenSSL but not yet written, or plaintext already decrypted, is dropped with the
    // error, and a retried write would resend data the peer has partly received. Do not use the connection again,
    // close the underlying stream with `closeUnderlying` instead.
    template<typename T>
        requires (zero::meta::Implements<T, IReader> && zero::meta::Implements<T, IWriter>)
    class TLS final : public IReader, public IWriter, public ICloseable, public IHalfCloseable {
    public:
        TLS(T stream, std::unique_ptr<SSL, decltype(&SSL_free)> ssl)
            : mStream{std::move(stream)}, mSSL{std::move(ssl)}, mCounter{0} {
        }

    private:
        // `counter` is the value of `mCounter` when the caller got `SSL_ERROR_WANT_READ`. If another coroutine has
        // read data since then, return without reading, so the caller retries instead of waiting for data that may
        // never come.
        task::Task<void, std::error_code> transferIn(const unsigned int counter) {
            auto &mutex = mMutexes[0];

            Z_CO_EXPECT(co_await mutex.lock());
            Z_DEFER(mutex.unlock());

            if (mCounter != counter)
                co_return {};

            std::array<std::byte, 10240> data; // NOLINT(*-pro-type-member-init)
            const auto n = co_await std::invoke(&IReader::read, mStream, data);
            Z_CO_EXPECT(n);

            if (*n == 0)
                co_return std::unexpected{make_error_code(TLSError::UnexpectedEOF)};

            const auto result = BIO_write(SSL_get_rbio(mSSL.get()), data.data(), static_cast<int>(*n));
            assert(result == *n);

            ++mCounter;
            co_return {};
        }

        // With `wait` false, skip the flush if another coroutine holds the lock. Its loop reads the `wbio` until it is
        // empty, so it also writes out what the caller just queued.
        task::Task<void, std::error_code> transferOut(const bool wait = true) {
            auto &mutex = mMutexes[1];

            if (!wait) {
                if (!mutex.tryLock())
                    co_return {};
            }
            else {
                Z_CO_EXPECT(co_await mutex.lock());
            }

            Z_DEFER(mutex.unlock());

            std::array<std::byte, 10240> data; // NOLINT(*-pro-type-member-init)

            while (true) {
                const auto n = BIO_read(SSL_get_wbio(mSSL.get()), data.data(), data.size());

                if (n <= 0)
                    break;

                Z_CO_EXPECT(co_await std::invoke(
                    &IWriter::writeAll,
                    mStream,
                    std::span{data.data(), static_cast<std::size_t>(n)}
                ));
            }

            co_return {};
        }

    public:
        SSL *raw() {
            return mSSL.get();
        }

        [[nodiscard]] const SSL *raw() const {
            return mSSL.get();
        }

        task::Task<std::size_t, std::error_code> handshake() {
            while (true) {
                ERR_clear_error();
                const auto result = SSL_do_handshake(mSSL.get());

                if (result == 1) {
                    Z_CO_EXPECT(co_await transferOut());
                    co_return {};
                }

                if (const auto error = SSL_get_error(mSSL.get(), result); error == SSL_ERROR_WANT_READ) {
                    const auto counter = mCounter;
                    Z_CO_EXPECT(co_await transferOut());
                    Z_CO_EXPECT(co_await transferIn(counter));
                }
                else if (error == SSL_ERROR_WANT_WRITE) {
                    Z_CO_EXPECT(co_await transferOut());
                }
                else if (error == SSL_ERROR_SSL) {
                    // Take the error before suspending: the error queue is per thread, and other connections on this
                    // thread clear it or push their own errors meanwhile.
                    const auto lastError = openSSLError();
                    // Send the fatal alert OpenSSL queued, so the peer learns why the connection failed.
                    std::ignore = co_await transferOut();
                    co_return std::unexpected{lastError};
                }
                else {
                    co_return std::unexpected{make_error_code(static_cast<SSLError>(error))};
                }
            }
        }

        task::Task<std::size_t, std::error_code> read(const std::span<std::byte> data) override {
            while (true) {
                ERR_clear_error();
                const auto result = SSL_read(
                    mSSL.get(),
                    data.data(),
                    static_cast<int>(std::min<std::size_t>(data.size(), std::numeric_limits<int>::max()))
                );

                // Do not wait for a concurrent write: it may be blocked until the peer reads, while the peer waits for
                // us to read.
                if (result > 0) {
                    Z_CO_EXPECT(co_await transferOut(false));
                    co_return result;
                }

                // A fatal alert from the peer also returns 0, so only `SSL_ERROR_ZERO_RETURN` (close_notify) is EOF.
                if (const auto error = SSL_get_error(mSSL.get(), result); error == SSL_ERROR_ZERO_RETURN) {
                    co_return 0;
                }
                else if (error == SSL_ERROR_WANT_READ) {
                    const auto counter = mCounter;
                    Z_CO_EXPECT(co_await transferOut(false));
                    Z_CO_EXPECT(co_await transferIn(counter));
                }
                else if (error == SSL_ERROR_WANT_WRITE) {
                    Z_CO_EXPECT(co_await transferOut());
                }
                else if (error == SSL_ERROR_SSL) {
                    // Take the error before suspending: the error queue is per thread, and other connections on this
                    // thread clear it or push their own errors meanwhile.
                    const auto lastError = openSSLError();
                    // Send the fatal alert OpenSSL queued, so the peer learns why the connection failed.
                    std::ignore = co_await transferOut();
                    co_return std::unexpected{lastError};
                }
                else {
                    co_return std::unexpected{make_error_code(static_cast<SSLError>(error))};
                }
            }
        }

        task::Task<std::size_t, std::error_code> write(const std::span<const std::byte> data) override {
            while (true) {
                ERR_clear_error();
                const auto result = SSL_write(
                    mSSL.get(),
                    data.data(),
                    static_cast<int>(std::min<std::size_t>(data.size(), std::numeric_limits<int>::max()))
                );

                if (result > 0) {
                    Z_CO_EXPECT(co_await transferOut());
                    co_return result;
                }

                if (const auto error = SSL_get_error(mSSL.get(), result); error == SSL_ERROR_WANT_READ) {
                    const auto counter = mCounter;
                    Z_CO_EXPECT(co_await transferOut());
                    Z_CO_EXPECT(co_await transferIn(counter));
                }
                else if (error == SSL_ERROR_WANT_WRITE) {
                    Z_CO_EXPECT(co_await transferOut());
                }
                else if (error == SSL_ERROR_SSL) {
                    co_return std::unexpected{openSSLError()};
                }
                else {
                    co_return std::unexpected{make_error_code(static_cast<SSLError>(error))};
                }
            }
        }

        task::Task<void, std::error_code> shutdown() override {
            while (true) {
                ERR_clear_error();
                const auto result = SSL_shutdown(mSSL.get());

                if (result == 0 || result == 1)
                    co_return co_await transferOut();

                if (const auto error = SSL_get_error(mSSL.get(), result); error == SSL_ERROR_WANT_READ) {
                    const auto counter = mCounter;
                    Z_CO_EXPECT(co_await transferOut());
                    Z_CO_EXPECT(co_await transferIn(counter));
                }
                else if (error == SSL_ERROR_WANT_WRITE) {
                    Z_CO_EXPECT(co_await transferOut());
                }
                else if (error == SSL_ERROR_SSL) {
                    co_return std::unexpected{openSSLError()};
                }
                else {
                    co_return std::unexpected{make_error_code(static_cast<SSLError>(error))};
                }
            }
        }

        task::Task<void, std::error_code> close() override {
            while (true) {
                ERR_clear_error();
                const auto result = SSL_shutdown(mSSL.get());

                if (result == 0) {
                    Z_CO_EXPECT(co_await transferOut());
                    continue;
                }

                if (result == 1) {
                    Z_CO_EXPECT(co_await transferOut());
                    break;
                }

                if (const auto error = SSL_get_error(mSSL.get(), result); error == SSL_ERROR_WANT_READ) {
                    const auto counter = mCounter;
                    Z_CO_EXPECT(co_await transferOut());
                    Z_CO_EXPECT(co_await transferIn(counter));
                }
                else if (error == SSL_ERROR_WANT_WRITE) {
                    Z_CO_EXPECT(co_await transferOut());
                }
                else if (error == SSL_ERROR_SSL) {
                    co_return std::unexpected{openSSLError()};
                }
                else {
                    co_return std::unexpected{make_error_code(static_cast<SSLError>(error))};
                }
            }

            co_return {};
        }

        task::Task<void, std::error_code> closeUnderlying() requires zero::meta::Implements<T, ICloseable> {
            co_return co_await std::invoke(&ICloseable::close, mStream);
        }

    private:
        T mStream;
        std::unique_ptr<SSL, decltype(&SSL_free)> mSSL;
        std::array<sync::Mutex, 2> mMutexes;
        unsigned int mCounter;
    };

    template<typename T>
        requires (
            zero::meta::Implements<T, IReader> &&
            zero::meta::Implements<T, IWriter> &&
            zero::meta::Implements<T, ICloseable>
        )
    task::Task<TLS<T>, std::error_code> connect(
        T stream,
        const Context context,
        const std::string serverName
    ) {
        std::unique_ptr<SSL, decltype(&SSL_free)> ssl{SSL_new(context.get()), SSL_free};

        if (!ssl)
            throw co_await error::StacktraceError<std::system_error>::make(openSSLError());

        // The name is verified against the certificate. A DNS name matches the DNS SANs and an IP address
        // matches the IP SANs. SNI must not carry an IP address (RFC 6066).
        if (!zero::os::net::parseIP(serverName)) {
            Z_CO_EXPECT(expected([&] {
                return SSL_set_tlsext_host_name(ssl.get(), serverName.c_str());
            }));
        }

        SSL_set_hostflags(ssl.get(), X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);

        Z_CO_EXPECT(expected([&] {
            return SSL_set1_host(ssl.get(), serverName.c_str());
        }));

        std::unique_ptr<BIO, decltype(&BIO_free)> readBIO{BIO_new(BIO_s_mem()), BIO_free};

        if (!readBIO)
            throw co_await error::StacktraceError<std::system_error>::make(openSSLError());

        std::unique_ptr<BIO, decltype(&BIO_free)> writeBIO{BIO_new(BIO_s_mem()), BIO_free};

        if (!writeBIO)
            throw co_await error::StacktraceError<std::system_error>::make(openSSLError());

        SSL_set_bio(ssl.get(), readBIO.release(), writeBIO.release());
        SSL_set_connect_state(ssl.get());

        TLS tls{std::move(stream), std::move(ssl)};
        Z_CO_EXPECT(co_await tls.handshake());
        co_return tls;
    }

    template<typename T>
        requires (
            zero::meta::Implements<T, IReader> &&
            zero::meta::Implements<T, IWriter> &&
            zero::meta::Implements<T, ICloseable>
        )
    task::Task<TLS<T>, std::error_code> accept(T stream, const Context context) {
        std::unique_ptr<SSL, decltype(&SSL_free)> ssl{SSL_new(context.get()), SSL_free};

        if (!ssl)
            throw co_await error::StacktraceError<std::system_error>::make(openSSLError());

        std::unique_ptr<BIO, decltype(&BIO_free)> readBIO{BIO_new(BIO_s_mem()), BIO_free};

        if (!readBIO)
            throw co_await error::StacktraceError<std::system_error>::make(openSSLError());

        std::unique_ptr<BIO, decltype(&BIO_free)> writeBIO{BIO_new(BIO_s_mem()), BIO_free};

        if (!writeBIO)
            throw co_await error::StacktraceError<std::system_error>::make(openSSLError());

        SSL_set_bio(ssl.get(), readBIO.release(), writeBIO.release());
        SSL_set_accept_state(ssl.get());

        TLS tls{std::move(stream), std::move(ssl)};
        Z_CO_EXPECT(co_await tls.handshake());
        co_return tls;
    }
}

Z_DECLARE_ERROR_CODES(
    asyncio::net::tls::OpenSSLError,
    asyncio::net::tls::SSLError,
    asyncio::net::tls::Config::Error,
    asyncio::net::tls::TLSError
)

#endif //ASYNCIO_TLS_H
