'use strict';
/*
 * 极简 MQTT 3.1.1 客户端（零依赖）
 * 只实现本项目需要的：CONNECT / SUBSCRIBE / PUBLISH(QoS0/1发) / PINGREQ
 * 支持明文 1883 与 TLS 8883
 */
const net = require('node:net');
const tls = require('node:tls');
const { EventEmitter } = require('node:events');

function encodeRemainingLength(len) {
  const out = [];
  do {
    let b = len % 128;
    len = Math.floor(len / 128);
    if (len > 0) b |= 0x80;
    out.push(b);
  } while (len > 0);
  return Buffer.from(out);
}

function str(s) {
  const b = Buffer.from(String(s), 'utf8');
  const l = Buffer.alloc(2);
  l.writeUInt16BE(b.length, 0);
  return Buffer.concat([l, b]);
}

function packet(type, flags, body) {
  const head = Buffer.from([(type << 4) | flags]);
  return Buffer.concat([head, encodeRemainingLength(body.length), body]);
}

class MqttClient extends EventEmitter {
  constructor(opts) {
    super();
    this.host = opts.host;
    this.port = opts.port || 1883;
    this.clientId = opts.clientId || 'yq-server-' + Math.random().toString(16).slice(2, 8);
    this.username = opts.username || '';
    this.password = opts.password || '';
    this.useTls = !!opts.tls;
    this.rejectUnauthorized = opts.rejectUnauthorized !== false;
    this.keepalive = opts.keepalive || 60;
    this.buf = Buffer.alloc(0);
    this.socket = null;
    this.connected = false;
    this.closed = false;
    this.packetId = 1;
    this.retry = 0;
    this.timer = null;
    this.pingTimer = null;
  }

  connect() {
    if (this.closed) return;
    const opts = { host: this.host, port: this.port };
    let sock;
    if (this.useTls) {
      opts.rejectUnauthorized = this.rejectUnauthorized;
      opts.servername = this.host;
      sock = tls.connect(opts);
    } else {
      sock = net.connect(opts);
    }
    this.socket = sock;

    const onReady = () => {
      sock.write(this._connectPacket());
    };
    if (this.useTls) sock.once('secureConnect', onReady);
    else sock.once('connect', onReady);

    sock.on('data', (d) => this._onData(d));
    sock.on('error', (e) => {
      this.emit('error', e);
    });
    sock.on('close', () => {
      const wasConnected = this.connected;
      this.connected = false;
      clearInterval(this.pingTimer);
      if (wasConnected) this.emit('offline');
      this._scheduleReconnect();
    });
  }

  _connectPacket() {
    let flags = 0x02; // clean session
    const parts = [str('MQTT'), Buffer.from([4])];
    if (this.username) flags |= 0x80;
    if (this.password) flags |= 0x40;
    const body = [str(this.clientId)];
    if (this.username) body.push(str(this.username));
    if (this.password) body.push(str(this.password));
    parts.push(Buffer.from([flags, this.keepalive >> 8, this.keepalive & 0xff]));
    return packet(1, 0, Buffer.concat([...parts, ...body]));
  }

  _scheduleReconnect() {
    if (this.closed) return;
    this.retry = Math.min(this.retry + 1, 6);
    const wait = Math.min(30000, 1000 * Math.pow(2, this.retry));
    setTimeout(() => this.connect(), wait).unref?.();
  }

  _onData(chunk) {
    this.buf = Buffer.concat([this.buf, chunk]);
    for (;;) {
      if (this.buf.length < 2) return;
      let mult = 1;
      let len = 0;
      let i = 1;
      let byte;
      do {
        if (i >= this.buf.length) return;
        byte = this.buf[i++];
        len += (byte & 0x7f) * mult;
        mult *= 128;
      } while (byte & 0x80);
      const total = i + len;
      if (this.buf.length < total) return;
      const type = this.buf[0] >> 4;
      const flags = this.buf[0] & 0x0f;
      const body = this.buf.slice(i, total);
      this.buf = this.buf.slice(total);
      this._handlePacket(type, flags, body);
    }
  }

  _handlePacket(type, flags, body) {
    if (type === 2) {
      // CONNACK
      const rc = body.length > 1 ? body[1] : 1;
      if (rc === 0) {
        this.connected = true;
        this.retry = 0;
        this._startPing();
        this.emit('connect');
      } else {
        this.emit('error', new Error('MQTT CONNACK 拒绝，返回码 ' + rc));
        this.socket?.destroy();
      }
      return;
    }
    if (type === 3) {
      // PUBLISH
      const qos = (flags >> 1) & 3;
      let p = 0;
      const tlen = body.readUInt16BE(p);
      p += 2;
      const topic = body.slice(p, p + tlen).toString('utf8');
      p += tlen;
      if (qos > 0) p += 2;
      const payload = body.slice(p);
      this.emit('message', topic, payload);
      return;
    }
    if (type === 13) {
      this.emit('pong');
      return;
    }
  }

  _startPing() {
    clearInterval(this.pingTimer);
    this.pingTimer = setInterval(() => {
      if (this.connected) this.socket?.write(packet(12, 0, Buffer.alloc(0)));
    }, this.keepalive * 500);
  }

  subscribe(topic) {
    const id = this._nextId();
    const body = Buffer.concat([Buffer.from([id >> 8, id & 0xff]), str(topic), Buffer.from([0])]);
    this.socket?.write(packet(8, 2, body));
  }

  publish(topic, payload, retain) {
    const body = Buffer.concat([str(topic), Buffer.from(String(payload), 'utf8')]);
    this.socket?.write(packet(3, retain ? 0x01 : 0x00, body));
  }

  _nextId() {
    this.packetId = (this.packetId % 65535) + 1;
    return this.packetId;
  }

  end() {
    this.closed = true;
    clearInterval(this.pingTimer);
    try {
      this.socket?.write(packet(14, 0, Buffer.alloc(0)));
    } catch (_) {}
    this.socket?.destroy();
  }
}

module.exports = { MqttClient };
