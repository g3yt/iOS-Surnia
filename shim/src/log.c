#include "lib.h"
#include "log.h"

static struct plog *plog;
static struct console *con;
static void (*con_flush)(void);
static volatile int drawing;

void log_init(struct plog *p)
{
    plog = p;
}

int log_in_console(void)
{
    return drawing;
}

void log_detach_console(void)
{
    con = 0;
    con_flush = 0;
}

void log_replay(void)
{
    static char tail[CON_MAX_COLS * 48];
    if (!con || !plog)
        return;
    uint32_t want = con->cols * con->rows;
    if (want > sizeof(tail))
        want = sizeof(tail);
    uint32_t n = plog_tail(plog->cur, plog->cur_data, tail, want);
    uint32_t start = 0;
    /* Start at a line boundary unless the whole log fits. */
    if (plog->cur->head > n)
        while (start < n && tail[start++] != '\n')
            ;
    drawing = 1;
    con_clear(con);
    con_set_color(con, CON_NORMAL);
    con_write(con, tail + start, n - start);
    drawing = 0;
    if (con_flush)
        con_flush();
}

void log_attach_console(struct console *c, void (*flush)(void))
{
    con = c;
    con_flush = flush;
    log_replay();
}

void klog(enum con_color col, const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = k_vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if ((unsigned)n >= sizeof(buf))
        n = sizeof(buf) - 1;

    if (plog)
        plog_write(plog, buf, (size_t)n);
    if (con) {
        drawing = 1;
        con_set_color(con, col);
        con_write(con, buf, (uint32_t)n);
        drawing = 0;
        if (con_flush)
            con_flush();
    }
}
