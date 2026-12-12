/*
 * os-win32.c
 *
 * Copyright (c) 2003-2008 Fabrice Bellard
 * Copyright (c) 2010 Red Hat, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include <windows.h>
#include <mmsystem.h>
#include "system/runstate.h"

static BOOL WINAPI qemu_ctrl_handler(DWORD type)
{
    qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_SIGNAL);
    /* Windows 7 kills application when the function returns.
       Sleep here to give QEMU a try for closing.
       Sleep period is 10000ms because Windows kills the program
       after 10 seconds anyway. */
    Sleep(10000);

    return TRUE;
}

static TIMECAPS mm_tc;

static void os_undo_timer_resolution(void)
{
    timeEndPeriod(mm_tc.wPeriodMin);
}

/*
 * vphone-windows: where and how fast Windows runs QEMU.
 *
 * On a hybrid CPU a vCPU thread on an efficiency core runs TCG code at about
 * half speed, and Windows does not reliably keep QEMU off those cores: keep
 * the process on the cores of the highest efficiency class (CPU sets, so the
 * scheduler still balances among them). Windows also throttles processes it
 * takes for background work (EcoQoS) and coarsens their timers: opt out.
 * VPHONE_CPUS=all leaves placement alone; VPHONE_NO_THROTTLE=0 leaves throttling.
 *
 * With few fast cores the vCPU threads fill them and leave no room for the
 * graphics and I/O threads. VPHONE_CPUS=tiered keeps only the main thread and
 * the guest's CPUs (vphone_win32_use_fast_cores) on the fast cores and lets
 * the other threads run on every core that shares their last-level cache.
 * The idea and measurements are from reiasu2 (atomsprout/vphone-windows#7).
 */
/* Windows 10 APIs, behind _WIN32_WINNT >= 0x0A00 in the headers (osdep.h asks for 0x0602) */
WINBASEAPI BOOL WINAPI GetSystemCpuSetInformation(PSYSTEM_CPU_SET_INFORMATION, ULONG,
                                                  PULONG, HANDLE, ULONG);
WINBASEAPI BOOL WINAPI SetProcessDefaultCpuSets(HANDLE, const ULONG *, ULONG);
WINBASEAPI BOOL WINAPI SetThreadSelectedCpuSets(HANDLE, const ULONG *, ULONG);

/* The fast cores' CPU sets, kept for the life of the process; none unless tiered. */
static ULONG *fast_ids;
static ULONG fast_count;

void vphone_win32_use_fast_cores(void)
{
    if (fast_count) {
        SetThreadSelectedCpuSets(GetCurrentThread(), fast_ids, fast_count);
    }
}

static void vphone_win32_host_tuning(void)
{
    const char *cpus = getenv("VPHONE_CPUS");
    const char *thr = getenv("VPHONE_NO_THROTTLE");
    ULONG len = 0;

    if (!thr || strcmp(thr, "0")) {
        PROCESS_POWER_THROTTLING_STATE st = {
            .Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION,
            .ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED |
                           0x4 /* IGNORE_TIMER_RESOLUTION */,
            .StateMask = 0,
        };
        if (!SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling,
                                   &st, sizeof(st))) {
            /* before Windows 11: without the timer-resolution bit */
            st.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
            SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling,
                                  &st, sizeof(st));
        }
    }

    if (cpus && !strcmp(cpus, "all")) {
        return;
    }
    GetSystemCpuSetInformation(NULL, 0, &len, GetCurrentProcess(), 0);
    if (len) {
        g_autofree uint8_t *buf = g_malloc(len);
        g_autofree ULONG *ids = g_new(ULONG, len / sizeof(ULONG));
        g_autofree ULONG *near_ids = g_new(ULONG, len / sizeof(ULONG));
        bool fast_llc[256] = { false };
        unsigned best = 0, n = 0, n_near = 0, total = 0;

        if (!GetSystemCpuSetInformation((PSYSTEM_CPU_SET_INFORMATION)buf, len,
                                        &len, GetCurrentProcess(), 0)) {
            return;
        }
        for (int pass = 0; pass < 3; pass++) {
            for (ULONG off = 0; off < len;) {
                PSYSTEM_CPU_SET_INFORMATION i = (void *)(buf + off);

                if (i->Type == CpuSetInformation) {
                    if (pass == 0) {
                        best = MAX(best, i->CpuSet.EfficiencyClass);
                        total++;
                    } else if (pass == 1) {
                        if (i->CpuSet.EfficiencyClass == best) {
                            ids[n++] = i->CpuSet.Id;
                            fast_llc[i->CpuSet.LastLevelCacheIndex] = true;
                        }
                    } else if (fast_llc[i->CpuSet.LastLevelCacheIndex]) {
                        near_ids[n_near++] = i->CpuSet.Id;
                    }
                }
                off += i->Size;
            }
        }
        if (n && n < total && cpus && !strcmp(cpus, "tiered")) {
            /* Too few cores beside the fast ones: leave the other threads to Windows. */
            if (n_near >= n + 2 && n_near < total) {
                SetProcessDefaultCpuSets(GetCurrentProcess(), near_ids, n_near);
            }
            fast_ids = g_steal_pointer(&ids);
            fast_count = n;
            vphone_win32_use_fast_cores();
            if (getenv("VPHONE_HOST_TUNING_LOG")) {
                fprintf(stderr, "vphone: tiered, %u fast, %u near, of %u logical CPUs\n",
                        n, n_near, total);
            }
        } else if (n && n < total) {
            SetProcessDefaultCpuSets(GetCurrentProcess(), ids, n);
            if (getenv("VPHONE_HOST_TUNING_LOG")) {
                fprintf(stderr, "vphone: %u of %u logical CPUs (efficiency class %u)\n",
                        n, total, best);
            }
        }
    }
}


