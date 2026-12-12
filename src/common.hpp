#pragma once

#include <util/platform.h>
#include <windows.h>
#include <stdio.h>
#include <stdint.h>

#include <obs.h>

#define do_log(level, format, ...) \
	do_log_source(level, "[win-capture-audio] (%s) " format, __func__, ##__VA_ARGS__)

inline static void do_log_source(int level, const char *format, ...)
{
	va_list args;
	va_start(args, format);

	blogva(level, format, args);

	va_end(args);
}

#define error(format, ...) do_log(LOG_ERROR, format, ##__VA_ARGS__)
#define warn(format, ...) do_log(LOG_WARNING, format, ##__VA_ARGS__)
#define info(format, ...) do_log(LOG_INFO, format, ##__VA_ARGS__)
#define debug(format, ...) do_log(LOG_DEBUG, format, ##__VA_ARGS__)

// Posts a worker thread the message that ends its loop. A full message queue
// rejects the post, and the join that follows would then wait forever for a
// thread that was never told to stop: wait for room instead. Any other
// failure means the thread is already gone, and the join returns at once.
inline void PostShutdownMessage(DWORD thread_id, UINT message)
{
	while (!PostThreadMessageW(thread_id, message, 0, 0)) {
		if (GetLastError() != ERROR_NOT_ENOUGH_QUOTA)
			return;

		Sleep(10);
	}
}
