#pragma once
#include "ntp_client.h"

// Append fields to an already open status object and close it.
typedef bool (*report_sink_t)(void *, const char *, size_t);
bool clock_report(const clock_bank_t *bank, report_sink_t send, void *context);
