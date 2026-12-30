/* limits.c -- how full the fixed tables of each program got.
 *
 * Open files, GDI objects, the message queue and the other tables below have a fixed size (the
 * table of memory regions grows; its size here is the largest it can get). A
 * program that needs more gets a failure from the call, or loses the message. The code that
 * owns a table reports here which entry it took and when no entry was free. The first time a
 * table is full for a program, one line goes to the log. The shell command "limits" prints
 * the highest use and the number of failures for each running program and for the last
 * programs that ended.
 *
 * Runs under the kernel lock. Writes no log in the normal case (docs/RULES.md 5.3).
 */
#include "kernel.h"
#include "pe.h"

#define ENDED 6 /* programs remembered after their end */

static const char *const s_name[LIM_COUNT] = {
    "open files",
    "file searches",
    "file mappings",
    "mapped views",
    "pipe ends",
    "events, mutexes, semaphores and thread handles",
    "threads",
    "sockets",
    "memory regions",
    "GDI objects",
    "device contexts",
    "window timers",
    "queued messages",
    "window classes",
    "windows and controls (all programs)",
    "top-level windows (all programs)",
};
static u32 s_size[LIM_COUNT];
static struct Ended {
    char name[MAX_NAME];
    u32 pid, peak[LIM_COUNT], full[LIM_COUNT];
} s_ended[ENDED];
static u32 s_nended; /* programs ended so far */

void limit_peak(Process *p, int table, u32 used, u32 size)
{
    s_size[table] = size;
    p->lim_peak[table] = used;
}

void limit_full(Process *p, int table, u32 size)
{
    s_size[table] = size;

    if (!p) {
        return;
    }

    p->lim_peak[table] = size;

    if (p->lim_full[table] == 0) {
        kprintf("limits: %s: the table of %s is full (%u entries)\n", p->name, s_name[table], size);
    }

    if (p->lim_full[table] != ~0u) {
        p->lim_full[table]++;
    }
}

void limits_ended(const Process *p)
{
    struct Ended *e = &s_ended[s_nended++ % ENDED];
    kstrlcpy(e->name, p->name, sizeof e->name);
    e->pid = p->pid;
    memcpy(e->peak, p->lim_peak, sizeof e->peak);
    memcpy(e->full, p->lim_full, sizeof e->full);
}

static void print_one(const char *name, u32 pid, const char *state, const u32 *peak,
                      const u32 *full)
{
    kprintf("  %s (pid %u%s)\n", name, pid, state);
    for (int t = 0; t < LIM_COUNT; t++) {
        if (!peak[t]) {
            continue;
        }

        kprintf("    %6u of %-6u %s", peak[t], s_size[t], s_name[t]);

        if (full[t]) {
            kprintf("   FULL %u times", full[t]);
        }

        kprintf("\n");
    }
}

void limits_print(void)
{
    u32 first = s_nended > ENDED ? s_nended - ENDED : 0;
    kprintf("Highest use of each fixed table, and how often a program found it full:\n");
    for (u32 i = first; i < s_nended; i++) {
        const struct Ended *e = &s_ended[i % ENDED];
        print_one(e->name, e->pid, ", ended", e->peak, e->full);
    }
    for (int i = 0; i < MAX_PROCS; i++) {
        if (g_procs[i]) {
            print_one(g_procs[i]->name, g_procs[i]->pid, "", g_procs[i]->lim_peak,
                      g_procs[i]->lim_full);
        }
    }
}
