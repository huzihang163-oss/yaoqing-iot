'use strict';
/*
 * 摇青机公网服务端（零依赖，Node 18+）
 *
 * 职责：
 *  1. 账号注册 / 登录（scrypt + JWT），令牌鉴权
 *  2. 设备认领：用设备 token 向设备发 ping，收到 ack 才绑定（防止别人抢占你的设备）
 *  3. 命令下发：由服务端代发 MQTT，设备 token 加密存在服务端，浏览器永远拿不到
 *  4. 遥测入库 + WebSocket 实时推送（只推给设备绑定者）
 *
 * 启动：node src/index.js
 */
const http = require('node:http');
const fs = require('node:fs');
const path = require('node:path');
const crypto = require('node:crypto');

const { Store } = require('./store');
const { MqttClient } = require('./mqtt');
const ws = require('./ws');
const auth = require('./auth');

// ---------------- 配置 ----------------
const PORT = Number(process.env.PORT || 8787);
const DATA_DIR = process.env.DATA_DIR || path.join(__dirname, '..', 'data');
const MQTT_HOST = process.env.MQTT_HOST || 'broker.emqx.io';
const MQTT_PORT = Number(process.env.MQTT_PORT || 1883);
const MQTT_USER = process.env.MQTT_USER || '';
const MQTT_PASS = process.env.MQTT_PASS || '';
const MQTT_TLS = String(process.env.MQTT_TLS || '0') === '1';
const MQTT_PREFIX = process.env.MQTT_PREFIX || 'yaoqing';
const PLATFORM_FILE = process.env.PLATFORM_FILE || path.join(__dirname, '..', '..', 'platform', 'index.html');
const ALLOWED_ORIGIN = process.env.ALLOWED_ORIGIN || '';
const ONLINE_TIMEOUT_MS = Number(process.env.ONLINE_TIMEOUT_MS || 25000);
const JWT_TTL = Number(process.env.JWT_TTL_SEC || 86400);

fs.mkdirSync(DATA_DIR, { recursive: true });

// JWT 密钥：优先环境变量，否则首次启动生成并落盘
let JWT_SECRET = process.env.JWT_SECRET || '';
const secretFile = path.join(DATA_DIR, 'jwt.secret');
if (!JWT_SECRET) {
  if (fs.existsSync(secretFile)) {
    JWT_SECRET = fs.readFileSync(secretFile, 'utf8').trim();
  } else {
    JWT_SECRET = crypto.randomBytes(48).toString('hex');
    fs.writeFileSync(secretFile, JWT_SECRET, { mode: 0o600 });
    console.log('[init] 已生成新的 JWT 密钥：data/jwt.secret（请勿外泄，也不要提交到仓库）');
  }
}

const store = new Store(DATA_DIR);
const encKey = crypto.createHash('sha256').update(JWT_SECRET + ':device-token').digest();
const limiter = new auth.RateLimiter();

function encryptToken(plain) {
  const iv = crypto.randomBytes(12);
  const c = crypto.createCipheriv('aes-256-gcm', encKey, iv);
  const ct = Buffer.concat([c.update(String(plain), 'utf8'), c.final()]);
  return Buffer.concat([iv, c.getAuthTag(), ct]).toString('base64');
}

function decryptToken(blob) {
  const buf = Buffer.from(String(blob), 'base64');
  const iv = buf.subarray(0, 12);
  const tag = buf.subarray(12, 28);
  const ct = buf.subarray(28);
  const d = crypto.createDecipheriv('aes-256-gcm', encKey, iv);
  d.setAuthTag(tag);
  return Buffer.concat([d.update(ct), d.final()]).toString('utf8');
}

// ---------------- MQTT ----------------
const pending = new Map(); // rid -> {resolve, timer}
const lastPersist = new Map(); // deviceId -> ts

const mqtt = new MqttClient({
  host: MQTT_HOST,
  port: MQTT_PORT,
  username: MQTT_USER,
  password: MQTT_PASS,
  tls: MQTT_TLS,
  clientId: 'yq-server-' + crypto.randomBytes(3).toString('hex'),
});

