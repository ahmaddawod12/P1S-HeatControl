#pragma once

#include <stdbool.h>

/* Pause the fake controller's command dequeue without holding runtime locks. */
void host_control_queue_pause(bool paused);
bool host_control_queue_is_paused(void);
bool host_control_queue_has_command(void);
/* Model a tick-aligned reply wait ending before the absolute time deadline. */
void host_reply_queue_timeout_early(void);
/* Run a callback after the given number of semaphore releases on this thread. */
void host_after_semaphore_releases(unsigned count, void (*callback)(void));
