'use strict';
/*
 * 极简 WebSocket 服务端（零依赖，RFC 6455 子集）
 * 只支持文本帧、ping/pong、close；payload 小于 64KB 的分片不做支持（本项目消息都很小）
 */
const crypto = require('node:crypto');

const GUID = '258EAFA5-E914-47DA-95CA-C5AB0DC85B11';

function acceptKey(key) {
  return crypto.createHash('sha1').update(key + GUID).digest('base64');
}

function encodeFrame(opcode, payload) {
  const data = Buffer.isBuffer(payload) ? payload : Buffer.from(String(payload), 'utf8');
  let head;
  if (data.length < 126) {
    head = Buffer.from([0x80 | opcode, data.length]);
  } else if (data.length < 65536) {
    head = Buffer.alloc(4);
    head[0] = 0x80 | opcode;
    head[1] = 126;
    head.writeUInt16BE(data.length, 2);
  } else {
    head = Buffer.alloc(10);
    head[0] = 0x80 | opcode;
    head[1] = 127;
    head.writeBigUInt64BE(BigInt(data.length), 2);
  }
  return Buffer.concat([head, data]);
}

class Conn {
  constructor(socket, req) {
    this.socket = socket;
    this.req = req;
    this.buf = Buffer.alloc(0);
    this.alive = true;
    this.closed = false;
    socket.on('data', (d) => this._onData(d));
    socket.on('close', () => {
      this.closed = true;
      this.alive = false;
    });
    socket.on('error', () => {
      this.closed = true;
      this.alive = false;
    });
  }

  _onData(chunk) {
    this.buf = Buffer.concat([this.buf, chunk]);
    for (;;) {
      if (this.buf.length < 2) return;
      const b1 = this.buf[1];
      const masked = (b1 & 0x80) !== 0;
      let len = b1 & 0x7f;
      let off = 2;
      if (len === 126) {
        if (this.buf.length < 4) return;
        len = this.buf.readUInt16BE(2);
        off = 4;
      } else if (len === 127) {
        if (this.buf.length < 10) return;
        len = Number(this.buf.readBigUInt64BE(2));
        off = 10;
      }
      const maskLen = masked ? 4 : 0;
      if (this.buf.length < off + maskLen + len) return;
      const mask = masked ? this.buf.slice(off, off + 4) : null;
      off += maskLen;
      const payload = Buffer.from(this.buf.slice(off, off + len));
      if (mask) for (let i = 0; i < payload.length; i++) payload[i] ^= mask[i % 4];
      const opcode = this.buf[0] & 0x0f;
      this.buf = this.buf.slice(off + len);

      if (opcode === 1) {
        this.onMessage?.(payload.toString('utf8'));
      } else if (opcode === 8) {
        this.close();
      } else if (opcode === 9) {
        this._raw(encodeFrame(10, payload));
      }
    }
  }

  _raw(buf) {
    if (this.closed) return;
    try {
      this.socket.write(buf);
    } catch (_) {}
  }

  send(text) {
    this._raw(encodeFrame(1, text));
  }

  sendJson(obj) {
    this.send(JSON.stringify(obj));
  }

  close() {
    if (this.closed) return;
    this._raw(encodeFrame(8, Buffer.alloc(0)));
    this.closed = true;
    this.alive = false;
    setTimeout(() => this.socket.destroy(), 50).unref?.();
  }
}

/*
 * 在 http.Server 上挂载升级处理；onConn(conn, url) 由调用方做鉴权
 */
function attach(server, onConn) {
  server.on('upgrade', (req, socket) => {
    const key = req.headers['sec-websocket-key'];
    if (!key) {
      socket.destroy();
      return;
    }
    const headers = [
      'HTTP/1.1 101 Switching Protocols',
      'Upgrade: websocket',
      'Connection: Upgrade',
      'Sec-WebSocket-Accept: ' + acceptKey(key),
    ];
    socket.write(headers.join('\r\n') + '\r\n\r\n');
    const conn = new Conn(socket, req);
    let url;
    try {
      url = new URL(req.url, 'http://localhost');
    } catch (_) {
      conn.close();
      return;
    }
    onConn(conn, url);
  });
}

module.exports = { attach };
