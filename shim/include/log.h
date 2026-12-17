/* Log sink: persistent RAM log always, screen console once it exists. */
#ifndef SURNIA_LOG_H
#define SURNIA_LOG_H

#include "console.h"
#include "plog.h"

void log_init(struct plog *p);
/* Starts mirroring to the console and replays what was logged before it. */
void log_attach_console(struct console *c, void (*flush)(void));
void log_detach_console(void);
/* Non-zero while the console is being drawn (the fault path checks it). */
int log_in_console(void);
void klog(enum con_color col, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/* Redraws the console from the tail of the current log. */
void log_replay(void);

#endif
