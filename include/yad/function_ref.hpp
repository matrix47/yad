#pragma once

#include <memory>
#include <type_traits>
#include <utility>

namespace yad {

// A non-owning reference to a callable, for callbacks run before the call that takes them returns.
// Unlike std::function it never allocates (a lambda with a few captures does not fit
// std::function's small buffer).
template <typename Sig>
class FunctionRef;

template <typename R, typename... Args>
class FunctionRef<R(Args...)> {
public:
    FunctionRef() = default;
    template <typename F, typename = std::enable_if_t<!std::is_same_v<std::decay_t<F>, FunctionRef> &&
                                                      std::is_invocable_r_v<R, F &, Args...>>>
    FunctionRef(F &&f)  // NOLINT: implicit, like std::function
        : obj_(const_cast<void *>(static_cast<const void *>(std::addressof(f)))),
          call_([](void *obj, Args... args) -> R {
              return (*static_cast<std::remove_reference_t<F> *>(obj))(std::forward<Args>(args)...);
          }) {}

    explicit operator bool() const { return call_ != nullptr; }
    R operator()(Args... args) const { return call_(obj_, std::forward<Args>(args)...); }

private:
    void *obj_ = nullptr;
    R (*call_)(void *, Args...) = nullptr;
};

}  // namespace yad