/*
 * vphone-windows: a crash record and a minidump.
 *
 * When a thread of the emulator faults and nothing handles it (a graphics driver's own threads
 * included), Windows ends the process and the log says nothing. This filter adds a record to
 * stderr (qemu.err.log): the exception, the module and offset where it happened, the thread's
 * name and its call stack as module and offset. It also writes a small minidump (thread stacks
 * and the module list) into the folder VPHONE_CRASH_DIR names, with Windows' own dbghelp.dll.
 * Then Windows goes on as before. VPHONE_TEST_CRASH=<seconds> faults a thread on purpose.
 */
static LONG vphone_crash_busy;
static wchar_t vphone_crash_dir[MAX_PATH];

static void G_GNUC_PRINTF(1, 2) vphone_crash_out(const char *fmt, ...)
{
    char line[768];
    va_list ap;
    DWORD done;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    if (n >= (int)sizeof(line)) {
        n = sizeof(line) - 1;
    }
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), line, n, &done, NULL);
}

/* "module.dll+0x1234" for an address in a loaded module: the file's name only, never its path. */
static void vphone_crash_where(DWORD64 addr, char *out, size_t size)
{
    HMODULE module = NULL;
    char path[MAX_PATH];

    if (addr && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (LPCSTR)(uintptr_t)addr, &module) && module &&
        GetModuleFileNameA(module, path, sizeof(path))) {
        const char *name = strrchr(path, '\\');
        snprintf(out, size, "%s+0x%llx", name ? name + 1 : path,
                 (unsigned long long)(addr - (DWORD64)(uintptr_t)module));
    } else {
        snprintf(out, size, "0x%llx (no module)", (unsigned long long)addr);
    }
}

static void vphone_crash_dump(EXCEPTION_POINTERS *info)
{
    typedef BOOL (WINAPI *WriteDump)(HANDLE, DWORD, HANDLE, int, void *, void *, void *);
#pragma pack(push, 4)
    struct {
        DWORD thread;
        EXCEPTION_POINTERS *pointers;
        BOOL client;
    } about = { GetCurrentThreadId(), info, FALSE };
#pragma pack(pop)
    wchar_t path[MAX_PATH + 64];
    SYSTEMTIME now;
    HMODULE dbghelp;
    WriteDump write_dump;
    HANDLE file;
    BOOL ok;
    DWORD error;

    if (!vphone_crash_dir[0]) {
        vphone_crash_out("vphone: crash: no dump: VPHONE_CRASH_DIR is not set\n");
        return;
    }
    dbghelp = LoadLibraryW(L"dbghelp.dll");
    write_dump = dbghelp ? (WriteDump)(void *)GetProcAddress(dbghelp, "MiniDumpWriteDump") : NULL;
    if (!write_dump) {
        vphone_crash_out("vphone: crash: no dump: dbghelp.dll has no MiniDumpWriteDump\n");
        return;
    }
    GetLocalTime(&now);
    _snwprintf(path, ARRAY_SIZE(path), L"%ls\\crash-%04u%02u%02u-%02u%02u%02u.dmp",
               vphone_crash_dir, now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute,
               now.wSecond);
    path[ARRAY_SIZE(path) - 1] = 0;
    file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        vphone_crash_out("vphone: crash: no dump: the file could not be made (error %lu)\n",
                         GetLastError());
        return;
    }
    /* MiniDumpNormal | MiniDumpWithUnloadedModules | MiniDumpWithThreadInfo */
    ok = write_dump(GetCurrentProcess(), GetCurrentProcessId(), file, 0x0 | 0x20 | 0x1000,
                    &about, NULL, NULL);
    error = GetLastError();
    CloseHandle(file);
    if (ok) {
        vphone_crash_out("vphone: crash: dump saved: crash-%04u%02u%02u-%02u%02u%02u.dmp\n",
                         now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
    } else {
        DeleteFileW(path);
        vphone_crash_out("vphone: crash: no dump: MiniDumpWriteDump failed (error 0x%lx)\n", error);
    }
}

