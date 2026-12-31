'use strict';
/*
 * JSON 文件存储（零依赖）
 * 数据量很小：账号、设备绑定、每台设备最近 2000 个采样点
 */
const fs = require('node:fs');
const path = require('node:path');

const MAX_POINTS = 2000;

class Store {
  constructor(dir) {
    this.dir = dir;
    this.usersFile = path.join(dir, 'users.json');
    this.devicesFile = path.join(dir, 'devices.json');
    this.telemetryDir = path.join(dir, 'telemetry');
    fs.mkdirSync(this.telemetryDir, { recursive: true });
    this.users = readJson(this.usersFile, {});
    this.devices = readJson(this.devicesFile, {});
    this._dirty = { users: false, devices: false };
    this._timer = setInterval(() => this.flush(), 3000);
    this._timer.unref?.();
  }

  flush() {
    if (this._dirty.users) {
      writeJson(this.usersFile, this.users);
      this._dirty.users = false;
    }
    if (this._dirty.devices) {
      writeJson(this.devicesFile, this.devices);
      this._dirty.devices = false;
    }
  }

  // ---------- 账号 ----------
  getUser(username) {
    return this.users[username] || null;
  }

  listUsers() {
    return Object.keys(this.users);
  }

  putUser(username, rec) {
    this.users[username] = rec;
    this._dirty.users = true;
    this.flush();
  }

  // ---------- 设备 ----------
  getDevice(deviceId) {
    return this.devices[deviceId] || null;
  }

  putDevice(deviceId, rec) {
    this.devices[deviceId] = rec;
    this._dirty.devices = true;
    this.flush();
  }

  delDevice(deviceId) {
    delete this.devices[deviceId];
    this._dirty.devices = true;
    this.flush();
    try {
      fs.unlinkSync(this._telemetryPath(deviceId));
    } catch (_) {}
  }

  listDevicesByOwner(owner) {
    return Object.values(this.devices).filter((d) => d.owner === owner);
  }

  // ---------- 遥测 ----------
  _telemetryPath(deviceId) {
    return path.join(this.telemetryDir, encodeURIComponent(deviceId) + '.json');
  }

  appendTelemetry(deviceId, point) {
    const p = this._telemetryPath(deviceId);
    let arr = readJson(p, []);
    arr.push(point);
    if (arr.length > MAX_POINTS) arr = arr.slice(arr.length - MAX_POINTS);
    writeJson(p, arr);
  }

  readTelemetry(deviceId, limit) {
    const arr = readJson(this._telemetryPath(deviceId), []);
    return limit ? arr.slice(Math.max(0, arr.length - limit)) : arr;
  }
}

function readJson(file, fallback) {
  try {
    const raw = fs.readFileSync(file, 'utf8');
    return JSON.parse(raw);
  } catch (_) {
    return fallback;
  }
}

function writeJson(file, data) {
  const tmp = file + '.tmp';
  fs.writeFileSync(tmp, JSON.stringify(data), 'utf8');
  fs.renameSync(tmp, file);
}

module.exports = { Store };
