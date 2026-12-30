// Built with -march=x86-64 so that it can run on any 64-bit PC, unlike the AVX2 codec code it protects.
// DLL: loading fails cleanly, so Explorer keeps running. CLI: prints a message and exits with code 3.
#include <windows.h>

static bool cpu_ok() {
    __builtin_cpu_init();
#if defined(CODEC_NEEDS_AVX512)
    if (!__builtin_cpu_supports("avx512f") || !__builtin_cpu_supports("avx512bw") ||
        !__builtin_cpu_supports("avx512vl") || !__builtin_cpu_supports("avx512dq")) return false;
#endif
    return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma") &&
           __builtin_cpu_supports("bmi") && __builtin_cpu_supports("bmi2");
}

#if defined(CODEC_CPU_CHECK_DLL)
extern "C" BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    return (reason != DLL_PROCESS_ATTACH || cpu_ok()) ? TRUE : FALSE;
}
#else
__attribute__((constructor(101))) static void check_cpu_before_main() {
    if (cpu_ok()) return;
    static const char msg[] = "codec_cli: this build does not support your CPU (it needs AVX2, or AVX-512 "
                              "for a -Native build). Build from source with cmake -DPORTABLE=ON.\r\n";
    DWORD n = 0;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), msg, sizeof(msg) - 1, &n, nullptr);
    ExitProcess(3);
}
#endif