static LONG WINAPI vphone_crash_filter(EXCEPTION_POINTERS *info)
{
    typedef HRESULT (WINAPI *GetDescription)(HANDLE, PWSTR *);
    EXCEPTION_RECORD *record = info->ExceptionRecord;
    GetDescription describe;
    char where[MAX_PATH + 32];
    char name[128] = "";
    PWSTR wide = NULL;

    if (InterlockedExchange(&vphone_crash_busy, 1)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    describe = (GetDescription)(void *)GetProcAddress(GetModuleHandleW(L"kernel32.dll"),
                                                      "GetThreadDescription");
    if (describe && SUCCEEDED(describe(GetCurrentThread(), &wide)) && wide) {
        WideCharToMultiByte(CP_UTF8, 0, wide, -1, name, sizeof(name) - 1, NULL, NULL);
        LocalFree(wide);
    }
    vphone_crash_where((DWORD64)(uintptr_t)record->ExceptionAddress, where, sizeof(where));
    vphone_crash_out("vphone: crash: exception 0x%08lx at %s, thread %lu \"%s\"\n",
                     record->ExceptionCode, where, GetCurrentThreadId(), name);
    if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2) {
        ULONG_PTR kind = record->ExceptionInformation[0];
        vphone_crash_out("vphone: crash: access violation: %s address 0x%llx\n",
                         kind == 0 ? "read of" : kind == 1 ? "write to" : "execution of",
                         (unsigned long long)record->ExceptionInformation[1]);
    }
#ifdef __x86_64__
    {
        CONTEXT context = *info->ContextRecord;
        int frame;

        for (frame = 0; frame < 48 && context.Rip; frame++) {
            DWORD64 base = 0;
            PRUNTIME_FUNCTION function;

            vphone_crash_where(context.Rip, where, sizeof(where));
            vphone_crash_out("vphone: crash: #%d %s\n", frame, where);
            function = RtlLookupFunctionEntry(context.Rip, &base, NULL);
            if (function) {
                void *handler_data;
                DWORD64 establisher;

                RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, function, &context,
                                 &handler_data, &establisher, NULL);
            } else {
                /* No unwind data (generated code, or a leaf): the return address is on top. */
                if (IsBadReadPtr((void *)(uintptr_t)context.Rsp, 8)) {
                    break;
                }
                context.Rip = *(DWORD64 *)(uintptr_t)context.Rsp;
                context.Rsp += 8;
            }
        }
    }
#endif
    vphone_crash_dump(info);
    return EXCEPTION_CONTINUE_SEARCH;
}

static void __attribute__((noinline)) vphone_test_crash_now(volatile int *where)
{
    *where = 1;
}

static DWORD WINAPI vphone_test_crash_thread(void *seconds)
{
    typedef HRESULT (WINAPI *SetDescription)(HANDLE, PCWSTR);
    SetDescription describe = (SetDescription)(void *)GetProcAddress(
        GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription");

    if (describe) {
        describe(GetCurrentThread(), L"vphone-test-crash");
    }
    Sleep((DWORD)(uintptr_t)seconds * 1000);
    fprintf(stderr, "vphone: VPHONE_TEST_CRASH: faulting this thread on purpose\n");
    vphone_test_crash_now(NULL);
    return 0;
}

static void vphone_crash_setup(void)
{
    const char *test = getenv("VPHONE_TEST_CRASH");
    DWORD length = GetEnvironmentVariableW(L"VPHONE_CRASH_DIR", vphone_crash_dir,
                                           ARRAY_SIZE(vphone_crash_dir));

    if (length == 0 || length >= ARRAY_SIZE(vphone_crash_dir)) {
        vphone_crash_dir[0] = 0;
    }
    SetUnhandledExceptionFilter(vphone_crash_filter);
    if (test && atoi(test) > 0) {
        HANDLE thread = CreateThread(NULL, 0, vphone_test_crash_thread,
                                     (void *)(uintptr_t)atoi(test), 0, NULL);
        if (thread) {
            CloseHandle(thread);
        }
    }
}

void os_setup_early_signal_handling(void)
{
    vphone_win32_host_tuning();
    vphone_crash_setup();
    SetConsoleCtrlHandler(qemu_ctrl_handler, TRUE);
    timeGetDevCaps(&mm_tc, sizeof(mm_tc));
    timeBeginPeriod(mm_tc.wPeriodMin);
    atexit(os_undo_timer_resolution);
}

void os_set_line_buffering(void)
{
    setbuf(stdout, NULL);
    setbuf(stderr, NULL);
}
