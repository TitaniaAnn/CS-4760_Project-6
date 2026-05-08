#ifndef SHARED_H
#define SHARED_H

#include <sys/types.h>

/* ── Memory layout ─────────────────────────────────────────────── */
#define NUM_PAGES        16
#define NUM_FRAMES       64
#define MAX_PROCESSES    20
#define MAX_RUNNING      18

/* ── IPC Keys ───────────────────────────────────────────────────── */
#define SHM_KEY   0x47607
#define MSG_KEY   0x47608

/* ── Clock increments (nanoseconds) ─────────────────────────────── */
#define CLOCK_INC_NS      10000000u   /* 10 ms base per main-loop tick   */
#define ACCESS_HIT_NS     100u        /* +100 ns for successful page hit  */
#define DISK_IO_NS        14000000u   /* +14 ms per disk I/O event       */

/* ── Periodic output interval ───────────────────────────────────── */
#define PRINT_INTERVAL_NS 500000000u  /* 0.5 simulated seconds           */

/* ── Hard limits ────────────────────────────────────────────────── */
#define MAX_LOG_LINES     10000
#define SIGALRM_LIMIT     30          /* wall-clock seconds before forced exit */
#define WALL_CLOCK_LIMIT  5           /* wall-clock seconds before stop forking */

/* ── Message action codes ───────────────────────────────────────── */
#define MSG_TURN      0   /* oss → user: your turn                   */
#define MSG_REQUEST   1   /* user → oss: memory access request       */
#define MSG_GRANT     2   /* oss → user: access granted              */
#define MSG_TERMINATE 3   /* bidirectional: terminate / ack          */

/* ── Simulated clock ────────────────────────────────────────────── */
typedef struct {
    unsigned int sec;
    unsigned int ns;
} SimClock;

/* ── Process control block ──────────────────────────────────────── */
typedef struct {
    int   occupied;
    pid_t pid;
    int   page_table[NUM_PAGES];  /* frame index, or -1 if not loaded */
    int   blocked;                /* 1 = waiting in device queue      */
    int   accesses;               /* total memory requests made       */
    int   page_faults;            /* page faults incurred             */
} PCB;

/* ── Frame table entry ──────────────────────────────────────────── */
typedef struct {
    int occupied;    /* 1 = frame holds a page           */
    int dirty;       /* 1 = written to since last load   */
    int owner_slot;  /* proctable index; -1 if free      */
    int page;        /* logical page number; -1 if free  */
} Frame;

/* ── Shared memory segment ──────────────────────────────────────── */
typedef struct {
    SimClock clock;
    PCB      proctable[MAX_PROCESSES];
    Frame    frames[NUM_FRAMES];
} SharedMem;

/* ── IPC message ────────────────────────────────────────────────── */
typedef struct {
    long mtype;       /* 1 = to oss; worker_pid = to that worker */
    int  sender_slot; /* proctable index of sender               */
    int  address;     /* logical address 0–16383                 */
    int  is_write;    /* 0 = read, 1 = write                     */
    int  msg_action;  /* MSG_TURN / MSG_REQUEST / MSG_GRANT / MSG_TERMINATE */
} Message;

#endif /* SHARED_H */
