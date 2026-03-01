/*
 * ptrace_stub.c — Stub out ptrace for anti-debug checks
 * Some games call ptrace(PTRACE_TRACEME) as anti-piracy.
 * Under QEMU user-mode this fails; we return success.
 */
#include <sys/types.h>

long ptrace(int request, ...) {
    (void)request;
    return 0;
}
