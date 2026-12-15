#include <asyncio/event_loop.h>
#include <asyncio/error.h>
#include <asyncio/task.h>

thread_local std::weak_ptr<asyncio::EventLoop> threadEventLoop;

asyncio::EventLoop::EventLoop(
    std::unique_ptr<uv_loop_t, void(*)(uv_loop_t *)> loop,
    std::unique_ptr<TaskQueue> taskQueue
) : mLoop{std::move(loop)}, mTaskQueue{std::move(taskQueue)} {
}

asyncio::EventLoop::~EventLoop() {
    mTaskQueue.reset();

    for (const auto &callback: std::exchange(mDestroyCallbacks, {}))
        callback();

    while (true) {
        if (uv_run(mLoop.get(), UV_RUN_DEFAULT) == 0)
            break;
    }
}

uv_loop_t *asyncio::EventLoop::raw() {
    return mLoop.get();
}

const uv_loop_t *asyncio::EventLoop::raw() const {
    return mLoop.get();
}

void asyncio::EventLoop::onDestroy(std::function<void()> callback) {
    mDestroyCallbacks.push_back(std::move(callback));
}

std::shared_ptr<asyncio::EventLoop> asyncio::EventLoop::make() {
    auto ptr = std::make_unique<uv_loop_t>();

    zero::error::guard(uv::expected([&] {
        return uv_loop_init(ptr.get());
    }));

    std::unique_ptr<uv_loop_t, void (*)(uv_loop_t *)> loop{
        ptr.release(),
        [](uv_loop_t *p) {
            zero::error::guard(uv::expected([&] {
                return uv_loop_close(p);
            }));
            delete p;
        }
    };

    auto async = std::make_unique<uv_async_t>();

    zero::error::guard(uv::expected([&] {
        return uv_async_init(
            loop.get(),
            async.get(),
            [](auto *handle) {
                auto &[h, mutex, queue] = *static_cast<TaskQueue *>(handle->data);

                // Run only the tasks queued before this callback, so tasks that keep posting each other cannot starve
                // timers and I/O. libuv clears the pending flag before calling us, so tasks posted meanwhile send
                // again and run in the next loop iteration.
                std::queue<std::function<void()>> tasks;

                {
                    const std::lock_guard guard{mutex};
                    tasks.swap(queue);
                }

                while (!tasks.empty()) {
                    const auto function = std::move(tasks.front());
                    tasks.pop();
                    function();
                }
            }
        );
    }));

    auto taskQueue = std::make_unique<TaskQueue>(uv::Handle{std::move(async)});
    taskQueue->async->data = taskQueue.get();

    return std::make_shared<EventLoop>(std::move(loop), std::move(taskQueue));
}

// ReSharper disable once CppMemberFunctionMayBeConst
void asyncio::EventLoop::post(std::function<void()> f) {
    const std::lock_guard guard{mTaskQueue->mutex};
    mTaskQueue->queue.push(std::move(f));

    zero::error::guard(uv::expected([this] {
        return uv_async_send(mTaskQueue->async.raw());
    }));
}

// ReSharper disable once CppMemberFunctionMayBeConst
void asyncio::EventLoop::stop() {
    uv_stop(mLoop.get());
}

// ReSharper disable once CppMemberFunctionMayBeConst
void asyncio::EventLoop::run() {
    zero::error::guard(uv::expected([this] {
        return uv_run(mLoop.get(), UV_RUN_DEFAULT);
    }));
}

std::shared_ptr<asyncio::EventLoop> asyncio::getEventLoop() {
    if (threadEventLoop.expired())
        return nullptr;

    return threadEventLoop.lock();
}

void asyncio::setEventLoop(const std::weak_ptr<EventLoop> &eventLoop) {
    threadEventLoop = eventLoop;
}

asyncio::task::Task<void, std::error_code> asyncio::reschedule() {
    auto ptr = std::make_unique<uv_idle_t>();

    co_await error::guard(uv::expected([&] {
        return uv_idle_init(getEventLoop()->raw(), ptr.get());
    }));

    uv::Handle idle{std::move(ptr)};

    Promise<void, std::error_code> promise;
    idle->data = &promise;

    co_await error::guard(uv::expected([&] {
        return uv_idle_start(
            idle.raw(),
            [](auto *handle) {
                zero::error::guard(uv::expected([&] {
                    return uv_idle_stop(handle);
                }));
                static_cast<Promise<void, std::error_code> *>(handle->data)->resolve();
            }
        );
    }));

    co_return co_await task::Cancellable{
        .awaitable = promise.getFuture(),
        .cancel = [&]() -> std::expected<void, std::error_code> {
            if (promise.isFulfilled())
                return std::unexpected{task::Error::CancellationTooLate};

            zero::error::guard(uv::expected([&] {
                return uv_idle_stop(idle.raw());
            }));

            promise.reject(task::Error::Cancelled);
            return {};
        }
    };
}