mqtt.on('connect', () => {
  console.log('[mqtt] 已连接 ' + MQTT_HOST + ':' + MQTT_PORT + (MQTT_TLS ? ' (TLS)' : ''));
  mqtt.subscribe(MQTT_PREFIX + '/+/status');
  mqtt.subscribe(MQTT_PREFIX + '/+/ack');
  mqtt.subscribe(MQTT_PREFIX + '/+/event');
});
mqtt.on('offline', () => console.log('[mqtt] 连接断开，自动重连中'));
mqtt.on('error', (e) => console.log('[mqtt] ' + e.message));

mqtt.on('message', (topic, payload) => {
  const parts = topic.split('/');
  if (parts.length < 3 || parts[0] !== MQTT_PREFIX) return;
  const deviceId = parts[1];
  const kind = parts[2];
  let data;
  try {
    data = JSON.parse(payload.toString('utf8'));
  } catch (_) {
    return;
  }
  const dev = store.getDevice(deviceId);

  if (kind === 'status') {
    if (dev) {
      dev.lastStatus = data;
      dev.lastSeen = Date.now();
      store.putDevice(deviceId, dev);
      const now = Date.now();
      const prev = lastPersist.get(deviceId) || 0;
      if (dev.owner && now - prev >= 5000) {
        lastPersist.set(deviceId, now);
        store.appendTelemetry(deviceId, {
          t: now,
          temp: Number(data.currentTemp) || 0,
          hum: Number(data.currentHum) || 0,
          spd: Number(data.currentSpeed) || 0,
          tgtTemp: Number(data.targetTemp) || 0,
          tgtSpd: Number(data.targetSpeed) || 0,
          run: !!data.isRunning,
        });
      }
    }
    broadcast(deviceId, { type: 'status', deviceId, data });
    return;
  }

  if (kind === 'ack') {
    if (data && data.rid && pending.has(data.rid)) {
      const p = pending.get(data.rid);
      pending.delete(data.rid);
      clearTimeout(p.timer);
      p.resolve(data);
    }
    broadcast(deviceId, { type: 'ack', deviceId, data });
    return;
  }

  broadcast(deviceId, { type: 'event', deviceId, data });
});

function waitAck(rid, timeoutMs) {
  return new Promise((resolve) => {
    const timer = setTimeout(() => {
      pending.delete(rid);
      resolve(null);
    }, timeoutMs);
    pending.set(rid, { resolve, timer });
  });
}

async function sendCommand(deviceId, deviceToken, cmd, value) {
  if (!mqtt.connected) return { ok: false, error: '服务端未连上消息服务器，稍后再试' };
  const rid = crypto.randomBytes(4).toString('hex');
  const body = { token: deviceToken, cmd, rid };
  if (value !== undefined && value !== null) body.value = value;
  const wait = waitAck(rid, 6000);
  mqtt.publish(MQTT_PREFIX + '/' + deviceId + '/cmd', JSON.stringify(body), false);
  const ack = await wait;
  if (!ack) return { ok: false, error: '设备没有回应（可能离线、token 不对或网络延迟）' };
  if (ack.ok === false) return { ok: false, error: ack.msg || '设备拒绝执行' };
  return { ok: true, ack };
}

// ---------------- WebSocket 客户端 ----------------
const clients = new Map(); // conn -> {user, devices:Set}

function broadcast(deviceId, msg) {
  const text = JSON.stringify(msg);
  for (const [conn, meta] of clients) {
    if (!conn.alive) {
      clients.delete(conn);
      continue;
    }
    if (meta.devices.has(deviceId)) conn.send(text);
  }
}

function deviceView(dev) {
  const online = Date.now() - (dev.lastSeen || 0) < ONLINE_TIMEOUT_MS;
  return {
    id: dev.id,
    name: dev.name || dev.id,
    online,
    lastSeen: dev.lastSeen || 0,
    status: dev.lastStatus || null,
  };
}

// ---------------- HTTP 工具 ----------------
function json(res, code, obj) {
  const body = JSON.stringify(obj);
  res.writeHead(code, {
    'Content-Type': 'application/json; charset=utf-8',
    'Content-Length': Buffer.byteLength(body),
    'Cache-Control': 'no-store',
  });
  res.end(body);
}

