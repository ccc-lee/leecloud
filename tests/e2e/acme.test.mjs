// 自動憑證：跑完整的 ACME 流程。預設用 acme-server.mjs（會檢查簽章與驗證內容的測試伺服器）；
// 設 PEBBLE_BIN=<放 pebble 與 pebble-challtestsrv 的資料夾> 時改用 Let's Encrypt 官方的測試伺服器 Pebble。
//   https://github.com/letsencrypt/pebble/releases
import { test } from 'node:test';
import assert from 'node:assert/strict';
import http from 'node:http';
import https from 'node:https';
import { spawn, execFileSync } from 'node:child_process';
import { mkdtempSync, writeFileSync, mkdirSync, existsSync, readFileSync, readdirSync, statSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { start, freePort, sleep } from './helpers.mjs';
import { acmeServer } from './acme-server.mjs';

const PEBBLE = process.env.PEBBLE_BIN;

async function authority(tlsPort) {
  if (PEBBLE) return pebble(tlsPort);
  const s = await acmeServer(tlsPort);
  const name = (h) => h.replace(/\.$/, '');
  return {
    ...s,
    acmeToml: s.toml,
    root: async () => s.root,
    dns: async (path, { host, value }) => {
      if (path === '/set-txt') s.txt.push({ name: name(host), value });
      else s.txt.splice(0, s.txt.length, ...s.txt.filter((t) => t.name !== name(host)));
    },
  };
}

function fetchText(url, { ca, servername, host } = {}) {
  const u = new URL(url);
  return new Promise((resolve, reject) => {
    const req = https.request({
      hostname: u.hostname, port: u.port, path: u.pathname + u.search, ca, servername,
      headers: host ? { host } : {}, rejectUnauthorized: !!ca,
    }, (res) => {
      let data = '';
      res.on('data', (d) => { data += d; });
      res.on('end', () => resolve({ status: res.statusCode, body: data }));
    });
    req.on('error', reject);
    req.end();
  });
}

// 起 Pebble 與假的 DNS（所有網域都解析到 127.0.0.1）；tlsPort 是 Pebble 做 TLS-ALPN-01 驗證時連的埠
async function pebble(tlsPort) {
  const dir = mkdtempSync(join(tmpdir(), 'rc-pebble-'));
  const run = (...a) => execFileSync('openssl', a, { cwd: dir, stdio: 'pipe' });
  run('req', '-x509', '-newkey', 'ec', '-pkeyopt', 'ec_paramgen_curve:prime256v1', '-nodes', '-keyout', 'ca.key', '-out', 'ca.pem', '-days', '2', '-subj', '/CN=pebble test ca');
  run('req', '-newkey', 'ec', '-pkeyopt', 'ec_paramgen_curve:prime256v1', '-nodes', '-keyout', 'key.pem', '-out', 'req.csr', '-subj', '/CN=localhost');
  writeFileSync(join(dir, 'ext.cnf'), 'subjectAltName=DNS:localhost,IP:127.0.0.1\n');
  run('x509', '-req', '-in', 'req.csr', '-CA', 'ca.pem', '-CAkey', 'ca.key', '-CAcreateserial', '-out', 'cert.pem', '-days', '2', '-extfile', 'ext.cnf');
  const [acmePort, mgmtPort, dnsPort, ctsPort] = await Promise.all(Array.from({ length: 4 }, freePort));
  writeFileSync(join(dir, 'pebble.json'), JSON.stringify({ pebble: {
    listenAddress: `127.0.0.1:${acmePort}`, managementListenAddress: `127.0.0.1:${mgmtPort}`,
    certificate: join(dir, 'cert.pem'), privateKey: join(dir, 'key.pem'),
    httpPort: 5002, tlsPort, ocspResponderURL: '', externalAccountBindingRequired: false,
  } }));
  const cts = spawn(join(PEBBLE, 'pebble-challtestsrv'), ['-defaultIPv4', '127.0.0.1', '-defaultIPv6', '', '-dnsserver', `127.0.0.1:${dnsPort}`,
    '-http01', '', '-https01', '', '-tlsalpn01', '', '-doh', '', '-management', `127.0.0.1:${ctsPort}`], { stdio: 'ignore' });
  const peb = spawn(join(PEBBLE, 'pebble'), ['-config', join(dir, 'pebble.json'), '-dnsserver', `127.0.0.1:${dnsPort}`],
    { env: { ...process.env, PEBBLE_VA_NOSLEEP: '1' }, stdio: 'ignore' });
  const caPem = readFileSync(join(dir, 'ca.pem'));
  for (let i = 0; i < 50; i++) {
    try { await fetchText(`https://127.0.0.1:${acmePort}/dir`, { ca: caPem }); break; } catch { await sleep(200); }
  }
  return {
    acmeToml: `directory = "https://127.0.0.1:${acmePort}/dir"\nca_root = "${join(dir, 'ca.pem')}"\n`,
    root: async () => (await fetchText(`https://127.0.0.1:${mgmtPort}/roots/0`, { ca: caPem })).body,
    // 假 DNS 的管理 API：設定 / 清除 TXT 記錄
    dns: (path, body) => fetch(`http://127.0.0.1:${ctsPort}${path}`, { method: 'POST', body: JSON.stringify(body) }),
    stop() { peb.kill(); cts.kill(); },
  };
}

function helloApp(dir) {
  const app = join(dir, 'hello');
  mkdirSync(join(app, 'src'), { recursive: true });
  writeFileSync(join(app, 'wrangler.jsonc'), JSON.stringify({ name: 'hello', main: 'src/worker.js' }));
  writeFileSync(join(app, 'src/worker.js'), 'export default { fetch: (r) => new Response("hi " + new URL(r.url).host + " " + new URL(r.url).protocol) };');
  return app;
}

test('ACME：啟動時替網域申請、on-demand、只發給屬於應用的網域', async () => {
  const dir = mkdtempSync(join(tmpdir(), 'rc-acme-'));
  const [httpsPort, edgePort, adminPort] = await Promise.all(Array.from({ length: 3 }, freePort));
  const p = await authority(httpsPort);
  let rc;
  try {
    const app = helloApp(dir);
    rc = await start({
      toml: `[edge]\nport = ${edgePort}\n[domain]\nbase = "example.test"\n` +
        `[admin]\nport = ${adminPort}\ntoken = "admin-token-0123456789"\n` +
        `[tls]\nport = ${httpsPort}\n[tls.acme]\n${p.acmeToml}[[app]]\npath = "${app}"\n`,
      ready: `http://127.0.0.1:${edgePort}/`,
    });
    // 啟動時就替 hello.example.test 申請
    const certFile = join(rc.state, 'acme', 'certs', 'hello.example.test.crt');
    for (let i = 0; i < 100 && !existsSync(certFile); i++) await sleep(200);
    assert.ok(existsSync(certFile), `沒有申請到憑證\n${rc.log()}`);
    // 用 Pebble 的根憑證驗證整條鏈
    const root = await p.root();
    const r = await fetchText(`https://127.0.0.1:${httpsPort}/`, { ca: root, servername: 'hello.example.test', host: 'hello.example.test' });
    assert.equal(r.body, 'hi hello.example.test https:');

    // on-demand：部署時新增的應用，第一次連線才申請
    const tar = execFileSync('tar', ['-czf', '-', '-C', app, '.'], { env: { ...process.env, COPYFILE_DISABLE: '1' } });
    const put = await fetch(`http://127.0.0.1:${adminPort}/apps/late`, { method: 'PUT', body: tar, headers: { authorization: 'Bearer admin-token-0123456789' } });
    assert.equal(put.status, 201);
    const d = await fetchText(`https://127.0.0.1:${httpsPort}/`, { ca: root, servername: 'late.example.test', host: 'late.example.test' });
    assert.equal(d.body, 'hi late.example.test https:');
    assert.ok(existsSync(join(rc.state, 'acme', 'certs', 'late.example.test.crt')));

    // 不屬於任何應用的網域：不申請，交握失敗
    await assert.rejects(fetchText(`https://127.0.0.1:${httpsPort}/`, { ca: root, servername: 'nobody.example.test', host: 'nobody.example.test' }));
    assert.equal(existsSync(join(rc.state, 'acme', 'certs', 'nobody.example.test.crt')), false);
  } finally {
    await rc?.stop();
    p.stop();
  }
});

// 模擬 DNS 供應商的 API：照它們的格式收請求，轉成假 DNS 的 TXT 記錄
function mockDns(provider, p) {
  const seen = [];
  const records = new Map();
  let next = 100;
  const server = http.createServer(async (req, res) => {
    let body = '';
    for await (const c of req) body += c;
    const send = (o, status = 200) => { res.writeHead(status, { 'content-type': 'application/json' }); res.end(JSON.stringify(o)); };
    if (req.headers.authorization !== `Bearer ${provider}-token`) return send({ success: false, errors: ['auth'] }, 403);
    const u = new URL(req.url, 'http://x');
    seen.push(`${req.method} ${u.pathname}`);
    if (provider === 'cloudflare') {
      if (req.method === 'GET' && u.pathname === '/zones') {
        return send({ success: true, result: u.searchParams.get('name') === 'example.test' ? [{ id: 'zone1' }] : [] });
      }
      if (req.method === 'POST' && u.pathname === '/zones/zone1/dns_records') {
        const b = JSON.parse(body);
        assert.equal(b.type, 'TXT');
        await p.dns('/set-txt', { host: `${b.name}.`, value: b.content });
        const id = `r${next++}`;
        records.set(id, b.name);
        return send({ success: true, result: { id } });
      }
      const m = u.pathname.match(/^\/zones\/zone1\/dns_records\/(\w+)$/);
      if (req.method === 'DELETE' && m) {
        await p.dns('/clear-txt', { host: `${records.get(m[1])}.` });
        return send({ success: true, result: { id: m[1] } });
      }
    } else {
      if (req.method === 'GET' && u.pathname === '/domains') {
        const f = JSON.parse(req.headers['x-filter'] || '{}');
        return send({ data: f.domain === 'example.test' ? [{ id: 7, domain: 'example.test' }] : [], page: 1, pages: 1 });
      }
      if (req.method === 'POST' && u.pathname === '/domains/7/records') {
        const b = JSON.parse(body);
        assert.equal(b.type, 'TXT');
        assert.ok(!b.name.endsWith('example.test'), 'Linode 的記錄名稱是相對的');
        await p.dns('/set-txt', { host: `${b.name}.example.test.`, value: b.target });
        const id = next++;
        records.set(String(id), `${b.name}.example.test`);
        return send({ id });
      }
      const m = u.pathname.match(/^\/domains\/7\/records\/(\d+)$/);
      if (req.method === 'DELETE' && m) {
        await p.dns('/clear-txt', { host: `${records.get(m[1])}.` });
        return send({});
      }
    }
    send({ success: false, errors: ['not found'] }, 404);
  });
  return new Promise((r) => server.listen(0, '127.0.0.1', () => r({ url: `http://127.0.0.1:${server.address().port}`, seen, close: () => server.close() })));
}

for (const provider of ['cloudflare', 'linode']) {
  test(`萬用字元憑證（DNS-01，${provider}）：涵蓋所有子網域，不再個別申請`, async () => {
    const dir = mkdtempSync(join(tmpdir(), 'rc-wild-'));
    const [httpsPort, edgePort] = await Promise.all(Array.from({ length: 2 }, freePort));
    const p = await authority(httpsPort);
    const api = await mockDns(provider, p);
    let rc;
    try {
      rc = await start({
        toml: `[edge]\nport = ${edgePort}\n[domain]\nbase = "example.test"\nroot = "hello"\n[tls]\nport = ${httpsPort}\n[tls.acme]\n${p.acmeToml}` +
          `dns = { provider = "${provider}", api_token = "${provider}-token", api_url = "${api.url}", propagation_seconds = 0 }\n` +
          `[[app]]\npath = "${helloApp(dir)}"\n`,
        ready: `http://127.0.0.1:${edgePort}/`,
      });
      const certs = join(rc.state, 'acme', 'certs');
      for (let i = 0; i < 100 && !existsSync(join(certs, '_wildcard.example.test.crt')); i++) await sleep(200);
      assert.ok(existsSync(join(certs, '_wildcard.example.test.crt')), `沒有申請到萬用字元憑證\n${rc.log()}`);
      const root = await p.root();
      for (const host of ['hello.example.test', 'example.test']) {
        const r = await fetchText(`https://127.0.0.1:${httpsPort}/`, { ca: root, servername: host, host });
        assert.equal(r.body, `hi ${host} https:`);
      }
      // 任何一層子網域都有憑證（交握成功；沒有這個應用所以是 404）
      assert.equal((await fetchText(`https://127.0.0.1:${httpsPort}/`, { ca: root, servername: 'other.example.test', host: 'other.example.test' })).status, 404);
      await sleep(300);
      assert.deepEqual(readdirSync(certs).sort(), ['_wildcard.example.test.crt', '_wildcard.example.test.key'], '只有一張萬用字元憑證');
      // 建立兩筆 TXT 記錄（*.example.test 與 example.test），用完刪掉
      assert.equal(api.seen.filter((s) => s.startsWith('POST')).length, 2, api.seen.join('\n'));
      assert.equal(api.seen.filter((s) => s.startsWith('DELETE')).length, 2, api.seen.join('\n'));
    } finally {
      await rc?.stop();
      api.close();
      p.stop();
    }
  });
}

test('憑證重開後沿用，快到期的會續期', { skip: PEBBLE && '只用內建的測試伺服器' }, async () => {
  const dir = mkdtempSync(join(tmpdir(), 'lc-renew-'));
  const [httpsPort, edgePort] = await Promise.all([freePort(), freePort()]);
  const p = await authority(httpsPort);
  const state = join(dir, 'state');
  const cfg = join(dir, 'leecloud.toml');
  writeFileSync(cfg, `state_dir = "${state}"\n[edge]\nport = ${edgePort}\n[domain]\nbase = "example.test"\n[tls]\nport = ${httpsPort}\n[tls.acme]\n${p.acmeToml}[[app]]\npath = "${helloApp(dir)}"\n`);
  const certs = join(state, 'acme', 'certs');
  const file = join(certs, 'hello.example.test.crt');
  // 一張只剩幾天的舊憑證
  mkdirSync(certs, { recursive: true });
  const run = (...a) => execFileSync('openssl', a, { cwd: dir, stdio: 'pipe' });
  const day = (n) => `${new Date(Date.now() + n * 86400000).toISOString().slice(0, 10).replaceAll('-', '')}000000Z`;
  writeFileSync(join(dir, 'ca.cnf'), '[ca]\ndefault_ca=d\n[d]\ndatabase=index.txt\nnew_certs_dir=.\nserial=serial\ndefault_md=sha256\npolicy=p\nx509_extensions=e\n[p]\ncommonName=supplied\n[e]\nsubjectAltName=DNS:hello.example.test\n');
  writeFileSync(join(dir, 'index.txt'), '');
  writeFileSync(join(dir, 'serial'), '01\n');
  const key = file.replace('.crt', '.key');
  run('req', '-newkey', 'ec', '-pkeyopt', 'ec_paramgen_curve:prime256v1', '-nodes', '-keyout', key, '-out', 'old.csr', '-subj', '/CN=old');
  run('ca', '-batch', '-notext', '-config', 'ca.cnf', '-selfsign', '-keyfile', key, '-in', 'old.csr', '-out', file, '-startdate', day(-85), '-enddate', day(5));
  const before = readFileSync(file, 'utf8');
  const args = { args: ['serve', cfg], ready: `http://127.0.0.1:${edgePort}/` };
  let rc = await start(args);
  try {
    for (let i = 0; i < 50 && readFileSync(file, 'utf8') === before; i++) await sleep(200);
    assert.notEqual(readFileSync(file, 'utf8'), before, `沒有續期\n${rc.log()}`);
    assert.equal(p.seen.orders.length, 1);
    assert.equal(statSync(file.replace('.crt', '.key')).mode & 0o77, 0, '私鑰只有自己讀得到');
    await rc.stop();
    rc = await start(args);
    const r = await fetchText(`https://127.0.0.1:${httpsPort}/`, { ca: p.root ? await p.root() : undefined, servername: 'hello.example.test', host: 'hello.example.test' });
    assert.equal(r.body, 'hi hello.example.test https:');
    await sleep(500);
    assert.deepEqual([p.seen.orders.length, p.seen.accounts], [1, 1], '重開後不重新申請，帳號也沿用');
  } finally {
    await rc.stop();
    p.stop();
  }
});

test('驗證沒過時說明原因，不會一直重試', { skip: PEBBLE && '只用內建的測試伺服器' }, async () => {
  const dir = mkdtempSync(join(tmpdir(), 'lc-fail-'));
  const [httpsPort, edgePort, wrong] = await Promise.all([freePort(), freePort(), freePort()]);
  const p = await authority(wrong);   // 驗證連到沒有人聽的埠
  const rc = await start({
    toml: `[edge]\nport = ${edgePort}\n[domain]\nbase = "example.test"\n[tls]\nport = ${httpsPort}\n[tls.acme]\n${p.acmeToml}[[app]]\npath = "${helloApp(dir)}"\n`,
    ready: `http://127.0.0.1:${edgePort}/`,
  });
  const connect = () => fetchText(`https://127.0.0.1:${httpsPort}/`, { servername: 'hello.example.test', host: 'hello.example.test' });
  try {
    for (let i = 0; i < 50 && !/申請失敗/.test(rc.log()); i++) await sleep(100);
    assert.match(rc.log(), /hello\.example\.test 申請失敗：.*驗證沒有通過.*ECONNREFUSED/);
    await assert.rejects(connect());
    await assert.rejects(connect());
    assert.equal(p.seen.orders.length, 1, '失敗後先等一段時間');
    assert.equal((await fetch(`http://127.0.0.1:${edgePort}/`)).status, 404, '伺服器還在');
  } finally {
    await rc.stop();
    p.stop();
  }
});
