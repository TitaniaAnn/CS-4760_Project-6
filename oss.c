/* oss.c — OS simulator for CS 4760 Project 6 (Virtual Memory)
 * Author: Cynthia Matsakis
 * Date:   2026-04-21
 */

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/shm.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "shared.h"

/* ── Device queue entry (oss-private; not in shared memory) ─────── */
typedef struct {
    int          slot;
    int          address;
    int          is_write;
    unsigned int complete_sec;
    unsigned int complete_ns;
} DevEntry;

/* ══════════════════════════════════════════════════════════════════
   Static globals
   ══════════════════════════════════════════════════════════════════ */

/* IPC handles */
static SharedMem *shm   = NULL;
static int        shmid = -1;
static int        msgid = -1;

/* FIFO replacement tracking */
static int fifo_seq[NUM_FRAMES];  /* allocation order stamp per frame */
static int fifo_counter = 0;

/* Device queue */
static DevEntry dev_queue[MAX_PROCESSES];
static int      dev_count = 0;

/* CLI config */
static int          n_limit       = 20;
static int          s_limit       = 5;
static int          t_limit_s     = 3;
static unsigned int launch_int_ns = 100000000u;  /* 100 ms */
static char         logfile[256]  = "oss.log";

/* Timing */
static unsigned int last_launch_s = 0, last_launch_ns = 0;
static unsigned int last_print_s  = 0, last_print_ns  = 0;
static time_t       start_real;

/* Logging */
static FILE *logfp     = NULL;
static int   log_lines = 0;

/* Statistics */
static long stat_total_accesses = 0;
static long stat_page_faults    = 0;
static long stat_reads          = 0;
static long stat_writes         = 0;

/* Process accounting */
static int total_launched    = 0;
static int currently_running = 0;

/* Round-robin dispatch index */
static int rr_index = 0;

/* ══════════════════════════════════════════════════════════════════
   Utility helpers
   ══════════════════════════════════════════════════════════════════ */

static void log_line(const char *fmt, ...)
{
    if (log_lines >= MAX_LOG_LINES) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    fputc('\n', stdout);
    va_end(ap);
    if (logfp) {
        va_start(ap, fmt);
        vfprintf(logfp, fmt, ap);
        fputc('\n', logfp);
        va_end(ap);
    }
    log_lines++;
}

static int sim_reached(unsigned int target_s, unsigned int target_ns)
{
    if (shm->clock.sec > target_s)  return 1;
    if (shm->clock.sec == target_s && shm->clock.ns >= target_ns) return 1;
    return 0;
}

static void sim_add(unsigned int base_s,  unsigned int base_ns,
                    unsigned int delta_ns,
                    unsigned int *out_s,  unsigned int *out_ns)
{
    *out_ns = base_ns + delta_ns;
    *out_s  = base_s;
    if (*out_ns >= 1000000000u) { (*out_s)++; *out_ns -= 1000000000u; }
}

static void clock_advance(unsigned int delta_ns)
{
    shm->clock.ns += delta_ns;
    if (shm->clock.ns >= 1000000000u) {
        shm->clock.sec++;
        shm->clock.ns -= 1000000000u;
    }
}

/* ══════════════════════════════════════════════════════════════════
   IPC setup and teardown
   ══════════════════════════════════════════════════════════════════ */

static void setup_ipc(void)
{
    int i, p;

    shmid = shmget(SHM_KEY, sizeof(SharedMem), IPC_CREAT | 0666);
    if (shmid == -1) { perror("shmget"); exit(1); }

    shm = (SharedMem *)shmat(shmid, NULL, 0);
    if (shm == (SharedMem *)-1) { perror("shmat"); exit(1); }

    memset(shm, 0, sizeof(SharedMem));

    /* Zero is a valid frame index; explicitly mark page tables as empty. */
    for (i = 0; i < MAX_PROCESSES; i++)
        for (p = 0; p < NUM_PAGES; p++)
            shm->proctable[i].page_table[p] = -1;

    /* Mark all frame owner_slot/page as free sentinels. */
    for (i = 0; i < NUM_FRAMES; i++) {
        shm->frames[i].owner_slot = -1;
        shm->frames[i].page       = -1;
    }

    memset(fifo_seq, 0, sizeof(fifo_seq));

    msgid = msgget(MSG_KEY, IPC_CREAT | 0666);
    if (msgid == -1) { perror("msgget"); exit(1); }
}

