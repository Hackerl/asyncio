#include <asyncio/http/request.h>
#include <asyncio/fs.h>
#include <zero/defer.h>

#ifdef ASYNCIO_EMBED_CA_CERT
#include <ca_cert.h>
#elifdef __linux__
#include <asyncio/net/tls.h>
#endif

#ifdef ASYNCIO_ENABLE_C_ARES
#include <asyncio/net/dns.h>
#endif

using namespace std::chrono_literals;

constexpr auto DefaultConnectTimeout = 30s;
constexpr auto DefaultTransferTimeout = 1h;

asyncio::http::Core::~Core() {
    zero::error::guard(expected([this] {
        return curl_multi_cleanup(multi);
    }));
}

void asyncio::http::Core::recycle() { // NOLINT(*-make-member-function-const)
    int n{};

    while (const auto msg = curl_multi_info_read(multi, &n)) {
        if (msg->msg != CURLMSG_DONE)
            continue;

        Connection *connection{};

        zero::error::guard(expected([&] {
            return curl_easy_getinfo(msg->easy_handle, CURLINFO_PRIVATE, &connection);
        }));

        connection->finished = true;

        if (msg->data.result != CURLE_OK) {
            connection->error = static_cast<CURLError>(msg->data.result);

            if (!connection->transferring) {
                if (!connection->promise.isFulfilled())
                    connection->promise.reject(*connection->error);

                continue;
            }

            auto &promise = connection->downstream.promise;

            if (!promise)
                continue;

            std::exchange(promise, std::nullopt)->reject(*connection->error);
            continue;
        }

        if (!connection->transferring) {
            if (!connection->promise.isFulfilled())
                connection->promise.resolve();

            continue;
        }

        auto &promise = connection->downstream.promise;

        if (!promise)
            continue;

        std::exchange(promise, std::nullopt)->resolve(0);
    }
}

void asyncio::http::Core::updateTimer(const long ms) {
    if (ms == -1) {
        zero::error::guard(uv::expected([&] {
            return uv_timer_stop(timer.raw());
        }));
        return;
    }

    zero::error::guard(uv::expected([&] {
        return uv_timer_start(
            timer.raw(),
            [](auto *handle) {
                zero::error::guard(uv::expected([&] {
                    return uv_timer_stop(handle);
                }));

                auto &core = *static_cast<Core *>(handle->data);

                zero::error::guard(expected([&] {
                    return curl_multi_socket_action(core.multi, CURL_SOCKET_TIMEOUT, 0, &core.running);
                }));

                core.recycle();
            },
            ms,
            0
        );
    }));
}

void asyncio::http::Core::updatePoll(const curl_socket_t socket, const int action, Context *context) {
    if (action == CURL_POLL_REMOVE) {
        if (!context)
            return;

        zero::error::guard(uv::expected([&] {
            return uv_poll_stop(context->poll.raw());
        }));

        delete context;

        zero::error::guard(expected([&] {
            return curl_multi_assign(multi, socket, nullptr);
        }));

        return;
    }

    if (!context) {
        auto poll = std::make_unique<uv_poll_t>();

        zero::error::guard(uv::expected([&] {
            return uv_poll_init_socket(getEventLoop()->raw(), poll.get(), socket);
        }));

        context = new Context{
            .poll = uv::Handle{std::move(poll)},
            .core = this,
            .socket = socket
        };

        context->poll->data = context;

        zero::error::guard(expected([&] {
            return curl_multi_assign(multi, socket, context);
        }));
    }

    zero::error::guard(uv::expected([&] {
        return uv_poll_start(
            context->poll.raw(),
            (action & CURL_POLL_IN ? UV_READABLE : 0) | (action & CURL_POLL_OUT ? UV_WRITABLE : 0),
            [](auto *handle, const int status, const int events) {
                const auto ctx = static_cast<const Context *>(handle->data);
                const auto core = ctx->core;

                /*
                 * This function may execute the CURL_POLL_REMOVE action,
                 * causing the Context to be deleted and no longer accessible,
                 * so save the core pointer in advance.
                 */
                zero::error::guard(expected([&] {
                    return curl_multi_socket_action(
                        core->multi,
                        ctx->socket,
                        status < 0
                            ? CURL_CSELECT_ERR
                            : (events & UV_READABLE ? CURL_CSELECT_IN : 0) | (events & UV_WRITABLE ? CURL_CSELECT_OUT : 0),
                        &core->running
                    );
                }));

                core->recycle();
            }
        );
    }));
}

