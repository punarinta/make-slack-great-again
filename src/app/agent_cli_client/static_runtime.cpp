// Replacements for parts of the C++ runtime, compiled only into the Linux
// msga-slack that links libstdc++.a statically (see CMakeLists.txt).
//
// MSGA is built with -fno-exceptions -fno-rtti, so nothing can catch. The
// static libstdc++ still links the code that reports and unwinds exceptions.
// The definitions here take its place and stop instead, which is what an
// exception without a handler does anyway.

#include <cstdlib>

namespace __gnu_cxx {

// The default terminate handler prints the exception's demangled type, which
// links the whole demangler.
void __verbose_terminate_handler() {
    std::abort();
}

} // namespace __gnu_cxx
