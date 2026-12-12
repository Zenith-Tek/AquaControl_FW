#ifndef __LOG_RETENTION_H__
#define __LOG_RETENTION_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * @brief Keeps a bounded, most-recent history of esp_log output in a
 *        dedicated flash partition ("logs", see partitions.csv) so this
 *        sender's log can be pulled on demand over LoRa (see
 *        send_log_dump_burst() in main.c) without needing a laptop on the
 *        console -- the sender has no internet of its own, unlike the
 *        receiver's equivalent Supabase Storage upload.
 *
 * Ring buffer over raw flash, sector-granularity (4KB): writes append
 * sequentially, and rolling into a new sector erases it first, which is what
 * makes this a ring rather than something that needs wear-levelling logic of
 * its own -- oldest sector is simply the next one due to be erased.
 *
 * Ported from Display_Audio_Project's audio_board/smart_token_display
 * modules of the same name (same module used verbatim on the receiver) --
 * keep in sync if the design changes there.
 *
 * Retrieval: type DUMPLOGS + Enter into the same serial console used for
 * `idf.py monitor`; see the RX-listener task started by log_retention_init().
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
 *         the stream early (e.g. the LoRa burst gave up). */
typedef bool (*log_retention_sink_t)(const uint8_t *data, size_t len, void *ctx);

/**
 * @brief Stream retained log content to `sink` without ever buffering the
 *        whole thing in RAM -- used for the on-demand LoRa dump burst.
 *
 * @param max_recent_bytes  0 = stream everything retained. Nonzero = skip
 *        forward and stream only the last this-many bytes.
 * @return false if the partition is unavailable or `sink` aborted early.
 */
bool log_retention_stream(log_retention_sink_t sink, void *ctx, size_t max_recent_bytes);

#endif /* __LOG_RETENTION_H__ */