asyncio::http::Response::Response(std::shared_ptr<Core> core, std::shared_ptr<Connection> connection)
    : mCore{std::move(core)}, mConnection{std::move(connection)} {
}

// The old value is destroyed through ~Response, which removes the easy handle from the multi handle before either is
// cleaned up. The defaulted operator released mCore first, so curl_multi_cleanup could run with the handle attached.
asyncio::http::Response &asyncio::http::Response::operator=(Response &&rhs) noexcept {
    Response tmp{std::move(rhs)};
    std::swap(mCore, tmp.mCore);
    std::swap(mConnection, tmp.mConnection);
    return *this;
}

asyncio::http::Response::~Response() {
    if (!mConnection)
        return;

    zero::error::guard(expected([this] {
        return curl_multi_remove_handle(mCore->multi, mConnection->easy.get());
    }));
}

long asyncio::http::Response::statusCode() const {
    long status{};

    zero::error::guard(expected([&] {
        return curl_easy_getinfo(mConnection->easy.get(), CURLINFO_RESPONSE_CODE, &status);
    }));

    return status;
}

std::optional<std::uint64_t> asyncio::http::Response::contentLength() const {
    curl_off_t length{};

    zero::error::guard(expected([&] {
        return curl_easy_getinfo(mConnection->easy.get(), CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &length);
    }));

    if (length == -1)
        return std::nullopt;

    assert(length >= 0);
    return length;
}

std::optional<std::string> asyncio::http::Response::contentType() const {
    const char *type{};

    zero::error::guard(expected([&] {
        return curl_easy_getinfo(mConnection->easy.get(), CURLINFO_CONTENT_TYPE, &type);
    }));

    if (!type)
        return std::nullopt;

    return type;
}

std::vector<std::string> asyncio::http::Response::cookies() const {
    curl_slist *list{};

    zero::error::guard(expected([&] {
        return curl_easy_getinfo(mConnection->easy.get(), CURLINFO_COOKIELIST, &list);
    }));

    std::vector<std::string> cookies;

    for (const auto *ptr = list; ptr; ptr = ptr->next)
        cookies.emplace_back(ptr->data);

    // Passing a null pointer is ok
    curl_slist_free_all(list);
    return cookies;
}

std::optional<std::string> asyncio::http::Response::header(const std::string &name) const {
    curl_header *header{};

    if (curl_easy_header(mConnection->easy.get(), name.c_str(), 0, CURLH_HEADER, -1, &header) != CURLHE_OK || !header)
        return std::nullopt;

    return header->value;
}

asyncio::task::Task<std::string, std::error_code> asyncio::http::Response::string() {
    StringWriter writer;
    Z_CO_EXPECT(co_await copy(*this, writer));
    co_return *std::move(writer);
}

// ReSharper disable once CppMemberFunctionMayBeConst
asyncio::task::Task<void, std::error_code>
asyncio::http::Response::output(std::filesystem::path path) {
    auto file = co_await fs::open(std::move(path), O_WRONLY | O_CREAT | O_TRUNC);
    Z_CO_EXPECT(file);

    Z_CO_EXPECT(co_await copy(*this, *file));
    co_return co_await file->close();
}

asyncio::task::Task<std::size_t, std::error_code>
asyncio::http::Response::read(const std::span<std::byte> data) {
    if (mConnection->finished) {
        if (const auto &error = mConnection->error)
            co_return std::unexpected{*error};

        co_return 0;
    }

    auto &downstream = mConnection->downstream;

    downstream.data = data;
    downstream.promise.emplace();

    auto future = downstream.promise->getFuture();

    Z_CO_EXPECT(expected([&] {
        return curl_easy_pause(mConnection->easy.get(), CURLPAUSE_RECV_CONT);
    }));

    co_return co_await task::Cancellable{
        .awaitable = std::move(future),
        .cancel = [this]() -> std::expected<void, std::error_code> {
            auto &promise = mConnection->downstream.promise;

            if (!promise)
                return std::unexpected{task::Error::CancellationTooLate};

            Z_EXPECT(expected([&] {
                return curl_easy_pause(mConnection->easy.get(), CURLPAUSE_RECV);
            }));

            std::exchange(promise, std::nullopt)->reject(task::Error::Cancelled);
            return {};
        }
    };
}

