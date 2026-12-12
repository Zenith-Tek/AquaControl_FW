#ifndef __LOG_RETENTION_H__
#define __LOG_RETENTION_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * @brief Keeps a bounded, most-recent history of esp_log output in a
 *        dedicated flash partition ("logs", see partitions_esp32s3.csv) so a
 *        boot issue that happened while nobody had a laptop on the console
 *        can still be inspected after the fact, by pulling it from Supabase
 *        Storage instead of being physically present at the device.
 *
 * Ring buffer over raw flash, sector-granularity (4KB): writes append
 * sequentially, and rolling into a new sector erases it first, which is what
 * makes this a ring rather than something that needs wear-levelling logic of
 * its own -- oldest sector is simply the next one due to be erased.
 *
 * Ported from Display_Audio_Project's audio_board/smart_token_display
 * modules of the same name -- keep in sync if the design changes there.
 *
 * Retrieval: type DUMPLOGS + Enter into the same serial console used for
 * `idf.py monitor`; see the RX-listener task started by log_retention_init().
 * Also feeds error_report.c's log-report path (Supabase Storage upload).
 */

void log_retention_init(void);

/** @brief Append one already-formatted log line (no trailing newline needed
 *         -- one is added). Safe to call before init (no-op) and from any
 *         task; internally serialized. */
void log_retention_append(const char *line);

/** @brief Dump all retained log history out over the console, oldest first. */
void log_retention_dump(void);

/** @brief Total bytes of valid (non-erased) retained log content, oldest to
 *         newest -- same traversal log_retention_dump()/_stream() use. Does
 *         two flash-read passes when called from log_retention_stream() with
 *         a cap; cheap relative to the transfer it's sizing. */
size_t log_retention_total_size(void);

/** @brief Sink callback for log_retention_stream(): called with successive
 *         chunks of retained log text, oldest first. Return false to abort
 *         the stream early (e.g. the HTTP write failed). */
typedef bool (*log_retention_sink_t)(const uint8_t *data, size_t len, void *ctx);

/**
 * @brief Stream retained log content to `sink` without ever buffering the
 *        whole thing in RAM -- used for the cloud upload (feeds an HTTP
 *        write).
 *
 * @param max_recent_bytes  0 = stream everything retained. Nonzero = skip
 *        forward and stream only the last this-many bytes.
 * @return false if the partition is unavailable or `sink` aborted early.
 */
bool log_retention_stream(log_retention_sink_t sink, void *ctx, size_t max_recent_bytes);

#endif /* __LOG_RETENTION_H__ */