static void cleanup_ipc(void)
{
    if (shm)         shmdt(shm);
    if (shmid != -1) shmctl(shmid, IPC_RMID, NULL);
    if (msgid != -1) msgctl(msgid, IPC_RMID, NULL);
    if (logfp)       fclose(logfp);
    shm   = NULL;
    shmid = -1;
    msgid = -1;
    logfp = NULL;
}

/* ══════════════════════════════════════════════════════════════════
   Signal handling
   ══════════════════════════════════════════════════════════════════ */

static void print_statistics(void);  /* forward declaration */

static void sig_handler(int sig)
{
    (void)sig;
    if (shm) {
        int i;
        for (i = 0; i < MAX_PROCESSES; i++)
            if (shm->proctable[i].occupied)
                kill(shm->proctable[i].pid, SIGTERM);
    }
    print_statistics();
    cleanup_ipc();
    exit(0);
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [-h] [-n proc] [-s simul] [-t timeLimitForChildren]"
        " [-i intervalMs] [-f logfile]\n",
        prog);
}

/* ══════════════════════════════════════════════════════════════════
   Zombie reaping and process table
   ══════════════════════════════════════════════════════════════════ */

static void reap_zombies(void)
{
    int status;
    while (waitpid(-1, &status, WNOHANG) > 0)
        ;
}

static int find_free_slot(void)
{
    int i;
    for (i = 0; i < MAX_PROCESSES; i++)
        if (!shm->proctable[i].occupied) return i;
    return -1;
}

/* ══════════════════════════════════════════════════════════════════
   Messaging
   ══════════════════════════════════════════════════════════════════ */

static void send_to_user(int slot, int msg_action)
{
    Message msg;
    memset(&msg, 0, sizeof(msg));
    msg.mtype      = (long)shm->proctable[slot].pid;
    msg.msg_action = msg_action;
    if (msgsnd(msgid, &msg, sizeof(msg) - sizeof(long), 0) == -1)
        perror("oss msgsnd");
}

/* ══════════════════════════════════════════════════════════════════
   Child process management
   ══════════════════════════════════════════════════════════════════ */

static void free_process_frames(int slot)
{
    int f, p;
    for (f = 0; f < NUM_FRAMES; f++) {
        if (shm->frames[f].occupied && shm->frames[f].owner_slot == slot) {
            shm->frames[f].occupied   = 0;
            shm->frames[f].dirty      = 0;
            shm->frames[f].owner_slot = -1;
            shm->frames[f].page       = -1;
            fifo_seq[f]               = 0;
        }
    }
    for (p = 0; p < NUM_PAGES; p++)
        shm->proctable[slot].page_table[p] = -1;
}

static void handle_terminate(int slot)
{
    if (!shm->proctable[slot].occupied) return;

    int    total  = shm->proctable[slot].accesses;
    int    faults = shm->proctable[slot].page_faults;
    int    hits   = total - faults;
    double eat    = (total > 0)
                    ? ((double)hits * ACCESS_HIT_NS
                       + (double)faults * DISK_IO_NS) / (double)total
                    : 0.0;

    log_line("oss: P%d (pid %d) terminated at time %u:%u — "
             "accesses=%d faults=%d effective_access_time=%.0f ns",
             slot, (int)shm->proctable[slot].pid,
             shm->clock.sec, shm->clock.ns,
             total, faults, eat);

    free_process_frames(slot);
    shm->proctable[slot].occupied    = 0;
    shm->proctable[slot].pid         = 0;
    shm->proctable[slot].blocked     = 0;
    shm->proctable[slot].accesses    = 0;
    shm->proctable[slot].page_faults = 0;
    currently_running--;
}

