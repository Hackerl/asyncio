#include <asyncio/net/tls.h>
#include <asyncio/fs.h>

#ifdef _WIN32
#include <zero/os/windows/error.h>
#endif

#ifdef ASYNCIO_EMBED_CA_CERT
#include <ca_cert.h>
#include <openssl/x509.h>
#endif

#ifdef __linux__
constexpr auto SystemCABundlePaths = {
    "/etc/ssl/certs/ca-certificates.crt",
    "/etc/pki/tls/certs/ca-bundle.crt",
    "/etc/ssl/ca-bundle.pem",
    "/etc/pki/tls/cacert.pem",
    "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
    "/etc/ssl/cert.pem"
};
#endif

std::error_code asyncio::net::tls::openSSLError() {
    return static_cast<OpenSSLError>(ERR_get_error());
}

#ifdef __linux__
std::optional<std::filesystem::path> asyncio::net::tls::systemCABundle() {
    const auto it = std::ranges::find_if(
        SystemCABundlePaths,
        [](const auto &path) {
            return zero::filesystem::exists(path).value_or(false);
        }
    );

    if (it == SystemCABundlePaths.end())
        return std::nullopt;

    return *it;
}
#endif

std::expected<std::list<asyncio::net::tls::Certificate>, std::error_code>
asyncio::net::tls::Certificate::load(const std::string_view content) {
    const std::unique_ptr<BIO, decltype(&BIO_free)> bio{
        BIO_new_mem_buf(content.data(), static_cast<int>(content.length())),
        BIO_free
    };

    if (!bio)
        throw zero::error::StacktraceError<std::system_error>{openSSLError()};

    ERR_clear_error();
    std::list<Certificate> certificates;

    while (true) {
        std::shared_ptr<X509> cert{
            PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr),
            X509_free
        };

        if (!cert)
            break;

        certificates.push_back(Certificate{std::move(cert)});
    }

    Z_DEFER(ERR_clear_error());

    // Running out of input fails with `PEM_R_NO_START_LINE`, any other error is a malformed certificate.
    if (const auto error = ERR_peek_error();
        ERR_GET_LIB(error) != ERR_LIB_PEM || ERR_GET_REASON(error) != PEM_R_NO_START_LINE)
        return std::unexpected{openSSLError()};

    return certificates;
}

asyncio::task::Task<std::list<asyncio::net::tls::Certificate>, std::error_code>
asyncio::net::tls::Certificate::loadFile(std::filesystem::path path) {
    co_return co_await fs::readString(std::move(path)).andThen(load);
}

std::expected<asyncio::net::tls::PrivateKey, std::error_code>
asyncio::net::tls::PrivateKey::load(const std::string_view content, const std::optional<std::string> &password) {
    const std::unique_ptr<BIO, decltype(&BIO_free)> bio{
        BIO_new_mem_buf(content.data(), static_cast<int>(content.length())),
        BIO_free
    };

    if (!bio)
        throw zero::error::StacktraceError<std::system_error>{openSSLError()};

    // Without a callback, OpenSSL prompts on the terminal or reads stdin for the password of an encrypted key, which
    // blocks the event loop. Supply the given password instead, and fail when there is none.
    ERR_clear_error();

    std::shared_ptr<EVP_PKEY> key{
        PEM_read_bio_PrivateKey(
            bio.get(),
            nullptr,
            // ReSharper disable once CppParameterMayBeConstPtrOrRef
            [](char *buffer, const int size, int, void *userdata) {
                const auto &pw = *static_cast<const std::optional<std::string> *>(userdata);

                if (!pw || pw->size() > static_cast<std::size_t>(size))
                    return -1;

                std::ranges::copy(*pw, buffer);
                return static_cast<int>(pw->size());
            },
            const_cast<std::optional<std::string> *>(&password)
        ),
        EVP_PKEY_free
    };

    // The decoders queue several errors, and the last one says why: "bad password read" without a password, a
    // decryption error with a wrong one.
    if (!key) {
        const auto error = ERR_peek_last_error();
        ERR_clear_error();
        return std::unexpected{static_cast<OpenSSLError>(error)};
    }

    return PrivateKey{std::move(key)};
}

asyncio::task::Task<asyncio::net::tls::PrivateKey, std::error_code>
asyncio::net::tls::PrivateKey::loadFile(std::filesystem::path path, const std::optional<std::string> password) {
    co_return co_await fs::readString(std::move(path)).andThen([&](const std::string &content) {
        return load(content, password);
    });
}

#ifdef ASYNCIO_EMBED_CA_CERT
std::expected<void, std::error_code> asyncio::net::tls::Config::loadEmbeddedCA(X509_STORE *store) {
    const std::unique_ptr<BIO, decltype(&BIO_free)> bio{
        BIO_new_mem_buf(CACert.data(), CACert.size()),
        BIO_free
    };

    if (!bio)
        throw zero::error::StacktraceError<std::system_error>{openSSLError()};

    const auto info = PEM_X509_INFO_read_bio(bio.get(), nullptr, nullptr, nullptr);

    if (!info)
        return std::unexpected{openSSLError()};

    Z_DEFER(sk_X509_INFO_pop_free(info, X509_INFO_free));

    for (int i{0}; i < sk_X509_INFO_num(info); ++i) {
        const auto *item = sk_X509_INFO_value(info, i);

        if (item->x509) {
            Z_EXPECT(asyncio::net::tls::expected([&] {
                return X509_STORE_add_cert(store, item->x509);
            }));
        }

        if (item->crl) {
            Z_EXPECT(asyncio::net::tls::expected([&] {
                return X509_STORE_add_crl(store, item->crl);
            }));
        }
    }

    return {};
}
#endif

#ifdef _WIN32
std::expected<void, std::error_code>
asyncio::net::tls::Config::loadSystemCerts(X509_STORE *store, const std::string &name) {
    const auto systemStore = CertOpenSystemStoreA(0, name.c_str());

    if (!systemStore)
        return std::unexpected{std::error_code{static_cast<int>(GetLastError()), std::system_category()}};

    Z_DEFER(zero::error::guard(zero::os::windows::expected([&] {
        return CertCloseStore(systemStore, 0);
    })));

    PCCERT_CONTEXT ctx{};

    Z_DEFER(
        if (ctx) {
            zero::error::guard(zero::os::windows::expected([&] {
                return CertFreeCertificateContext(ctx);
            }));
        }
    );

    while (true) {
        ctx = CertEnumCertificatesInStore(systemStore, ctx);

        if (!ctx)
            return {};

        // `d2i_X509` advances the pointer it is given, so pass a copy instead of the context's own field.
        const auto *encoded = ctx->pbCertEncoded;
        const auto cert = d2i_X509(nullptr, &encoded, static_cast<long>(ctx->cbCertEncoded));

        // The system store can hold certificates OpenSSL cannot parse, skip them instead of failing the whole store.
        if (!cert) {
            ERR_clear_error();
            continue;
        }

        Z_DEFER(X509_free(cert));
        Z_EXPECT(expected([&] {
            return X509_STORE_add_cert(store, cert);
        }));
    }
}
#endif

asyncio::net::tls::ServerConfig::ServerConfig() : Config{} {
    mInsecure = true;
}

Z_DEFINE_ERROR_CATEGORY_INSTANCES(
    asyncio::net::tls::OpenSSLError,
    asyncio::net::tls::SSLError,
    asyncio::net::tls::Config::Error,
    asyncio::net::tls::TLSError
)
