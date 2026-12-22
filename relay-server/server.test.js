import test from 'node:test';
import assert from 'node:assert/strict';
import net from 'node:net';
import dgram from 'node:dgram';
import crypto from 'node:crypto';
import { createAetherServer } from './server.js';

const WS_GUID = '258EAFA5-E914-47DA-95CA-C5AB0DC85B11';

function createMaskedTextFrame(text) {
  const payload = Buffer.from(text, 'utf8');
  const mask = crypto.randomBytes(4);
  let header;
  if (payload.length < 126) {
    header = Buffer.allocUnsafe(2);
    header[0] = 0x81;
    header[1] = 0x80 | payload.length;
  } else {
    header = Buffer.allocUnsafe(4);
    header[0] = 0x81;
    header[1] = 0x80 | 126;
    header.writeUInt16BE(payload.length, 2);
  }
  const masked = Buffer.allocUnsafe(payload.length);
  for (let i = 0; i < payload.length; i++) masked[i] = payload[i] ^ mask[i & 3];
  return Buffer.concat([header, mask, masked]);
}

function connectWs(port) {
  return new Promise((resolve, reject) => {
    const key = crypto.randomBytes(16).toString('base64');
    const socket = net.connect(port, '127.0.0.1', () => {
      socket.write(
        `GET / HTTP/1.1\r\nHost: 127.0.0.1:${port}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: ${key}\r\nSec-WebSocket-Version: 13\r\n\r\n`
      );
    });

    let upgraded = false;
    let buf = Buffer.alloc(0);
    const waiters = [];
    const queue = [];

    const pushMsg = (json) => {
      if (waiters.length > 0) waiters.shift()(json);
      else queue.push(json);
    };

    socket.on('data', (chunk) => {
      buf = Buffer.concat([buf, chunk]);
      if (!upgraded) {
        const end = buf.indexOf('\r\n\r\n');
        if (end === -1) return;
        const headers = buf.subarray(0, end).toString('utf8');
        const expected = crypto.createHash('sha1').update(key + WS_GUID).digest('base64');
        assert.ok(headers.includes(expected), 'Invalid Sec-WebSocket-Accept');
        upgraded = true;
        buf = buf.subarray(end + 4);
        resolve({
          send(obj) {
            socket.write(createMaskedTextFrame(JSON.stringify(obj)));
          },
          next() {
            if (queue.length > 0) return Promise.resolve(queue.shift());
            return new Promise((r) => waiters.push(r));
          },
          close() {
            socket.destroy();
          }
        });
      }

      while (upgraded && buf.length >= 2) {
        let len = buf[1] & 0x7F;
        let offset = 2;
        if (len === 126) {
          if (buf.length < 4) return;
          len = buf.readUInt16BE(2);
          offset = 4;
        }
        if (buf.length < offset + len) return;
        const text = buf.subarray(offset, offset + len).toString('utf8');
        buf = buf.subarray(offset + len);
        if ((text.startsWith('{'))) pushMsg(JSON.parse(text));
      }
    });
    socket.on('error', reject);
  });
}

test('Signaling room match, candidate exchange, UDP echo, and E2EE UDP relay', async () => {
  const srv = createAetherServer({ host: '127.0.0.1', httpPort: 0, udpPort: 0, quiet: true });
  const { httpPort, udpPort } = await srv.start();

  const hostWs = await connectWs(httpPort);
  const clientWs = await connectWs(httpPort);

  try {
    hostWs.send({
      type: 'register_host',
      hostCode: 'TEST1234',
      name: 'Gaming-PC',
      codec: 'h264',
      width: 1920,
      height: 1080,
      fps: 60
    });
    const reg = await hostWs.next();
    assert.equal(reg.type, 'host_registered');
    assert.equal(reg.hostCode, 'TEST1234');
    assert.equal(reg.relayUdpPort, udpPort);

    clientWs.send({ type: 'join_host', hostCode: 'TEST1234', clientName: 'iPhone-16' });
    const hostMatch = await hostWs.next();
    const clientMatch = await clientWs.next();
    assert.equal(hostMatch.type, 'peer_matched');
    assert.equal(clientMatch.type, 'peer_matched');
    assert.equal(hostMatch.roomId, clientMatch.roomId);
    assert.equal(hostMatch.relayToken, clientMatch.relayToken);

    clientWs.send({
      type: 'candidate',
      roomId: clientMatch.roomId,
      candidateType: 'local',
      ip: '192.168.1.50',
      port: 51234
    });
    const forwarded = await hostWs.next();
    assert.equal(forwarded.type, 'candidate');
    assert.equal(forwarded.ip, '192.168.1.50');

    // UDP Echo + Relay test
    const hostUdp = dgram.createSocket('udp4');
    const clientUdp = dgram.createSocket('udp4');
    await Promise.all([
      new Promise((r) => hostUdp.bind(0, '127.0.0.1', r)),
      new Promise((r) => clientUdp.bind(0, '127.0.0.1', r))
    ]);

    const token = Buffer.from(hostMatch.relayToken, 'hex');
    const echoReq = Buffer.alloc(16);
    echoReq[0] = 0xAF;
    echoReq[1] = 1;
    echoReq[2] = 0x03;
    echoReq[3] = 0x01;
    const echoResp = await new Promise((resolve) => {
      hostUdp.once('message', resolve);
      hostUdp.send(echoReq, udpPort, '127.0.0.1');
    });
    assert.equal(echoResp[2], 0x04);
    assert.equal(echoResp.readUInt16BE(20), hostUdp.address().port);

    // Bind both peers and relay a packet Host -> Client
    const makePacket = (msgType, role, payload) => {
      const hdr = Buffer.alloc(16);
      hdr[0] = 0xAF;
      hdr[1] = 1;
      hdr[2] = msgType;
      hdr[3] = role;
      token.copy(hdr, 4);
      return Buffer.concat([hdr, payload]);
    };

    const bindHost = makePacket(0x01, 0x01, Buffer.alloc(0));
    const bindClient = makePacket(0x01, 0x02, Buffer.alloc(0));
    hostUdp.send(bindHost, udpPort, '127.0.0.1');
    clientUdp.send(bindClient, udpPort, '127.0.0.1');
    await new Promise((r) => setTimeout(r, 40));

    const secretPayload = Buffer.from([0xAE, 0x11, 0x20, 0x01, 1, 2, 3, 4, 5, 6, 7, 8]);
    const relayed = await new Promise((resolve) => {
      clientUdp.once('message', resolve);
      hostUdp.send(makePacket(0x02, 0x01, secretPayload), udpPort, '127.0.0.1');
    });
    assert.deepEqual(relayed.subarray(16), secretPayload);

    hostUdp.close();
    clientUdp.close();
  } finally {
    hostWs.close();
    clientWs.close();
    await srv.stop();
  }
});
