/*
 * vphone-linux A/B switch (include/qemu/vphone-ab.h).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/vphone-ab.h"
#include "qemu/thread.h"
#include "hw/core/cpu.h"
#include "exec/tb-flush.h"
#include "exec/cputlb.h"

int vphone_ab_arm;
const char *vphone_ab_what;
static char *vab_file;
bool vphone_ab_jc_fold_off, vphone_ab_jc_large_off, vphone_ab_walk_off,
     vphone_ab_asid_ng_off;

static void vab_run_time_features(void)
{
    qatomic_set(&vphone_ab_jc_fold_off, vphone_ab("jc_fold_off"));
    qatomic_set(&vphone_ab_jc_large_off, vphone_ab("jc_large_off"));
    qatomic_set(&vphone_ab_walk_off, vphone_ab("walk_off"));
    qatomic_set(&vphone_ab_asid_ng_off, vphone_ab("asid_ng_off"));
}

static void vab_tlb_flush(CPUState *cpu, run_on_cpu_data d)
{
    tlb_flush(cpu);
}

static void *vab_thread(void *opaque)
{
    g_autofree char *last = NULL;

    for (;;) {
        char line[256] = "";
        FILE *f;
        CPUState *cpu;
        struct timespec ts;
        size_t n;

        g_usleep(500 * 1000);
        f = fopen(vab_file, "r");
        if (!f) {
            continue;
        }
        n = fread(line, 1, sizeof(line) - 1, f);
        fclose(f);
        line[n] = 0;
        g_strchomp(line);
        if ((line[0] != '0' && line[0] != '1') || (line[1] && line[1] != ' ') ||
            !g_strcmp0(line, last)) {
            continue;
        }
        g_free(last);
        last = g_strdup(line);
        if (line[1]) {
            /* never freed: a vCPU may be reading the old one */
            qatomic_set(&vphone_ab_what, g_strdup(g_strstrip(line + 1)));
        }
        qatomic_set(&vphone_ab_arm, last[0] - '0');
        vab_run_time_features();
        if (first_cpu) {
            queue_tb_flush(first_cpu);
            CPU_FOREACH(cpu) {
                async_run_on_cpu(cpu, vab_tlb_flush, RUN_ON_CPU_NULL);
            }
        }
        clock_gettime(CLOCK_MONOTONIC, &ts);
        fprintf(stderr, "vphone-ab arm=%d what=%s t=%ld.%03ld\n", vphone_ab_arm,
                vphone_ab_what ? vphone_ab_what : "", (long)ts.tv_sec, ts.tv_nsec / 1000000);
    }
    return NULL;
}

static void __attribute__((constructor)) vab_init(void)
{
    const char *e = getenv("VPHONE_AB_FILE");
    const char *a = getenv("VPHONE_AB");
    QemuThread th;

    vphone_ab_arm = a && *a == '1';
    vphone_ab_what = getenv("VPHONE_AB_WHAT");
    vab_run_time_features();
    if (!e || !*e) {
        return;
    }
    vab_file = g_strdup(e);
    qemu_thread_create(&th, "vphone-ab", vab_thread, NULL, QEMU_THREAD_DETACHED);
}
