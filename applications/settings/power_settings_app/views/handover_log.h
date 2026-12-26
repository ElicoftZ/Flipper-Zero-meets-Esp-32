#pragma once

#include <gui/view.h>

typedef struct HandoverLog HandoverLog;

HandoverLog* handover_log_alloc(void);

void handover_log_free(HandoverLog* handover_log);

View* handover_log_get_view(HandoverLog* handover_log);

void handover_log_reset(HandoverLog* handover_log);

void handover_log_update(HandoverLog* handover_log);