function readBody(req, limit = 64 * 1024) {
  return new Promise((resolve, reject) => {
    let size = 0;
    const chunks = [];
    req.on('data', (c) => {
      size += c.length;
      if (size > limit) {
        reject(new Error('请求体过大'));
        req.destroy();
        return;
      }
      chunks.push(c);
    });
    req.on('end', () => {
      if (!chunks.length) return resolve({});
      try {
        resolve(JSON.parse(Buffer.concat(chunks).toString('utf8')));
      } catch (_) {
        reject(new Error('请求体不是合法 JSON'));
      }
    });
    req.on('error', reject);
  });
}

function clientIp(req) {
  const fwd = req.headers['x-forwarded-for'];
  if (fwd) return String(fwd).split(',')[0].trim();
  return req.socket.remoteAddress || 'unknown';
}

function cors(res) {
  if (ALLOWED_ORIGIN) {
    res.setHeader('Access-Control-Allow-Origin', ALLOWED_ORIGIN);
    res.setHeader('Vary', 'Origin');
  }
  res.setHeader('Access-Control-Allow-Headers', 'Content-Type, Authorization');
  res.setHeader('Access-Control-Allow-Methods', 'GET, POST, DELETE, OPTIONS');
}

function baseHeaders(res) {
  res.setHeader('X-Content-Type-Options', 'nosniff');
  res.setHeader('X-Frame-Options', 'SAMEORIGIN');
  res.setHeader('Referrer-Policy', 'no-referrer');
  res.setHeader('Content-Security-Policy', "default-src 'self'; img-src 'self' data:; style-src 'self' 'unsafe-inline'; script-src 'self' 'unsafe-inline'; connect-src 'self' ws: wss:");
}

function bearer(req) {
  const h = req.headers.authorization || '';
  const m = h.match(/^Bearer\s+(.+)$/i);
  return m ? m[1] : '';
}

function currentUser(req) {
  const body = auth.verifyJwt(bearer(req), JWT_SECRET);
  if (!body) return null;
  return { username: body.sub, exp: body.exp };
}

