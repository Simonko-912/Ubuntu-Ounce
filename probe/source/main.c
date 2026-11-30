/* SPDX-License-Identifier: MIT
 *
 * arch-ounce-probe: checks on the console that Linux aarch64 ELF images can be
 * mapped and run natively under kaiHEN, the way the arch-ounce loader will
 * run Arch Linux ARM's programs (ptests.c lists the steps).
 *
 * Log: sdmc:/switch/arch-ounce/probe.log (each line written through).
 * Before each step that could end the game process, the step is written to
 * sdmc:/switch/arch-ounce/probe-step.txt; the next launch reports it.
 */
#include <switch.h>
#include <kaihen.h>

#include <errno.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "backend.h"
#include "ao_ctx.h"
#include "ptests.h"

#define DIR_ "sdmc:/switch/arch-ounce"
#define LOG_PATH DIR_ "/probe.log"
#define STEP_PATH DIR_ "/probe-step.txt"
#define VERSION "0.1.0"

_Static_assert(sizeof(Thread) <= sizeof(((ao_thread *)0)->hthread), "Thread fits the context");
_Static_assert(__builtin_offsetof(ao_thread, hthread) == T_HTHREAD, "T_HTHREAD");
_Static_assert(__builtin_offsetof(ao_thread, host_sp) == T_HOST_SP, "T_HOST_SP");
_Static_assert(__builtin_offsetof(ao_thread, stub_ret) == T_STUB_RET, "T_STUB_RET");
_Static_assert(__builtin_offsetof(ao_thread, resume_kind) == T_RESUME_KIND, "T_RESUME_KIND");
_Static_assert(__builtin_offsetof(ao_thread, resume_stub) == T_RESUME_STUB, "T_RESUME_STUB");
_Static_assert(__builtin_offsetof(ao_regs, sp) == R_SP, "R_SP");
_Static_assert(__builtin_offsetof(ao_regs, pc) == R_PC, "R_PC");
_Static_assert(__builtin_offsetof(ao_regs, tpidr) == R_TPIDR, "R_TPIDR");
_Static_assert(__builtin_offsetof(ao_regs, v) == R_V, "R_V");

static FILE *g_log;
static Mutex g_log_lock;

void pt_log(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    mutexLock(&g_log_lock);
    printf("%s\n", line);
    consoleUpdate(NULL);
    if (g_log) {
        fprintf(g_log, "%s\n", line);
        fflush(g_log);
        fsync(fileno(g_log));
    }
    mutexUnlock(&g_log_lock);
}

void pt_progress(const char *step)
{
    FILE *f = fopen(STEP_PATH, "w");
    if (f) {
        fprintf(f, "%s\n", step);
        fflush(f);
        fsync(fileno(f));
        fclose(f);
    }
}

static const char *perm_str(u32 p)
{
    static const char *s[] = {"---", "r--", "-w-", "rw-", "--x", "r-x", "-wx", "rwx"};
    return s[p & 7];
}

int pt_query(uintptr_t addr, char *out, size_t n)
{
    MemoryInfo mi;
    u32 pi;
    Result rc = svcQueryMemory(&mi, &pi, addr);
    if (R_FAILED(rc))
        return snprintf(out, n, "query failed %#x", rc), -1;
    snprintf(out, n, "type %#x perm %s attr %#x, block %#lx+%#lx", mi.type, perm_str(mi.perm), mi.attr,
             (unsigned long)mi.addr, (unsigned long)mi.size);
    return 0;
}

int pt_set_perm(uintptr_t addr, size_t size, int perm)
{
    return (int)svcSetMemoryPermission((void *)addr, size, perm == 0 ? Perm_None : perm == 1 ? Perm_R : Perm_Rw);
}

int pt_read_file(const char *name, uint8_t **data, size_t *size)
{
    char path[256];
    snprintf(path, sizeof(path), "romfs:/%s", name);
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    *data = malloc(len > 0 ? len : 1);
    *size = *data ? fread(*data, 1, len, f) : 0;
    fclose(f);
    return *data && *size == (size_t)len ? 0 : -1;
}

typedef struct {
    const char *name;
    int (*fn)(void);
} test;

static const test g_tests[] = {
    {"1 synthetic: code and data side by side in the stack region", pt_test_synthetic},
    {"2 region: permissions on stack-region data", pt_test_region_perm},
    {"3 payload: a linked library and its patched instructions", pt_test_payload},
    {"4 zlib: Arch Linux ARM's libz.so.1, natively", pt_test_zlib},
    {"5 glibc: Arch's ld.so and libc.so.6 mapped", pt_test_glibc_map},
    {"6 scale: 256 images", pt_test_scale},
};