asyncio::http::Requests::Requests(std::shared_ptr<Core> core) : mCore{std::move(core)} {
}

asyncio::http::Requests asyncio::http::Requests::make(Options options) {
    static std::once_flag flag;

    std::call_once(
        flag,
        [] {
            zero::error::guard(expected([] {
                return curl_global_init(CURL_GLOBAL_DEFAULT);
            }));

            std::atexit([] {
                curl_global_cleanup();
            });
        }
    );

    std::unique_ptr<CURLM, decltype(&curl_multi_cleanup)> ptr{curl_multi_init(), curl_multi_cleanup};

    if (!ptr)
        throw zero::error::StacktraceError<std::system_error>{errno, std::generic_category()};

    auto timer = std::make_unique<uv_timer_t>();

    zero::error::guard(uv::expected([&] {
        return uv_timer_init(getEventLoop()->raw(), timer.get());
    }));

    auto core = std::make_shared<Core>(
        0,
        std::move(options),
        uv::Handle{std::move(timer)},
        ptr.release()
    );

    core->timer->data = core.get();
    const auto multi = core->multi;

    zero::error::guard(expected([&] {
        return curl_multi_setopt(
            multi,
            CURLMOPT_SOCKETFUNCTION,
            static_cast<curl_socket_callback>(
                [](CURL *, const curl_socket_t socket, const int action, void *ctx, void *socketContext) {
                    static_cast<Core *>(ctx)->updatePoll(socket, action, static_cast<Core::Context *>(socketContext));
                    return 0;
                }
            )
        );
    }));

    zero::error::guard(expected([&] {
        return curl_multi_setopt(multi, CURLMOPT_SOCKETDATA, core.get());
    }));

    zero::error::guard(expected([&] {
        return curl_multi_setopt(
            multi,
            CURLMOPT_TIMERFUNCTION,
            static_cast<curl_multi_timer_callback>([](CURLM *, const long ms, void *ctx) {
                static_cast<Core *>(ctx)->updateTimer(ms);
                return 0;
            })
        );
    }));

    zero::error::guard(expected([&] {
        return curl_multi_setopt(multi, CURLMOPT_TIMERDATA, core.get());
    }));

    return Requests{std::move(core)};
}

std::size_t asyncio::http::Requests::onRead(char *buffer, const std::size_t size, const std::size_t n, void *userdata) {
    const auto total = size * n;
    const auto connection = static_cast<Connection *>(userdata);

    auto &[data, offset, reader, task, future, aborted] = connection->upstream;

    // Bytes already read from the reader but not yet handed to curl. The buffer size can change between calls,
    // e.g. after a pause with a send speed limit, so it may take more than one call to deliver them.
    const auto deliver = [&] {
        const auto length = std::min(data.size() - offset, total);

        std::memcpy(buffer, data.data() + offset, length);
        offset += length;

        return length;
    };

    // `request` stops reading the payload once the response arrives. curl keeps uploading after a 2xx response,
    // so abort the transfer when it asks for more.
    if (aborted)
        return CURL_READFUNC_ABORT;

    if (task) {
        assert(task->done());
        assert(future);
        assert(future->isReady());

        task.reset();
        const auto result = std::exchange(future, std::nullopt)->result();

        if (!result)
            return CURL_READFUNC_ABORT;

        data.resize(*result);
        offset = 0;

        return deliver();
    }

    if (offset < data.size())
        return deliver();

    data.resize(total);
    offset = 0;

    task = reader->read(data);

    if (!task->done()) {
        future = task->future().finally([&, easy = connection->easy.get()] {
            if (aborted)
                return;

            // The `onRead` callback will not be executed immediately,
            // otherwise it needs to be put into the next event loop.
            std::ignore = expected([&] {
                return curl_easy_pause(easy, CURLPAUSE_SEND_CONT);
            });
        });

        return CURL_READFUNC_PAUSE;
    }

    const auto result = std::exchange(task, std::nullopt)->future().result();

    if (!result)
        return CURL_READFUNC_ABORT;

    data.resize(*result);
    return deliver();
}

