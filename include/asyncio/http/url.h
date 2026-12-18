#ifndef ASYNCIO_URL_H
#define ASYNCIO_URL_H

#include <memory>
#include <cassert>
#include <curl/curl.h>
#include <zero/error.h>
#include <zero/cmdline.h>
#include <zero/meta/concepts.h>

namespace asyncio::http {
    std::string urlEscape(const std::string &str);
    std::string urlUnescape(const std::string &str);

    class URL {
    public:
        Z_DEFINE_ERROR_TRANSFORMER_INNER(
            Error,
            "asyncio::http::url",
            [](const int value) { return curl_url_strerror(static_cast<CURLUcode>(value)); }
        )

    private:
        template<typename F>
            requires requires(F &&f) {
                { std::invoke(std::forward<F>(f)) } -> std::same_as<CURLUcode>;
            }
        static std::expected<void, std::error_code> expected(F &&f) {
            if (const auto code = std::invoke(std::forward<F>(f)); code != CURLUE_OK)
                return std::unexpected{make_error_code(static_cast<Error>(code))};

            return {};
        }

    public:
        explicit URL(std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> url);
        URL(const URL &rhs);
        URL(URL &&rhs) noexcept;

        URL &operator=(const URL &rhs);
        URL &operator=(URL &&rhs) noexcept;

        static std::expected<URL, std::error_code> from(const std::string &str);

        [[nodiscard]] std::string string() const;
        [[nodiscard]] std::string scheme() const;
        [[nodiscard]] std::optional<std::string> user() const;
        [[nodiscard]] std::optional<std::string> password() const;
        [[nodiscard]] std::optional<std::string> host() const;
        [[nodiscard]] std::string path() const;
        [[nodiscard]] std::string rawPath() const;
        [[nodiscard]] std::optional<std::string> query() const;
        [[nodiscard]] std::optional<std::string> rawQuery() const;
        [[nodiscard]] std::optional<std::string> fragment() const;
        [[nodiscard]] std::optional<std::uint16_t> port() const;

        template<zero::meta::Mutable Self>
        Self &&scheme(this Self &&self, const std::string &scheme) {
            zero::error::guard(expected([&] {
                return curl_url_set(self.mURL.get(), CURLUPART_SCHEME, scheme.c_str(), CURLU_NON_SUPPORT_SCHEME);
            }));

            return std::forward<Self>(self);
        }

        template<zero::meta::Mutable Self>
        Self &&user(this Self &&self, const std::optional<std::string> &user) {
            zero::error::guard(expected([&] {
                return curl_url_set(self.mURL.get(), CURLUPART_USER, user ? user->c_str() : nullptr, CURLU_URLENCODE);
            }));

            return std::forward<Self>(self);
        }

        template<zero::meta::Mutable Self>
        Self &&password(this Self &&self, const std::optional<std::string> &password) {
            zero::error::guard(expected([&] {
                return curl_url_set(
                    self.mURL.get(),
                    CURLUPART_PASSWORD,
                    password ? password->c_str() : nullptr,
                    CURLU_URLENCODE
                );
            }));

            return std::forward<Self>(self);
        }

        template<zero::meta::Mutable Self>
        Self &&host(this Self &&self, const std::optional<std::string> &host) {
            zero::error::guard(expected([&] {
                return curl_url_set(self.mURL.get(), CURLUPART_HOST, host ? host->c_str() : nullptr, 0);
            }));

            return std::forward<Self>(self);
        }

        template<zero::meta::Mutable Self>
        Self &&path(this Self &&self, const std::string &path) {
            zero::error::guard(expected([&] {
                return curl_url_set(self.mURL.get(), CURLUPART_PATH, path.c_str(), CURLU_URLENCODE);
            }));

            return std::forward<Self>(self);
        }

