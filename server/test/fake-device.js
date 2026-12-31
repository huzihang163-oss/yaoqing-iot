'use strict';
/*
 * 虚拟摇青机（测试用，不需要真硬件）
 * 用来验证服务端：认领、下发命令、状态上报整条链路
 *
 * 用法：node test/fake-device.js [设备ID] [token]
 *   node test/fake-device.js YQ-TEST01 yqTEST01
 */
const { MqttClient } = require('../src/mqtt');

const deviceId = process.argv[2] || 'YQ-TEST01';
const token = process.argv[3] || 'yqTEST01';
const prefix = process.env.MQTT_PREFIX || 'yaoqing';
const host = process.env.MQTT_HOST || 'broker.emqx.io';
const port = Number(process.env.MQTT_PORT || 1883);

const st = {
  temp: 24.5,
  hum: 62.0,
  spd: 0,
  targetTemp: 25.0,
  targetSpeed: 30,
  running: false,
  paused: false,
  fanPWM: 0,
  startAt: 0,
};

function statusJson() {
  return JSON.stringify({
    deviceId,
    online: true,
    fw: '2.1.0-fake',
    currentTemp: Number(st.temp.toFixed(1)),
    targetTemp: Number(st.targetTemp.toFixed(1)),
    currentSpeed: Number(st.spd.toFixed(1)),
    targetSpeed: st.targetSpeed,
    currentHum: Number(st.hum.toFixed(1)),
    sensorOk: true,
    tachoOn: true,
    fanPWM: st.fanPWM,
    motorPWM: st.running ? 180 : 0,
    isRunning: st.running,
    isPaused: st.paused,
    motorDir: st.running ? 'forward' : 'stop',
    elapsedMinutes: st.running ? Math.floor((Date.now() - st.startAt) / 60000) : 0,
    wifiRssi: -55,
    ip: '192.168.1.88',
    uptimeSec: Math.floor(process.uptime()),
    mqtt: true,
  });
}

const c = new MqttClient({
  host,
  port,
  clientId: 'yq-fake-' + Math.random().toString(16).slice(2, 8),
});

c.on('connect', () => {
  console.log('[fake] 已连接，设备 ' + deviceId + ' 开始上报');
  c.subscribe(prefix + '/' + deviceId + '/cmd');
  c.publish(prefix + '/' + deviceId + '/status', statusJson(), true);
});

c.on('message', (topic, payload) => {
  let msg;
  try {
    msg = JSON.parse(payload.toString('utf8'));
  } catch (_) {
    return;
  }
  const refuse = (text) => {
    c.publish(prefix + '/' + deviceId + '/ack', JSON.stringify({ ok: false, rid: msg.rid, msg: text }));
    console.log('[fake] 拒绝：' + text);
  };
  if (msg.token !== token) return refuse('token 错误');

  switch (msg.cmd) {
    case 'ping':
      c.publish(prefix + '/' + deviceId + '/ack', JSON.stringify({ ok: true, rid: msg.rid, msg: 'pong' }));
      return;
    case 'start':
      st.running = true;
      st.paused = false;
      st.startAt = Date.now();
      st.fanPWM = 150;
      break;
    case 'pause':
      st.paused = !st.paused;
      break;
    case 'stop':
    case 'estop':
      st.running = false;
      st.paused = false;
      st.fanPWM = msg.cmd === 'estop' ? 255 : 0;
      st.spd = 0;
      break;
    case 'settemp':
      st.targetTemp = Math.min(40, Math.max(20, Number(msg.value) || 25));
      break;
    case 'setspeed':
      st.targetSpeed = Math.min(50, Math.max(10, Number(msg.value) || 30));
      break;
    case 'reset':
      st.targetTemp = 25;
      st.targetSpeed = 30;
      break;
    default:
      return refuse('未知命令 ' + msg.cmd);
  }
  c.publish(prefix + '/' + deviceId + '/ack', JSON.stringify({ ok: true, rid: msg.rid, msg: '已执行 ' + msg.cmd }));
  c.publish(prefix + '/' + deviceId + '/status', statusJson(), true);
  console.log('[fake] 执行 ' + msg.cmd);
});

// 简易物理模拟：运行中转速爬升、温度向目标漂移
setInterval(() => {
  if (st.running && !st.paused) {
    st.spd += (st.targetSpeed * 0.85 - st.spd) * 0.3;
    st.temp += (st.targetTemp - st.temp) * 0.08;
    st.hum -= 0.05;
  } else {
    st.spd *= 0.6;
    st.temp += (22 - st.temp) * 0.02;
  }
  c.publish(prefix + '/' + deviceId + '/status', statusJson(), true);
}, 2000).unref?.();

c.on('error', (e) => console.log('[fake] ' + e.message));
c.connect();
console.log('[fake] 启动，等待连接 ' + host + ':' + port);
