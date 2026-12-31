// Logos stdlib — libc functions the stdlib calls that Bionic gained after the
// Android API level a target names (ADR 0068). Each is weak, so the C
// library's own wins where it has one (a static link, a newer API level).
#if defined(__ANDROID__)
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

#if __ANDROID_API__ < 31
// std.process (Child::pidfd). Bionic: API 31. The kernel: Linux 5.3.
__attribute__((weak)) int pidfd_open(pid_t pid, unsigned int flags) {
    return (int)syscall(__NR_pidfd_open, pid, flags);
}
#endif
#endif
