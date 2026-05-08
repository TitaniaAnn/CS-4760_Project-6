/* user.c — Simulated user process for CS 4760 Project 6 (Virtual Memory)
 * Author: Cynthia Matsakis
 * Date:   2026-04-21
 *
 * Receives a turn message from oss, sends a random memory read/write request,
 * then blocks until oss responds with MSG_GRANT. Exits when the simulated
 * time limit is reached or oss sends MSG_TERMINATE.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/shm.h>
#include <sys/types.h>
#include <unistd.h>

#include "shared.h"

/* ── Static globals ─────────────────────────────────────────────── */
static SharedMem *shm    = NULL;
static int        shmid  = -1;
static int        msgid  = -1;
static int        my_slot = -1;

/* ── Helpers ────────────────────────────────────────────────────── */

static int sim_exceeded(unsigned int sta_s, unsigned int sta_ns,
                        unsigned int lim_s, unsigned int lim_ns)
{
    /* Deadline = start + limit */
    unsigned int dead_ns = sta_ns + lim_ns;
    unsigned int dead_s  = sta_s  + lim_s;
    if (dead_ns >= 1000000000u) { dead_s++; dead_ns -= 1000000000u; }

    if (shm->clock.sec > dead_s)  return 1;
    if (shm->clock.sec == dead_s && shm->clock.ns >= dead_ns) return 1;
    return 0;
}

static void send_to_oss(int address, int is_write, int action)
{
    Message msg;
    memset(&msg, 0, sizeof(msg));
    msg.mtype      = 1L;
    msg.sender_slot = my_slot;
    msg.address    = address;
    msg.is_write   = is_write;
    msg.msg_action = action;
    if (msgsnd(msgid, &msg, sizeof(msg) - sizeof(long), 0) == -1) {
        perror("user msgsnd");
        exit(1);
    }
}

static Message recv_from_oss(void)
{
    Message msg;
    memset(&msg, 0, sizeof(msg));
    if (msgrcv(msgid, &msg, sizeof(msg) - sizeof(long),
               (long)getpid(), 0) == -1) {
        perror("user msgrcv");
        exit(1);
    }
    return msg;
}

/* ══════════════════════════════════════════════════════════════════
   main
   ══════════════════════════════════════════════════════════════════ */

int main(int argc, char *argv[])
{
    if (argc != 6) {
        fprintf(stderr, "Usage: user slot limitSec limitNs startSec startNs\n");
        exit(1);
    }

    my_slot             = atoi(argv[1]);
    unsigned int lim_s  = (unsigned int)atoi(argv[2]);
    unsigned int lim_ns = (unsigned int)atoi(argv[3]);
    unsigned int sta_s  = (unsigned int)atoi(argv[4]);
    unsigned int sta_ns = (unsigned int)atoi(argv[5]);

    shmid = shmget(SHM_KEY, sizeof(SharedMem), 0666);
    if (shmid == -1) { perror("user shmget"); exit(1); }

    shm = (SharedMem *)shmat(shmid, NULL, SHM_RDONLY);
    if (shm == (SharedMem *)-1) { perror("user shmat"); exit(1); }

    msgid = msgget(MSG_KEY, 0666);
    if (msgid == -1) { perror("user msgget"); exit(1); }

    srand((unsigned int)getpid());

    while (1) {
        Message msg = recv_from_oss();

        if (msg.msg_action == MSG_TERMINATE) {
            shmdt(shm);
            exit(0);
        }

        /* Check simulated time limit */
        if (sim_exceeded(sta_s, sta_ns, lim_s, lim_ns)) {
            send_to_oss(0, 0, MSG_TERMINATE);
            shmdt(shm);
            exit(0);
        }

        /* Generate a random memory address */
        int page    = rand() % NUM_PAGES;          /* 0–15 */
        int offset  = rand() % 1024;               /* 0–1023 */
        int address = page * 1024 + offset;        /* 0–16383 */

        /* 80% reads, 20% writes */
        int is_write = (rand() % 100 < 20) ? 1 : 0;

        send_to_oss(address, is_write, MSG_REQUEST);

        /* Block here until oss responds with MSG_GRANT or MSG_TERMINATE.
         * On a page fault oss does not respond immediately; we stay
         * blocked in recv_from_oss until the disk I/O simulation completes. */
        msg = recv_from_oss();

        if (msg.msg_action == MSG_TERMINATE) {
            shmdt(shm);
            exit(0);
        }
        /* MSG_GRANT — continue loop */
    }

    /* unreachable */
    shmdt(shm);
    return 0;
}
