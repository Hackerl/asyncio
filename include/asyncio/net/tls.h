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

        static std::expected<Certificate, std::error_code> load(std::string_view content);
        static task::Task<Certificate, std::error_code> loadFile(std::filesystem::path path);
    };

    struct PrivateKey {
        std::shared_ptr<EVP_PKEY> inner;

        static std::expected<PrivateKey, std::error_code> load(std::string_view content);
        static task::Task<PrivateKey, std::error_code> loadFile(std::filesystem::path path);
    };

    struct CertKeyPair {
        Certificate cert;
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

            for (const auto &[cert, key]: self.mCertKeyPairs) {
                Z_EXPECT(expected([&] {
                    return SSL_CTX_use_certificate(context.get(), cert.inner.get());
                }));
                Z_EXPECT(expected([&] {
                    return SSL_CTX_use_PrivateKey(context.get(), key.inner.get());
                }));
            }

            if constexpr (std::is_same_v<Self, ClientConfig>) {
                SSL_CTX_set_verify(context.get(), self.mInsecure ? SSL_VERIFY_NONE : SSL_VERIFY_PEER, nullptr);
            }
            else {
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

    template<typename T>
        requires (zero::meta::Implements<T, IReader> && zero::meta::Implements<T, IWriter>)
    class TLS final : public IReader, public IWriter, public ICloseable, public IHalfCloseable {
    public:
        TLS(T stream, std::unique_ptr<SSL, decltype(&SSL_free)> ssl)
            : mStream{std::move(stream)}, mSSL{std::move(ssl)} {
        }

    private:
        task::Task<void, std::error_code> transferIn() {
            auto &mutex = mMutexes[0];
            const auto locked = mutex.locked();

            Z_CO_EXPECT(co_await mutex.lock());
            Z_DEFER(mutex.unlock());

            if (locked)
                co_return {};

            std::array<std::byte, 10240> data; // NOLINT(*-pro-type-member-init)
            const auto n = co_await std::invoke(&IReader::read, mStream, data);
            Z_CO_EXPECT(n);

            if (*n == 0)
                co_return std::unexpected{make_error_code(TLSError::UnexpectedEOF)};

            const auto result = BIO_write(SSL_get_rbio(mSSL.get()), data.data(), static_cast<int>(*n));
            assert(result == *n);
            co_return {};
        }

        task::Task<void, std::error_code> transferOut() {
            auto &mutex = mMutexes[1];

            Z_CO_EXPECT(co_await mutex.lock());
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
                const auto result = SSL_do_handshake(mSSL.get());

                if (result == 1) {
                    Z_CO_EXPECT(co_await transferOut());
                    co_return {};
                }

                if (const auto error = SSL_get_error(mSSL.get(), result); error == SSL_ERROR_WANT_READ) {
                    Z_CO_EXPECT(co_await transferOut());
                    Z_CO_EXPECT(co_await transferIn());
                }
                else if (error == SSL_ERROR_WANT_WRITE) {
                    Z_CO_EXPECT(co_await transferOut());
                }
                else if (error == SSL_ERROR_SSL) {
                    co_return std::unexpected{openSSLError()};
                }
                else {
                    co_return std::unexpected{make_error_code(static_cast<OpenSSLError>(error))};
                }
            }
        }

        task::Task<std::size_t, std::error_code> read(const std::span<std::byte> data) override {
            while (true) {
                const auto result = SSL_read(mSSL.get(), data.data(), static_cast<int>(data.size()));

                if (result > 0) {
                    Z_CO_EXPECT(co_await transferOut());
                    co_return result;
                }

                if (result == 0)
                    co_return 0;

                if (const auto error = SSL_get_error(mSSL.get(), result); error == SSL_ERROR_WANT_READ) {
                    Z_CO_EXPECT(co_await transferOut());
                    Z_CO_EXPECT(co_await transferIn());
                }
                else if (error == SSL_ERROR_WANT_WRITE) {
                    Z_CO_EXPECT(co_await transferOut());
                }
                else if (error == SSL_ERROR_SSL) {
                    co_return std::unexpected{openSSLError()};
                }
                else {
                    co_return std::unexpected{make_error_code(static_cast<OpenSSLError>(error))};
                }
            }
        }

        task::Task<std::size_t, std::error_code> write(const std::span<const std::byte> data) override {
            while (true) {
                const auto result = SSL_write(mSSL.get(), data.data(), static_cast<int>(data.size()));

                if (result > 0) {
                    Z_CO_EXPECT(co_await transferOut());
                    co_return result;
                }

                if (const auto error = SSL_get_error(mSSL.get(), result); error == SSL_ERROR_WANT_READ) {
                    Z_CO_EXPECT(co_await transferOut());
                    Z_CO_EXPECT(co_await transferIn());
                }
                else if (error == SSL_ERROR_WANT_WRITE) {
                    Z_CO_EXPECT(co_await transferOut());
                }
                else if (error == SSL_ERROR_SSL) {
                    co_return std::unexpected{openSSLError()};
                }
                else {
                    co_return std::unexpected{make_error_code(static_cast<OpenSSLError>(error))};
                }
            }
        }

        task::Task<void, std::error_code> shutdown() override {
            while (true) {
                const auto result = SSL_shutdown(mSSL.get());

                if (result == 0 || result == 1)
                    co_return co_await transferOut();

                if (const auto error = SSL_get_error(mSSL.get(), result); error == SSL_ERROR_WANT_READ) {
                    Z_CO_EXPECT(co_await transferOut());
                    Z_CO_EXPECT(co_await transferIn());
                }
                else if (error == SSL_ERROR_WANT_WRITE) {
                    Z_CO_EXPECT(co_await transferOut());
                }
                else if (error == SSL_ERROR_SSL) {
                    co_return std::unexpected{openSSLError()};
                }
                else {
                    co_return std::unexpected{make_error_code(static_cast<OpenSSLError>(error))};
                }
            }
        }

        task::Task<void, std::error_code> close() override {
            while (true) {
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
                    Z_CO_EXPECT(co_await transferOut());
                    Z_CO_EXPECT(co_await transferIn());
                }
                else if (error == SSL_ERROR_WANT_WRITE) {
                    Z_CO_EXPECT(co_await transferOut());
                }
                else if (error == SSL_ERROR_SSL) {
                    co_return std::unexpected{openSSLError()};
                }
                else {
                    co_return std::unexpected{make_error_code(static_cast<OpenSSLError>(error))};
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
    asyncio::net::tls::Config::Error,
    asyncio::net::tls::TLSError
)

#endif //ASYNCIO_TLS_H
