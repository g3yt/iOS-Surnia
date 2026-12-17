/* Stackshot buffer parser: see snap.h for the layout. */
#include "snap.h"

#include <stddef.h>

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t le64(const uint8_t *p)
{
    return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
}

int ss_parse(const uint8_t *buf, uint32_t len, struct ss_snapshot *s)
{
    uint32_t off = 0;
    struct ss_task *task = NULL;
    s->ntasks = s->nthreads = 0;
    s->bad_offset = 0;
    while (off < len) {
        s->bad_offset = off;
        if (len - off < 4)
            return SS_ETRUNC;
        uint32_t magic = le32(buf + off);
        if (magic == SS_TASK_MAGIC) {
            if (len - off < SS_TASK_SIZE)
                return SS_ETRUNC;
            if (s->ntasks == s->max_tasks)
                return SS_EFULL;
            const uint8_t *p = buf + off;
            task = &s->tasks[s->ntasks++];
            task->pid = (int32_t)le32(p + 4);
            task->nload = le32(p + 8);
            task->suspend_count = (int32_t)le32(p + 28);
            task->task_size = (int32_t)le32(p + 32);
            task->faults = (int32_t)le32(p + 36);
            task->flags = p[48];
            for (int i = 0; i < 17; i++)
                task->comm[i] = (char)p[49 + i];
            task->comm[17] = 0;
            task->first_thread = s->nthreads;
            task->nthreads = 0;
            off += SS_TASK_SIZE;
            uint32_t n = task->nload;
            if (n > (len - off) / SS_LOADINFO_SIZE)
                return SS_ETRUNC;
            task->load = buf + off;
            off += n * SS_LOADINFO_SIZE;
        } else if (magic == SS_THREAD_MAGIC) {
            if (!task)
                return SS_EORDER;
            if (len - off < SS_THREAD_SIZE)
                return SS_ETRUNC;
            if (s->nthreads == s->max_threads)
                return SS_EFULL;
            const uint8_t *p = buf + off;
            struct ss_thread *t = &s->threads[s->nthreads];
            t->nkern = le32(p + 4);
            t->nuser = le32(p + 8);
            t->wait_event = le64(p + 12);
            t->continuation = le64(p + 20);
            t->tid = le64(p + 28);
            t->user_time = le64(p + 36);
            t->system_time = le64(p + 44);
            t->state = (int32_t)le32(p + 52);
            t->sched_pri = (int32_t)le32(p + 56);
            t->flags = p[64];
            off += SS_THREAD_SIZE;
            if (t->flags & SS_F_DISPATCH_SERIAL) {
                if (len - off < 8)
                    return SS_ETRUNC;
                off += 8;
            }
            /* 64-bit user frames are (pc, fp) pairs of 64-bit words: not on this kernel. */
            uint32_t ufs = (t->flags & SS_F_USER64) ? 16 : SS_FRAME_SIZE;
            if (t->nkern > (len - off) / SS_FRAME_SIZE)
                return SS_ETRUNC;
            t->kframes = buf + off;
            off += t->nkern * SS_FRAME_SIZE;
            if (t->nuser > (len - off) / ufs)
                return SS_ETRUNC;
            t->uframes = buf + off;
            off += t->nuser * ufs;
            if (ufs != SS_FRAME_SIZE)
                t->nuser = 0;
            s->nthreads++;
            task->nthreads++;
        } else {
            return SS_EMAGIC;
        }
    }
    s->bad_offset = off;
    return 0;
}
