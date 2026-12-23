#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Maximum accepted live JPEG snapshot size (bytes). Exceeding this fails closed (503).
#define SNAPSHOT_MAX_BYTES (128u * 1024u)

typedef void (*snapshot_cb)(bool ok, const uint8_t *jpeg, size_t len, void *ctx);

// Load snapshot target & Digest credentials from the owner-only (0600) private config file.
// Uses host (or optional snapshot_host), optional snapshot_port (default 80),
// optional snapshot_path (default /snapshot.jpg), and user/pass.
bool snapshot_client_configure(const char *conf_path);

// Returns true when live snapshot mode is active (production fail-closed; never synthetic).
bool snapshot_client_enabled(void);

// Start a single non-blocking RFC 2617 HTTP Digest GET for a live JPEG snapshot.
// Invokes cb on ADK's run loop when complete or failed. Returns false if busy/unconfigured.
bool snapshot_client_fetch(snapshot_cb cb, void *ctx);

// Cancel any in-flight snapshot fetch and close its socket/timer immediately.
void snapshot_client_cancel(void);

// Cancel any in-flight fetch and zero credentials/buffers on shutdown.
void snapshot_client_shutdown(void);
