#ifndef PS4_LOG_H
#define PS4_LOG_H

// Asynchronous stdout/stderr (see ps4_log.c). Restores direct writes and waits until everything
// written so far has reached the original files. Async-signal-safe; safe to call repeatedly and
// from several threads.
void ps4_log_drain_sync(double timeout_s);

// Makes `fd` the file stdout and stderr end up in, and leaves them writing to it directly (the
// asynchronous pipes end here: what a crash would lose in them is what is needed most). For a host
// that opens its log after the library loaded, when the pipes already stand in for fd 1 and 2.
void ps4_log_redirect_to_fd(int fd);

#endif
