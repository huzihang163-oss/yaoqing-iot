'use strict';
/*
 * 账号安全：scrypt 密码哈希 + HMAC-SHA256 JWT + 登录限流
 * 全部用 Node 内置 crypto，不引第三方包
 */
const crypto = require('node:crypto');

const SCRYPT_N = 16384;
const SCRYPT_KEYLEN = 64;

function hashSecret(secret) {
  const salt = crypto.randomBytes(16).toString('hex');
  const hash = crypto.scryptSync(String(secret), salt, SCRYPT_KEYLEN, { N: SCRYPT_N }).toString('hex');
  return { salt, hash };
}

function verifySecret(secret, salt, expectedHash) {
  if (!salt || !expectedHash) return false;
  const hash = crypto.scryptSync(String(secret), salt, SCRYPT_KEYLEN, { N: SCRYPT_N });
  const expected = Buffer.from(expectedHash, 'hex');
  if (expected.length !== hash.length) return false;
  return crypto.timingSafeEqual(hash, expected);
}

function b64url(buf) {
  return Buffer.from(buf).toString('base64').replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
}

function fromB64url(str) {
  const s = str.replace(/-/g, '+').replace(/_/g, '/');
  return Buffer.from(s, 'base64');
}

function signJwt(payload, secret, ttlSec) {
  const header = { alg: 'HS256', typ: 'JWT' };
  const now = Math.floor(Date.now() / 1000);
  const body = { ...payload, iat: now, exp: now + ttlSec };
  const p1 = b64url(JSON.stringify(header));
  const p2 = b64url(JSON.stringify(body));
  const sig = crypto.createHmac('sha256', secret).update(p1 + '.' + p2).digest();
  return p1 + '.' + p2 + '.' + b64url(sig);
}

function verifyJwt(token, secret) {
  if (!token || typeof token !== 'string') return null;
  const parts = token.split('.');
  if (parts.length !== 3) return null;
  const expect = crypto.createHmac('sha256', secret).update(parts[0] + '.' + parts[1]).digest();
  const got = fromB64url(parts[2]);
  if (got.length !== expect.length || !crypto.timingSafeEqual(got, expect)) return null;
  let body;
  try {
    body = JSON.parse(fromB64url(parts[1]).toString('utf8'));
  } catch (_) {
    return null;
  }
  if (!body.exp || body.exp < Math.floor(Date.now() / 1000)) return null;
  return body;
}

// ---------- 限流：按 key 的滑动窗口 ----------
class RateLimiter {
  constructor() {
    this.map = new Map();
  }

  hit(key, limit, windowMs) {
    const now = Date.now();
    const arr = (this.map.get(key) || []).filter((t) => now - t < windowMs);
    arr.push(now);
    this.map.set(key, arr);
    return { allowed: arr.length <= limit, count: arr.length };
  }

  reset(key) {
    this.map.delete(key);
  }
}

function passwordProblem(pw) {
  if (typeof pw !== 'string') return '密码必须是字符串';
  if (pw.length < 8) return '密码至少 8 位';
  if (pw.length > 128) return '密码太长（最多 128 位）';
  if (!/[A-Za-z]/.test(pw) || !/[0-9]/.test(pw)) return '密码必须同时包含字母和数字';
  return null;
}

function usernameProblem(u) {
  if (typeof u !== 'string') return '账号必须是字符串';
  if (!/^[A-Za-z0-9_.-]{3,24}$/.test(u)) return '账号 3～24 位，只能是字母、数字、下划线、点、减号';
  return null;
}

module.exports = {
  hashSecret,
  verifySecret,
  signJwt,
  verifyJwt,
  RateLimiter,
  passwordProblem,
  usernameProblem,
};
