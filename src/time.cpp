#include <asyncio/time.h>

asyncio::task::Task<void, std::error_code> asyncio::sleep(const std::chrono::milliseconds ms) {
    assert(ms >= std::chrono::milliseconds::zero());

    auto ptr = std::make_unique<uv_timer_t>();

    co_await error::guard(uv::expected([&] {
        return uv_timer_init(getEventLoop()->raw(), ptr.get());
    }));

    uv::Handle timer{std::move(ptr)};

    Promise<void, std::error_code> promise;
    timer->data = &promise;

    co_await error::guard(uv::expected([&] {
        return uv_timer_start(
            timer.raw(),
            [](auto *handle) {
                zero::error::guard(uv::expected([&] {
                    return uv_timer_stop(handle);
                }));
                static_cast<Promise<void, std::error_code> *>(handle->data)->resolve();
            },
            ms.count(),
            0
        );
    }));

    co_return co_await task::Cancellable{
        .awaitable = promise.getFuture(),
        .cancel = [&]() -> std::expected<void, std::error_code> {
            if (promise.isFulfilled())
                return std::unexpected{task::Error::CancellationTooLate};

            zero::error::guard(uv::expected([&] {
                return uv_timer_stop(timer.raw());
            }));

            promise.reject(task::Error::Cancelled);
            return {};
        }
    };
}

Z_DEFINE_ERROR_CATEGORY_INSTANCE(asyncio::TimeoutError)
