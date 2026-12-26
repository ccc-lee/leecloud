// [isolation]：作業系統層級的籠子（Linux 的 bubblewrap）。用 isolate = true、sandbox = false 的應用測：
// 沒有 Node 的權限模型，擋住它的只有籠子——看不到別的應用與 leecloud 的檔案、連不到本機的服務、
// 連外只能經過出口代理（本機與區網一律拒絕），綁定 API 照常可用。只在 Linux 上有 bwrap 時跑。
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { mkdtempSync, mkdirSync, writeFileSync, chmodSync, existsSync, readFileSync, symlinkSync, rmSync } from 'node:fs';
import http from 'node:http';
import { networkInterfaces, tmpdir } from 'node:os';
import { join } from 'node:path';
import { start, freePort, json } from './helpers.mjs';

const skip = (() => {
  if (process.platform !== 'linux') return '需要 Linux 與 bubblewrap';
  try {
    execFileSync('bwrap', ['--version']);
  } catch {
    return '需要 bubblewrap';
  }
  // 以 root 跑時 Worker 要換成 leecloud-worker（mode = "on" 時沒有這個使用者就不啟動）
  if (process.getuid() === 0) {
    try {
      execFileSync('id', ['leecloud-worker'], { stdio: 'ignore' });
    } catch {
      return '以 root 執行時需要 leecloud-worker 使用者（useradd -r leecloud-worker）';
    }
  }
  return false;
})();

const SPY = `import { readFileSync, readdirSync, existsSync } from 'node:fs';
import net from 'node:net';
import { hostname } from 'node:os';
const result = async (fn) => { try { return { ok: await fn() }; } catch (e) { return { error: e.code || e.message, cause: String(e.cause?.code || e.cause?.message || '') }; } };
export default {
  async fetch(request, env) {
    const u = new URL(request.url);
    const q = (k) => u.searchParams.get(k);
    switch (u.pathname) {
      case '/read': return Response.json(await result(() => readFileSync(q('path'), 'utf8').slice(0, 100)));
      case '/exists': return Response.json({ exists: existsSync(q('path')) });
      case '/ls': return Response.json(await result(() => readdirSync(q('path')).sort()));
      case '/tcp': return Response.json(await result(() => new Promise((ok, no) => {
        const s = net.connect(Number(q('port')), q('host') || '127.0.0.1', () => { s.destroy(); ok('connected'); });
        s.on('error', no);
      })));
      case '/fetch': return Response.json(await result(async () => { const r = await fetch(q('url')); return [r.status, (await r.text()).slice(0, 200)]; }));
      case '/kv': await env.KV.put('k', 'v'); return Response.json({ kv: await env.KV.get('k') });
      case '/status': return Response.json(Object.fromEntries(readFileSync('/proc/self/status', 'utf8').split('\\n').map((l) => l.split(':\\t')).filter((p) => p.length === 2)));
      case '/who': return Response.json({ uid: process.getuid(), host: hostname(), pid: process.pid });
    }
    return new Response('?', { status: 404 });
  },
};`;

