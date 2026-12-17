#include <asyncio/stream.h>
#include <zero/defer.h>

#ifndef _WIN32
#include <unistd.h>
#include <zero/os/unix/error.h>
#endif

asyncio::Stream::Stream(uv::Handle<uv_stream_t> stream) : mStream{std::move(stream)} {
}

std::array<asyncio::Stream, 2> asyncio::Stream::pair() {
    std::array<uv_os_sock_t, 2> sockets{};

    zero::error::guard(uv::expected([&] {
        return uv_socketpair(SOCK_STREAM, 0, sockets.data(), UV_NONBLOCK_PIPE, UV_NONBLOCK_PIPE);
    }));
#ifdef _WIN32
    Z_DEFER(
        for (const auto &fd: sockets) {
            if (fd == -1)
                continue;

            if (closesocket(fd) != 0)
                throw zero::error::StacktraceError<std::system_error>{WSAGetLastError(), std::system_category()};
        }
    );

    std::unique_ptr<uv_tcp_t, decltype(&std::free)> first{
        static_cast<uv_tcp_t *>(std::malloc(sizeof(uv_tcp_t))),
        std::free
    };

    if (!first)
        throw zero::error::StacktraceError<std::system_error>{errno, std::generic_category()};

    zero::error::guard(uv::expected([&] {
        return uv_tcp_init(getEventLoop()->raw(), first.get());
    }));

    uv::Handle firstHandle{
        std::unique_ptr<uv_stream_t, decltype(&std::free)>{
            reinterpret_cast<uv_stream_t *>(first.release()),
            std::free
        }
    };

    zero::error::guard(uv::expected([&] {
        return uv_tcp_open(reinterpret_cast<uv_tcp_t *>(firstHandle.raw()), sockets[0]);
    }));
    sockets[0] = -1;

    std::unique_ptr<uv_tcp_t, decltype(&std::free)> second{
        static_cast<uv_tcp_t *>(std::malloc(sizeof(uv_tcp_t))),
        std::free
    };

    if (!second)
        throw zero::error::StacktraceError<std::system_error>{errno, std::generic_category()};

    zero::error::guard(uv::expected([&] {
        return uv_tcp_init(getEventLoop()->raw(), second.get());
    }));

    uv::Handle secondHandle{
        std::unique_ptr<uv_stream_t, decltype(&std::free)>{
            reinterpret_cast<uv_stream_t *>(second.release()),
            std::free
        }
    };

    zero::error::guard(uv::expected([&] {
        return uv_tcp_open(reinterpret_cast<uv_tcp_t *>(secondHandle.raw()), sockets[1]);
    }));
    sockets[1] = -1;

    return {Stream{std::move(firstHandle)}, Stream{std::move(secondHandle)}};
#else
    Z_DEFER(
        for (const auto &fd: sockets) {
            if (fd == -1)
                continue;

            zero::error::guard(zero::os::unix::expected([&] {
                return ::close(fd);
            }));
        }
    );

    std::unique_ptr<uv_pipe_t, decltype(&std::free)> first{
        static_cast<uv_pipe_t *>(std::malloc(sizeof(uv_pipe_t))),
        std::free
    };

    if (!first)
        throw zero::error::StacktraceError<std::system_error>{errno, std::generic_category()};

    zero::error::guard(uv::expected([&] {
        return uv_pipe_init(getEventLoop()->raw(), first.get(), 0);
    }));

    uv::Handle firstHandle{
        std::unique_ptr<uv_stream_t, decltype(&std::free)>{
            reinterpret_cast<uv_stream_t *>(first.release()),
            std::free
        }
    };

    zero::error::guard(uv::expected([&] {
        return uv_pipe_open(reinterpret_cast<uv_pipe_t *>(firstHandle.raw()), sockets[0]);
    }));
    sockets[0] = -1;

    std::unique_ptr<uv_pipe_t, decltype(&std::free)> second{
        static_cast<uv_pipe_t *>(std::malloc(sizeof(uv_pipe_t))),
        std::free
    };

    if (!second)
        throw zero::error::StacktraceError<std::system_error>{errno, std::generic_category()};

    zero::error::guard(uv::expected([&] {
        return uv_pipe_init(getEventLoop()->raw(), second.get(), 0);
    }));

    uv::Handle secondHandle{
        std::unique_ptr<uv_stream_t, decltype(&std::free)>{
            reinterpret_cast<uv_stream_t *>(second.release()),
            std::free
        }
    };

    zero::error::guard(uv::expected([&] {
        return uv_pipe_open(reinterpret_cast<uv_pipe_t *>(secondHandle.raw()), sockets[1]);
    }));
    sockets[1] = -1;

    return {Stream{std::move(firstHandle)}, Stream{std::move(secondHandle)}};
#endif
}

