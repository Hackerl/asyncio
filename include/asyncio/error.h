#ifndef ASYNCIO_ERROR_H
#define ASYNCIO_ERROR_H

#include "task.h"
#include <fmt/std.h>

namespace asyncio::error {
    template<std::derived_from<std::exception> T>
    class StacktraceError final : public T {
    public:
        template<typename... Args>
        explicit StacktraceError(const std::vector<std::source_location> &stacktrace, Args &&... args)
            : T{std::forward<Args>(args)...},
              mMessage{fmt::format("{} {}", T::what(), to_string(fmt::join(stacktrace | std::views::drop(1), "\n")))} {
        }

        // Although this is a coroutine, the arguments are taken by reference. This is safe because
        // nearly every call is `throw co_await StacktraceError::make(...)`, so the arguments live
        // until the end of the full expression, which outlasts the coroutine. No dangling reference.
        template<typename... Args>
        static task::Task<StacktraceError> make(Args &&... args) {
            co_return StacktraceError{co_await task::backtrace, std::forward<Args>(args)...};
        }

        [[nodiscard]] const char *what() const noexcept override {
            return mMessage.c_str();
        }

    private:
        std::string mMessage;
    };

    // Although this is a coroutine, the context arguments are taken by reference. The values are only
    // formatted on the error path, so copying them on every call would be wasted work. The caller must
    // keep them alive until the guard task completes. Temporaries are safe in `co_await guard(...)`,
    // but not when the task is stored first, as in `auto t = guard(op(), "k", f());`.
    template<typename T, std::convertible_to<std::error_code> E, typename... Args>
    task::Task<T> guard(std::expected<T, E> expected, Args &&... args) {
        if (!expected) {
            if constexpr (sizeof...(args) > 0)
                throw co_await StacktraceError<zero::error::ErrorWithContext<std::system_error>>::make(
                    zero::error::ErrorWithContext<std::system_error>{expected.error()}.with(std::forward<Args>(args)...)
                );
            else
                throw co_await StacktraceError<std::system_error>::make(expected.error());
        }

        if constexpr (std::is_void_v<T>)
            co_return;
        else
            co_return *std::move(expected);
    }

    // Context arguments are taken by reference for the same reason as the overload above.
    template<typename T, std::convertible_to<std::error_code> E, typename... Args>
    task::Task<T> guard(task::Task<T, E> task, Args &&... args) {
        auto result = co_await task;

        if (!result) {
            if constexpr (sizeof...(args) > 0)
                throw co_await StacktraceError<zero::error::ErrorWithContext<std::system_error>>::make(
                    zero::error::ErrorWithContext<std::system_error>{result.error()}.with(std::forward<Args>(args)...)
                );
            else
                throw co_await StacktraceError<std::system_error>::make(result.error());
        }

        if constexpr (std::is_void_v<T>)
            co_return;
        else
            co_return *std::move(result);
    }

    template<typename T>
    task::Task<std::expected<T, std::exception_ptr>>
    capture(task::Task<T> task) {
        try {
            if constexpr (std::is_void_v<T>) {
                co_await task;
                co_return {};
            }
            else {
                co_return co_await task;
            }
        }
        catch (const std::exception &) {
            co_return std::unexpected{std::current_exception()};
        }
    }
}

#endif //ASYNCIO_ERROR_H