static void maybe_launch_user(void)
{
    int slot;
    pid_t pid;
    char s_slot[16], s_tsec[16], s_tns[16], s_csec[16], s_cns[16];
    unsigned int next_s, next_ns;

    if (total_launched >= n_limit)                        return;
    if (currently_running >= s_limit)                     return;
    if (currently_running >= MAX_RUNNING)                 return;
    if ((time(NULL) - start_real) >= WALL_CLOCK_LIMIT)    return;

    /* Enforce launch interval only after the first process has been started. */
    if (total_launched > 0) {
        sim_add(last_launch_s, last_launch_ns, launch_int_ns, &next_s, &next_ns);
        if (!sim_reached(next_s, next_ns)) return;
    }

    slot = find_free_slot();
    if (slot == -1) return;

    pid = fork();
    if (pid < 0) { perror("fork"); return; }

    if (pid == 0) {
        snprintf(s_slot, sizeof(s_slot), "%d", slot);
        snprintf(s_tsec, sizeof(s_tsec), "%d", t_limit_s);
        snprintf(s_tns,  sizeof(s_tns),  "%u", 0u);
        snprintf(s_csec, sizeof(s_csec), "%u", shm->clock.sec);
        snprintf(s_cns,  sizeof(s_cns),  "%u", shm->clock.ns);
        execl("./user", "user", s_slot, s_tsec, s_tns, s_csec, s_cns, NULL);
        perror("execl");
        exit(1);
    }

    /* Parent: initialize PCB */
    int p;
    shm->proctable[slot].occupied    = 1;
    shm->proctable[slot].pid         = pid;
    shm->proctable[slot].blocked     = 0;
    shm->proctable[slot].accesses    = 0;
    shm->proctable[slot].page_faults = 0;
    for (p = 0; p < NUM_PAGES; p++)
        shm->proctable[slot].page_table[p] = -1;

    total_launched++;
    currently_running++;
    last_launch_s  = shm->clock.sec;
    last_launch_ns = shm->clock.ns;

    log_line("oss: Launched user P%d (pid %d) at time %u:%u",
             slot, (int)pid, shm->clock.sec, shm->clock.ns);
}

/* ══════════════════════════════════════════════════════════════════
   Frame / FIFO management
   ══════════════════════════════════════════════════════════════════ */

static int find_free_frame(void)
{
    int f;
    for (f = 0; f < NUM_FRAMES; f++)
        if (!shm->frames[f].occupied) return f;
    return -1;
}

static int fifo_victim(void)
{
    int f, victim = -1;
    int oldest = INT_MAX;
    for (f = 0; f < NUM_FRAMES; f++) {
        if (shm->frames[f].occupied && fifo_seq[f] < oldest) {
            oldest = fifo_seq[f];
            victim = f;
        }
    }
    return victim;
}

/* Load page into a frame (find free or evict); return frame index. */
static int load_page(int slot, int page, int is_write)
{
    int frame = find_free_frame();

    if (frame == -1) {
        /* FIFO eviction */
        frame = fifo_victim();

        int old_slot = shm->frames[frame].owner_slot;
        int old_page = shm->frames[frame].page;

        /* Invalidate old owner's page table entry */
        if (old_slot >= 0 && old_slot < MAX_PROCESSES)
            shm->proctable[old_slot].page_table[old_page] = -1;

        log_line("oss: Clearing frame %d and swapping in P%d page %d",
                 frame, slot, page);

        if (shm->frames[frame].dirty) {
            log_line("oss: Dirty bit of frame %d set, adding additional time to the clock",
                     frame);
            clock_advance(DISK_IO_NS);  /* extra 14ms for dirty writeback */
        }
    }

    /* Install new page */
    shm->frames[frame].occupied   = 1;
    shm->frames[frame].dirty      = (is_write ? 1 : 0);
    shm->frames[frame].owner_slot = slot;
    shm->frames[frame].page       = page;

    shm->proctable[slot].page_table[page] = frame;
    fifo_seq[frame] = ++fifo_counter;

    return frame;
}

/* ══════════════════════════════════════════════════════════════════
   Page hit / fault handlers
   ══════════════════════════════════════════════════════════════════ */

static void handle_page_hit(int slot, int frame, int address, int is_write)
{
    if (is_write)
        shm->frames[frame].dirty = 1;

    clock_advance(ACCESS_HIT_NS);

    if (is_write)
        log_line("oss: Address %d in frame %d, writing data to frame at time %u:%u",
                 address, frame, shm->clock.sec, shm->clock.ns);
    else
        log_line("oss: Address %d in frame %d, giving data to P%d at time %u:%u",
                 address, frame, slot, shm->clock.sec, shm->clock.ns);

    shm->proctable[slot].blocked = 0;
    send_to_user(slot, MSG_GRANT);
}

static void handle_page_fault(int slot, int address, int is_write)
{
    unsigned int cs, cns;

    stat_page_faults++;
    shm->proctable[slot].page_faults++;

    log_line("oss: Address %d is not in a frame, pagefault", address);

    /* Queue the I/O request; process stays blocked */
    sim_add(shm->clock.sec, shm->clock.ns, DISK_IO_NS, &cs, &cns);

    dev_queue[dev_count].slot         = slot;
    dev_queue[dev_count].address      = address;
    dev_queue[dev_count].is_write     = is_write;
    dev_queue[dev_count].complete_sec = cs;
    dev_queue[dev_count].complete_ns  = cns;
    dev_count++;

    shm->proctable[slot].blocked = 1;
}

