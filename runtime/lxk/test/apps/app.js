// node checks: app.js SECTION, one PASS/FAIL line per check (execArgv carries --jitless to children and workers)
const cp = require('child_process'), fs = require('fs'), http = require('http'), util = require('util');
const { Worker, isMainThread, parentPort, workerData } = require('worker_threads');
let failed = false;
async function check(name, want, fn) {
  console.log('RUN ', name);
  let got, timer;
  try {
    got = await Promise.race([fn(), new Promise((_, no) => { timer = setTimeout(() => no(new Error('timeout')), 30000); })]);
  } catch (e) { got = String(e.stack || e); }
  clearTimeout(timer);
  if (util.isDeepStrictEqual(got, want)) console.log('PASS', name);
  else { failed = true; console.log('FAIL', name, '\n  want:', util.inspect(want), '\n  got: ', util.inspect(got)); }
}
const exec = util.promisify(cp.execFile);
const sections = {
  async child() {
    await check('execFileSync', 'sync\n', async () => cp.execFileSync('echo', ['sync']).toString());
    await check('exec-shell', '3\n', async () => (await util.promisify(cp.exec)('seq 3 | wc -l')).stdout);
    await check('spawn-pipes', ['ABC', 3], () => new Promise((ok) => {
      const p = cp.spawn('sh', ['-c', 'tr a-z A-Z; exit 3']);
      let out = '';
      p.stdout.on('data', (d) => { out += d; });
      p.on('close', (code) => ok([out, code]));
      p.stdin.end('abc');
    }));
    await check('kill', 'SIGTERM', () => new Promise((ok) => { const p = cp.spawn('sleep', ['30']); p.on('exit', (c, s) => ok(s)); p.kill(); }));
    await check('fork-ipc', { echo: 'ping' }, () => new Promise((ok, no) => {
      const p = cp.fork(__filename, ['ipc']);
      p.on('message', (m) => { ok(m); p.disconnect(); });
      p.on('error', no);
      p.send('ping');
    }));
    await check('many', 16, async () => (await Promise.all([...Array(16).keys()].map((i) => exec('echo', [String(i)])))).length);
  },
  ipc() { process.on('message', (m) => process.send({ echo: m })); },
  async watch() {
    fs.mkdirSync('w', { recursive: true });
    await check('fs.watch', 'made', () => new Promise((ok) => {
      const w = fs.watch('w', (ev, f) => { if (f === 'made') { w.close(); ok(f); } });
      setTimeout(() => cp.spawn('touch', ['w/made']), 200);
    }));
    await check('fs.promises', 100, async () => {
      await Promise.all([...Array(100).keys()].map((i) => fs.promises.writeFile('w/f' + i, String(i))));
      return (await fs.promises.readdir('w')).filter((f) => /^f\d+$/.test(f)).length;
    });
  },
  async http() {
    const srv = http.createServer((q, r) => { let b = ''; q.on('data', (d) => { b += d; }); q.on('end', () => r.end(q.url + ':' + b)); });
    await new Promise((ok) => srv.listen(0, '127.0.0.1', ok));
    const url = 'http://127.0.0.1:' + srv.address().port;
    const get = (path, body) => new Promise((ok, no) => {
      const q = http.request(url + path, { method: body ? 'POST' : 'GET' }, (r) => { let b = ''; r.on('data', (d) => { b += d; }); r.on('end', () => ok(b)); });
      q.on('error', no);
      q.end(body);
    });
    await check('post', '/p:data', () => get('/p', 'data'));
    await check('parallel', 50, async () => (await Promise.all([...Array(50).keys()].map((i) => get('/' + i)))).filter((b, i) => b === '/' + i + ':').length);
    await check('curl-client', '/c:', async () => (await exec('curl', ['-s', url + '/c'])).stdout);
    srv.close();
  },
  async worker() {
    await check('workers', [0, 1, 4, 9], () => Promise.all([0, 1, 2, 3].map((n) => new Promise((ok, no) => {
      const w = new Worker(__filename, { workerData: n });
      w.on('message', ok);
      w.on('error', no);
    }))));
    await check('atomics', 1000, async () => {
      const a = new Int32Array(new SharedArrayBuffer(4));
      await Promise.all([0, 1].map(() => new Promise((ok, no) => {
        const w = new Worker(__filename, { workerData: a.buffer });
        w.on('exit', ok);
        w.on('error', no);
      })));
      return a[0];
    });
  },
};
if (!isMainThread) {
  if (typeof workerData === 'number') parentPort.postMessage(workerData ** 2);
  else { const a = new Int32Array(workerData); for (let i = 0; i < 500; i++) Atomics.add(a, 0, 1); }
} else {
  Promise.resolve(sections[process.argv[2]]()).then(() => { if (process.argv[2] !== 'ipc') process.exitCode = failed ? 1 : 0; });
}
