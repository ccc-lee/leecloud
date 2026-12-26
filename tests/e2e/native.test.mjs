// [[native]]：leecloud 看管的原生程式（這裡用 Node 寫一個），依 Host 轉過去，當掉重開
import { test, before, after } from 'node:test';
import assert from 'node:assert/strict';
import http from 'node:http';
import net from 'node:net';
import { mkdtempSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { ROOT, start, freePort, json, sleep } from './helpers.mjs';

let rc, dir;
const P = {};

before(async () => {
  dir = mkdtempSync(join(tmpdir(), 'lc-native-'));
  for (const k of ['edge', 'admin', 'native']) P[k] = await freePort();
  writeFileSync(join(dir, 'server.mjs'), `import http from 'node:http';
import { createHash } from 'node:crypto';
let sick = false;
const s = http.createServer(async (q, r) => {
  let body = '';
  for await (const c of q) body += c;
  if (q.url === '/health') { r.statusCode = sick ? 500 : 200; return r.end('h'); }
  if (q.url === '/crash') { r.end('bye'); return setTimeout(() => process.exit(3), 50); }
  if (q.url === '/sick') sick = true;
  if (q.url === '/slow') { for (const x of 'abc') { r.write(x); await new Promise((f) => setTimeout(f, 60)); } return r.end(); }
  console.log('asked ' + q.url);
  r.setHeader('x-native', 'yes');
  r.end(JSON.stringify({ pid: process.pid, cwd: process.cwd(), greeting: process.env.GREETING, secret: process.env.HOST_SECRET ?? null, method: q.method, url: q.url, body, headers: q.headers }));
});
s.on('upgrade', (q, sock) => {
  const key = createHash('sha1').update(q.headers['sec-websocket-key'] + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').digest('base64');
  sock.write('HTTP/1.1 101 Switching Protocols\\r\\nupgrade: websocket\\r\\nconnection: upgrade\\r\\nsec-websocket-accept: ' + key + '\\r\\n\\r\\n');
  sock.write(Buffer.from([0x81, 2, 0x68, 0x69]));
});
s.listen(process.env.PORT, '127.0.0.1');`);
  rc = await start({
    toml: `[edge]\nport = ${P.edge}\n[admin]\nport = ${P.admin}\ntoken = "native-token-0123456789"\n[domain]\nbase = "example.test"\n`
      + `[[native]]\nname = "tool"\ncommand = ["${process.execPath}", "server.mjs"]\ncwd = "${dir}"\nport = ${P.native}\nhosts = ["tool.other.test"]\n`
      + `health_path = "/health"\nhealth_failures = 1\nenv = { GREETING = "哈囉" }\n[[app]]\npath = "${ROOT}/examples/hello"\n`,
    env: { HOST_SECRET: 'leak' },
    ready: `http://127.0.0.1:${P.edge}/`,
  });
  for (let i = 0; i < 100 && !(await status()).healthy; i++) await sleep(100);
});
after(async () => { await rc?.stop(); rmSync(dir, { recursive: true, force: true }); });

const status = async () => (await json(`http://127.0.0.1:${P.admin}/stats`, { headers: { authorization: 'Bearer native-token-0123456789' } })).body.natives.find((a) => a.name === 'tool');
// fetch 不讓人改 Host，用 http
const ask = (path, { host = 'tool.example.test', method = 'GET', body, headers = {} } = {}) => new Promise((resolve, reject) => {
  const r = http.request({ host: '127.0.0.1', port: P.edge, path, method, headers: { host, ...headers } }, (res) => {
    let data = '';
    res.on('data', (d) => { data += d; });
    res.on('end', () => resolve({ status: res.statusCode, headers: res.headers, text: data }));
  });
  r.on('error', reject);
  r.end(body);
});

test('依 Host 轉給 native 程式，帶上來源資訊', async () => {
  const r = await ask('/x?a=1', { method: 'POST', body: '內容' });
  const j = JSON.parse(r.text);
  assert.deepEqual([r.status, r.headers['x-native'], j.method, j.url, j.body, j.greeting, j.secret, j.cwd], [200, 'yes', 'POST', '/x?a=1', '內容', '哈囉', null, dir]);
  assert.equal(j.headers['x-forwarded-proto'], 'http');
  assert.equal(j.headers['x-forwarded-for'], '127.0.0.1');
  assert.equal(JSON.parse((await ask('/', { host: 'tool.other.test' })).text).url, '/');
  assert.equal((await ask('/', { host: 'hello.example.test' })).headers['x-native'], undefined, '別的應用不受影響');
  assert.equal((await ask('/slow')).text, 'abc');
});

test('WebSocket 也轉過去', async () => {
  const s = net.connect(P.edge, '127.0.0.1');
  s.write('GET /ws HTTP/1.1\r\nhost: tool.example.test\r\nupgrade: websocket\r\nconnection: Upgrade\r\nsec-websocket-version: 13\r\nsec-websocket-key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n');
  let got = Buffer.alloc(0);
  for await (const d of s) { got = Buffer.concat([got, d]); if (got.includes('hi')) break; }
  assert.match(got.toString('latin1'), /^HTTP\/1\.1 101[\s\S]*s3pPLMBiTxaQ9kYGzzhZRbK\+xOo=[\s\S]*hi$/);
});

test('管理 API 看得到狀態；當掉會重開，健康檢查一直失敗也會', async () => {
  const s = await status();
  assert.deepEqual([s.kind, s.port, s.healthy, s.restarts], ['native', P.native, true, 0]);
  const pid = async () => JSON.parse((await ask('/')).text).pid;
  const again = async (old) => {
    for (let i = 0; i < 160; i++) {
      await sleep(100);
      const p = await pid().catch(() => old);
      if (p !== old) return p;
    }
    throw new Error(`沒有重開\n${rc.log()}`);
  };
  const first = await pid();
  assert.equal(s.pid, first);
  await ask('/crash');
  const second = await again(first);
  assert.equal((await status()).restarts, 1);
  for (let i = 0; i < 80 && !(await status()).healthy; i++) await sleep(100);
  await ask('/sick');
  assert.notEqual(await again(second), second);
  assert.match(rc.log(), /健康檢查連續失敗/);
});