std::size_t asyncio::http::Requests::onWrite(
    const char *buffer,
    const std::size_t size,
    const std::size_t n,
    void *userdata
) {
    const auto total = size * n;
    const auto connection = static_cast<Connection *>(userdata);

    if (!connection->transferring) {
        connection->transferring = true;

        if (!connection->promise.isFulfilled())
            connection->promise.resolve();
    }

    if (total == 0)
        return 0;

    auto &[skip, data, promise] = connection->downstream;

    if (!promise)
        return CURL_WRITEFUNC_PAUSE;

    const auto remaining = total - skip;

    if (data.size() < remaining) {
        std::memcpy(data.data(), reinterpret_cast<const std::byte *>(buffer) + skip, data.size());
        std::exchange(promise, std::nullopt)->resolve(data.size());
        skip += data.size();
        return CURL_WRITEFUNC_PAUSE;
    }

    std::memcpy(data.data(), reinterpret_cast<const std::byte *>(buffer) + skip, remaining);
    std::exchange(promise, std::nullopt)->resolve(remaining);

    skip = 0;
    return total;
}

// ReSharper disable once CppMemberFunctionMayBeConst
std::expected<std::shared_ptr<asyncio::http::Connection>, std::error_code>
asyncio::http::Requests::prepare(std::string method, const URL &url, const std::optional<Options> &options) {
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> ptr{curl_easy_init(), curl_easy_cleanup};

    if (!ptr)
        throw zero::error::StacktraceError<std::system_error>{errno, std::generic_category()};

    const auto [
        proxy,
        headers,
        cookies,
        timeout,
        connectTimeout,
        userAgent,
        tls,
        hooks
    ] = options.value_or(mCore->options);

    auto connection = std::make_shared<Connection>(std::move(ptr));
    const auto easy = connection->easy.get();

    method = zero::strings::toupper(method);

    if (method == "HEAD") {
        zero::error::guard(expected([&] {
            return curl_easy_setopt(easy, CURLOPT_NOBODY, 1L);
        }));
    }
    else if (method == "GET") {
        zero::error::guard(expected([&] {
            return curl_easy_setopt(easy, CURLOPT_HTTPGET, 1L);
        }));
    }
    else if (method == "POST") {
        zero::error::guard(expected([&] {
            return curl_easy_setopt(easy, CURLOPT_POST, 1L);
        }));
    }
    else {
        zero::error::guard(expected([&] {
            return curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, method.c_str());
        }));

        // A body makes curl treat a custom method as POST, which 301 and 302 would turn into a GET. RFC 9110 allows
        // that only for POST, so keep the method and body there. 303 is left out, so it still switches to GET.
        zero::error::guard(expected([&] {
            return curl_easy_setopt(
                easy,
                CURLOPT_POSTREDIR,
                static_cast<long>(CURL_REDIR_POST_301 | CURL_REDIR_POST_302)
            );
        }));
    }

    zero::error::guard(expected([&] {
        return curl_easy_setopt(easy, CURLOPT_URL, url.string().c_str());
    }));

    zero::error::guard(expected([&] {
        return curl_easy_setopt(easy, CURLOPT_COOKIEFILE, "");
    }));

    zero::error::guard(expected([&] {
        return curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, onWrite);
    }));

    zero::error::guard(expected([&] {
        return curl_easy_setopt(easy, CURLOPT_WRITEDATA, connection.get());
    }));

    zero::error::guard(expected([&] {
        return curl_easy_setopt(easy, CURLOPT_PRIVATE, connection.get());
    }));

    // Let the redirect status decide the method. With 1L (CURLFOLLOW_ALL) curl kept a custom method but dropped the
    // body on 301, 302 and 303, so the server got, say, a PUT with no body.
    zero::error::guard(expected([&] {
        return curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, CURLFOLLOW_OBEYCODE);
    }));

    zero::error::guard(expected([&] {
        return curl_easy_setopt(easy, CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
    }));

    zero::error::guard(expected([&] {
        return curl_easy_setopt(easy, CURLOPT_USERAGENT, userAgent.value_or("asyncio requests").c_str());
    }));

    zero::error::guard(expected([&] {
        return curl_easy_setopt(easy, CURLOPT_ACCEPT_ENCODING, "");
    }));

    zero::error::guard(expected([&] {
        return curl_easy_setopt(
            easy,
            CURLOPT_CONNECTTIMEOUT,
            static_cast<long>(connectTimeout.value_or(DefaultConnectTimeout).count())
        );
    }));

    zero::error::guard(expected([&] {
        return curl_easy_setopt(
            easy,
            CURLOPT_TIMEOUT,
            static_cast<long>(timeout.value_or(DefaultTransferTimeout).count())
        );
    }));

    if (proxy) {
        zero::error::guard(expected([&] {
            return curl_easy_setopt(easy, CURLOPT_PROXY, proxy->c_str());
        }));
    }

    if (!cookies.empty()) {
        zero::error::guard(expected([&] {
            return curl_easy_setopt(
                easy,
                CURLOPT_COOKIE,
                to_string(fmt::join(
                    cookies | std::views::transform([](const auto &it) { return it.first + "=" + it.second; }),
                    "; "
                )).c_str()
            );
        }));
    }

    curl_slist *list{nullptr};

    Z_DEFER(
        if (list)
            curl_slist_free_all(list);
    );

    for (const auto &[k, v]: headers) {
        const auto l = curl_slist_append(list, fmt::format("{}: {}", k, v).c_str());

        if (!l)
            throw zero::error::StacktraceError<std::system_error>{errno, std::generic_category()};

        list = l;
    }

    if (list) {
        zero::error::guard(expected([&] {
            return curl_easy_setopt(easy, CURLOPT_HTTPHEADER, list);
        }));

        connection->defers.emplace_back([list = std::exchange(list, nullptr)] {
            curl_slist_free_all(list);
        });
    }

    const auto &[insecure, ca, cert, privateKey, password] = tls;

    zero::error::guard(expected([&] {
        return curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, insecure ? 0L : 1L);
    }));

    // VERIFYPEER alone still checks the host name. Skip both, as net::tls does with SSL_VERIFY_NONE.
    zero::error::guard(expected([&] {
        return curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, insecure ? 0L : 2L);
    }));

    if (ca) {
        zero::error::guard(expected([&] {
            return curl_easy_setopt(easy, CURLOPT_CAINFO, zero::filesystem::stringify(*ca).c_str());
        }));
    }
    else {
#ifdef ASYNCIO_EMBED_CA_CERT
        constexpr curl_blob blob{
            .data = const_cast<char *>(CACert.data()),
            .len = CACert.size(),
            .flags = CURL_BLOB_COPY
        };

        zero::error::guard(expected([&] {
            return curl_easy_setopt(easy, CURLOPT_CAINFO_BLOB, &blob);
        }));
#elifdef __linux__
        if (const auto bundle = net::tls::systemCABundle()) {
            zero::error::guard(expected([&] {
                return curl_easy_setopt(easy, CURLOPT_CAINFO, bundle->c_str());
            }));
        }
#endif
    }

    if (cert) {
        zero::error::guard(expected([&] {
            return curl_easy_setopt(easy, CURLOPT_SSLCERT, zero::filesystem::stringify(*cert).c_str());
        }));
    }

    if (privateKey) {
        zero::error::guard(expected([&] {
            return curl_easy_setopt(easy, CURLOPT_SSLKEY, zero::filesystem::stringify(*privateKey).c_str());
        }));
    }

    if (password) {
        zero::error::guard(expected([&] {
            return curl_easy_setopt(easy, CURLOPT_KEYPASSWD, password->c_str());
        }));
    }

