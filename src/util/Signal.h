#pragma once

#include <AUI/Thread/AFuture.h>
#include <AUI/Common/AOptional.h>

/**
 * @brief A future that is resolved manually: an AFuture paired with its resolver.
 * @details
 * AFuture has no public default constructor and cannot be resolved by the consumer, so a result that is supplied by
 * somebody else (an event handler, another worker) needs both sides at hand. Await or subscribe on `future`, supply
 * the result with `resolve()`.
 *
 * The first `resolve()` wins, the later ones are ignored. To reuse it, assign a new `ManualFuture::create()`.
 */
template <typename T = void>
struct ManualFuture {
    AFuture<T> future;
    typename AFuture<T>::Resolver resolver;

    [[nodiscard]]
    static ManualFuture create() {
        AOptional<typename AFuture<T>::Resolver> resolver;
        auto future = AFuture<T>::create([&](typename AFuture<T>::Resolver r) { resolver = std::move(r); });
        return { .future = std::move(future), .resolver = std::move(*resolver) };
    }

    template <typename... Args>
    void resolve(Args&&... args) const noexcept {
        resolver.supplyValue(std::forward<Args>(args)...);
    }

    [[nodiscard]]
    bool isResolved() const noexcept {
        return future.hasValue();
    }
};

/**
 * @brief A one-shot event: a ManualFuture without a value.
 */
using Signal = ManualFuture<>;
