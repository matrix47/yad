#pragma once

#include <cstddef>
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
    FunctionRef(std::nullptr_t) {}  // NOLINT: implicit
    // A plain function (null: an empty reference).
    FunctionRef(R (*fn)(Args...))  // NOLINT: implicit
        : obj_(reinterpret_cast<void *>(fn)),
          call_(fn ? [](void *obj, Args... args) -> R {
              return reinterpret_cast<R (*)(Args...)>(obj)(std::forward<Args>(args)...);
          } : nullptr) {}
    // A lambda or other callable object, which must outlive this reference.
    template <typename F,
              typename = std::enable_if_t<!std::is_same_v<std::decay_t<F>, FunctionRef> &&
                                          !std::is_pointer_v<std::decay_t<F>> &&
                                          std::is_invocable_r_v<R, F &, Args...>>>
    FunctionRef(F &&f)  // NOLINT: implicit, like std::function
        : obj_(const_cast<void *>(static_cast<const void *>(std::addressof(f)))),
          call_([](void *obj, Args... args) -> R {
              auto &fn = *static_cast<std::remove_reference_t<F> *>(obj);
              if constexpr (std::is_void_v<R>) {
                  fn(std::forward<Args>(args)...);  // a result, if any, is dropped
              } else {
                  return fn(std::forward<Args>(args)...);
              }
          }) {}

    explicit operator bool() const { return call_ != nullptr; }
    R operator()(Args... args) const { return call_(obj_, std::forward<Args>(args)...); }

private:
    void *obj_ = nullptr;
    R (*call_)(void *, Args...) = nullptr;
};

}  // namespace yad