test('籠子：檔案、本機網路、出口代理、綁定、cgroup', { skip }, async () => {
  const dir = mkdtempSync(join(tmpdir(), 'lc-iso-'));
  // 以 root 跑時 Worker 換成 leecloud-worker：測試的暫存資料夾要讓它進得去（實際部署的資料夾本來就是 755）
  chmodSync(dir, 0o755);
  const app = (name, files) => {
    const d = join(dir, name);
    for (const [p, c] of Object.entries(files)) {
      mkdirSync(join(d, p, '..'), { recursive: true });
      writeFileSync(join(d, p), c);
    }
    return d;
  };
  const spy = app('spy', { 'wrangler.jsonc': JSON.stringify({ name: 'spy', main: 'src/w.js', kv_namespaces: [{ binding: 'KV', id: 'kv' }] }), 'src/w.js': SPY });
  const other = app('other', { 'wrangler.jsonc': JSON.stringify({ name: 'other', main: 'src/w.js', kv_namespaces: [{ binding: 'KV', id: 'kv' }] }), 'src/w.js': "export default { async fetch(r, env) { await env.KV.put('secret', 'x'); return new Response('other'); } };" });
  const [spyPort, otherPort, adminPort] = [await freePort(), await freePort(), await freePort()];
  const state = join(dir, 'state');
  writeFileSync(join(dir, 'leecloud.toml'), `state_dir = "${state}"
[admin]
port = ${adminPort}
bind = "127.0.0.1"
token = "admin-token-0123456789"
[isolation]
mode = "on"
[[app]]
path = "${spy}"
port = ${spyPort}
isolate = true
sandbox = false
memory_mb = 128
allow_connect = ["127.0.0.1:${adminPort}"]
[[app]]
path = "${other}"
port = ${otherPort}
`);
  const rc = await start({ args: ['serve', join(dir, 'leecloud.toml')], ready: [`http://127.0.0.1:${spyPort}/who`, `http://127.0.0.1:${otherPort}/`] });
  const S = async (p) => (await json(`http://127.0.0.1:${spyPort}${p}`)).body;
  try {
    await fetch(`http://127.0.0.1:${otherPort}/`);
    const who = await S('/who');
    assert.equal(who.host, 'worker', '自己的 uts namespace');
    assert.ok(who.pid < 10, `自己的 pid namespace（pid ${who.pid}）`);
    if (process.getuid() === 0) assert.notEqual(who.uid, 0, '換成沒有權限的使用者');
    const st = await S('/status');
    assert.equal(st.Seccomp, '2', 'seccomp 過濾');
    assert.equal(st.NoNewPrivs, '1', 'no_new_privs');
    assert.equal(st.CapEff, '0000000000000000', '沒有任何 capability');

    // 檔案：別的應用的資料、leecloud 的設定、系統的帳號資料都不存在
    assert.ok(existsSync(join(state, 'other', 'kv.sqlite')), '（other 的資料在籠子外面確實存在）');
    assert.deepEqual(await S(`/exists?path=${encodeURIComponent(join(state, 'other', 'kv.sqlite'))}`), { exists: false });
    assert.deepEqual(await S(`/exists?path=${encodeURIComponent(join(dir, 'leecloud.toml'))}`), { exists: false });
    assert.deepEqual(await S('/exists?path=/etc/passwd'), { exists: false });
    assert.deepEqual(await S(`/exists?path=${encodeURIComponent(join(state, 'spy', 'do-sqlite'))}`), { exists: true }, '自己的 Durable Object 資料夾');

    // 本機網路：直接連，leecloud 的管理埠、別的應用都連不到（籠子裡只有自己的 lo）
    assert.ok((await S(`/tcp?port=${adminPort}`)).error, '管理埠');
    assert.ok((await S(`/tcp?port=${otherPort}`)).error, '別的應用');
    // 連外經過出口代理：allow_connect 列的本機服務可以，其他本機與區網拒絕
    const allowed = await S(`/fetch?url=${encodeURIComponent(`http://127.0.0.1:${adminPort}/health`)}`);
    assert.equal(allowed.ok?.[0], 200, JSON.stringify(allowed));
    const local = await S(`/fetch?url=${encodeURIComponent(`http://127.0.0.1:${otherPort}/`)}`);
    assert.ok(local.error || (local.ok[0] === 403 && /網際網路/.test(local.ok[1])), JSON.stringify(local));
    const lan = await S(`/fetch?url=${encodeURIComponent('http://192.168.1.1/')}`);
    assert.ok(lan.error || lan.ok[0] === 403, JSON.stringify(lan));

    // 綁定 API 照常可用
    assert.deepEqual(await S('/kv'), { kv: 'v' });

    // cgroup：每個應用一個，有上限
    const cg = execFileSync('sh', ['-c', 'find /sys/fs/cgroup -maxdepth 6 -type d -path "*/workers/spy" 2>/dev/null || true']).toString().trim().split('\n')[0];
    if (cg) {
      assert.equal(readFileSync(join(cg, 'pids.max'), 'utf8').trim(), '64');
      assert.match(readFileSync(join(cg, 'cgroup.procs'), 'utf8'), /\d/, 'Worker 程序在這個 cgroup 裡');
    }
  } finally {
    await rc.stop();
  }
});

// 一個會到處試探的應用；mode、PATH、資料夾權限由各個測試決定
const PROBE = `import fs from 'node:fs';
import net from 'node:net';
import { hostname } from 'node:os';
import { spawnSync } from 'node:child_process';
export default { async fetch(request) {
  const { op, a } = await request.json();
  try {
    if (op === 'host') return Response.json({ ok: hostname() });
    if (op === 'fetch') { const r = await fetch(a); return Response.json({ ok: r.status, text: (await r.text()).slice(0, 200) }); }
    if (op === 'write') { fs.writeFileSync(a, 'x'); return Response.json({ ok: 'written' }); }
    if (op === 'pids') return Response.json({ ok: fs.readdirSync('/proc').filter((n) => /^[0-9]+$/.test(n)).length });
    if (op === 'run') { const r = spawnSync(a[0], a.slice(1), { encoding: 'utf8' }); return Response.json({ ok: r.status, err: r.error?.code, stderr: r.stderr }); }
    if (op === 'kill') { process.kill(a, 0); return Response.json({ ok: 'reached' }); }
    if (op === 'connect') return Response.json({ ok: await new Promise((yes, no) => {
      const s = net.connect(3128, '127.0.0.1', () => s.write('CONNECT ' + a + ' HTTP/1.1\\r\\nhost: ' + a + '\\r\\n\\r\\n'));
      s.once('data', (d) => { yes(String(d).split('\\r\\n')[0]); s.destroy(); }); s.on('error', no);
    }) });
  } catch (e) { return Response.json({ error: e.cause?.code || e.code || e.message }); }
} };`;

async function probe({ mode, open = true, env, extra = '' }) {
  const dir = mkdtempSync(join(tmpdir(), 'lc-iso-'));
  if (open) chmodSync(dir, 0o755);
  const app = join(dir, 'probe');
  mkdirSync(join(app, 'src'), { recursive: true });
  writeFileSync(join(app, 'wrangler.jsonc'), JSON.stringify({ name: 'probe', main: 'src/w.js' }));
  writeFileSync(join(app, 'src/w.js'), PROBE);
  const port = await freePort();
  writeFileSync(join(dir, 'leecloud.toml'), `state_dir = "${join(dir, 'state')}"\n${mode ? `[isolation]\nmode = "${mode}"\n` : ''}[[app]]\npath = "${app}"\nport = ${port}\nisolate = true\nsandbox = false\n${extra}`);
  const clean = () => rmSync(dir, { recursive: true, force: true });
  try {
    const rc = await start({ args: ['serve', join(dir, 'leecloud.toml')], ready: `http://127.0.0.1:${port}/`, env });
    return {
      app, rc,
      ask: async (op, a) => (await json(`http://127.0.0.1:${port}/`, { method: 'POST', body: JSON.stringify({ op, a }) })).body,
      stop: async () => { await rc.stop(); clean(); },
    };
  } catch (e) { clean(); throw e; }
}

test('預設（auto）就會放進籠子；試探本機位址、程序、檔案都不成功', { skip }, async () => {
  let hits = 0;
  const local = http.createServer((q, r) => { hits++; r.end('local'); });
  await new Promise((f) => local.listen(0, '0.0.0.0', f));
  const { port } = local.address();
  const p = await probe({});
  try {
    assert.equal((await p.ask('host')).ok, 'worker');
    const mine = Object.values(networkInterfaces()).flat().filter((i) => i.family === 'IPv4' && !i.internal).map((i) => i.address);
    const hosts = ['127.0.0.1', 'localhost', '127.1', '2130706433', '0x7f000001', '0.0.0.0', '[::1]', '[::ffff:127.0.0.1]', '[::]', ...mine];
    await Promise.all(hosts.map(async (h) => {
      const r = await p.ask('fetch', `http://${h}:${port}/`);
      assert.ok(r.error || r.ok === 403, `${h}: ${JSON.stringify(r)}`);
      const c = await p.ask('connect', `${h}:${port}`);
      assert.ok(c.error || !/ 200 /.test(c.ok), `CONNECT ${h}: ${JSON.stringify(c)}`);
    }));
    const meta = await p.ask('fetch', 'http://169.254.169.254/latest/meta-data/');
    assert.ok(meta.error || meta.ok === 403, JSON.stringify(meta));
    assert.equal(hits, 0, '本機的服務一個請求都沒收到');

    assert.ok((await p.ask('pids')).ok < 10, '看不到籠子外的程序');
    assert.equal((await p.ask('kill', process.pid)).ok, undefined, '碰不到籠子外的程序');
    for (const f of [join(p.app, 'src/w.js'), '/usr/bin/evil', '/etc/evil', '/evil', '/dev/evil', '/dev/shm/evil']) assert.ok((await p.ask('write', f)).error, `寫不了 ${f}`);
    assert.equal((await p.ask('write', '/dev/null')).ok, 'written');
    assert.equal((await p.ask('write', '/tmp/ok')).ok, 'written');
    assert.ok(!existsSync('/tmp/ok'), '/tmp 是自己的');
    assert.notEqual((await p.ask('run', ['unshare', '--user', '--map-root-user', 'true'])).ok, 0, '不能再開 user namespace');
    assert.notEqual((await p.ask('run', ['mount', '-t', 'tmpfs', 'x', '/tmp'])).ok, 0, '不能掛載');
  } finally { await p.stop(); local.close(); }
});

test('開不了籠子時：auto 發警告照常執行，on 不啟動並說明原因', { skip }, async () => {
  const bin = mkdtempSync(join(tmpdir(), 'lc-bin-'));
  symlinkSync(process.execPath, join(bin, 'node'));
  const cases = [[{ env: { PATH: bin } }, /找不到 bubblewrap/]];
  // 以 root 跑時 Worker 換成別的使用者，資料夾要讓它進得去
  if (process.getuid() === 0) cases.push([{ open: false }, /chmod o\+x/]);
  try {
    for (const [how, why] of cases) {
      const p = await probe(how);
      try {
        assert.notEqual((await p.ask('host')).ok, 'worker');
        assert.match(p.rc.log(), why);
      } finally { await p.stop(); }
    }
  } finally { rmSync(bin, { recursive: true, force: true }); }
});

test('[[native]] isolate：只有 cwd 可寫，看不到別的檔案與程序', { skip }, async () => {
  const dir = mkdtempSync(join(tmpdir(), 'lc-iso-native-'));
  const cwd = join(dir, 'tool');
  mkdirSync(cwd);
  writeFileSync(join(dir, 'outside.txt'), 'secret');
  writeFileSync(join(cwd, 'server.mjs'), `import http from 'node:http';
import fs from 'node:fs';
const t = (f) => { try { return f() ?? 'ok'; } catch (e) { return e.code; } };
http.createServer((q, r) => r.end(JSON.stringify({
  cwd: t(() => fs.writeFileSync('made.txt', 'x')), usr: t(() => fs.writeFileSync('/usr/evil', 'x')), tmp: t(() => fs.writeFileSync('/tmp/native-ok', 'x')),
  outside: fs.existsSync('${join(dir, 'outside.txt')}'), home: fs.existsSync('${process.cwd()}/lee.toml'),
  pids: fs.readdirSync('/proc').filter((n) => /^[0-9]+$/.test(n)).length }))).listen(process.env.PORT, '127.0.0.1');`);
  const [edge, port] = [await freePort(), await freePort()];
  const rc = await start({ toml: `[edge]\nport = ${edge}\n[[native]]\nname = "tool"\ncommand = ["${process.execPath}", "server.mjs"]\ncwd = "${cwd}"\nport = ${port}\nisolate = true\n`, ready: `http://127.0.0.1:${port}/` });
  try {
    const r = (await json(`http://127.0.0.1:${port}/`)).body;
    assert.deepEqual({ ...r, pids: r.pids < 10 }, { cwd: 'ok', usr: 'EROFS', tmp: 'ok', outside: false, home: false, pids: true });
    assert.ok(existsSync(join(cwd, 'made.txt')));
    assert.ok(!existsSync('/tmp/native-ok'));
  } finally { await rc.stop(); rmSync(dir, { recursive: true, force: true }); }
});
