// The resolver behind the stubs of src/tools/lazy_libs.cmake (x86-64 ELF):
// the first call of a library function arrives here, the library is loaded,
// and the stub's pointer is set to the function for every later call.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>

extern "C" {

extern const char msga_lazy_sonames[] __attribute__((visibility("hidden")));

struct MsgaLazyRecord {
    void    *target; // what the stub jumps through
    uint32_t library;
    char     name[1];
};

__attribute__((visibility("hidden"), used)) void *msga_lazy_bind(MsgaLazyRecord *record) {
    const char *soname = msga_lazy_sonames;
    for (uint32_t i = 0; i < record->library; ++i)
        soname += std::strlen(soname) + 1;
    // A repeated dlopen() returns the loaded library.
    void *library  = dlopen(soname, RTLD_NOW | RTLD_LOCAL);
    void *function = library ? dlsym(library, record->name) : nullptr;
    if (!function) {
        std::fprintf(stderr, "msga: %s: %s\n", record->name, dlerror());
        std::abort();
    }
    __atomic_store_n(&record->target, function, __ATOMIC_RELEASE);
    return function;
}

} // extern "C"

// Entered by a jump from a stub with the record in %r11 and the caller's
// arguments in place: keep every argument register, bind, restore, go on.
__asm__(R"(
    .text
    .hidden msga_lazy_enter
    .globl msga_lazy_enter
    .type msga_lazy_enter,%function
msga_lazy_enter:
    push %rbp
    mov %rsp, %rbp
    push %rdi
    push %rsi
    push %rdx
    push %rcx
    push %r8
    push %r9
    push %rax
    push %r10
    sub $128, %rsp
    movdqu %xmm0, 0(%rsp)
    movdqu %xmm1, 16(%rsp)
    movdqu %xmm2, 32(%rsp)
    movdqu %xmm3, 48(%rsp)
    movdqu %xmm4, 64(%rsp)
    movdqu %xmm5, 80(%rsp)
    movdqu %xmm6, 96(%rsp)
    movdqu %xmm7, 112(%rsp)
    mov %r11, %rdi
    call msga_lazy_bind
    mov %rax, %r11
    movdqu 0(%rsp), %xmm0
    movdqu 16(%rsp), %xmm1
    movdqu 32(%rsp), %xmm2
    movdqu 48(%rsp), %xmm3
    movdqu 64(%rsp), %xmm4
    movdqu 80(%rsp), %xmm5
    movdqu 96(%rsp), %xmm6
    movdqu 112(%rsp), %xmm7
    add $128, %rsp
    pop %r10
    pop %rax
    pop %r9
    pop %r8
    pop %rcx
    pop %rdx
    pop %rsi
    pop %rdi
    pop %rbp
    jmp *%r11
    .size msga_lazy_enter, .-msga_lazy_enter
)");
