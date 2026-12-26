# Guest trace extension (v1)

This extends Nexia's **private paired** diagnostic inbox, not the upstream public telemetry service. Do not send this data to another origin. The server extension is required before uploads will work.

## POST /api/trace

Use the existing HTTPS origin and X-Nexia-Token authentication header. Reject expired or unauthorized pairings before storage. Content-Type is text/plain. Preserve existing rate limits and owner isolation.

- Capability request: exact body `NEXIA_TRACE_V1`. Respond HTTP 200 with exact text `ready` only when the endpoint can authenticate, validate and persist this schema.
- Trace request: first line `NEXIA_TRACE_V1|<32 lowercase hex report ID>|<four-part app version>\n`, followed by the fixed numeric CSV header and 1–4096 rows. Maximum request size is 8 MiB. Use the version-specific column list produced by `uwp/app/uwp_guest_trace.h`. Every cell must be a nonnegative uint64 integer, not a string, expression, raw log, address or credential. Reject malformed rows, oversized input, and unknown schemas before storage.
- On durable private storage, respond HTTP 200 with exact text `saved`. Key idempotency to the authenticated pairing owner and report ID; repeated identical requests must return saved without making duplicate rows. Never include the pairing token or raw request body in public logs or links.
- On a missing capability or rejected transfer, the client retains a bounded local queue and the latest CSV. Existing reports use their unchanged /api/report protocol.

The file contains frame timing and aggregate diagnostic counters only. CPU samples are repeated across intervening frames and must be deduplicated before averaging. Waits are charged on completion and correlations do not imply causation.

The client implementation is tested with synthetic numeric payloads. The server must implement and test this contract independently before claiming live delivery.
