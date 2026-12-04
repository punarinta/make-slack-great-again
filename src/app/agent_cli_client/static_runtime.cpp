// Replacements for parts of the C++ runtime, compiled only into the Linux
// msga-slack that links libstdc++.a statically (see CMakeLists.txt).
//
// MSGA is built with -fno-exceptions -fno-rtti, so nothing can catch. The
// static libstdc++ still links the code that reports and unwinds exceptions.
// The definitions here take its place: where the library would throw, they
// print one line and stop, which is what an exception without a handler does
// anyway.

#include <cstdlib>
#include <cstring>
#include <cxxabi.h>
#include <new>
#include <sched.h>
#include <unistd.h>

namespace {

void put(const char *text) {
    if (::write(STDERR_FILENO, text, std::strlen(text)) < 0) {
        // Nothing more can be done about a closed stderr.
    }
}

[[noreturn]] void fail(const char *what, const char *detail = nullptr) {
    put("msga-slack: fatal: ");
    put(what);
    if (detail) {
        put(": ");
        put(detail);
    }
    put("\n");
    std::abort();
}

} // namespace

namespace __gnu_cxx {

// The default terminate handler prints the exception's demangled type, which
// links the whole demangler.
void __verbose_terminate_handler() {
    std::abort();
}

} // namespace __gnu_cxx

// The functions libstdc++ headers call to throw.
namespace std {

void __throw_bad_alloc() {
    fail("out of memory");
}
void __throw_bad_array_new_length() {
    fail("array too large");
}
void __throw_bad_function_call() {
    fail("call of an empty std::function");
}
void __throw_length_error(const char *where) {
    fail("length error", where);
}
void __throw_logic_error(const char *where) {
    fail("logic error", where);
}
void __throw_out_of_range(const char *where) {
    fail("out of range", where);
}
void __throw_out_of_range_fmt(const char *where, ...) {
    fail("out of range", where);
}
void __glibcxx_assert_fail(const char *, int, const char *, const char *condition) noexcept {
    fail("library assertion failed", condition);
}

} // namespace std

// The library's operator new throws std::bad_alloc when malloc fails.
void *operator new(std::size_t size) {
    if (void *memory = std::malloc(size ? size : 1))
        return memory;
    fail("out of memory");
}
void *operator new(std::size_t size, const std::nothrow_t &) noexcept {
    return std::malloc(size ? size : 1);
}
void *operator new[](std::size_t size) {
    return operator new(size);
}
void *operator new[](std::size_t size, const std::nothrow_t &tag) noexcept {
    return operator new(size, tag);
}
void operator delete(void *memory) noexcept {
    std::free(memory);
}
void operator delete(void *memory, std::size_t) noexcept {
    std::free(memory);
}
void operator delete[](void *memory) noexcept {
    std::free(memory);
}
void operator delete[](void *memory, std::size_t) noexcept {
    std::free(memory);
}

// Guards of function-local statics. The library's version reports a failed or
// recursive initialisation by throwing. Byte 0 is the "initialised" flag the
// compiler tests inline (Itanium C++ ABI); byte 1 is the lock held while the
// initialiser runs. The client starts no threads, so the lock is never
// contended; a waiter just yields. A recursive initialisation, which is
// undefined behaviour, would wait forever.
extern "C" {

int __cxa_guard_acquire(__cxxabiv1::__guard *guard) {
    auto *bytes = reinterpret_cast<unsigned char *>(guard);
    for (;;) {
        if (__atomic_load_n(&bytes[0], __ATOMIC_ACQUIRE))
            return 0;
        if (!__atomic_exchange_n(&bytes[1], 1, __ATOMIC_ACQUIRE)) {
            if (!__atomic_load_n(&bytes[0], __ATOMIC_ACQUIRE))
                return 1;
            __atomic_store_n(&bytes[1], 0, __ATOMIC_RELEASE);
            return 0;
        }
        sched_yield();
    }
}

void __cxa_guard_release(__cxxabiv1::__guard *guard) noexcept {
    auto *bytes = reinterpret_cast<unsigned char *>(guard);
    __atomic_store_n(&bytes[0], 1, __ATOMIC_RELEASE);
    __atomic_store_n(&bytes[1], 0, __ATOMIC_RELEASE);
}

void __cxa_guard_abort(__cxxabiv1::__guard *guard) noexcept {
    __atomic_store_n(&reinterpret_cast<unsigned char *>(guard)[1], 0, __ATOMIC_RELEASE);
}

} // extern "C"

// libstdc++.a's own string code is compiled with exceptions: its cleanup
// paths name the personality routine and the catch and resume entry points.
// The library versions of these bring in the DWARF unwinder (about 35 KB) and
// an exception memory pool allocated at every start. Nothing in this program
// can raise an exception (the unwinder's raise function is not linked at
// all), so none of these can run.
extern "C" {

int __gxx_personality_v0(...) {
    fail("C++ exception");
}
void *__cxa_begin_catch(void *) noexcept {
    fail("C++ exception");
}
void __cxa_end_catch() {
    fail("C++ exception");
}
void __cxa_rethrow() {
    fail("C++ exception");
}
void _Unwind_Resume(void *) {
    fail("C++ exception");
}

} // extern "C"
