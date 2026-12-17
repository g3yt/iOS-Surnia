/* iOS 6.1.3 (xnu-2107) system calls used by surniamon; numbers and argument
 * counts checked against 10B329's sysent table (0x802f00b8). */
#ifndef SURNIAMON_SYS_H
#define SURNIAMON_SYS_H

#include <stdint.h>

long sys7(long num, long a0, long a1, long a2, long a3, long a4, long a5, long a6);
int sys_gettimeofday(uint32_t out[2]);

#define SYS_exit 1
#define SYS_read 3
#define SYS_write 4
#define SYS_open 5
#define SYS_close 6
#define SYS_fsync 95
#define SYS_rename 128
#define SYS_getpid 20
#define SYS_select 93
#define SYS_getdirentries 196
#define SYS_mmap 197
#define SYS_lseek 199
#define SYS_sysctl 202
#define SYS_shared_region_check_np 294
#define SYS_proc_info 336
#define SYS_stack_snapshot 365

#define IOS_O_RDONLY 0
#define IOS_O_WRONLY 1
#define IOS_O_APPEND 0x8
#define IOS_O_CREAT 0x200
#define IOS_O_TRUNC 0x400
#define IOS_O_NOCTTY 0x20000
#define IOS_PROT_READ 1
#define IOS_PROT_WRITE 2
#define IOS_MAP_PRIVATE 2
#define IOS_MAP_ANON 0x1000
#define IOS_SEEK_END 2

static inline long sys_write(int fd, const void *p, uint32_t n)
{
    return sys7(SYS_write, fd, (long)p, (long)n, 0, 0, 0, 0);
}
static inline long sys_open(const char *path, int flags)
{
    return sys7(SYS_open, (long)path, flags, 0, 0, 0, 0, 0);
}
/* open(path, flags, mode): for O_CREAT. */
static inline long sys_open_mode(const char *path, int flags, int mode)
{
    return sys7(SYS_open, (long)path, flags, mode, 0, 0, 0, 0);
}
static inline long sys_fsync(int fd)
{
    return sys7(SYS_fsync, fd, 0, 0, 0, 0, 0, 0);
}
static inline long sys_rename(const char *from, const char *to)
{
    return sys7(SYS_rename, (long)from, (long)to, 0, 0, 0, 0, 0);
}
static inline long sys_close(int fd)
{
    return sys7(SYS_close, fd, 0, 0, 0, 0, 0, 0);
}
/* mmap(addr, len, prot, flags, fd, off_t pos): pos is r5:r6. */
static inline long sys_mmap(uint32_t len, int prot, int flags, int fd)
{
    return sys7(SYS_mmap, 0, (long)len, prot, flags, fd, 0, 0);
}
/* lseek(fd, off_t offset, whence): offset is r1:r2; the low word of the result. */
static inline long sys_lseek_end(int fd)
{
    return sys7(SYS_lseek, fd, 0, 0, IOS_SEEK_END, 0, 0, 0);
}
static inline long sys_getpid(void)
{
    return sys7(SYS_getpid, 0, 0, 0, 0, 0, 0, 0);
}
/* proc_info(callnum, pid, flavor, uint64_t arg, buffer, buffersize). */
static inline long sys_proc_info(int call, int pid, int flavor, uint32_t arg, void *buf, uint32_t size)
{
    return sys7(SYS_proc_info, call, pid, flavor, (long)arg, 0, (long)buf, (long)size);
}
/* stack_snapshot(pid, tracebuf, size, flags, dispatch_offset): bytes written. */
static inline long sys_stack_snapshot(int pid, void *buf, uint32_t size, uint32_t flags)
{
    return sys7(SYS_stack_snapshot, pid, (long)buf, (long)size, (long)flags, 0, 0, 0);
}
static inline long sys_sysctl(const int *name, uint32_t namelen, void *old, uint32_t *oldlen, const void *new_,
                              uint32_t newlen)
{
    return sys7(SYS_sysctl, (long)name, (long)namelen, (long)old, (long)oldlen, (long)new_, (long)newlen, 0);
}
/* shared_region_check_np(uint64_t *start): where this task's shared cache is mapped. */
static inline long sys_shared_region_check_np(uint64_t *start)
{
    return sys7(SYS_shared_region_check_np, (long)start, 0, 0, 0, 0, 0, 0);
}
/* getdirentries(fd, buf, nbytes, long *basep): old 32-bit struct dirent records. */
static inline long sys_getdirentries(int fd, void *buf, uint32_t n, long *base)
{
    return sys7(SYS_getdirentries, fd, (long)buf, (long)n, (long)base, 0, 0, 0);
}
/* select(0, NULL, NULL, NULL, &tv) as a sleep; struct timeval is two 32-bit words here. */
static inline void sys_sleep_ms(uint32_t ms)
{
    int32_t tv[2] = { (int32_t)(ms / 1000), (int32_t)((ms % 1000) * 1000) };
    sys7(SYS_select, 0, 0, 0, 0, (long)tv, 0, 0);
}

#endif
