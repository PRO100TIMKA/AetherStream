import http from 'node:http';
import dgram from 'node:dgram';
import crypto from 'node:crypto';
import { fileURLToPath } from 'node:url';

const WS_GUID = '258EAFA5-E914-47DA-95CA-C5AB0DC85B11';
const RELAY_MAGIC = 0xAF;
const RELAY_VERSION = 1;
const RELAY_BIND = 0x01;
const RELAY_DATA = 0x02;
const RELAY_ECHO_REQ = 0x03;
const RELAY_ECHO_RESP = 0x04;
const ROLE_HOST = 0x01;
const ROLE_CLIENT = 0x02;
const RELAY_HEADER_SIZE = 16;

const MAX_WS_PAYLOAD = 64 * 1024;
const ROOM_TTL_MS = 10 * 60 * 1000;
const SWEEP_INTERVAL_MS = 30 * 1000;

/**
 * Encodes a UTF-8 text message into an unmasked RFC 6455 server->client WebSocket frame.
 */
function encodeWsFrame(opcode, payloadBuffer) {
  const len = payloadBuffer.length;
  let header;
  if (len < 126) {
    header = Buffer.allocUnsafe(2);
    header[0] = 0x80 | opcode;
    header[1] = len;
  } else if (len <= 0xFFFF) {
    header = Buffer.allocUnsafe(4);
    header[0] = 0x80 | opcode;
    header[1] = 126;
    header.writeUInt16BE(len, 2);
  } else {
    header = Buffer.allocUnsafe(10);
    header[0] = 0x80 | opcode;
    header[1] = 127;
    header.writeBigUInt64BE(BigInt(len), 2);
  }
  return Buffer.concat([header, payloadBuffer]);
}

/**
 * Minimal RFC 6455 WebSocket connection wrapper with zero external dependencies.
 */
class SimpleWebSocket {
  constructor(socket, onMessage, onClose) {
    this.socket = socket;
    this.onMessage = onMessage;
    this.onClose = onClose;
    this.buffer = Buffer.alloc(0);
    this.closed = false;
    this.fragments = [];
    this.fragmentOpcode = 0;

    socket.on('data', (chunk) => this._onData(chunk));
    socket.on('close', () => this._handleClose());
    socket.on('error', () => this._handleClose());
  }

  sendJson(obj) {
    this.sendText(JSON.stringify(obj));
  }

  sendText(text) {
    if (this.closed || this.socket.destroyed) return;
    const payload = Buffer.from(text, 'utf8');
    this.socket.write(encodeWsFrame(0x1, payload));
  }

  sendPong(payload) {
    if (this.closed || this.socket.destroyed) return;
    this.socket.write(encodeWsFrame(0xA, payload));
  }

  close(code = 1000, reason = '') {
    if (this.closed) return;
    this.closed = true;
    try {
      const reasonBuf = Buffer.from(reason, 'utf8');
      const payload = Buffer.allocUnsafe(2 + reasonBuf.length);
      payload.writeUInt16BE(code, 0);
      reasonBuf.copy(payload, 2);
      if (!this.socket.destroyed) {
        this.socket.end(encodeWsFrame(0x8, payload));
      }
    } catch {
      this.socket.destroy();
    }
    this.onClose(this);
  }

  _handleClose() {
    if (this.closed) return;
    this.closed = true;
    this.onClose(this);
  }

  _onData(chunk) {
    if (this.closed) return;
    this.buffer = Buffer.concat([this.buffer, chunk]);

    while (this.buffer.length >= 2) {
      const b0 = this.buffer[0];
      const b1 = this.buffer[1];
      const fin = (b0 & 0x80) !== 0;
      const opcode = b0 & 0x0F;
      const masked = (b1 & 0x80) !== 0;
      let payloadLen = b1 & 0x7F;
      let offset = 2;

      if (payloadLen === 126) {
        if (this.buffer.length < 4) return;
        payloadLen = this.buffer.readUInt16BE(2);
        offset = 4;
      } else if (payloadLen === 127) {
        if (this.buffer.length < 10) return;
        const bigLen = this.buffer.readBigUInt64BE(2);
        if (bigLen > BigInt(MAX_WS_PAYLOAD)) {
          this.close(1009, 'Frame too large');
          return;
        }
        payloadLen = Number(bigLen);
        offset = 10;
      }

      if (payloadLen > MAX_WS_PAYLOAD) {
        this.close(1009, 'Payload too large');
        return;
      }

      const maskOffset = offset;
      if (masked) offset += 4;
      if (this.buffer.length < offset + payloadLen) return;

      const payload = Buffer.from(this.buffer.subarray(offset, offset + payloadLen));
      if (masked) {
        const mask = this.buffer.subarray(maskOffset, maskOffset + 4);
        for (let i = 0; i < payload.length; i++) {
          payload[i] ^= mask[i & 3];
        }
      }

      this.buffer = this.buffer.subarray(offset + payloadLen);

      if (opcode === 0x8) {
        this.close(1000, 'Normal closure');
        return;
      } else if (opcode === 0x9) {
        this.sendPong(payload);
      } else if (opcode === 0xA) {
        // Ignore pong
      } else if (opcode === 0x0) {
        this.fragments.push(payload);
        if (fin && this.fragmentOpcode === 0x1) {
          const full = Buffer.concat(this.fragments).toString('utf8');
          this.fragments = [];
          this.fragmentOpcode = 0;
          this.onMessage(this, full);
        }
      } else if (opcode === 0x1) {
        if (fin) {
          this.onMessage(this, payload.toString('utf8'));
        } else {
          this.fragmentOpcode = opcode;
          this.fragments = [payload];
        }
      }
    }
  }
}