/* ══════════════════════════════════════════════════════════════════
   Main event-loop phases
   ══════════════════════════════════════════════════════════════════ */

static void process_messages(void)
{
    Message msg;
    int rc, slot, address, is_write, action, page, frame;

    while (1) {
        memset(&msg, 0, sizeof(msg));
        rc = (int)msgrcv(msgid, &msg, sizeof(msg) - sizeof(long), 1L, IPC_NOWAIT);
        if (rc == -1) {
            if (errno == ENOMSG) break;
            if (errno == EINTR)  continue;
            perror("oss msgrcv");
            break;
        }

        slot    = msg.sender_slot;
        address = msg.address;
        is_write = msg.is_write;
        action  = msg.msg_action;

        if (slot < 0 || slot >= MAX_PROCESSES) continue;

        if (action == MSG_TERMINATE) {
            handle_terminate(slot);
            continue;
        }

        if (action == MSG_REQUEST) {
            stat_total_accesses++;
            if (is_write) stat_writes++; else stat_reads++;
            shm->proctable[slot].accesses++;

            page  = address / 1024;
            frame = shm->proctable[slot].page_table[page];

            log_line("oss: P%d requesting %s of address %d at time %u:%u",
                     slot, is_write ? "write" : "read",
                     address, shm->clock.sec, shm->clock.ns);

            if (frame >= 0)
                handle_page_hit(slot, frame, address, is_write);
            else
                handle_page_fault(slot, address, is_write);
        }
    }
}

static void process_device_queue(void)
{
    int i = 0;
    while (i < dev_count) {
        DevEntry *e = &dev_queue[i];

        if (!sim_reached(e->complete_sec, e->complete_ns)) {
            i++;
            continue;
        }

        int slot    = e->slot;
        int page    = e->address / 1024;
        int is_write = e->is_write;

        int frame = load_page(slot, page, is_write);
        (void)frame;

        shm->proctable[slot].blocked = 0;
        send_to_user(slot, MSG_GRANT);

        log_line("oss: Indicating to P%d that %s has happened to address %d at time %u:%u",
                 slot, is_write ? "write" : "read",
                 e->address, shm->clock.sec, shm->clock.ns);

        /* Remove by swap-with-last — do NOT increment i */
        dev_queue[i] = dev_queue[dev_count - 1];
        dev_count--;
    }
}

static void soft_deadlock_check(void)
{
    int i;
    if (currently_running == 0 || dev_count == 0) return;

    /* Check whether every running process is blocked */
    for (i = 0; i < MAX_PROCESSES; i++) {
        if (shm->proctable[i].occupied && !shm->proctable[i].blocked)
            return;  /* at least one unblocked process */
    }

    /* All running processes are waiting on disk I/O — advance to soonest completion */
    unsigned int min_s = UINT_MAX, min_ns = UINT_MAX;
    for (i = 0; i < dev_count; i++) {
        if (dev_queue[i].complete_sec < min_s ||
            (dev_queue[i].complete_sec == min_s && dev_queue[i].complete_ns < min_ns)) {
            min_s  = dev_queue[i].complete_sec;
            min_ns = dev_queue[i].complete_ns;
        }
    }

    if (min_s != UINT_MAX && !sim_reached(min_s, min_ns)) {
        log_line("oss: Soft deadlock detected — advancing clock to %u:%u", min_s, min_ns);
        shm->clock.sec = min_s;
        shm->clock.ns  = min_ns;
    }
}

/* Returns 1 if a MSG_TURN was sent, 0 if all processes are busy/absent. */
static int dispatch_one_turn(void)
{
    int checked, i;
    for (checked = 0; checked < MAX_PROCESSES; checked++) {
        i = rr_index % MAX_PROCESSES;
        rr_index++;
        if (!shm->proctable[i].occupied) continue;
        if (shm->proctable[i].blocked)   continue;
        /* Mark blocked before sending so we don't double-dispatch this slot. */
        shm->proctable[i].blocked = 1;
        send_to_user(i, MSG_TURN);
        return 1;
    }
    return 0;
}

/* ══════════════════════════════════════════════════════════════════
   Periodic output
   ══════════════════════════════════════════════════════════════════ */

