#pragma once
#include <chrono>
#include <memory>
#include <semaphore>
#include <utility>

namespace Common {
// Callbacks can borrow the caller's stack. A timeout is only a wake-up
// opportunity, never permission to release the caller or replay the work.
class UrgentCompletion {
    std::shared_ptr<std::binary_semaphore> done = std::make_shared<std::binary_semaphore>(0);
public:
    template<class F> auto Bind(F&& f) const {
        return [signal = done, operation = std::forward<F>(f)]() mutable {
            operation();
            signal->release();
        };
    }
    template<class Wake> void Wait(Wake wake, std::chrono::milliseconds delay = std::chrono::milliseconds(32)) const {
        while (!done->try_acquire_for(delay)) wake();
    }
};
}
