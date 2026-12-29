/*
 * crash_report.c - writes a native crash into runtime.log before Android's own handler runs.
 *
 * Some phones encrypt or hide the system log, so an exported log would end without a reason.
 * Runs inside a signal handler: no allocations, no ol_log (its lock may be held) and no dladdr
 * (the linker's lock may be held). Libraries are looked up in /proc/self/maps instead. Memory is
 * read with process_vm_readv, which returns an error for a bad address.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ol.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <unistd.h>

#define MAX_FRAMES 24
#define MAX_GUEST_FRAMES 16

static const struct { int sig; const char *name; } g_signals[] = {
    { SIGSEGV, "SIGSEGV" }, { SIGBUS, "SIGBUS" }, { SIGABRT, "SIGABRT" }, { SIGILL, "SIGILL" },
    { SIGFPE, "SIGFPE" }, { SIGTRAP, "SIGTRAP" }, { SIGSYS, "SIGSYS" },
};
#define N_SIGNALS ((int)(sizeof g_signals / sizeof g_signals[0]))

static struct sigaction g_old[N_SIGNALS];
static int g_fd = -1;
static atomic_flag g_reported = ATOMIC_FLAG_INIT;
/* Static: the alternate signal stack is small. Only one thread gets past g_reported. */
static char g_line[512], g_maps[4096], g_entry[512];

static void put(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void put(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(g_line, sizeof g_line, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof g_line - 1) n = sizeof g_line - 1;
    if (n > 0) (void)!write(g_fd, g_line, (size_t)n);
}

static int read_mem(uint64_t addr, void *out, size_t n)
{
    struct iovec to = { out, n }, from = { (void *)(uintptr_t)addr, n };
    return process_vm_readv(getpid(), &to, 1, &from, 1, 0) == (ssize_t)n;
}

static uint64_t hex(const char **s)
{
    uint64_t v = 0;
    for (;; (*s)++) {
        char c = **s;
        if (c >= '0' && c <= '9') v = v << 4 | (uint64_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v = v << 4 | (uint64_t)(c - 'a' + 10);
        else return v;
    }
}

/* One line of /proc/self/maps: "start-end perms offset dev inode   path". */
static int match_entry(const char *what, uint64_t pc)
{
    const char *s = g_entry;
    uint64_t lo = hex(&s);
    if (*s++ != '-') return 0;
    uint64_t hi = hex(&s);
    if (pc < lo || pc >= hi) return 0;
    while (*s == ' ') s++;
    while (*s && *s != ' ') s++;
    while (*s == ' ') s++;
    uint64_t file_off = hex(&s);
    const char *path = strchr(s, '/');
    if (!path) path = strchr(s, '[');
    const char *base = path && *path == '/' ? strrchr(path, '/') + 1 : path;
    put("[crash]   %s %#llx %s+%#llx\n", what, (unsigned long long)pc, base ? base : "generated code",
        (unsigned long long)(pc - lo + (path && *path == '/' ? file_off : 0)));
    return 1;
}

static void put_code(const char *what, uint64_t pc)
{
    uint64_t guest_off = 0;
    const char *guest = NULL;
    if (ol_guest_module(pc, &guest, &guest_off)) {
        put("[crash]   %s %#llx game code %s+%#llx\n", what, (unsigned long long)pc, guest,
            (unsigned long long)guest_off);
        return;
    }
    int fd = (int)syscall(__NR_openat, AT_FDCWD, "/proc/self/maps", O_RDONLY | O_CLOEXEC, 0);
    int found = 0;
    size_t len = 0;
    ssize_t n;
    while (fd >= 0 && !found && (n = read(fd, g_maps, sizeof g_maps)) > 0) {
        for (ssize_t i = 0; i < n && !found; i++) {
            if (g_maps[i] == '\n') {
                g_entry[len] = 0;
                len = 0;
                found = match_entry(what, pc);
            } else if (len < sizeof g_entry - 1) {
                g_entry[len++] = g_maps[i];
            }
        }
    }
    if (fd >= 0) close(fd);
    if (!found) put("[crash]   %s %#llx (not mapped)\n", what, (unsigned long long)pc);
}

static void report(int sig, const siginfo_t *info, const ucontext_t *uc)
{
    const char *name = "?";
    for (int i = 0; i < N_SIGNALS; i++) if (g_signals[i].sig == sig) name = g_signals[i].name;
    char thread[17] = "?";
    prctl(PR_GET_NAME, thread, 0, 0, 0);
    int tid = gettid();
    put("\n[crash] signal %d (%s) code %d address %#llx thread '%s' (%d) after %llu frames\n",
        sig, name, info ? info->si_code : 0,
        (unsigned long long)(info ? (uint64_t)(uintptr_t)info->si_addr : 0), thread, tid,
        (unsigned long long)ol_swap_frames);
    if (info && info->si_code <= 0 && info->si_pid != getpid())
        put("[crash]   sent by process %d\n", (int)info->si_pid);

#if defined(__aarch64__)
    put_code("pc", uc->uc_mcontext.pc);
    put_code("lr", uc->uc_mcontext.regs[30]);
    uint64_t fp = uc->uc_mcontext.regs[29];
    for (int i = 0; i < MAX_FRAMES && fp && !(fp & 7); i++) {
        uint64_t frame[2];
        if (!read_mem(fp, frame, sizeof frame) || !frame[1]) break;
        put_code("called from", frame[1]);
        if (frame[0] <= fp) break; /* the stack grows down, so callers are always above */
        fp = frame[0];
    }
#endif

    const SeCpu *c = ol_cpu_of_thread(tid);
    if (c) {
        put("[crash] game's own calls (last known position, then return addresses on its stack):\n");
        put_code("rip", c->rip);
        uint64_t rsp = c->r[R_RSP], v, off;
        const char *mod;
        for (int i = 0, shown = 0; i < 2048 && shown < MAX_GUEST_FRAMES; i++) {
            if (!read_mem(rsp + (uint64_t)i * 8, &v, 8)) break;
            if (ol_guest_module(v, &mod, &off)) { put_code("stack", v); shown++; }
        }
    }
    put("[crash] end\n");
}

static void on_crash(int sig, siginfo_t *info, void *ctx)
{
    int saved = errno;
    if (!atomic_flag_test_and_set(&g_reported)) report(sig, info, ctx);
    errno = saved;

    /* Hand over to Android's handler, which writes the system's crash record and ends the app. */
    for (int i = 0; i < N_SIGNALS; i++) {
        if (g_signals[i].sig != sig) continue;
        if ((g_old[i].sa_flags & SA_SIGINFO) && g_old[i].sa_sigaction) {
            g_old[i].sa_sigaction(sig, info, ctx);
            return;
        }
        if (!(g_old[i].sa_flags & SA_SIGINFO) && g_old[i].sa_handler != SIG_DFL &&
            g_old[i].sa_handler != SIG_IGN) {
            g_old[i].sa_handler(sig);
            return;
        }
    }
    signal(sig, SIG_DFL);
    syscall(__NR_tgkill, getpid(), gettid(), sig);
}

void fom_install_crash_report(const char *log_path)
{
    if (g_fd >= 0) return;
    g_fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0664);
    if (g_fd < 0) return;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_crash;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigfillset(&sa.sa_mask);
    for (int i = 0; i < N_SIGNALS; i++) sigaction(g_signals[i].sig, &sa, &g_old[i]);
}