#ifdef ASYNCIO_ENABLE_C_ARES
    if (const auto &servers = net::dns::getServers(); !servers.empty()) {
        zero::error::guard(expected([&] {
            return curl_easy_setopt(
                easy,
                CURLOPT_DNS_SERVERS,
                to_string(fmt::join(servers, ",")).c_str()
            );
        }));
    }
#endif

    for (const auto &hook: hooks) {
        Z_EXPECT(hook(*connection));
    }

    return connection;
}

// ReSharper disable once CppMemberFunctionMayBeConst
asyncio::task::Task<asyncio::http::Response, std::error_code>
asyncio::http::Requests::perform(std::shared_ptr<Connection> connection) {
    const auto easy = connection->easy.get();
    const auto multi = mCore->multi;

    co_await error::guard(expected([&] {
        return curl_multi_add_handle(multi, easy);
    }));

    Z_DEFER(
        if (connection) {
            zero::error::guard(expected([&] {
                return curl_multi_remove_handle(multi, easy);
            }));
        }
    );

    Z_CO_EXPECT(co_await task::Cancellable{
        .awaitable = connection->promise.getFuture(),
        .cancel = [&promise = connection->promise]() -> std::expected<void, std::error_code> {
            if (promise.isFulfilled())
                return std::unexpected{task::Error::CancellationTooLate};

            promise.reject(task::Error::Cancelled);
            return {};
        }
    });

    co_return Response{mCore, std::move(connection)};
}

