/* Native C-- -AJ transport. No filesystem scratch files are involved. */
#ifdef _KOS_
#include "tok.h"
#include <conio.h>

namespace {
enum {
    ARG_CAP = 4096, ARG_COUNT = 256, RECORD_CAP = 256 * 1024,
    WAITING = -1, NO_SCRATCH = 43, MAGIC = 0x434d414a
};
struct AJShared {
    unsigned int magic;
    unsigned int argc, argBytes, records;
    volatile int status;
    char args[ARG_CAP];
    char log[RECORD_CAP];
};
AJShared *childState;
char *childArgs[ARG_COUNT + 1];

void *OpenArea(const char *name, unsigned int &size, unsigned int flags)
{
    void *result;
    // SHM_CREATE fails if a name already exists, unlike mkdir on native FAT.
    __asm__ __volatile__("int $0x40" : "=a"(result), "+d"(size)
        : "0"(68), "b"(22), "c"(name), "S"(flags) : "memory", "cc");
    return result;
}

void CloseArea(const char *name)
{
    __asm__ __volatile__("int $0x40" : : "a"(68), "b"(23), "c"(name) : "memory", "cc");
}

unsigned int ThisPid()
{
    char info[1024];
    unsigned int pid;
    int result;
    __asm__ __volatile__("int $0x40" : "=a"(result)
        : "0"(9), "b"(info), "c"(-1) : "memory", "cc");
    if (result < 0) return 0;
    memcpy(&pid, info + 30, sizeof(pid));
    return pid;
}

int Spawn(const char *program, const char *args)
{
    // SF70.7, encoding zero and pointer-based path; x86 fields may be unaligned.
    unsigned char req[25] = {7};
    memcpy(req + 8, &args, 4);
    memcpy(req + 21, &program, 4);
    int pid;
    unsigned int parameter = (unsigned int)req;
    __asm__ __volatile__("int $0x40" : "=a"(pid), "+b"(parameter)
        : "0"(70) : "memory", "cc");
    return pid;
}

void WaitForProcess(int pid)
{
    for (;;) {
        int slot;
        __asm__ __volatile__("int $0x40" : "=a"(slot)
            : "0"(18), "b"(21), "c"(pid) : "memory", "cc");
        if (slot <= 0) return;
        __asm__ __volatile__("int $0x40" : : "a"(5), "b"(2) : "memory", "cc");
    }
}
}

bool AutoJumpKosEnter(int &argc, char **&argv)
{
    static const char prefix[] = "-AJPASS=cmm-aj-";
    if (argc != 2 || strncmp(argv[1], prefix, sizeof(prefix) - 1) != 0) return false;
    const char *name = argv[1] + 8;
    if (strlen(name) >= 31) return false;
    unsigned int size = 0;
    AJShared *state = (AJShared *)OpenArea(name, size, 1); // existing, read/write
    if (!state) return false;
    if (size < sizeof(*state) || state->magic != MAGIC || state->status != WAITING ||
        state->argc < 1 || state->argc > ARG_COUNT || state->argBytes > ARG_CAP ||
        state->records > RECORD_CAP) {
        CloseArea(name);
        return false;
    }
    const char *p = state->args, *end = p + state->argBytes;
    for (unsigned int i = 0; i < state->argc; ++i) {
        const char *next = (const char *)memchr(p, 0, end - p);
        if (!next) {
            CloseArea(name);
            return false;
        }
        // main() edits its argv in place; do not mutate the driver's copy.
        childArgs[i] = strdup(p);
        if (!childArgs[i]) {
            CloseArea(name);
            return false;
        }
        p = next + 1;
    }
    if (p != end) {
        CloseArea(name);
        return false;
    }
    childArgs[state->argc] = NULL;
    argc = state->argc;
    argv = childArgs;
    childState = state;
    autojumpfile = (char *)"native-shared-pass"; // active pass, not a path
    return true;
}

int AutoJumpKosDrive(int argc, char **argv)
{
    unsigned int pid = ThisPid();
    if (pid == 0 || argc < 1 || argc > ARG_COUNT) return -1;
    char name[31];
    AJShared *state = NULL;
    for (unsigned int i = 0; i < 32; ++i) {
        snprintf(name, sizeof(name), "cmm-aj-%08x-%u", pid, i);
        unsigned int size = sizeof(*state);
        state = (AJShared *)OpenArea(name, size, 9); // SHM_CREATE | SHM_WRITE
        if (state) break;
    }
    if (!state) return -1;

    state->magic = MAGIC;
    state->argc = argc;
    state->argBytes = state->records = 0;
    for (int i = 0; i < argc; ++i) {
        size_t n = strlen(argv[i]) + 1;
        if (n > ARG_CAP - state->argBytes) {
            CloseArea(name);
            return -1;
        }
        memcpy(state->args + state->argBytes, argv[i], n);
        state->argBytes += n;
    }

    char arg[40];
    snprintf(arg, sizeof(arg), "-AJPASS=%s", name);
    int code = -1;
    for (int pass = 0; pass < 16; ++pass) {
        unsigned int before = state->records;
        state->status = WAITING;
        int child = Spawn(argv[0], arg);
        if (child <= 0) break;
        WaitForProcess(child);
        int status = state->status;
        if (status == E_AUTOJUMP_RETRY && state->records > before &&
            state->records <= RECORD_CAP) continue;
        if (status >= 0 && status < E_AUTOJUMP_RETRY) code = status;
        break;
    }
    CloseArea(name);
    if (code >= 0) con_exit(1); // keep only the final pass's native report
    return code;
}

bool AutoJumpKosRecord(int tok, unsigned int line, const char *file)
{
    if (!childState || childState->records > RECORD_CAP) return false;
    unsigned int pos = childState->records;
    size_t n = strlen(file) + 1;
    if (RECORD_CAP - pos < sizeof(tok) + sizeof(line) ||
        n > RECORD_CAP - pos - sizeof(tok) - sizeof(line)) return false;
    char *p = childState->log + pos;
    memcpy(p, &tok, sizeof(tok));
    memcpy(p + sizeof(tok), &line, sizeof(line));
    memcpy(p + sizeof(tok) + sizeof(line), file, n);
    childState->records = pos + sizeof(tok) + sizeof(line) + n;
    return true;
}

bool AutoJumpKosLoad(void (*add)(int, unsigned int, const char *))
{
    if (!childState || childState->records > RECORD_CAP) return false;
    const char *p = childState->log, *end = p + childState->records;
    while (p < end) {
        int tok;
        unsigned int line;
        if ((size_t)(end - p) < sizeof(tok) + sizeof(line) + 1) return false;
        memcpy(&tok, p, sizeof(tok));
        memcpy(&line, p + sizeof(tok), sizeof(line));
        p += sizeof(tok) + sizeof(line);
        const char *next = (const char *)memchr(p, 0, end - p);
        if (!next) return false;
        add(tok, line, p);
        p = next + 1;
    }
    return true;
}

void AutoJumpKosExit(int code)
{
    if (!childState) return;
    fflush(stdout);
    childState->status = code;
    if (code == E_AUTOJUMP_RETRY || code == NO_SCRATCH) con_exit(1);
    // The final pass leaves its report in the normal KolibriOS console.
}
#endif
