# ADR-0122: `request::on_trace()` and the step in a timeout's message

Status: implemented

## Context

`httpp curl -m 10 https://httpbin.org/get` once ended with `error: timed out after 10000 ms with 0 bytes received`, and the same host answered
over plain HTTP. Finding where it stood took strace and several rounds of guessing (a slow lookup, a filtered handshake, a stuck read), because
nothing said which step was running: `bytes_received` counts only the body, so it is `0` for a lookup that never ended, a handshake that never
ended and a server that never answered alike, and `-v` printed the request lines before anything had happened.

## Decision

- **A timeout names the step it happened in.** The connection knows what it is doing (`resolving the host`, `connecting`, `opening the proxy
  tunnel`, `negotiating with the SOCKS proxy`, `doing the TLS handshake`, `sending the request`, `waiting for the response`). A per-step timeout
  gives `error_message` = `timed out while <step>`, and the total limit (`max_time`) `total time limit reached while <step>`. The sentence
  without a step is unchanged. `httpp curl` shows the step after curl's own numbers: `error: timed out after 5001 ms with 0 bytes received (doing
  the TLS handshake)`.
- **`request::on_trace(std::function<void(trace_step, std::string_view)>)`** reports the steps towards the server while they happen:
  `resolved` ("host: address, ..."), `connected` ("address port N"), `reused` ("host:port"), `tls_established` ("TLSv1.3, TLS_AES_128_GCM_SHA256")
  and `sending`. It runs on the network thread, like `on_body`, `on_head` and `on_retry`. The callback is carried by `request_spec` and `async_job`,
  so a retry and a redirect report their steps too. A pooled connection forgets the callback when the request ends.
- **`httpp curl -v` uses it**: `* Resolved ...`, `* Connected to ...`, `* TLS handshake done (...)`, `* Re-using the connection to ...`. The `> ` request
  lines are printed at the `sending` step (the first one only), after the connection lines as in curl, and no longer before the request starts: a
  lookup that fails shows no `> GET` line.

## Rejected alternatives

- **A `phase` field in `response`.** The message already carries it, and a field would grow `response` for every consumer to rebuild.
- **Counting header bytes in `bytes_received`.** It would change what ADR-0097 promises (body bytes) and would still not say which step stood still.
- **Printing the steps from the engine through the logger.** `-v` is the user's switch for one command, a logger level is a process-wide one.

## Consequences

- C++ only for now; `on_trace` is not bound in Python.
- A script that matched `timed out` or `total time limit reached` exactly now sees a longer message when a step is known; matching the start still works.
- The `> ` lines of `-v` come later than before; a test that needs them on a failed lookup must not expect them.
