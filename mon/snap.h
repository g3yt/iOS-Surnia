/*
 * Parser for XNU stackshot buffers (stack_snapshot, system call 365), in the
 * layout iOS 6.1.3's kdp_stackshot writes (checked against 10B329's kernel,
 * 0x80009700-0x80009cc0, and machine_trace_thread, 0x80090c0c):
 *
 *   per task:   a packed 66-byte task_snapshot (magic 0xdecafbad), then
 *               nloadinfos 20-byte dyld_uuid_info records (load address, UUID);
 *   per thread: a packed 65-byte thread_snapshot (magic 0xfeedface), an 8-byte
 *               dispatch queue serial if ss_flags has kHasDispatchSerial, then
 *               nkern_frames and nuser_frames (pc, fp) pairs of 32-bit words.
 *               User frames start with (pc, sp) from the saved state, then
 *               (lr, r7), then the r7 chain.
 */
#ifndef SURNIAMON_SNAP_H
#define SURNIAMON_SNAP_H

#include <stdint.h>

#define SS_TASK_MAGIC 0xdecafbadu
#define SS_THREAD_MAGIC 0xfeedfaceu
#define SS_TASK_SIZE 66
#define SS_THREAD_SIZE 65
#define SS_LOADINFO_SIZE 20
#define SS_FRAME_SIZE 8

/* stack_snapshot flags */
#define SS_GET_DQ 0x1
#define SS_SAVE_LOADINFO 0x2

/* ss_flags */
#define SS_F_USER64 0x01
#define SS_F_DISPATCH_SERIAL 0x04
#define SS_F_TERMINATED 0x08
#define SS_F_PID_SUSPENDED 0x10

/* thread state bits (osfmk/kern/thread.h) */
#define TH_WAIT 0x01
#define TH_SUSP 0x02
#define TH_RUN 0x04
#define TH_UNINT 0x08
#define TH_IDLE 0x80

struct ss_thread {
    uint64_t tid;
    uint64_t wait_event;
    uint64_t continuation;
    uint64_t user_time;      /* mach absolute time units */
    uint64_t system_time;
    int32_t state;
    int32_t sched_pri;
    uint8_t flags;
    uint32_t nkern, nuser;
    const uint8_t *kframes;  /* nkern (pc, fp) pairs */
    const uint8_t *uframes;  /* nuser (pc, fp) pairs */
};

struct ss_task {
    int32_t pid;
    char comm[18];
    uint8_t flags;
    int32_t suspend_count;
    int32_t task_size;       /* resident pages */
    int32_t faults;
    uint32_t nload;
    const uint8_t *load;     /* nload (load address, 16-byte UUID) records */
    uint32_t first_thread;   /* index into ss_snapshot.threads */
    uint32_t nthreads;
};

struct ss_snapshot {
    struct ss_task *tasks;
    uint32_t max_tasks, ntasks;
    struct ss_thread *threads;
    uint32_t max_threads, nthreads;
    uint32_t bad_offset;     /* where parsing stopped, on an error */
};

#define SS_ETRUNC (-1)       /* a record runs past the end of the buffer */
#define SS_EMAGIC (-2)       /* no task or thread magic at bad_offset */
#define SS_EFULL (-3)        /* more tasks or threads than room */
#define SS_EORDER (-4)       /* a thread before any task */

int ss_parse(const uint8_t *buf, uint32_t len, struct ss_snapshot *s);

static inline uint32_t ss_frame_pc(const uint8_t *frames, uint32_t i)
{
    const uint8_t *p = frames + i * SS_FRAME_SIZE;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

#endif