export function createAetherServer(options = {}) {
  const hostIp = options.host || '0.0.0.0';
  const httpPort = options.httpPort ?? Number(process.env.PORT || process.env.WS_PORT || 8080);
  const udpPort = options.udpPort ?? Number(process.env.UDP_PORT || 3479);
  const log = options.quiet ? () => {} : (...args) => console.log('[AetherRelay]', ...args);

  // Maps
  const hosts = new Map();       // hostCode -> { ws, hostCode, name, codec, width, height, fps, roomId }
  const rooms = new Map();       // roomId -> { roomId, hostCode, relayTokenHex, hostWs, clientWs, hostAddr, clientAddr, lastActivity }
  const tokenToRoom = new Map(); // relayTokenHex -> roomId
  const wsMeta = new WeakMap();  // ws -> { role, hostCode, roomId }
  const activeWs = new Set();

  let stats = {
    startedAt: Date.now(),
    totalRooms: 0,
    relayedPackets: 0,
    relayedBytes: 0,
    echoRequests: 0
  };

  function cleanupRoom(roomId, reason = 'peer_left', notifyWs = null) {
    const room = rooms.get(roomId);
    if (!room) return;
    rooms.delete(roomId);
    tokenToRoom.delete(room.relayTokenHex);

    const hostEntry = hosts.get(room.hostCode);
    if (hostEntry && hostEntry.roomId === roomId) {
      hostEntry.roomId = null;
    }

    if (room.hostWs && room.hostWs !== notifyWs) {
      room.hostWs.sendJson({ type: 'peer_left', roomId, reason });
    }
    if (room.clientWs && room.clientWs !== notifyWs) {
      room.clientWs.sendJson({ type: 'peer_left', roomId, reason });
    }
    if (room.hostWs) {
      const m = wsMeta.get(room.hostWs);
      if (m && m.roomId === roomId) m.roomId = null;
    }
    if (room.clientWs) {
      const m = wsMeta.get(room.clientWs);
      if (m && m.roomId === roomId) m.roomId = null;
    }
  }

  function handleWsMessage(ws, raw) {
    let msg;
    try {
      msg = JSON.parse(raw);
    } catch {
      ws.sendJson({ type: 'error', code: 'BAD_JSON', message: 'Invalid JSON payload' });
      return;
    }

    const type = String(msg.type || '');
    if (type === 'ping') {
      ws.sendJson({ type: 'pong', ts: msg.ts ?? Date.now() });
      return;
    }

    if (type === 'register_host') {
      const hostCode = String(msg.hostCode || '').trim().toUpperCase().replace(/[^A-Z0-9]/g, '');
      if (hostCode.length < 4 || hostCode.length > 16) {
        ws.sendJson({ type: 'error', code: 'BAD_HOST_CODE', message: 'Host code must be 4-16 alphanumeric chars' });
        return;
      }

      const existing = hosts.get(hostCode);
      if (existing && existing.ws !== ws) {
        if (existing.roomId) cleanupRoom(existing.roomId, 'host_replaced');
        existing.ws.close(1000, 'Replaced by new session');
      }

      const entry = {
        ws,
        hostCode,
        name: String(msg.name || 'Windows PC').slice(0, 64),
        codec: String(msg.codec || 'h264'),
        width: Number(msg.width || 1920),
        height: Number(msg.height || 1080),
        fps: Number(msg.fps || 60),
        roomId: null
      };
      hosts.set(hostCode, entry);
      wsMeta.set(ws, { role: 'host', hostCode, roomId: null });

      const actualUdpPort = udpSocket.address().port;
      ws.sendJson({
        type: 'host_registered',
        hostCode,
        relayUdpPort: actualUdpPort,
        serverTime: Date.now()
      });
      log(`Host registered: ${hostCode} (${entry.name})`);
      return;
    }

    if (type === 'join_host') {
      const hostCode = String(msg.hostCode || '').trim().toUpperCase().replace(/[^A-Z0-9]/g, '');
      const hostEntry = hosts.get(hostCode);
      if (!hostEntry || hostEntry.ws.closed) {
        ws.sendJson({ type: 'error', code: 'HOST_NOT_FOUND', message: `Host ${hostCode} is offline` });
        return;
      }

      if (hostEntry.roomId) {
        cleanupRoom(hostEntry.roomId, 'replaced_by_new_client');
      }

      const roomId = crypto.randomUUID();
      const relayTokenHex = crypto.randomBytes(12).toString('hex');
      const room = {
        roomId,
        hostCode,
        relayTokenHex,
        hostWs: hostEntry.ws,
        clientWs: ws,
        hostAddr: null,
        clientAddr: null,
        lastActivity: Date.now()
      };

      rooms.set(roomId, room);
      tokenToRoom.set(relayTokenHex, roomId);
      hostEntry.roomId = roomId;
      stats.totalRooms += 1;

      const hostMeta = wsMeta.get(hostEntry.ws);
      if (hostMeta) hostMeta.roomId = roomId;
      wsMeta.set(ws, { role: 'client', hostCode, roomId });

      const actualUdpPort = udpSocket.address().port;
      const clientName = String(msg.clientName || 'iPhone').slice(0, 64);

      hostEntry.ws.sendJson({
        type: 'peer_matched',
        roomId,
        hostCode,
        relayToken: relayTokenHex,
        relayUdpPort: actualUdpPort,
        role: 'host',
        peerName: clientName
      });

      ws.sendJson({
        type: 'peer_matched',
        roomId,
        hostCode,
        relayToken: relayTokenHex,
        relayUdpPort: actualUdpPort,
        role: 'client',
        peerName: hostEntry.name,
        codec: hostEntry.codec,
        width: hostEntry.width,
        height: hostEntry.height,
        fps: hostEntry.fps
      });
      log(`Matched room ${roomId}: host=${hostCode} <-> client=${clientName}`);
      return;
    }

    if (type === 'candidate' || type === 'ready_punch') {
      const meta = wsMeta.get(ws);
      const roomId = String(msg.roomId || meta?.roomId || '');
      const room = rooms.get(roomId);
      if (!room) {
        ws.sendJson({ type: 'error', code: 'ROOM_NOT_FOUND', message: 'Room not found' });
        return;
      }
      if (ws !== room.hostWs && ws !== room.clientWs) return;
      room.lastActivity = Date.now();
      const target = ws === room.hostWs ? room.clientWs : room.hostWs;
      if (target && !target.closed) {
        target.sendJson(msg);
      }
      return;
    }

    if (type === 'leave_room') {
      const meta = wsMeta.get(ws);
      if (meta?.roomId) {
        cleanupRoom(meta.roomId, 'client_left', ws);
      }
      return;
    }

    ws.sendJson({ type: 'error', code: 'UNKNOWN_TYPE', message: `Unknown message type: ${type}` });
  }

  function handleWsClose(ws) {
    activeWs.delete(ws);
    const meta = wsMeta.get(ws);
    if (!meta) return;
    if (meta.roomId) {
      cleanupRoom(meta.roomId, `${meta.role}_disconnected`, ws);
    }
    if (meta.role === 'host') {
      const existing = hosts.get(meta.hostCode);
      if (existing && existing.ws === ws) {
        hosts.delete(meta.hostCode);
        log(`Host disconnected: ${meta.hostCode}`);
      }
    }
  }

  // HTTP Server (Health check + WebSocket upgrade)
  const httpServer = http.createServer((req, res) => {
    const url = req.url || '/';
    if (url === '/health' || url === '/') {
      const body = JSON.stringify({
        status: 'ok',
        hostsOnline: hosts.size,
        activeRooms: rooms.size,
        udpPort: udpSocket.address()?.port || udpPort,
        uptimeSec: Math.floor((Date.now() - stats.startedAt) / 1000),
        stats
      });
      res.writeHead(200, {
        'Content-Type': 'application/json',
        'Access-Control-Allow-Origin': '*'
      });
      res.end(body);
      return;
    }
    res.writeHead(404);
    res.end('Not found');
  });

  httpServer.on('upgrade', (req, socket, head) => {
    const upgradeHeader = (req.headers.upgrade || '').toLowerCase();
    const key = req.headers['sec-websocket-key'];
    if (upgradeHeader !== 'websocket' || !key) {
      socket.write('HTTP/1.1 400 Bad Request\r\n\r\n');
      socket.destroy();
      return;
    }

    const accept = crypto
      .createHash('sha1')
      .update(key + WS_GUID)
      .digest('base64');

    const headers = [
      'HTTP/1.1 101 Switching Protocols',
      'Upgrade: websocket',
      'Connection: Upgrade',
      `Sec-WebSocket-Accept: ${accept}`,
      '\r\n'
    ];
    socket.setNoDelay(true);
    socket.write(headers.join('\r\n'));

    const ws = new SimpleWebSocket(socket, handleWsMessage, handleWsClose);
    activeWs.add(ws);
    if (head && head.length > 0) {
      ws._onData(head);
    }
  });

  // UDP Relay + Reflexive Address Echo (STUN-lite)
  const udpSocket = dgram.createSocket('udp4');
  udpSocket.on('message', (msg, rinfo) => {
    if (msg.length < RELAY_HEADER_SIZE) return;
    if (msg[0] !== RELAY_MAGIC || msg[1] !== RELAY_VERSION) return;

    const msgType = msg[2];
    const role = msg[3];

    if (msgType === RELAY_ECHO_REQ) {
      stats.echoRequests += 1;
      const resp = Buffer.allocUnsafe(RELAY_HEADER_SIZE + 6);
      msg.copy(resp, 0, 0, RELAY_HEADER_SIZE);
      resp[2] = RELAY_ECHO_RESP;
      const octets = rinfo.address.split('.').map((n) => Number(n) & 0xFF);
      for (let i = 0; i < 4; i++) resp[RELAY_HEADER_SIZE + i] = octets[i] || 0;
      resp.writeUInt16BE(rinfo.port & 0xFFFF, RELAY_HEADER_SIZE + 4);
      udpSocket.send(resp, rinfo.port, rinfo.address);
      return;
    }

    const tokenHex = msg.subarray(4, 16).toString('hex');
    const roomId = tokenToRoom.get(tokenHex);
    if (!roomId) return;
    const room = rooms.get(roomId);
    if (!room) return;

    room.lastActivity = Date.now();
    const addr = { address: rinfo.address, port: rinfo.port };
    if (role === ROLE_HOST) {
      room.hostAddr = addr;
    } else if (role === ROLE_CLIENT) {
      room.clientAddr = addr;
    } else {
      return;
    }

    if (msgType === RELAY_BIND) {
      return;
    }

    if (msgType === RELAY_DATA) {
      const target = role === ROLE_HOST ? room.clientAddr : room.hostAddr;
      if (!target) return;
      stats.relayedPackets += 1;
      stats.relayedBytes += msg.length;
      udpSocket.send(msg, target.port, target.address);
    }
  });

  udpSocket.on('error', (err) => {
    log('UDP socket error:', err.message);
  });

  const sweepTimer = setInterval(() => {
    const now = Date.now();
    for (const [roomId, room] of rooms.entries()) {
      if (now - room.lastActivity > ROOM_TTL_MS) {
        cleanupRoom(roomId, 'room_timeout');
      }
    }
  }, SWEEP_INTERVAL_MS);
  sweepTimer.unref();

  async function start() {
    await new Promise((resolve, reject) => {
      udpSocket.once('error', reject);
      udpSocket.bind(udpPort, hostIp, () => {
        udpSocket.off('error', reject);
        resolve();
      });
    });

    await new Promise((resolve, reject) => {
      httpServer.once('error', reject);
      httpServer.listen(httpPort, hostIp, () => {
        httpServer.off('error', reject);
        resolve();
      });
    });

    const boundHttp = httpServer.address().port;
    const boundUdp = udpSocket.address().port;
    log(`Signaling WS/HTTP listening on ${hostIp}:${boundHttp}`);
    log(`UDP Relay & Echo listening on ${hostIp}:${boundUdp}`);
    return { httpPort: boundHttp, udpPort: boundUdp };
  }

  async function stop() {
    clearInterval(sweepTimer);
    for (const roomId of [...rooms.keys()]) cleanupRoom(roomId, 'server_shutdown');
    for (const ws of [...activeWs]) {
      try {
        ws.closed = true;
        ws.socket.destroy();
      } catch { /* ignore */ }
    }
    activeWs.clear();
    hosts.clear();
    await new Promise((resolve) => {
      try {
        udpSocket.close(() => resolve());
      } catch {
        resolve();
      }
    });
    if (httpServer.listening) {
      httpServer.closeAllConnections?.();
      await new Promise((resolve) => httpServer.close(() => resolve()));
    }
  }

  return { start, stop, httpServer, udpSocket };
}

const isMain = process.argv[1] && fileURLToPath(import.meta.url) === process.argv[1];
if (isMain) {
  const srv = createAetherServer();
  srv.start().catch((err) => {
    console.error('Failed to start AetherStream Relay Server:', err);
    process.exit(1);
  });
  for (const sig of ['SIGINT', 'SIGTERM']) {
    process.on(sig, () => {
      srv.stop().finally(() => process.exit(0));
    });
  }
}