asyncio::task::Task<std::size_t, std::error_code> asyncio::Stream::read(const std::span<std::byte> data) {
    // With an empty buffer libuv waits until the stream is readable and then fails with UV_ENOBUFS.
    assert(!data.empty());

    struct Context {
        std::span<std::byte> data;
        Promise<std::size_t, std::error_code> promise;
    };

    Context context{.data = data};
    mStream->data = &context;

    Z_CO_EXPECT(uv::expected([&] {
        return uv_read_start(
            mStream.raw(),
            [](auto *handle, const size_t, uv_buf_t *buf) {
                const auto span = static_cast<const Context *>(handle->data)->data;
                buf->base = reinterpret_cast<char *>(span.data());
                buf->len = static_cast<decltype(uv_buf_t::len)>(
                    std::min<std::size_t>(span.size(), std::numeric_limits<decltype(uv_buf_t::len)>::max())
                );
            },
            [](auto *handle, const ssize_t n, const uv_buf_t *) {
                // libuv reports 0 when the stream was readable but no data was available (EAGAIN), EOF is UV_EOF.
                if (n == 0)
                    return;

                zero::error::guard(uv::expected([&] {
                    return uv_read_stop(handle);
                }));

                auto &promise = static_cast<Context *>(handle->data)->promise;

                if (n < 0) {
                    if (n == UV_EOF) {
                        promise.resolve(0);
                        return;
                    }

                    promise.reject(static_cast<uv::Error>(n));
                    return;
                }

                promise.resolve(static_cast<std::size_t>(n));
            }
        );
    }));

    co_return co_await task::Cancellable{
        .awaitable = context.promise.getFuture(),
        .cancel = [&]() -> std::expected<void, std::error_code> {
            if (context.promise.isFulfilled())
                return std::unexpected{task::Error::CancellationTooLate};

            zero::error::guard(uv::expected([&] {
                return uv_read_stop(mStream.raw());
            }));

            context.promise.reject(task::Error::Cancelled);
            return {};
        }
    };
}

asyncio::task::Task<std::size_t, std::error_code>
asyncio::Stream::write(const std::span<const std::byte> data) {
    Promise<std::size_t, std::error_code> promise;
    uv_write_t request{.data = &promise};

    Z_CO_EXPECT(uv::expected([&] {
        uv_buf_t buffer;

        buffer.base = reinterpret_cast<char *>(const_cast<std::byte *>(data.data()));
        buffer.len = static_cast<decltype(uv_buf_t::len)>(
            std::min<std::size_t>(data.size(), std::numeric_limits<decltype(uv_buf_t::len)>::max())
        );

        return uv_write(
            &request,
            mStream.raw(),
            &buffer,
            1,
            [](auto *req, const int status) {
                const auto p = static_cast<Promise<std::size_t, std::error_code> *>(req->data);

                if (status < 0) {
                    if (status != UV_ECANCELED) {
                        p->reject(static_cast<uv::Error>(status));
                        return;
                    }

                    const auto n = uv_write_nwritten(req);

                    if (n == 0) {
                        p->reject(static_cast<uv::Error>(status));
                        return;
                    }

                    p->resolve(n);
                    return;
                }

                p->resolve(uv_write_nwritten(req));
            }
        );
    }));

    co_return co_await task::Cancellable{
        .awaitable = promise.getFuture(),
        .cancel = [&]() -> std::expected<void, std::error_code> {
            Z_EXPECT(uv::expected([&] {
                return uv_cancel(reinterpret_cast<uv_req_t *>(&request));
            }));
            return {};
        }
    };
}