static void print_memory_layout(void)
{
    int f, i, p;

    log_line("oss: Current memory layout at time %u:%u is:",
             shm->clock.sec, shm->clock.ns);
    log_line("      %-10s %-10s %-8s %-4s", "Occupied", "DirtyBit", "Process", "Page");

    for (f = 0; f < NUM_FRAMES; f++) {
        Frame *fr = &shm->frames[f];
        log_line("Frame %2d: %-10s %-10d %-8d %-4d",
                 f,
                 fr->occupied ? "Yes" : "No",
                 fr->dirty,
                 fr->occupied ? fr->owner_slot : -1,
                 fr->occupied ? fr->page       : -1);
    }

    /* Print each active process's page table */
    for (i = 0; i < MAX_PROCESSES; i++) {
        if (!shm->proctable[i].occupied) continue;
        char buf[256];
        int  pos = 0;
        pos += snprintf(buf + pos, sizeof(buf) - pos, "[ ");
        for (p = 0; p < NUM_PAGES; p++) {
            pos += snprintf(buf + pos, sizeof(buf) - pos,
                            "%d ", shm->proctable[i].page_table[p]);
        }
        snprintf(buf + pos, sizeof(buf) - pos, "]");
        log_line("oss: P%d page table: %s", i, buf);
    }

    /* List processes currently blocked waiting on disk I/O */
    log_line("oss: Blocked processes:");
    int any_blocked = 0;
    for (i = 0; i < MAX_PROCESSES; i++) {
        if (shm->proctable[i].occupied && shm->proctable[i].blocked) {
            log_line("  P%d (pid %d) waiting for disk I/O",
                     i, (int)shm->proctable[i].pid);
            any_blocked = 1;
        }
    }
    if (!any_blocked)
        log_line("  (none)");
}

static void maybe_print_tables(void)
{
    unsigned int ts, tns;
    sim_add(last_print_s, last_print_ns, PRINT_INTERVAL_NS, &ts, &tns);
    if (!sim_reached(ts, tns)) return;

    print_memory_layout();

    last_print_s  = shm->clock.sec;
    last_print_ns = shm->clock.ns;
}

static void print_statistics(void)
{
    double pct = 0.0;
    if (stat_total_accesses > 0)
        pct = 100.0 * (double)stat_page_faults / (double)stat_total_accesses;

    log_line("oss: === Final Statistics ===");
    log_line("oss: Total memory accesses : %ld", stat_total_accesses);
    log_line("oss: Total reads           : %ld", stat_reads);
    log_line("oss: Total writes          : %ld", stat_writes);
    log_line("oss: Total page faults     : %ld", stat_page_faults);
    log_line("oss: Page fault rate       : %.2f%%", pct);
}

/* ══════════════════════════════════════════════════════════════════
   main
   ══════════════════════════════════════════════════════════════════ */

int main(int argc, char *argv[])
{
    int opt, done;

    while ((opt = getopt(argc, argv, "hn:s:t:i:f:")) != -1) {
        switch (opt) {
        case 'h': usage(argv[0]); return 0;
        case 'n': n_limit       = atoi(optarg); break;
        case 's': s_limit       = atoi(optarg); break;
        case 't': t_limit_s     = atoi(optarg); break;
        case 'i': launch_int_ns = (unsigned int)atoi(optarg) * 1000000u; break;
        case 'f': snprintf(logfile, sizeof(logfile), "%s", optarg); break;
        default:  usage(argv[0]); return 1;
        }
    }

    if (s_limit > MAX_RUNNING) s_limit = MAX_RUNNING;

    logfp = fopen(logfile, "w");
    if (!logfp) { perror("fopen logfile"); return 1; }

    setup_ipc();

    signal(SIGINT,  sig_handler);
    signal(SIGTERM, sig_handler);
    signal(SIGALRM, sig_handler);
    alarm(SIGALRM_LIMIT);
    start_real = time(NULL);

    log_line("oss: Started — n=%d s=%d t=%d i=%ums logfile=%s",
             n_limit, s_limit, t_limit_s,
             launch_int_ns / 1000000u, logfile);

    done = 0;
    while (!done) {
        reap_zombies();
        maybe_launch_user();
        process_messages();
        soft_deadlock_check();
        process_device_queue();
        /* Only advance the base clock when a process gets a turn, per the spec:
           "increment the clock each time before sending a message to a user". */
        if (dispatch_one_turn())
            clock_advance(CLOCK_INC_NS);
        maybe_print_tables();

        int stop = (total_launched >= n_limit)
                || ((time(NULL) - start_real) >= WALL_CLOCK_LIMIT);
        done = stop && (currently_running == 0);
    }

    print_statistics();
    cleanup_ipc();
    return 0;
}