// ---------------- 路由 ----------------
async function handleApi(req, res, url) {
  const p = url.pathname;
  const method = req.method;

  // ---- 注册 ----
  if (p === '/api/register' && method === 'POST') {
    const ip = clientIp(req);
    if (!limiter.hit('reg:' + ip, 5, 3600_000).allowed) return json(res, 429, { error: '注册太频繁，请稍后再试' });
    const body = await readBody(req);
    const uErr = auth.usernameProblem(body.username);
    if (uErr) return json(res, 400, { error: uErr });
    const pErr = auth.passwordProblem(body.password);
    if (pErr) return json(res, 400, { error: pErr });
    if (store.getUser(body.username)) return json(res, 409, { error: '这个账号已被注册' });
    const { salt, hash } = auth.hashSecret(body.password);
    store.putUser(body.username, { salt, hash, createdAt: Date.now(), fail: 0, lockUntil: 0 });
    return json(res, 200, { ok: true, username: body.username });
  }

  // ---- 登录 ----
  if (p === '/api/login' && method === 'POST') {
    const ip = clientIp(req);
    const body = await readBody(req);
    const user = store.getUser(String(body.username || ''));
    const failKey = 'login:' + (body.username || '') + ':' + ip;
    if (!limiter.hit(failKey, 10, 600_000).allowed) return json(res, 429, { error: '尝试次数过多，请 10 分钟后再试' });
    if (!user) return json(res, 401, { error: '账号或密码不对' });
    if (user.lockUntil && user.lockUntil > Date.now()) return json(res, 429, { error: '账号已临时锁定，请稍后再试' });
    if (!auth.verifySecret(body.password, user.salt, user.hash)) {
      user.fail = (user.fail || 0) + 1;
      if (user.fail >= 8) {
        user.lockUntil = Date.now() + 15 * 60_000;
        user.fail = 0;
      }
      store.putUser(body.username, user);
      return json(res, 401, { error: '账号或密码不对' });
    }
    user.fail = 0;
    user.lockUntil = 0;
    store.putUser(body.username, user);
    limiter.reset(failKey);
    const token = auth.signJwt({ sub: body.username }, JWT_SECRET, JWT_TTL);
    return json(res, 200, { ok: true, token, username: body.username, expiresIn: JWT_TTL });
  }

  // ---- 以下都要登录 ----
  const me = currentUser(req);
  if (!me) return json(res, 401, { error: '请先登录' });

  if (p === '/api/me' && method === 'GET') {
    return json(res, 200, { username: me.username });
  }

  // ---- 我的设备列表 ----
  if (p === '/api/devices' && method === 'GET') {
    const list = store.listDevicesByOwner(me.username).map(deviceView);
    return json(res, 200, { devices: list });
  }

  // ---- 认领设备 ----
  if (p === '/api/devices/claim' && method === 'POST') {
    const ip = clientIp(req);
    if (!limiter.hit('claim:' + ip, 12, 600_000).allowed) return json(res, 429, { error: '操作太频繁' });
    const body = await readBody(req);
    const deviceId = String(body.deviceId || '').trim();
    const token = String(body.token || '').trim();
    if (!/^[A-Za-z0-9_-]{4,40}$/.test(deviceId)) return json(res, 400, { error: '设备 ID 格式不对（4～40 位字母数字）' });
    if (token.length < 4 || token.length > 80) return json(res, 400, { error: 'token 长度不对' });
    const exist = store.getDevice(deviceId);
    if (exist && exist.owner !== me.username) return json(res, 409, { error: '这台设备已被其他账号绑定' });
    if (!mqtt.connected) return json(res, 503, { error: '服务端未连上消息服务器，暂时无法校验设备' });

    const probe = await sendCommand(deviceId, token, 'ping');
    if (!probe.ok) return json(res, 400, { error: probe.error });

    const dev = exist || { id: deviceId, createdAt: Date.now() };
    dev.owner = me.username;
    dev.name = String(body.name || dev.name || deviceId).slice(0, 40);
    dev.tokenEnc = encryptToken(token);
    store.putDevice(deviceId, dev);
    return json(res, 200, { ok: true, device: deviceView(dev) });
  }

  // ---- 设备详情 / 解绑 / 改名 ----
  const mDev = p.match(/^\/api\/devices\/([^/]+)$/);
  if (mDev) {
    const id = decodeURIComponent(mDev[1]);
    const dev = store.getDevice(id);
    if (!dev || dev.owner !== me.username) return json(res, 404, { error: '没有这台设备' });
    if (method === 'GET') return json(res, 200, { device: deviceView(dev) });
    if (method === 'DELETE') {
      store.delDevice(id);
      return json(res, 200, { ok: true });
    }
    if (method === 'POST') {
      const body = await readBody(req);
      if (body.name) dev.name = String(body.name).slice(0, 40);
      store.putDevice(id, dev);
      return json(res, 200, { ok: true, device: deviceView(dev) });
    }
  }

  // ---- 下发命令 ----
  const mCmd = p.match(/^\/api\/devices\/([^/]+)\/cmd$/);
  if (mCmd && method === 'POST') {
    const id = decodeURIComponent(mCmd[1]);
    const dev = store.getDevice(id);
    if (!dev || dev.owner !== me.username) return json(res, 404, { error: '没有这台设备' });
    const ip = clientIp(req);
    if (!limiter.hit('cmd:' + ip, 120, 60_000).allowed) return json(res, 429, { error: '命令太频繁' });
    const body = await readBody(req);
    const allowed = ['start', 'pause', 'stop', 'estop', 'settemp', 'setspeed', 'reset', 'status', 'ping'];
    const cmd = String(body.cmd || '');
    if (!allowed.includes(cmd)) return json(res, 400, { error: '不支持的命令：' + cmd });
    let token;
    try {
      token = decryptToken(dev.tokenEnc);
    } catch (_) {
      return json(res, 500, { error: '设备凭据已损坏，请删除后重新认领' });
    }
    const r = await sendCommand(id, token, cmd, body.value);
    if (!r.ok) return json(res, 502, { error: r.error });
    return json(res, 200, { ok: true, ack: r.ack });
  }

  // ---- 历史遥测 ----
  const mHis = p.match(/^\/api\/devices\/([^/]+)\/history$/);
  if (mHis && method === 'GET') {
    const id = decodeURIComponent(mHis[1]);
    const dev = store.getDevice(id);
    if (!dev || dev.owner !== me.username) return json(res, 404, { error: '没有这台设备' });
    const limit = Math.min(2000, Math.max(1, Number(url.searchParams.get('limit') || 300)));
    return json(res, 200, { points: store.readTelemetry(id, limit) });
  }

  // ---- 导出 CSV ----
  const mCsv = p.match(/^\/api\/devices\/([^/]+)\/export\.csv$/);
  if (mCsv && method === 'GET') {
    const id = decodeURIComponent(mCsv[1]);
    const dev = store.getDevice(id);
    if (!dev || dev.owner !== me.username) return json(res, 404, { error: '没有这台设备' });
    const rows = [['时间', '实测温度', '实测湿度', '实测转速', '目标温度', '目标转速', '运行中']];
    for (const pt of store.readTelemetry(id, 2000)) {
      rows.push([
        new Date(pt.t).toISOString(),
        pt.temp,
        pt.hum,
        pt.spd,
        pt.tgtTemp,
        pt.tgtSpd,
        pt.run ? '1' : '0',
      ]);
    }
    const csv = rows.map((r) => r.map(csvCell).join(',')).join('\r\n');
    res.writeHead(200, {
      'Content-Type': 'text/csv; charset=utf-8',
      'Content-Disposition': 'attachment; filename="' + id + '.csv"',
      'Cache-Control': 'no-store',
    });
    return res.end('\uFEFF' + csv);
  }

  return json(res, 404, { error: '接口不存在' });
}

