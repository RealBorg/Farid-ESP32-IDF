#pragma once
#include "farid.h"

// Timing producers submit value copies to a single clock-bank owner.
void clock_service_start(void);
void clock_local_update(const receiver_t *r);
void clock_service_pause(void);
void clock_service_resume(void);
void receiver_activity(activity_t *out);
