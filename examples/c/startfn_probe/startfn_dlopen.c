/* startfn_dlopen - a position-independent main module that loads the library
 * package its argument names with dlopen (tests/test_start_function.py). A
 * library whose start function returns is loaded, and the line it prints
 * shows what the start function stored and what the library's constructor
 * saw of it; a start function that traps ends this process. */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>

int main(int argc, char** argv) {
    if (argc < 2) {
        printf("[startfn] usage: startfn_dlopen <library>\n");
        return 2;
    }
    void* lib = dlopen(argv[1], RTLD_NOW);
    if (!lib) {
        const char* why = dlerror();
        printf("[startfn] dlopen %s failed: %s\n", argv[1], why ? why : "(no error)");
        return 1;
    }
    int32_t (*started)(void) = (int32_t (*)(void))dlsym(lib, "startfn_lib_started");
    int32_t (*ctor_saw)(void) = (int32_t (*)(void))dlsym(lib, "startfn_lib_ctor_saw");
    if (!started || !ctor_saw) {
        printf("[startfn] dlsym failed\n");
        return 1;
    }
    printf("[startfn] dlopen ran start %d, constructor saw %d\n", (int)started(), (int)ctor_saw());
    return 0;
}