        template<zero::meta::Mutable Self>
        Self &&query(this Self &&self, const std::optional<std::string> &query) {
            zero::error::guard(expected([&] {
                return curl_url_set(self.mURL.get(), CURLUPART_QUERY, query ? query->c_str() : nullptr, 0);
            }));

            return std::forward<Self>(self);
        }

        template<zero::meta::Mutable Self>
        Self &&fragment(this Self &&self, const std::optional<std::string> &fragment) {
            zero::error::guard(expected([&] {
                return curl_url_set(
                    self.mURL.get(),
                    CURLUPART_FRAGMENT,
                    fragment ? fragment->c_str() : nullptr,
                    CURLU_URLENCODE
                );
            }));

            return std::forward<Self>(self);
        }

        template<zero::meta::Mutable Self>
        Self &&port(this Self &&self, const std::optional<std::uint16_t> port) {
            zero::error::guard(expected([&] {
                return curl_url_set(self.mURL.get(), CURLUPART_PORT, port ? std::to_string(*port).c_str() : nullptr, 0);
            }));

            return std::forward<Self>(self);
        }

        template<zero::meta::Mutable Self>
        Self &&appendQuery(this Self &&self, const std::string &query) {
            zero::error::guard(expected([&] {
                return curl_url_set(
                    self.mURL.get(),
                    CURLUPART_QUERY,
                    query.c_str(),
                    CURLU_APPENDQUERY | CURLU_URLENCODE
                );
            }));

            return std::forward<Self>(self);
        }

        template<zero::meta::Mutable Self>
        Self &&appendQuery(this Self &&self, const std::string &key, const std::string &value) {
            return std::forward<Self>(self).appendQuery(key + "=" + value);
        }

        // `char *` will be implicitly converted to bool, not std::string.
        template<typename Self, typename T>
            requires std::same_as<T, bool>
        Self &&appendQuery(this Self &&self, const std::string &key, const T value) {
            return std::forward<Self>(self).appendQuery(key, value ? "true" : "false");
        }

        template<typename Self, typename T>
            requires (std::is_arithmetic_v<T> && !std::same_as<T, bool>)
        Self &&appendQuery(this Self &&self, const std::string &key, const T value) {
            return std::forward<Self>(self).appendQuery(key, std::to_string(value));
        }

        // Appends `segment` as a single path segment: it is percent-encoded as a whole, including `/` and `%`, so
        // append("a/b") adds the segment `a%2Fb`. Call append once per segment to add several. The existing path is
        // kept as encoded, so an encoded `/` in it stays part of its segment.
        template<zero::meta::Mutable Self>
        Self &&append(this Self &&self, const std::string &segment) {
            assert(!segment.empty());

            const auto parent = self.rawPath();
            const auto path = (parent.back() == '/' ? parent : parent + '/') + urlEscape(segment);

            zero::error::guard(expected([&] {
                return curl_url_set(self.mURL.get(), CURLUPART_PATH, path.c_str(), 0);
            }));

            return std::forward<Self>(self);
        }

        template<typename Self, typename T>
            requires (!std::is_const_v<Self> && std::is_arithmetic_v<T> && !std::same_as<T, bool>)
        Self &&append(this Self &&self, T segment) {
            return std::forward<Self>(self).append(std::to_string(segment));
        }

    private:
        std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> mURL;
    };

    std::strong_ordering operator<=>(const URL &lhs, const URL &rhs);
    bool operator==(const URL &lhs, const URL &rhs);
}

Z_DECLARE_ERROR_CODE(asyncio::http::URL::Error)

template<>
asyncio::http::URL zero::scan(std::string_view input);

template<typename Char>
struct fmt::formatter<asyncio::http::URL, Char> {
    template<typename ParseContext>
    static constexpr auto parse(ParseContext &ctx) {
        return ctx.begin();
    }

    template<typename FmtContext>
    static auto format(const asyncio::http::URL &url, FmtContext &ctx) {
        return std::ranges::copy(fmt::to_string(url.string()), ctx.out()).out;
    }
};

#endif //ASYNCIO_URL_H