static int g_failures, g_ran;

static void test_thread(void *arg)
{
    ao_thread *t = arg;
    pt_thread_init(t);
    for (size_t i = 0; i < sizeof(g_tests) / sizeof(g_tests[0]); i++) {
        pt_log("== %s", g_tests[i].name);
        pt_progress(g_tests[i].name);
        if (g_tests[i].fn())
            g_failures++;
        g_ran++;
    }
}

static void log_environment(void)
{
    u64 v[6] = {0};
    svcGetInfo(&v[0], InfoType_StackRegionAddress, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&v[1], InfoType_StackRegionSize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&v[2], InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&v[3], InfoType_HeapRegionSize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&v[4], InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&v[5], InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    pt_log("hbloader's system version: %u.%u.%u", HOSVER_MAJOR(hosversionGet()), HOSVER_MINOR(hosversionGet()),
           HOSVER_MICRO(hosversionGet()));
    pt_log("stack region %#lx-%#lx (%lu MiB); heap region %#lx (+%lu MiB)", (unsigned long)v[0],
           (unsigned long)(v[0] + v[1]), (unsigned long)(v[1] >> 20), (unsigned long)v[2], (unsigned long)(v[3] >> 20));
    pt_log("memory: %lu MiB total, %lu MiB used", (unsigned long)(v[4] >> 20), (unsigned long)(v[5] >> 20));

    Service ro, hen;
    HenStatus st;
    if (R_SUCCEEDED(kaihenGetRoSession(&ro)) && R_SUCCEEDED(kaihenOpenHomebrewSession(&ro, &hen))) {
        if (R_SUCCEEDED(henGetStatus(&hen, &st)))
            pt_log("HEN protocol version %u", st.protocol_version);
        serviceClose(&hen);
    } else {
        pt_log("no kaiHEN session: not started from kaiHEN's hbloader?");
    }
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    mutexInit(&g_log_lock);
    mkdir("sdmc:/switch", 0777);
    mkdir(DIR_, 0777);

    /* A step left over from the last launch ended the process there. */
    char last[256] = "";
    FILE *f = fopen(STEP_PATH, "r");
    if (f) {
        if (!fgets(last, sizeof(last), f))
            last[0] = 0;
        fclose(f);
        last[strcspn(last, "\n")] = 0;
    }
    g_log = fopen(LOG_PATH, "a");
    pt_log("=== arch-ounce-probe " VERSION " (devkit: %s)", ARCHOUNCE_DEVKIT);
    if (last[0])
        pt_log("!!! the previous launch ended during: %s", last);

    Result rc = romfsInit();
    if (R_FAILED(rc))
        pt_log("romfsInit failed: %#x", rc);
    log_environment();

    int be = be_init(256 << 20);
    if (be) {
        pt_log("backend init failed (%d)", be);
    } else {
        uintptr_t lo, hi;
        be_region_bounds(&lo, &hi);
        pt_log("image region (the stack region) %#lx-%#lx", (unsigned long)lo, (unsigned long)hi);

        /* The tests run on a thread whose libounce Thread is inside its
         * ao_thread context: that is how the svc entry finds it. */
        static ao_thread t;
        size_t hs = 256 << 10;
        t.host_stack = memalign(16, hs);
        t.host_sp = ((u64)(uintptr_t)t.host_stack + hs) & ~15ULL;
        Thread *th = (Thread *)t.hthread;
        rc = threadCreate(th, test_thread, &t, NULL, 512 << 10, 0x2c, -2);
        if (R_SUCCEEDED(rc))
            rc = threadStart(th);
        if (R_FAILED(rc)) {
            pt_log("threadCreate/Start failed: %#x", rc);
        } else {
            threadWaitForExit(th);
            threadClose(th);
        }
        pt_log("=== %s: %d of %d tests failed", g_failures ? "FINISHED WITH FAILURES" : "ALL PASSED", g_failures,
               g_ran);
    }
    remove(STEP_PATH);
    pt_log("Send %s back. Press + to exit.", LOG_PATH);
    if (g_log)
        fclose(g_log);
    g_log = NULL;

    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus)
            break;
        consoleUpdate(NULL);
    }
    romfsExit();
    consoleExit(NULL);
    return 0;
}
