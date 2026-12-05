"use strict";

const assert = require("node:assert/strict");
const { spawn } = require("node:child_process");
const { once } = require("node:events");
const readline = require("node:readline");
const { Manager } = require("socket.io-client");

async function main() {
  const [executable, format, transport] = process.argv.slice(2);
  const server = spawn(executable, [format], { stdio: ["pipe", "pipe", "inherit"] });
  const stopped = once(server, "exit");
  let manager;

  try {
    const output = readline.createInterface({ input: server.stdout });
    const [port] = await Promise.race([
      once(output, "line"),
      stopped.then(([code]) => { throw new Error(`server exited before listening (${code})`); }),
    ]);
    assert.match(port, /^[0-9]+$/);

    const options = { autoConnect: false, reconnection: false, timeout: 3000 };
    if (format === "msgpack") options.parser = require("socket.io-msgpack-parser");
    if (transport === "websocket") options.transports = ["websocket"];
    manager = new Manager(`http://127.0.0.1:${port}`, options);
    const root = manager.socket("/");
    const chat = manager.socket("/chat");
    const missing = manager.socket("/missing");
    const sockets = [root, chat, missing];
    try {
      const connected = [root, chat].map((socket) => new Promise((resolve, reject) => {
        socket.once("connect", resolve);
        socket.once("connect_error", reject);
      }));
      const rejected = once(missing, "connect_error");
      const closed = new Promise((_, reject) => {
        manager.once("close", (reason) => reject(new Error(`transport closed: ${reason}`)));
      });
      for (const socket of sockets) socket.connect();
      const [, , [reason]] = await Promise.race([Promise.all([...connected, rejected]), closed]);
      assert.match(reason.message, /invalid namespace/i);
      assert.equal(root.io.engine.transport.name, transport);
      assert.notEqual(root.id, chat.id);
      assert.notEqual(root.id, root.io.engine.id);

      const args = { nested: [Buffer.from([0, 1, 255])] };
      chat.on("question", (value, reply) => {
        assert.deepEqual(value, args);
        reply(value);
      });
      assert.deepEqual(await chat.timeout(3000).emitWithAck("echo", args), args);
      assert.deepEqual(await chat.timeout(3000).emitWithAck("probe", args), args);

      chat.disconnect();
      assert.equal(root.connected, true);
      assert.deepEqual(await root.timeout(3000).emitWithAck("echo", args), args);
    } finally {
      for (const socket of sockets) socket.disconnect();
    }
  } finally {
    server.stdin.end();
    const kill = setTimeout(() => server.kill(), 3000);
    try {
      assert.equal((await stopped)[0], 0);
    } finally {
      clearTimeout(kill);
    }
  }
}

main().catch((error) => {
  console.error(error);
  process.exitCode = 1;
});
