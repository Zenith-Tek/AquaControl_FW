#ifndef __ERROR_REPORT_H__
#define __ERROR_REPORT_H__

#include <stdbool.h>

/**
 * @brief Installs an esp_log hook that feeds every log line into
 *        log_retention.c, and starts the worker task that uploads the
 *        retained log ring buffer to Supabase Storage (device-logs bucket)
 *        either automatically (repeated unclassified errors) or on demand
 *        (error_report_trigger_now(), wired to the remote "receiver log
 *        request" toggle on the device_control table).
 *
 * Call once, after log_retention_init() and before anything you want
 * captured logs from.
 */
void error_report_init(void);

/** @brief Request an upload for `error_tag`, debounced (at most once per tag
 *         per 10 minutes) -- for automatic triggers. */
void error_report_trigger(const char *error_tag);

/** @brief Same as error_report_trigger() but bypasses the debounce and jumps
 *         the queue -- for an explicit, user-initiated request. */
void error_report_trigger_now(const char *error_tag);

#endif /* __ERROR_REPORT_H__ */
