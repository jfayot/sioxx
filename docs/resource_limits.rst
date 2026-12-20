Resource limits
===============

The built-in transports and decoders bound individual incoming messages.
These limits apply to both library-owned I/O and a caller-owned Asio context.
Set :cpp:member:`sioxx::client_options::limits` before constructing a client.
Each client keeps its own copy and uses it across reconnects and transport
fallback. All limits must be positive, and the decode depth must be between
1 and 512 inclusive. Invalid limits throw ``std::invalid_argument`` during
construction, before the custom parser factory is called.

.. code-block:: cpp

   sioxx::client_options options;
   options.limits.max_websocket_message_bytes = 32 * 1024 * 1024;
   options.limits.max_decode_depth = 64;
   sioxx::client client(options);

.. list-table:: Default incoming limits
   :header-rows: 1
   :widths: 25 26 15 34

   * - Input
     - ``resource_limits`` member
     - Default
     - On exceeding the limit
   * - WS or WSS message, including all fragments
     - ``max_websocket_message_bytes``
     - 16 MiB
     - The WebSocket connection closes.
   * - HTTP or HTTPS polling response body
     - ``max_polling_response_body_bytes``
     - 8 MiB, including all chunks
     - The transport reports an error and closes.
   * - Polling and proxy CONNECT response headers
     - ``max_http_response_header_bytes``
     - 8 KiB
     - The transport reports an error and closes.
   * - Polling network read buffer, including incomplete chunk metadata
     - ``max_polling_read_buffer_bytes``
     - 64 KiB
     - The transport reports an error and closes.
   * - JSON binary event or acknowledgement
     - ``max_binary_attachments`` and ``max_binary_packet_bytes``
     - 64 attachments and 8 MiB combined
     - The decoder discards the pending packet and resumes at the next text
       packet.
   * - JSON or MessagePack arrays and objects
     - ``max_decode_depth``
     - 128 nested containers
     - The Socket.IO decoder discards the packet; an over-limit Engine.IO
       handshake is rejected.

Decoder and framing review
--------------------------

The JSON and MessagePack decoders and Engine.IO handshake parser build their
JSON trees through the same depth-limited SAX handler. The handler does not
reserve arrays or objects from advertised MessagePack element counts. The
MessagePack decoder stops at the first parse error, including with older
nlohmann-json versions, so truncated strings and binary values are bounded
by the available input.

JSON binary assembly retains at most one pending packet. Attachment indices
must be unique and cover exactly the advertised count, so reconstruction
cannot expand one attachment into many copies. A new text packet replaces an
incomplete assembly, and an oversized attachment releases it.
The byte budget includes the Socket.IO header and all binary attachments.
The depth limit counts the outermost array or object as level one.

Polling delivers one packet at a time from its bounded response body. Packet
splitting and base64 decoding scan the available input; base64 output is no
larger than its encoded input. The HTTP body budget applies to declared
lengths, cumulative chunked bodies, and bodies delimited by connection close.
The Beast header budget and polling read buffer also limit framing metadata.
Proxy CONNECT responses skip their bodies and use the configured header
budget. CONNECT responses for HTTPS polling also use the polling read-buffer
limit. Beast handles the WebSocket Upgrade response with its own limits.

URL parsing and query construction operate on application-provided strings.
Applications accepting URLs or options from another trust boundary must bound
those values before connecting. Custom parsers must enforce their own decoding
and assembly limits. The transport and Engine.IO handshake limits still apply.

Operational boundaries
----------------------

Wire-size limits are not a process-memory quota. JSON trees, packet copies,
binary reconstruction, and application-retained values need additional memory.
There is no separate limit on the number of JSON values within a packet.

There is no receive-rate limit or global queue budget. Sustained traffic can
consume CPU and queue automatic heartbeat replies. Application emissions,
disconnected-event buffers, pending acknowledgements, and work dispatched by
callbacks also need application-level admission control. Use deployment-level
traffic and process limits when connecting to potentially hostile endpoints.

Polling requests have no request deadline. In library-owned I/O mode, a stalled
server or proxy can keep a blocking request and ``sync_close()`` waiting.
The receive-size checks do not provide a wall-clock shutdown guarantee.

Validation
----------

Unit tests exercise the exact polling body limit and one byte over it with
Content-Length, multiple chunks, and connection-close framing in both I/O
modes. They also reject oversized headers and chunk metadata. MessagePack
tests reject truncated strings, binary values, extensions, arrays, and maps
and verify decoding of the next valid packet.

The existing unit and E2E tests cover nesting, binary assembly limits and
recovery, and fragmented oversized WS/WSS messages. The sanitizer CI jobs fuzz
JSON, MessagePack, Engine.IO, URLs, and polling payloads. These checks cover
individual inputs; they do not establish a global memory or CPU bound under
sustained traffic.
