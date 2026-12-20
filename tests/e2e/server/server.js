"use strict";

const fs = require("fs");
const http = require("http");
const https = require("https");
const path = require("path");
const { Server } = require("socket.io");

const mode = process.env.SIOXX_E2E_SERVER_MODE || "default";
const configuredPort = Number(process.env.SIOXX_E2E_PORT || 0);
const options = {};

if (mode === "polling-only") {
  options.transports = ["polling"];
} else if (mode === "msgpack") {
  options.parser = require("socket.io-msgpack-parser");
} else if (mode === "custom-options") {
  options.path = "/realtime/";
} else if (mode === "reject-handshake") {
  options.allowRequest = (_request, accept) => accept(null, false);
}

const tlsFixture = {
  tls: "localhost",
  "tls-wrong-host": "wrong-host",
  "tls-untrusted": "untrusted",
}[mode];
const httpServer =
  tlsFixture
    ? https.createServer({
        cert: fs.readFileSync(
          path.join(__dirname, "fixtures", `${tlsFixture}-test-cert.pem`)
        ),
        key: fs.readFileSync(
          path.join(__dirname, "fixtures", "localhost-test-key.pem")
        ),
      })
    : http.createServer();
const io = new Server(httpServer, options);

function installCommonHandlers(namespace) {
  namespace.on("connection", (socket) => {
    socket.on("namespace_with_ack", (acknowledgement) => {
      acknowledgement(socket.nsp.name);
    });
    socket.on("request_scoped_event", () => {
      socket.emit("scoped_event", socket.nsp.name);
    });
    socket.on("connection_headers_with_ack", (acknowledgement) => {
      acknowledgement({
        testHeader: socket.handshake.headers["x-sioxx-test"],
        transport: socket.conn.transport.name,
      });
    });
  });
}

installCommonHandlers(io.of("/"));
const e2e = io.of("/e2e");
installCommonHandlers(e2e);
installCommonHandlers(io.of("/e2e-a"));
installCommonHandlers(io.of("/e2e-b"));

io.of("/rejected").use((socket, next) => {
  next(new Error("unauthorized"));
});

if (mode === "custom-options") {
  io.of("/private").on("connection", (socket) => {
    socket.on("connection_details_with_ack", (acknowledgement) => {
      acknowledgement({
        auth: socket.handshake.auth,
        query: socket.handshake.query,
        transport: socket.conn.transport.name,
      });
    });
    socket.on("disconnect_namespace", (acknowledgement) => {
      acknowledgement();
      socket.disconnect();
    });
  });
}

const retryAttempts = new Map();

e2e.on("connection", (socket) => {
  socket.emit("server_arguments", 1, "two", { three: 3 });

  socket.emit("server_ack_request", 7, "question", (...reply) => {
    socket.emit("server_ack_reply_received", ...reply);
  });

  let timeoutProbeCount = 0;
  socket.on("timeout_probe", () => { ++timeoutProbeCount; });
  socket.on("timeout_probe_count", (acknowledge) => { acknowledge(timeoutProbeCount); });

  const bufferedEvents = [];
  socket.on("buffer_probe", (value, acknowledge) => {
    bufferedEvents.push(value);
    if (typeof acknowledge === "function") acknowledge(value);
  });
  socket.on("buffer_probe_log", (acknowledge) => { acknowledge(bufferedEvents); });
  socket.on("disconnect_namespace", () => { socket.disconnect(); });

  socket.on("retry_with_ack", (request, acknowledge) => {
    const attempt = (retryAttempts.get(request.id) || 0) + 1;
    retryAttempts.set(request.id, attempt);
    socket.emit("retry_attempt", request.id, attempt);
    if (request.dropFirst && attempt === 1) {
      socket.conn.close();
    } else if (request.ackAfter > 0 && attempt >= request.ackAfter) {
      acknowledge({ attempt, payload: request.payload });
    }
  });
  socket.on("retry_attempt_count", (id, acknowledge) => {
    acknowledge(retryAttempts.get(id) || 0);
  });

  socket.on("echo_with_ack", (...args) => {
    const acknowledgement = args.pop();
    acknowledgement({ received: args });
  });

  socket.on("transport_with_ack", (acknowledgement) => {
    acknowledgement(socket.conn.transport.name);
  });

  socket.on("request_websocket_limit_probe", (limit = 16 * 1024 * 1024) => {
    const transport = socket.conn.transport;
    if (transport.name !== "websocket") return;

    if (!Number.isInteger(limit) || limit < 128 || limit > 16 * 1024 * 1024)
      return;
    const prefix = `42${socket.nsp.name},["websocket_limit_probe","`;
    const suffix = '"]';
    const body = prefix + "x".repeat(limit - prefix.length - suffix.length);
    // Send one complete message at the limit and one fragmented message over it.
    transport.socket.send(body + suffix);
    transport.socket.send(body, { fin: false });
    transport.socket.send("x" + suffix, { fin: true });
  });

  socket.on("drop_websocket", () => {
    // Drop this connection while keeping the listener available for reconnect.
    socket.request.socket.destroy();
  });

  socket.on("drop_transport", (acknowledgement) => {
    acknowledgement("dropping");
    setTimeout(() => {
      if (process.send) {
        process.send(
          {
            type: "restart",
            port: httpServer.address().port,
          },
          () => process.exit(0)
        );
      } else {
        process.exit(0);
      }
    }, 10);
  });

  socket.on("msgpack_echo_with_ack", (...args) => {
    const acknowledgement = args.pop();
    acknowledgement(...args);
  });

  socket.on("json_binary_echo_with_ack", (...args) => {
    const acknowledgement = args.pop();
    acknowledgement(...args);
  });

  socket.on("request_json_binary_attachment_batches", () => {
    socket.emit(
      "json_binary_over_limit",
      Array.from({ length: 65 }, () => Buffer.from([0x42])),
    );
    socket.emit(
      "json_binary_within_limit",
      socket.conn.transport.name,
      Buffer.from([0x42]),
    );
  });

  socket.emit(
    "json_binary_ack_request",
    Buffer.from([0x00, 0x7f, 0xff]),
    { nested: [Buffer.from([0x01, 0x02])] },
    (...reply) => {
      socket.emit("json_binary_ack_reply_received", ...reply);
    },
  );
});

function close() {
  io.close(() => process.exit(0));
}

process.on("SIGTERM", close);
process.on("SIGINT", close);
process.on("message", (message) => {
  if (message === "shutdown") close();
});

httpServer.listen(configuredPort, "127.0.0.1", () => {
  const address = httpServer.address();
  if (process.send) {
    process.send({ type: "ready", mode, port: address.port });
  }
});