function csvCell(v) {
  const s = String(v == null ? '' : v);
  return /[",\r\n]/.test(s) ? '"' + s.replace(/"/g, '""') + '"' : s;
}

// ---------------- 静态页面 ----------------
function servePlatform(res) {
  fs.readFile(PLATFORM_FILE, (err, buf) => {
    if (err) {
      res.writeHead(500, { 'Content-Type': 'text/plain; charset=utf-8' });
      return res.end('找不到 platform/index.html，请检查部署目录');
    }
    res.writeHead(200, {
      'Content-Type': 'text/html; charset=utf-8',
      'Content-Length': buf.length,
      'Cache-Control': 'no-cache',
    });
    res.end(buf);
  });
}

const server = http.createServer(async (req, res) => {
  baseHeaders(res);
  cors(res);
  if (req.method === 'OPTIONS') {
    res.writeHead(204);
    return res.end();
  }
  let url;
  try {
    url = new URL(req.url, 'http://localhost');
  } catch (_) {
    return json(res, 400, { error: '请求地址不合法' });
  }
  try {
    if (url.pathname.startsWith('/api/')) return await handleApi(req, res, url);
    if (req.method === 'GET' && (url.pathname === '/' || url.pathname === '/index.html')) return servePlatform(res);
    if (req.method === 'GET' && url.pathname === '/healthz') return json(res, 200, { ok: true, mqtt: mqtt.connected });
    return json(res, 404, { error: '路径不存在' });
  } catch (e) {
    console.log('[error] ' + e.stack);
    return json(res, 500, { error: e.message || '服务器内部错误' });
  }
});

// ---------------- WebSocket 鉴权 ----------------
ws.attach(server, (conn, url) => {
  const token = url.searchParams.get('token') || '';
  const me = auth.verifyJwt(token, JWT_SECRET);
  if (!me) {
    conn.sendJson({ type: 'error', error: '登录已失效，请重新登录' });
    conn.close();
    return;
  }
  const mine = new Set(store.listDevicesByOwner(me.sub).map((d) => d.id));
  clients.set(conn, { user: me.sub, devices: mine });
  conn.sendJson({
    type: 'hello',
    user: me.sub,
    devices: store.listDevicesByOwner(me.sub).map(deviceView),
    mqttOk: mqtt.connected,
  });
  conn.onMessage = (text) => {
    let msg;
    try {
      msg = JSON.parse(text);
    } catch (_) {
      return;
    }
    if (msg && msg.type === 'ping') conn.sendJson({ type: 'pong', t: Date.now() });
  };
});

setInterval(() => {
  for (const [conn, meta] of clients) {
    if (!conn.alive) {
      clients.delete(conn);
      continue;
    }
    const list = store.listDevicesByOwner(meta.user).map(deviceView);
    conn.sendJson({ type: 'devices', devices: list });
  }
}, 10000).unref?.();

mqtt.connect();
server.listen(PORT, () => {
  console.log('[server] 已启动 http://0.0.0.0:' + PORT);
  console.log('[server] 数据目录 ' + DATA_DIR);
  console.log('[server] 消息服务器 ' + MQTT_HOST + ':' + MQTT_PORT + ' 前缀 ' + MQTT_PREFIX);
});
