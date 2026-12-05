// prim::Fn — the stored callback type, in place of std::function.
//
// libstdc++'s std::function keeps a "manager" per stored lambda type that
// clones, moves, destroys and answers target() queries. Fn keeps only an
// invoker, plus a deleter for lambdas that live on the heap:
//   - a lambda of up to two pointers that is trivially copyable (the usual
//     [this] or [this, id]) is stored inline: no heap, no deleter, copied
//     and moved as plain bytes;
//   - anything else is boxed once on the heap with a reference count.
//     Copying an Fn shares the box (one increment, no per-type code), so the
//     common "copy the callback, then call the copy: it may destroy its
//     owner" stays cheap. Copies share a mutable lambda's state.
//
// prim::FnRef is the non-owning counterpart for a parameter that is only
// called before the function returns: two pointers, nothing allocated.
// Never store one.
#pragma once

#include <cstddef>
#include <cstring>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

namespace prim {

namespace fn_detail {
// The reference count sits first in every box. Atomic: a callback may be
// copied on a worker thread and dropped on the UI thread.
inline void addRef(void *box) {
    __atomic_add_fetch(static_cast<unsigned *>(box), 1, __ATOMIC_RELAXED);
}
inline bool release(void *box) {
    return __atomic_sub_fetch(static_cast<unsigned *>(box), 1, __ATOMIC_ACQ_REL) == 0;
}
template <class F>
struct Box {
    unsigned refs = 1;
    F        f;
};
} // namespace fn_detail

template <class Sig>
class Fn;

template <class R, class... A>
class Fn<R(A...)> {
    using Call = R (*)(void *, A &&...);
    using Drop = void (*)(void *);

    template <class F>
    static constexpr bool inlined =
        sizeof(F) <= 2 * sizeof(void *) && alignof(F) <= alignof(void *) &&
        std::is_trivially_copyable_v<F>;

    template <class F>
    static R callInline(void *p, A &&...a) {
        return (*static_cast<F *>(p))(std::forward<A>(a)...);
    }
    template <class F>
    static R callBoxed(void *p, A &&...a) {
        return (*static_cast<fn_detail::Box<F> **>(p))->f(std::forward<A>(a)...);
    }
    template <class F>
    static void dropBoxed(void *box) {
        delete static_cast<fn_detail::Box<F> *>(box);
    }

public:
    Fn() = default;
    Fn(std::nullptr_t) {}

    template <class G, class F = std::decay_t<G>>
        requires(!std::is_same_v<F, Fn> && std::is_invocable_r_v<R, F &, A...>)
    Fn(G &&g) {
        if constexpr (std::is_pointer_v<F> || std::is_member_pointer_v<F>) {
            if (!g)
                return;
        }
        if constexpr (inlined<F>) {
            ::new (static_cast<void *>(_buf)) F(std::forward<G>(g));
            _call = &callInline<F>;
        } else {
            auto *box = new fn_detail::Box<F>{1, F(std::forward<G>(g))};
            std::memcpy(_buf, &box, sizeof box);
            _call = &callBoxed<F>;
            _drop = &dropBoxed<F>;
        }
    }

    Fn(const Fn &o) {
        copyFrom(o);
        if (_drop)
            fn_detail::addRef(box());
    }
    Fn(Fn &&o) noexcept {
        copyFrom(o);
        o._call = nullptr;
        o._drop = nullptr;
    }
    Fn &operator=(const Fn &o) {
        if (this != &o) {
            if (o._drop)
                fn_detail::addRef(o.box());
            reset();
            copyFrom(o);
        }
        return *this;
    }
    Fn &operator=(Fn &&o) noexcept {
        if (this != &o) {
            reset();
            copyFrom(o);
            o._call = nullptr;
            o._drop = nullptr;
        }
        return *this;
    }
    Fn &operator=(std::nullptr_t) {
        reset();
        return *this;
    }
    ~Fn() { reset(); }

    explicit    operator bool() const { return _call != nullptr; }
    friend bool operator==(const Fn &f, std::nullptr_t) { return !f._call; }

    R operator()(A... a) const { return _call(_buf, std::forward<A>(a)...); }

private:
    void *box() const {
        void *b;
        std::memcpy(&b, _buf, sizeof b);
        return b;
    }
    void reset() {
        if (_drop && fn_detail::release(box()))
            _drop(box());
        _call = nullptr;
        _drop = nullptr;
    }
    // Both storage forms copy as bytes: the inline lambda is trivially
    // copyable, the boxed one is a pointer.
    void copyFrom(const Fn &o) {
        std::memcpy(_buf, o._buf, sizeof _buf);
        _call = o._call;
        _drop = o._drop;
    }

    alignas(void *) mutable unsigned char _buf[2 * sizeof(void *)];
    Call _call = nullptr;
    Drop _drop = nullptr;
};

template <class Sig>
class FnRef;

template <class R, class... A>
class FnRef<R(A...)> {
    template <class F>
    static R callRef(void *p, A &&...a) {
        return (*static_cast<F *>(p))(std::forward<A>(a)...);
    }
    // A plain function: the pointer itself rides in _obj.
    template <class F>
    static R callFunction(void *p, A &&...a) {
        return reinterpret_cast<F *>(p)(std::forward<A>(a)...);
    }

public:
    template <class G, class F = std::remove_reference_t<G>>
        requires(!std::is_same_v<std::remove_cv_t<F>, FnRef> && std::is_invocable_r_v<R, F &, A...>)
    FnRef(G &&g) {
        if constexpr (std::is_function_v<F>) {
            _obj  = reinterpret_cast<void *>(&g);
            _call = &callFunction<F>;
        } else if constexpr (std::is_pointer_v<F> && std::is_function_v<std::remove_pointer_t<F>>) {
            _obj  = reinterpret_cast<void *>(g);
            _call = &callFunction<std::remove_pointer_t<F>>;
        } else {
            _obj  = const_cast<void *>(static_cast<const void *>(std::addressof(g)));
            _call = &callRef<std::remove_cv_t<F>>;
        }
    }

    R operator()(A... a) const { return _call(_obj, std::forward<A>(a)...); }

private:
    void *_obj;
    R (*_call)(void *, A &&...);
};

} // namespace prim