asyncio::task::Task<void, std::error_code> asyncio::Stream::close() {
    const auto handle = mStream.release();

    Promise<void, std::error_code> promise;
    handle->data = &promise;

    uv_close(
        reinterpret_cast<uv_handle_t *>(handle.get()),
        [](auto *h) {
            static_cast<Promise<void, std::error_code> *>(h->data)->resolve();
        }
    );

    co_return co_await promise.getFuture();
}

asyncio::task::Task<void, std::error_code> asyncio::Stream::shutdown() {
    Promise<void, std::error_code> promise;
    uv_shutdown_t request{.data = &promise};

    Z_CO_EXPECT(uv::expected([&] {
        return uv_shutdown(
            &request,
            mStream.raw(),
            [](auto *req, const int status) {
                const auto p = static_cast<Promise<void, std::error_code> *>(req->data);

                if (status < 0) {
                    p->reject(static_cast<uv::Error>(status));
                    return;
                }

                p->resolve();
            }
        );
    }));

    co_return co_await promise.getFuture();
}

std::expected<std::size_t, std::error_code> asyncio::Stream::tryWrite(const std::span<const std::byte> data) {
    return uv::expected([&] {
        uv_buf_t buffer;

        buffer.base = reinterpret_cast<char *>(const_cast<std::byte *>(data.data()));
        buffer.len = static_cast<decltype(uv_buf_t::len)>(
            std::min<std::size_t>(data.size(), std::numeric_limits<decltype(uv_buf_t::len)>::max())
        );

        return uv_try_write(mStream.raw(), &buffer, 1);
    });
}

asyncio::Listener::Listener(std::unique_ptr<Core> core) : mCore{std::move(core)} {
}

std::expected<asyncio::Listener, std::error_code> asyncio::Listener::make(uv::Handle<uv_stream_t> stream) {
    Z_EXPECT(uv::expected([&] {
        return uv_listen(
            stream.raw(),
            256,
            [](auto *handle, const int status) {
                auto &[h, event, error] = *static_cast<Core *>(handle->data);

                if (status < 0)
                    error = static_cast<uv::Error>(status);

                event.set();
            }
        );
    }));

    auto core = std::make_unique<Core>(std::move(stream));
    core->stream->data = core.get();

    return Listener{std::move(core)};
}

// ReSharper disable once CppMemberFunctionMayBeConst
asyncio::task::Task<void, std::error_code> asyncio::Listener::accept(uv_stream_t *stream) {
    while (true) {
        // The listening handle stops after an unrecoverable error, so it stays reported by every call.
        if (mCore->error)
            co_return std::unexpected{*mCore->error};

        const auto result = uv::expected([&] {
            return uv_accept(mCore->stream.raw(), stream);
        });

        if (result)
            co_return {};

        if (const auto &error = result.error(); error != std::errc::resource_unavailable_try_again)
            co_return std::unexpected{error};

        mCore->event.reset();
        Z_CO_EXPECT(co_await mCore->event.wait());
    }
}

asyncio::task::Task<void, std::error_code> asyncio::Listener::close() {
    const auto handle = mCore->stream.release();
    mCore.reset();

    Promise<void, std::error_code> promise;
    handle->data = &promise;

    uv_close(
        reinterpret_cast<uv_handle_t *>(handle.get()),
        [](auto *h) {
            static_cast<Promise<void, std::error_code> *>(h->data)->resolve();
        }
    );

    co_return co_await promise.getFuture();
}
