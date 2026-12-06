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
 */
/* Windows 10 APIs, behind _WIN32_WINNT >= 0x0A00 in the headers (osdep.h asks for 0x0602) */
WINBASEAPI BOOL WINAPI GetSystemCpuSetInformation(PSYSTEM_CPU_SET_INFORMATION, ULONG,
                                                  PULONG, HANDLE, ULONG);
WINBASEAPI BOOL WINAPI SetProcessDefaultCpuSets(HANDLE, const ULONG *, ULONG);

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
        unsigned best = 0, n = 0, total = 0;

        if (!GetSystemCpuSetInformation((PSYSTEM_CPU_SET_INFORMATION)buf, len,
                                        &len, GetCurrentProcess(), 0)) {
            return;
        }
        for (int pass = 0; pass < 2; pass++) {
            for (ULONG off = 0; off < len;) {
                PSYSTEM_CPU_SET_INFORMATION i = (void *)(buf + off);

                if (i->Type == CpuSetInformation) {
                    if (pass == 0) {
                        best = MAX(best, i->CpuSet.EfficiencyClass);
                        total++;
                    } else if (i->CpuSet.EfficiencyClass == best) {
                        ids[n++] = i->CpuSet.Id;
                    }
                }
                off += i->Size;
            }
        }
        if (n && n < total) {
            SetProcessDefaultCpuSets(GetCurrentProcess(), ids, n);
            if (getenv("VPHONE_HOST_TUNING_LOG")) {
                fprintf(stderr, "vphone: %u of %u logical CPUs (efficiency class %u)\n",
                        n, total, best);
            }
        }
    }
}

void os_setup_early_signal_handling(void)
{
    vphone_win32_host_tuning();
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