asyncio::http::Options &asyncio::http::Requests::options() {
    return mCore->options;
}

const asyncio::http::Options &asyncio::http::Requests::options() const {
    return mCore->options;
}

asyncio::task::Task<asyncio::http::Response, std::error_code>
asyncio::http::Requests::request(std::string method, const URL url, const std::optional<Options> options) {
    auto connection = prepare(std::move(method), url, options);
    Z_CO_EXPECT(connection);
    co_return co_await perform(*std::move(connection));
}

asyncio::task::Task<asyncio::http::Response, std::error_code>
asyncio::http::Requests::request(
    std::string method,
    const URL url,
    const std::optional<Options> options,
    const std::string payload
) {
    auto connection = prepare(std::move(method), url, options);
    Z_CO_EXPECT(connection);

    const auto easy = connection.value()->easy.get();

    zero::error::guard(expected([&] {
        return curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(payload.length()));
    }));

    zero::error::guard(expected([&] {
        return curl_easy_setopt(easy, CURLOPT_COPYPOSTFIELDS, payload.c_str());
    }));

    co_return co_await perform(*std::move(connection));
}

asyncio::task::Task<asyncio::http::Response, std::error_code>
asyncio::http::Requests::request(
    std::string method,
    const URL url,
    const std::optional<Options> options,
    std::map<std::string, std::string> payload
) {
    auto connection = prepare(std::move(method), url, options);
    Z_CO_EXPECT(connection);

    const auto easy = connection.value()->easy.get();
    const auto body = to_string(
        fmt::join(
            payload | std::views::transform([](const auto &it) {
                return urlEscape(it.first) + "=" + urlEscape(it.second);
            }),
            "&"
        )
    );

    // Without a size set first, curl copies the data as a string and rejects one longer than 8000000 bytes.
    zero::error::guard(expected([&] {
        return curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
    }));

    zero::error::guard(expected([&] {
        return curl_easy_setopt(easy, CURLOPT_COPYPOSTFIELDS, body.c_str());
    }));

    co_return co_await perform(*std::move(connection));
}

asyncio::task::Task<asyncio::http::Response, std::error_code>
asyncio::http::Requests::request(
    std::string method,
    const URL url,
    const std::optional<Options> options,
    std::map<std::string, std::variant<std::string, std::filesystem::path>> payload
) {
    auto connection = prepare(std::move(method), url, options);
    Z_CO_EXPECT(connection);

    const auto easy = connection.value()->easy.get();

    std::unique_ptr<curl_mime, decltype(&curl_mime_free)> form{
        curl_mime_init(easy),
        curl_mime_free
    };

    if (!form)
        throw co_await error::StacktraceError<std::system_error>::make(errno, std::generic_category());

    for (const auto &[k, v]: payload) {
        const auto field = curl_mime_addpart(form.get());

        if (!field)
            throw co_await error::StacktraceError<std::system_error>::make(errno, std::generic_category());

        zero::error::guard(expected([&] {
            return curl_mime_name(field, k.c_str());
        }));

        if (const auto str = std::get_if<std::string>(&v)) {
            zero::error::guard(expected([&] {
                return curl_mime_data(field, str->c_str(), CURL_ZERO_TERMINATED);
            }));
            continue;
        }

        zero::error::guard(expected([&] {
            return curl_mime_filedata(field, zero::filesystem::stringify(std::get<std::filesystem::path>(v)).c_str());
        }));
    }

    zero::error::guard(expected([&] {
        return curl_easy_setopt(easy, CURLOPT_MIMEPOST, form.get());
    }));

    connection.value()->defers.emplace_back([form = form.release()] {
        curl_mime_free(form);
    });

    co_return co_await perform(*std::move(connection));
}

Z_DEFINE_ERROR_CATEGORY_INSTANCES(asyncio::http::CURLError, asyncio::http::CURLMError)
