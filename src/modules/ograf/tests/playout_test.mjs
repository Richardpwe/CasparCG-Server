import assert from 'node:assert/strict';
import {execFileSync, spawn} from 'node:child_process';
import {once} from 'node:events';
import {createServer} from 'node:http';
import net from 'node:net';
import {closeSync, openSync} from 'node:fs';
import {cp, lstat, mkdir, readFile, readdir, rename, rmdir, stat, symlink, unlink, utimes, writeFile} from 'node:fs/promises';
import {join, resolve} from 'node:path';
import {fileURLToPath} from 'node:url';
import {setTimeout as delay} from 'node:timers/promises';

const [exeArg, workArg, ffmpegArg, exportArg] = process.argv.slice(2);
assert.ok(exeArg && workArg && ffmpegArg, 'Usage: node playout_test.mjs <casparcg> <empty output directory> <ffmpeg> [exported graphic directory]');
const exe = resolve(exeArg);
const work = resolve(workArg);
const clock = () => performance.now();
const ffmpeg = resolve(ffmpegArg);
const template = join(work, 'template');
const media = join(work, 'media');
const gpu = process.platform === 'win32';
const sockets = await Promise.all(Array.from({length: 4}, async () => {
  const socket = net.createServer();
  await new Promise((ok, fail) => {
    socket.once('error', fail);
    socket.listen(0, '127.0.0.1', ok);
  });
  return socket;
}));
const [amcpPort, picturePort, restPort, pagePort] = sockets.map(socket => socket.address().port);
await Promise.all(sockets.map(socket => new Promise(ok => socket.close(ok))));
const origin = 'http://localhost:3000';
const actionBase = `http://127.0.0.1:${restPort}/ograf/v1/renderers/casparcg/target/graphicInstance`;
const target = {channel: 1, layer: 20};
const xmlPath = name => join(work, name).replaceAll('\\', '/');
for (const name of ['media', 'log', 'data', 'template']) await mkdir(join(work, name), {recursive: true});

const fixtures = fileURLToPath(new URL('./fixtures/', import.meta.url));
await cp(join(fixtures, 'lower-third'), join(template, 'lower-third'), {recursive: true});
const countless = {
  $schema: 'https://ograf.ebu.io/v1/specification/json-schemas/graphics/schema.json',
  id: 'zero-steps', name: 'Zero steps', main: 'zero-steps.mjs', stepCount: 0,
  supportsRealTime: true, supportsNonRealTime: false,
};
await writeFile(join(template, 'zero-steps.ograf.json'), JSON.stringify(countless));
await writeFile(join(template, 'zero-steps.mjs'),
  'export default class extends HTMLElement { async load() {} async playAction() { return {statusCode:200}; } async dispose() {} }');
await writeFile(join(template, 'classic.html'), `<!doctype html>
<div style="position:absolute;top:48px;right:48px;width:260px;height:90px;background:#a030a8"></div>
<script>
function play() {}
function stop() {}
function update(data) {
  if (data === '<replace-slow-subframe/>') {
    document.getElementById('slow-subframe').src = 'missing-subframe.html';
    return;
  }
  if (data !== '{}') return;
  const frame = document.createElement('iframe');
  frame.id = 'slow-subframe';
  frame.hidden = true;
  document.body.append(frame);
  frame.src = 'http://127.0.0.1:${pagePort}/slow';
}
</script>`);
await writeFile(join(template, 'main-failure.html'), `<!doctype html>
<div style="position:absolute;top:48px;left:48px;width:260px;height:90px;background:#32d54f"></div>
<script>function play() {} function update(data) { if (data === '{}') location.href = 'missing-main-frame.html'; }</script>`);
await writeFile(join(work, 'casparcg.config'), `<configuration>
<paths><media-path>${xmlPath('media')}/</media-path><log-path>${xmlPath('log')}/</log-path>
<data-path>${xmlPath('data')}/</data-path><template-path>${xmlPath('template')}/</template-path></paths>
<channels><channel><video-mode>720p2500</video-mode><consumers><ffmpeg><path>playout.h264</path><args>-codec:v libx264 -preset:v ultrafast -crf 34</args><realtime>true</realtime></ffmpeg></consumers></channel><channel><video-mode>1080p5000</video-mode></channel></channels>
<controllers>${[amcpPort, picturePort].map(port =>
  `<tcp><host>127.0.0.1</host><port>${port}</port><protocol>AMCP</protocol></tcp>`).join('')}</controllers>
<ograf><server><enabled>true</enabled><host>127.0.0.1</host><port>${restPort}</port><allowed-origins><origin>${origin}</origin></allowed-origins></server></ograf>
<html><enable-gpu>${gpu}</enable-gpu>${gpu ? '<angle-backend>d3d11</angle-backend>' : ''}</html>
</configuration>`);
let slowNavigationStarted = false;
let cancelledRequest = false;
let releaseLoad;
const loadGate = new Promise(ok => { releaseLoad = ok; });
let releaseFirstPlay;
const firstPlayGate = new Promise(ok => { releaseFirstPlay = ok; });
const playGates = new Map();
const pages = createServer((request, response) => {
  if (request.url === '/slow') {
    slowNavigationStarted = true;
    response.on('close', () => { if (!response.writableEnded) cancelledRequest = true; });
  } else if (request.url === '/release-load') {
    void loadGate.then(() => response.writeHead(200).end('ready'));
  } else if (request.url === '/release-first-play') {
    void firstPlayGate.then(() => response.writeHead(200).end('ready'));
  } else if (request.url.startsWith('/parallel-play/')) {
    const tag = request.url.slice('/parallel-play/'.length);
    if (playGates.has(tag)) {
      response.writeHead(409).end('duplicate Play');
      return;
    }
    playGates.set(tag, response);
    if (tag === 'disconnected-completed' || tag.endsWith('-dispose-detached')) {
      response.writeHead(200, {'access-control-allow-origin': '*'}).end();
    }
  } else response.writeHead(404).end();
});
await new Promise((ok, fail) => { pages.once('error', fail); pages.listen(pagePort, '127.0.0.1', ok); });
function startServer(logName) {
  const out = openSync(join(work, logName), 'w');
  const server = spawn(exe, [join(work, 'casparcg.config')], {
    cwd: work, stdio: ['pipe', out, out], windowsHide: true,
  });
  closeSync(out);
  server.on('error', error => console.error(error));
  return server;
}
let child = startServer('server.log');

async function stopServer(server) {
  if (server.exitCode === null && server.signalCode === null) {
    const ended = new Promise(ok => server.once('exit', ok));
    server.stdin.end();
    await amcp('KILL').catch(() => {});
    await Promise.race([ended, delay(6000, undefined, {ref: false})]);
    if (server.exitCode === null && server.signalCode === null) {
      server.kill('SIGKILL');
      await ended;
      throw new Error('CasparCG did not shut down after KILL');
    }
  }
  assert.equal(server.signalCode, null, 'CasparCG stopped with a signal');
  assert.equal(server.exitCode, 0, 'CasparCG reported a failure at exit');
}

async function eventually(run, timeout = 12000) {
  const deadline = Date.now() + timeout;
  let last;
  while (Date.now() < deadline) {
    if (child.exitCode !== null) throw new Error(`CasparCG exited with ${child.exitCode}`);
    try { return await run(); } catch (error) { last = error; }
    await delay(120);
  }
  throw last ?? new Error('Timed out waiting for CasparCG');
}
async function amcp(command, code = 202, port = amcpPort) {
  const result = await new Promise((resolve, reject) => {
    const socket = net.createConnection(port, '127.0.0.1');
    let response = '';
    socket.setTimeout(8000, () => socket.destroy(new Error(`AMCP timeout: ${command}`)));
    socket.on('error', reject);
    socket.on('close', () => reject(new Error(`AMCP connection closed: ${command}`)));
    socket.on('connect', () => socket.write(`${command}\r\n`));
    socket.on('data', chunk => {
      response += chunk.toString('utf8');
      const expectedLines = response.startsWith('201') ? 3 : 2;
      if (response.split('\r\n').length >= expectedLines) {
        socket.destroy();
        resolve(response);
      }
    });
  });
  if (command === 'PING') assert.equal(result.trim(), 'PONG');
  else assert.equal(Number(result.slice(0, 3)), code, `${command}: ${result}`);
  return result.trim().split('\r\n')[1];
}
async function assertAmcpRemoveFailureFraming(command) {
  const response = await new Promise((resolve, reject) => {
    const socket = net.createConnection(amcpPort, '127.0.0.1');
    let replies = '';
    let ping = false;
    socket.setTimeout(8000, () => socket.destroy(new Error(`AMCP timeout: ${command}`)));
    socket.on('error', reject);
    socket.on('close', () => reject(new Error(`AMCP connection closed: ${command}`)));
    socket.on('connect', () => socket.write(`${command}\r\n`));
    socket.on('data', chunk => {
      replies += chunk.toString('utf8');
      if (!ping && replies.includes('\r\n')) {
        ping = true;
        socket.write('PING\r\n');
      }
      if (replies.endsWith('PONG\r\n')) {
        resolve(replies);
        socket.destroy();
      }
    });
  });
  assert.equal(response, '501 CG FAILED\r\nPONG\r\n');
  console.log('AMCP rejected Remove and kept the connection framed:', JSON.stringify(response));
}
async function action(name, payload, method = 'POST') {
  const response = await fetch(`${actionBase}/${name}`, {
    method, headers: {'content-type': 'application/json'}, body: JSON.stringify(payload),
    signal: AbortSignal.timeout(35000),
  });
  const body = await response.json();
  assert.equal(response.status, 200, JSON.stringify(body));
  return body;
}
async function capture(name, condition, channel = 1) {
  return eventually(async () => {
    // Keep frame capture independent of a command held in the control queue.
    await amcp(`PRINT ${channel} ${name}`, 202, picturePort);
    await delay(140);
    const pixels = execFileSync(ffmpeg, ['-v', 'error', '-threads', '1', '-i', join(media, `${name}.png`),
      '-frames:v', '1', '-threads', '1', '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-'], {maxBuffer: 8e6});
    const count = {html: 0, ograf: 0, main: 0, counter: pixels[(50 * 1280 + 350) * 3], picture: 0};
    for (let i = 0; i < pixels.length; i += 3) {
      const [r, g, b] = [pixels[i], pixels[i + 1], pixels[i + 2]];
      if (r + g + b > 110) count.picture++;
      if (r > 110 && g < 95 && b > 110) count.html++;
      if (r < 110 && g > 120 && b > 185) count.ograf++;
      if (r < 110 && g > 130 && b < 140) count.main++;
    }
    assert.ok(condition(count), `${name}: ${JSON.stringify(count)}`);
    console.log(`${name}: ${JSON.stringify(count)}`);
    return count;
  });
}
async function seenInLog(text) {
  await eventually(async () => assert.ok((await readFile(join(work, 'server.log'), 'utf8')).includes(text), text));
}
const api = actionBase.split('/renderers/')[0];
async function request(path, {method = 'GET', body, headers = {}, status = 200, signal} = {}) {
  const response = await fetch(api + path, {
    method, headers: body === undefined ? headers : {'content-type': 'application/json', ...headers},
    body: body === undefined ? undefined : JSON.stringify(body),
    signal: signal ? AbortSignal.any([signal, AbortSignal.timeout(35000)]) : AbortSignal.timeout(35000),
  });
  const result = await response.text();
  assert.equal(response.status, status, result);
  return {body: result ? JSON.parse(result) : null, headers: response.headers};
}

async function instances(renderTarget) {
  const query = encodeURIComponent(JSON.stringify(renderTarget));
  return (await request('/renderers/casparcg/target?renderTarget=' + query)).body.graphicInstances;
}

async function verifyLoadErrorOrigin() {
  const loadPath = '/renderers/casparcg/target/graphicInstance/load';
  const runtime = join(work, 'data', 'ograf-runtime');
  const body = {renderTarget: target, graphicId: 'zero-steps', params: {data: {}}};
  await writeFile(runtime, 'This fixture blocks creation of the renderer directory.', {flag: 'wx'});
  try {
    const failure = await request(loadPath, {method: 'POST', body, status: 500});
    assert.match(failure.body.detail, /Could not create OGraf runtime directory/);
    assert.deepEqual(await instances(target), []);
  } finally {
    await unlink(runtime);
  }
  const replay = await request(loadPath, {method: 'POST', body});
  assert.equal(replay.body.statusCode, 200);
  await action('clear', {filters: [{renderTarget: target, graphicInstanceId: replay.body.graphicInstanceId}]}, 'PUT');

  await writeFile(join(template, 'throwing-load.ograf.json'),
    JSON.stringify({...countless, id: 'throwing-load', main: 'throwing-load.mjs'}));
  await writeFile(join(template, 'throwing-load.mjs'),
    'export default class extends HTMLElement { async load() { throw new Error("Fixture load threw"); } async dispose() {} }');
  const failure = await request(loadPath, {method: 'POST', body: {...body, graphicId: 'throwing-load'}, status: 550});
  assert.match(failure.body.detail, /Fixture load threw/);
  assert.deepEqual(await instances(target), []);
  console.log('PASS: an unavailable renderer directory is HTTP 500 and a throwing graphic Load is HTTP 550');
}

async function verifyDisposeDuringCgReplacement({packageFor, call, clearAt}) {
  const renderTarget = {channel: 1, layer: 51};
  const cg = 'CG 1-51';
  const gateURL = 'http://127.0.0.1:' + pagePort + '/parallel-play/';
  const box = 'position:absolute;inset:48px auto auto 400px;width:180px;height:80px;background:';
  await packageFor('replace-old', `export default class extends HTMLElement {
    async load() { this.style.cssText = '${box}#20bfdc'; }
    async playAction() {}
    async dispose() {
      const response = await fetch('${gateURL}replace-old-dispose');
      if (!response.ok) throw new Error('Duplicate old Dispose');
    }
  }`);
  await packageFor('replace-new', `export default class extends HTMLElement {
    async load() { this.style.cssText = '${box}#32d54f'; this.plays = 0; }
    async playAction() {
      if (++this.plays === 1) {
        const response = await fetch('${gateURL}replace-new-play');
        if (!response.ok) throw new Error('Duplicate initial Play');
      }
      return {statusCode: 200, currentStep: this.plays};
    }
    async stopAction() {}
    async dispose() {}
  }`, {stepCount: -1});

  function waitForGate(tag, reply) {
    return Promise.race([
      eventually(() => assert.ok(playGates.has(tag), 'Graphic did not enter ' + tag)),
      reply.then(value => assert.fail(tag + ' completed before its gate: ' + JSON.stringify(value))),
    ]);
  }
  function release(tag) {
    const response = playGates.get(tag);
    if (response && !response.writableEnded) response.writeHead(200, {'access-control-allow-origin': '*'}).end();
  }
  const old = JSON.parse(await amcp(cg + ' ADD 1 replace-old 1', 201));
  assert.equal(old.statusCode, 200);
  assert.ok(old.graphicInstanceId);
  await capture('06q-cg-original-on-air', x => x.ograf > 5000 && x.main < 100);

  const disposed = clearAt(renderTarget, old.graphicInstanceId);
  let replacement;
  try {
    await waitForGate('replace-old-dispose', disposed);
    const added = amcp(cg + ' ADD 1 replace-new 1', 201);
    await waitForGate('replace-new-play', added);
    release('replace-old-dispose');
    assert.deepEqual(await disposed, [{renderTarget, graphicInstanceId: old.graphicInstanceId}]);
    assert.deepEqual(await instances(renderTarget), []);
    release('replace-new-play');
    replacement = JSON.parse(await added);
  } finally {
    release('replace-old-dispose');
    release('replace-new-play');
  }

  const id = replacement.graphicInstanceId;
  assert.equal(replacement.statusCode, 200);
  assert.equal(replacement.currentStep, 1);
  assert.ok(id && id !== old.graphicInstanceId);
  const inventory = await instances(renderTarget);
  assert.deepEqual(inventory.map(instance => [instance.graphicInstanceId, instance.graphic.id]), [[id, 'replace-new']]);
  await capture('06r-cg-replacement-after-dispose', x => x.main > 5000 && x.ograf < 100);
  const stopped = await call('stopAction', {renderTarget, graphicInstanceId: id, params: {skipAnimation: true}});
  assert.equal(stopped.body.statusCode, 200);
  assert.equal(stopped.body.graphicInstanceId, id);
  await capture('06s-cg-replacement-stopped-by-rest', x => x.main < 100 && x.ograf < 100 && x.html > 5000);
  const replayed = JSON.parse(await amcp(cg + ' PLAY 1', 201));
  assert.equal(replayed.graphicInstanceId, id);
  assert.equal(replayed.currentStep, 2);
  await capture('06t-cg-replacement-played-again', x => x.main > 5000 && x.ograf < 100);
  assert.deepEqual(await clearAt(renderTarget, id), [{renderTarget, graphicInstanceId: id}]);
  assert.deepEqual(await instances(renderTarget), []);
  console.log('PASS: REST Dispose during AMCP CG replacement preserves the on-air graphic and its UUID');
}

async function verifyLateSuccessfulDispose({packageFor, loadAt, call, clearAt}) {
  const renderTarget = {channel: 1, layer: 60};
  const liveIds = async () => (await instances(renderTarget)).map(x => x.graphicInstanceId).sort();
  const play = graphicInstanceId => call('playAction', {renderTarget, graphicInstanceId, params: {}});
  const release = tag => {
    const response = playGates.get(tag);
    if (response && !response.writableEnded) response.writeHead(200, {'access-control-allow-origin': '*'}).end();
  };
  const waitForGate = (tag, result) => Promise.race([
    eventually(() => assert.ok(playGates.has(tag), 'Graphic did not enter ' + tag)),
    result.then(() => assert.fail('Action completed before the graphic entered ' + tag)),
  ]);

  const control = (await loadAt(renderTarget, 'zero-steps')).graphicInstanceId;
  await play(control);
  for (const force of [false, true]) {
    const id = force ? 'late-success-force-delete' : 'late-success-clear';
    const updateTag = id + '-update';
    const disposeTag = id + '-dispose';
    const detachedTag = id + '-dispose-detached';
    const gateUrl = 'http://127.0.0.1:' + pagePort + '/parallel-play/';
    const asset = '<svg xmlns="http://www.w3.org/2000/svg" width="29" height="7"><rect width="29" height="7"/></svg>';
    await packageFor(id, `export default class extends HTMLElement {
      load() { return {statusCode: 200, result: new URL('./late.svg', import.meta.url).href}; }
      playAction() {}
      async updateAction() {
        const response = await fetch(${JSON.stringify(gateUrl + updateTag)});
        if (!response.ok) throw new Error('Unexpected repeated Update');
        const image = new Image();
        image.src = new URL('./late.svg', import.meta.url).href;
        await image.decode();
        return {statusCode: 200, result: [image.naturalWidth, image.naturalHeight]};
      }
      async dispose() {
        const response = await fetch(${JSON.stringify(gateUrl + disposeTag)});
        if (!response.ok) throw new Error('Unexpected repeated Dispose');
        this.disposed = true;
        return {statusCode: 200};
      }
      disconnectedCallback() {
        if (this.disposed) void fetch(${JSON.stringify(gateUrl + detachedTag)});
      }
    }`, {version: '1.0'}, {'late.svg': asset});

    const path = '/graphics/' + id;
    const tag = force ? (await request(path)).headers.get('etag') : undefined;
    if (force) assert.ok(tag);
    const removeRevision = status => request(path + '?force=true', {
      method: 'DELETE', headers: {'If-Match': tag}, status,
    });
    const checkIncomplete = result => {
      assert.equal(result.headers.get('etag'), tag);
      assert.match(result.body.detail, /cleanup is incomplete/);
    };
    const loaded = await loadAt(renderTarget, id);
    const {graphicInstanceId} = loaded;
    const stagedAsset = fileURLToPath(loaded.result);
    await play(graphicInstanceId);
    assert.deepEqual(await liveIds(), [control, graphicInstanceId].sort());

    const updating = call('updateAction', {renderTarget, graphicInstanceId, params: {data: {}}});
    updating.catch(() => {});
    let cleanup;
    let replacement;
    let replacementTag;
    try {
      await waitForGate(updateTag, updating);
      cleanup = force ? removeRevision(500) : clearAt(renderTarget, graphicInstanceId);
      cleanup.catch(() => {});
      await waitForGate(disposeTag, cleanup);
      const timedOut = await cleanup;
      if (force) checkIncomplete(timedOut);
      else assert.deepEqual(timedOut, []);
      assert.ok(!playGates.has(detachedTag), 'Dispose must still be held after the original timeout');
      assert.deepEqual(await liveIds(), [control, graphicInstanceId].sort());

      release(disposeTag);
      await eventually(() => assert.ok(playGates.has(detachedTag), 'Successful Dispose did not detach the graphic'));
      await eventually(async () => assert.deepEqual(await liveIds(), [control]));
      await call('playAction', {renderTarget, graphicInstanceId, params: {}}, 404);
      assert.equal(await readFile(stagedAsset, 'utf8'), asset);
      await play(control);

      if (force) {
        await request(path, {status: 404});
        await packageFor(id, `export default class extends HTMLElement {
          load() { return {statusCode: 200, result: 'replacement'}; }
          playAction() {}
          dispose() {}
        }`, {version: '2.0'});
        replacementTag = (await request(path)).headers.get('etag');
        assert.ok(replacementTag && replacementTag !== tag);
        const installed = await loadAt(renderTarget, id);
        assert.equal(installed.result, 'replacement');
        replacement = installed.graphicInstanceId;
        assert.notEqual(replacement, graphicInstanceId);
        await play(replacement);
        checkIncomplete(await removeRevision(500));
        assert.equal((await request(path)).headers.get('etag'), replacementTag);
        assert.deepEqual(await liveIds(), [control, replacement].sort());
      }

      release(updateTag);
      const read = await updating;
      assert.equal(read.body.graphicInstanceId, graphicInstanceId);
      assert.deepEqual(read.body.result, [29, 7]);
      await eventually(() => assert.rejects(stat(stagedAsset), {code: 'ENOENT'}));
      if (force) {
        await removeRevision(200);
        assert.equal((await request(path)).headers.get('etag'), replacementTag);
        assert.deepEqual(await liveIds(), [control, replacement].sort());
        await play(replacement);
        assert.deepEqual(await clearAt(renderTarget, replacement), [{renderTarget, graphicInstanceId: replacement}]);
      }
    } finally {
      release(disposeTag);
      release(updateTag);
      await Promise.allSettled([updating, cleanup]);
    }
  }

  await play(control);
  assert.deepEqual(await clearAt(renderTarget, control), [{renderTarget, graphicInstanceId: control}]);
  assert.deepEqual(await liveIds(), []);
  console.log('PASS: late successful Clear and Force-Delete remove the old UUID while earlier Update retains its staged assets');
}

async function verifyForceDeleteDuringCgPrepare({packageFor, loadAt, call, clearAt}) {
  const layer = {channel: 1, layer: 52};
  const reimportLayer = {channel: 1, layer: 53};
  const graphicPath = '/graphics/force-swap-a';
  const forcePath = graphicPath + '?force=true';
  const box = 'position:absolute;inset:48px auto auto 400px;width:180px;height:80px;background:';
  const gateURL = 'http://127.0.0.1:' + pagePort + '/parallel-play/forced-swap-prepare';
  await packageFor('force-swap-a', `export default class extends HTMLElement {
    async load() { this.style.cssText = '${box}#20bfdc'; }
    async playAction() {}
    async dispose() { return {statusCode: this.disposed ? 200 : (this.disposed = true, 409)}; }
  }`, {version: '1.0'});
  await packageFor('force-swap-b', `export default class extends HTMLElement {
    async load() {
      await fetch('${gateURL}');
      return {statusCode: 422};
    }
    async dispose() {}
  }`);

  const old = JSON.parse(await amcp('CG 1-52 ADD 1 force-swap-a 1', 201));
  const oldTag = (await request(graphicPath)).headers.get('etag');
  assert.ok(oldTag);
  await capture('force-swap-original-on-air', x => x.ograf > 5000 && x.main < 100);
  let preparing = true;
  const replacement = amcp('CG 1-52 ADD 1 force-swap-b 1', 501).finally(() => { preparing = false; });
  try {
    await Promise.race([
      eventually(() => assert.ok(playGates.has('forced-swap-prepare'), 'Replacement did not enter Prepare')),
      replacement.then(() => assert.fail('Replacement finished before its Prepare gate')),
    ]);
    const blocked = await request(forcePath, {method: 'DELETE', headers: {'If-Match': oldTag}, status: 500});
    assert.equal(blocked.headers.get('etag'), oldTag);
    assert.match(blocked.body.detail, /cleanup is incomplete/);
    assert.ok(preparing, 'Force-Delete must withdraw the old UUID while Prepare is still pending');
    await capture('force-swap-withdrawn-during-prepare', x => x.ograf < 100 && x.main < 100 && x.html > 5000);
    assert.ok(preparing, 'The replacement must remain held during withdrawal');
  } finally {
    playGates.get('forced-swap-prepare')?.writeHead(200, {'access-control-allow-origin': '*'}).end();
    await replacement;
  }
  await capture('force-swap-withdrawn-after-abort', x => x.ograf < 100 && x.main < 100 && x.html > 5000);
  assert.deepEqual((await instances(layer)).map(entry => entry.graphicInstanceId), [old.graphicInstanceId]);

  await packageFor('force-swap-a', `export default class extends HTMLElement {
    async load() { this.style.cssText = '${box}#32d54f'; }
    async playAction() {}
    async dispose() {}
  }`, {version: '2.0'});
  const newTag = (await request(graphicPath)).headers.get('etag');
  assert.ok(newTag && newTag !== oldTag);
  const revived = await loadAt(reimportLayer, 'force-swap-a');
  assert.notEqual(revived.graphicInstanceId, old.graphicInstanceId);
  await call('playAction', {renderTarget: reimportLayer, graphicInstanceId: revived.graphicInstanceId, params: {}});
  await request(forcePath, {method: 'DELETE', headers: {'If-Match': oldTag}});
  assert.deepEqual(await instances(layer), []);
  assert.deepEqual((await instances(reimportLayer)).map(entry => entry.graphicInstanceId), [revived.graphicInstanceId]);
  assert.equal((await request(graphicPath)).headers.get('etag'), newTag);
  await capture('force-swap-new-revision-still-on-air', x => x.main > 5000 && x.ograf < 100);
  await clearAt(reimportLayer, revived.graphicInstanceId);
  console.log('PASS: Force-Delete withdraws the selected UUID during Prepare and protects the imported revision');
}

async function verifyForceDeleteDuringFirstPlay(packageFor) {
  const layer = {channel: 1, layer: 54};
  const path = '/graphics/force-first-play';
  const gate = 'force-first-play-entered';
  await packageFor('force-first-play', `export default class extends HTMLElement {
    async load() {
      this.style.cssText = 'position:absolute;inset:48px auto auto 400px;width:180px;height:80px;background:#32d54f';
    }
    async playAction() {
      await fetch('http://127.0.0.1:${pagePort}/parallel-play/${gate}');
    }
    async dispose() {}
  }`);

  const tag = (await request(path)).headers.get('etag');
  assert.ok(tag);
  let playing = true;
  const firstPlay = amcp('CG 1-54 ADD 1 force-first-play 1', 501).finally(() => { playing = false; });
  try {
    await Promise.race([
      eventually(() => assert.ok(playGates.has(gate), 'Graphic did not enter first Play')),
      firstPlay.then(() => assert.fail('First Play completed before its gate')),
    ]);
    assert.deepEqual(await instances(layer), []);
    await capture('force-first-play-before-delete', x => x.main > 5000 && x.html > 5000);
    const pending = await request(path + '?force=true', {method: 'DELETE', headers: {'If-Match': tag}, status: 500});
    assert.equal(pending.headers.get('etag'), tag);
    assert.ok(playing);
    await capture('force-first-play-withdrawn', x => x.main < 100 && x.html > 5000);
    assert.ok(playing, 'The first Play must remain held during withdrawal');
  } finally {
    playGates.get(gate)?.writeHead(200, {'access-control-allow-origin': '*'}).end();
    await firstPlay;
  }
  assert.deepEqual(await instances(layer), []);
  await capture('force-first-play-remains-withdrawn', x => x.main < 100 && x.html > 5000);
  await request(path + '?force=true', {method: 'DELETE', headers: {'If-Match': tag}});
  console.log('PASS: Force-Delete withdraws a visible first Play before its instance is published');
}

async function verifyForceDeleteDuringMix({packageFor, loadAt, call, clearAt}) {
  const outgoingTarget = {channel: 1, layer: 61};
  const controlTarget = {channel: 1, layer: 62};
  const graphicId = 'force-delete-mix';
  const peerId = 'force-delete-mix-peer';
  const disposeTag = 'force-delete-mix-dispose';
  const detachedTag = disposeTag + '-detached';
  const gateUrl = 'http://127.0.0.1:' + pagePort + '/parallel-play/';
  const path = '/graphics/' + graphicId;
  const tile = (left, color) => 'position:absolute;top:48px;width:180px;height:80px;left:' + left + 'px;background:' + color;

  await packageFor(graphicId, `export default class extends HTMLElement {
    load() { this.style.cssText = ${JSON.stringify(tile(218, '#64ffff'))}; }
    playAction() {}
    async dispose() {
      if (this.refusedOnce) {
        this.disposed = true;
        return {statusCode: 200};
      }
      this.refusedOnce = true;
      const response = await fetch(${JSON.stringify(gateUrl + disposeTag)});
      if (!response.ok) throw new Error('Unexpected repeated first Dispose');
      return {statusCode: 409, statusMessage: 'Fixture refused first Dispose during MIX'};
    }
    disconnectedCallback() {
      if (this.disposed) void fetch(${JSON.stringify(gateUrl + detachedTag)});
    }
  }`, {version: '1.0'});
  await packageFor(peerId, `export default class extends HTMLElement {
    load() { this.style.cssText = ${JSON.stringify(tile(390, '#32d54f'))}; }
    playAction() {}
    dispose() {}
  }`);

  const play = (renderTarget, graphicInstanceId) =>
    call('playAction', {renderTarget, graphicInstanceId, params: {}});
  const old = (await loadAt(outgoingTarget, graphicId)).graphicInstanceId;
  const peer = (await loadAt(outgoingTarget, peerId)).graphicInstanceId;
  const control = (await loadAt(controlTarget, 'zero-steps')).graphicInstanceId;
  await play(outgoingTarget, old);
  await play(outgoingTarget, peer);
  const oldTag = (await request(path)).headers.get('etag');
  assert.ok(oldTag);
  const removeOld = status => request(path + '?force=true', {
    method: 'DELETE', headers: {'If-Match': oldTag}, status,
  });
  const bothOnAir = pixels => pixels.ograf > 5000 && pixels.main > 5000 && pixels.counter > 60;
  // The target tile covers the sampled pixel (350, 50). Its red value detects it even as the MIX dims.
  const onlyPeerOnAir = pixels => pixels.counter < 15 && pixels.ograf < 100 &&
    pixels.main > 5000 && pixels.html > 5000;
  await capture('force-delete-mix-before-transition', bothOnAir);
  await amcp('PLAY 1-61 #000000 MIX 500');
  assert.deepEqual(await instances(outgoingTarget), []);
  await capture('force-delete-mix-both-graphics-during-transition', bothOnAir);

  const releaseDispose = () => {
    const gate = playGates.get(disposeTag);
    if (gate && !gate.writableEnded) gate.writeHead(200, {'access-control-allow-origin': '*'}).end();
  };
  let firstSettled = false;
  const firstDelete = removeOld(500).finally(() => { firstSettled = true; });
  firstDelete.catch(() => {});
  try {
    await Promise.race([
      eventually(() => assert.ok(playGates.has(disposeTag), 'Force-Delete did not start outgoing Dispose')),
      firstDelete.then(() => assert.fail('Force-Delete returned before outgoing Dispose began')),
    ]);
    await capture('force-delete-mix-hidden-during-pending-dispose',
      pixels => !firstSettled && onlyPeerOnAir(pixels));
    assert.equal((await play(controlTarget, control)).body.graphicInstanceId, control);
    assert.equal(firstSettled, false);
    releaseDispose();

    const incomplete = await firstDelete;
    assert.equal(incomplete.headers.get('etag'), oldTag);
    assert.match(incomplete.body.detail, /cleanup is incomplete/);
    await request(path, {status: 404});
    await capture('force-delete-mix-hidden-after-refused-dispose', onlyPeerOnAir);

    await packageFor(graphicId, `export default class extends HTMLElement {
      load() { return {statusCode: 200, result: 'reimported'}; }
      playAction() {}
      dispose() {}
    }`, {version: '2.0'});
    const replacementTag = (await request(path)).headers.get('etag');
    assert.ok(replacementTag && replacementTag !== oldTag);
    const replacement = await loadAt(controlTarget, graphicId);
    assert.equal(replacement.result, 'reimported');
    const replacementId = replacement.graphicInstanceId;
    assert.notEqual(replacementId, old);
    await play(controlTarget, replacementId);

    await removeOld(200);
    await eventually(() => assert.ok(playGates.has(detachedTag), 'Retry did not detach the outgoing instance'));
    assert.equal((await request(path)).headers.get('etag'), replacementTag);
    assert.deepEqual((await instances(controlTarget)).map(x => x.graphicInstanceId).sort(),
      [control, replacementId].sort());
    assert.equal((await play(controlTarget, replacementId)).body.graphicInstanceId, replacementId);
    await capture('force-delete-mix-peer-survives-old-etag-retry', onlyPeerOnAir);
    await clearAt(controlTarget, replacementId);
    await clearAt(controlTarget, control);
    await amcp('CLEAR 1-61');
    console.log('PASS: Force-Delete withdraws the selected live MIX source before Dispose, and its original ETag retries without affecting the peer or reimport');
  } finally {
    releaseDispose();
    await Promise.allSettled([firstDelete]);
  }
}

async function verifyParallelPlays({packageFor, loadAt, call, clearAt}) {
  const renderTarget = {channel: 1, layer: 50};
  await packageFor('parallel-play', `export default class extends HTMLElement {
    async load() {
      this.calls = 0;
      this.style.cssText = 'position:absolute;inset:48px auto auto 48px;width:260px;height:90px;background:#32d54f';
    }
    async playAction(params) {
      const callNumber = ++this.calls;
      this.style.visibility = 'visible';
      const response = await fetch('http://127.0.0.1:${pagePort}/parallel-play/' + params.v_tag);
      if (!response.ok) throw new Error('Duplicate fixture call for ' + params.v_tag);
      const outcome = await response.text();
      if (outcome === 'throw') throw new Error('Fixture rejection ' + params.v_tag);
      if (outcome === 'refuse') return {statusCode: 422, statusMessage: params.v_tag, result: {params, callNumber}};
      if (params.v_tag === 'disconnected')
        await fetch('http://127.0.0.1:${pagePort}/parallel-play/disconnected-completed');
      this.style.visibility = 'visible';
      return {statusCode: 200, currentStep: params.goto ?? params.delta, result: {params, callNumber}};
    }
    async stopAction(params) {
      if (params.v_tag) {
        await fetch('http://127.0.0.1:${pagePort}/parallel-play/' + params.v_tag);
      }
      this.style.visibility = 'hidden';
    }
    async dispose() {}
  }`, {stepCount: -1});

  const load = async () => (await loadAt(renderTarget, 'parallel-play')).graphicInstanceId;
  async function begin(id, tag, step, expectedHttp = 200) {
    const params = {...step, v_tag: tag};
    let finished = false;
    const reply = call('playAction', {renderTarget, graphicInstanceId: id, params}, expectedHttp)
      .then(result => result.body)
      .finally(() => { finished = true; });
    await Promise.race([
      eventually(() => assert.ok(playGates.has(tag), 'Graphic did not enter Play ' + tag)),
      reply.then(body => { throw new Error('Play completed before its graphic gate: ' + JSON.stringify(body)); }),
    ]);
    function release(outcome = 'success') {
      playGates.get(tag).writeHead(200, {'access-control-allow-origin': '*'}).end(outcome);
    }
    return {params, reply, release, pending: () => !finished};
  }
  function checkSuccess(body, id, operation, callNumber) {
    assert.equal(body.graphicInstanceId, id);
    assert.equal(body.statusCode, 200);
    assert.equal(body.currentStep, operation.params.goto ?? operation.params.delta);
    assert.deepEqual(body.result, {params: operation.params, callNumber});
  }

  const reversed = await load();
  const first = await begin(reversed, 'first', {goto: 4, skipAnimation: false});
  const second = await begin(reversed, 'second', {delta: 2, skipAnimation: true});
  second.release();
  checkSuccess(await second.reply, reversed, second, 2);
  assert.ok(first.pending(), 'Later Play must complete while the first is still pending');
  first.release();
  checkSuccess(await first.reply, reversed, first, 1);
  await clearAt(renderTarget, reversed);

  const capacityId = await load();
  const stopTarget = {channel: 1, layer: 51};
  const stopId = (await loadAt(stopTarget, 'parallel-play')).graphicInstanceId;
  const operations = [];
  for (let index = 0; index < 4; ++index) {
    operations.push(await begin(capacityId, 'occupied-' + index, {goto: index}));
  }

  const rejected = await call('playAction', {
    renderTarget, graphicInstanceId: capacityId, params: {goto: 4, v_tag: 'over-capacity'},
  }, 500);
  assert.equal(rejected.body.type, 'urn:casparcg:ograf:request-capacity');
  assert.ok(!playGates.has('over-capacity'));
  assert.ok(operations.every(operation => operation.pending()));
  assert.deepEqual((await instances(renderTarget)).map(instance => instance.graphicInstanceId), [capacityId]);

  const stop = call('stopAction', {
    renderTarget: stopTarget, graphicInstanceId: stopId, params: {skipAnimation: true, v_tag: 'reserved-stop'},
  });
  await eventually(() => assert.ok(playGates.has('reserved-stop')));
  const rejectedStop = await call('stopAction', {
    renderTarget: stopTarget, graphicInstanceId: stopId, params: {skipAnimation: true, v_tag: 'extra-stop'},
  }, 500);
  assert.equal(rejectedStop.body.type, rejected.body.type);
  assert.ok(!playGates.has('extra-stop'));
  assert.deepEqual(await clearAt(renderTarget, capacityId), [{renderTarget, graphicInstanceId: capacityId}]);
  assert.ok(operations.every(operation => operation.pending()));
  assert.deepEqual(await instances(renderTarget), []);

  playGates.get('reserved-stop').writeHead(200, {'access-control-allow-origin': '*'}).end('success');
  assert.equal((await stop).body.graphicInstanceId, stopId);
  for (let index = operations.length - 1; index >= 0; --index) {
    operations[index].release();
    checkSuccess(await operations[index].reply, capacityId, operations[index], index + 1);
  }
  await clearAt(stopTarget, stopId);
  await capture('06q-overload-clear-stays-hidden', x => x.main < 100 && x.html > 5000);
  assert.ok(!playGates.has('over-capacity'));
  console.log('PASS: REST rejects excess Play before dispatch and reserves Stop, Clear, and status capacity');

  const surviving = await load();
  const disconnect = new AbortController();
  const disconnected = request('/renderers/casparcg/target/graphicInstance/playAction', {
    method: 'POST',
    body: {renderTarget, graphicInstanceId: surviving, params: {goto: 3, v_tag: 'disconnected'}},
    signal: disconnect.signal,
  });
  const disconnectedFailure = assert.rejects(disconnected, {name: 'AbortError'});
  await eventually(() => assert.ok(playGates.has('disconnected')));
  disconnect.abort();
  await disconnectedFailure;
  const followUp = await begin(surviving, 'after-disconnect', {goto: 4});
  followUp.release();
  checkSuccess(await followUp.reply, surviving, followUp, 2);
  playGates.get('disconnected').writeHead(200, {'access-control-allow-origin': '*'}).end('success');
  await eventually(() => assert.ok(playGates.has('disconnected-completed')));
  await clearAt(renderTarget, surviving);

  const mixed = await load();
  const thrown = await begin(mixed, 'exception', {goto: 3}, 550);
  const refused = await begin(mixed, 'refusal', {goto: 2});
  const accepted = await begin(mixed, 'accepted', {delta: 1, skipAnimation: true});
  accepted.release();
  checkSuccess(await accepted.reply, mixed, accepted, 3);
  refused.release('refuse');
  const failure = await refused.reply;
  assert.equal(failure.graphicInstanceId, mixed);
  assert.equal(failure.statusCode, 422);
  assert.equal(failure.statusMessage, 'refusal');
  assert.deepEqual(failure.result, {params: refused.params, callNumber: 2});
  thrown.release('throw');
  assert.match((await thrown.reply).detail, /Fixture rejection exception/);
  await capture('06l-parallel-play-survives-earlier-errors', x => x.main > 5000 && x.html > 5000);
  await clearAt(renderTarget, mixed);

  const timed = await load();
  const timeout = await begin(timed, 'timeout', {goto: 5}, 500);
  const healthy = await begin(timed, 'healthy', {goto: 7});
  healthy.release();
  checkSuccess(await healthy.reply, timed, healthy, 2);
  assert.ok(timeout.pending());
  // Hold just this graphic Promise past the real server deadline. The other reply already succeeded.
  assert.match((await timeout.reply).detail, /timed out|timeout/i);
  timeout.release();
  await capture('06m-parallel-play-survives-timeout', x => x.main > 5000 && x.html > 5000);
  await clearAt(renderTarget, timed);

  for (const command of ['stop', 'clear']) {
    const id = await load();
    const late = await begin(id, 'late-' + command, {goto: 6});
    await capture('06n-visible-before-' + command, x => x.main > 5000 && x.html > 5000);
    if (command === 'stop') {
      const stopped = await call('stopAction', {renderTarget, graphicInstanceId: id, params: {skipAnimation: true}});
      assert.equal(stopped.body.statusCode, 200);
      assert.equal(stopped.body.graphicInstanceId, id);
    } else {
      assert.deepEqual(await clearAt(renderTarget, id), [{renderTarget, graphicInstanceId: id}]);
    }
    assert.ok(late.pending(), command + ' must finish before the held Play');
    await capture('06o-hidden-after-' + command, x => x.main < 100 && x.html > 5000);
    late.release();
    checkSuccess(await late.reply, id, late, 1);
    await capture('06p-hidden-after-late-play-' + command, x => x.main < 100 && x.html > 5000);
    assert.deepEqual((await instances(renderTarget)).map(instance => instance.graphicInstanceId),
      command === 'stop' ? [id] : []);
    if (command === 'stop') await clearAt(renderTarget, id);
  }
  console.log('PASS: independent concurrent REST Plays, reversed replies, rejection, timeout, Stop and Clear');
}

async function verifyManifestLinks({packageFor, call, loadAt, clearAt}) {
  const ordinaryId = 'manifest-link-target';
  const aliasId = 'manifest-link-alias';
  const directory = join(template, ordinaryId);
  const targetManifest = join(directory, 'fixture.ograf.json');
  const disguisedManifest = join(directory, 'metadata.json');
  const links = [[targetManifest, join(directory, 'alias.ograf.json')],
    [disguisedManifest, join(directory, 'disguised.ograf.json')],
    [join(directory, 'absent.json'), join(directory, 'dangling.ograf.json')]];
  await packageFor(ordinaryId, `export default class extends HTMLElement {
    load() { return {statusCode: 200, result: 'regular manifest'}; }
    dispose() {}
  }`, {}, {'metadata.json': JSON.stringify({...countless, id: aliasId, main: 'entry.mjs'})});
  const ordinaryPath = '/graphics/' + ordinaryId;
  const targetBefore = await readFile(targetManifest);
  const disguisedBefore = await readFile(disguisedManifest);
  const tag = (await request(ordinaryPath)).headers.get('etag');
  assert.ok(tag);

  const created = [];
  try {
    try {
      for (const [source, link] of links) {
        await symlink(source, link, 'file');
        created.push(link);
      }
    } catch (error) {
      if (process.platform !== 'win32' || !['EPERM', 'EACCES'].includes(error.code)) throw error;
      console.log('SKIP: file symlinks require Windows Developer Mode or Create symbolic links permission');
      return;
    }
    const {graphics} = (await request('/graphics')).body;
    assert.equal(graphics.filter(graphic => graphic.id === ordinaryId).length, 1);
    assert.ok(!graphics.some(graphic => graphic.id === aliasId));
    assert.equal((await request(ordinaryPath)).headers.get('etag'), tag);

    const instanceTarget = {channel: 1, layer: 59};
    const ordinary = await loadAt(instanceTarget, ordinaryId);
    assert.equal(ordinary.result, 'regular manifest');
    await request('/graphics/' + aliasId, {status: 404});
    await call('load', {renderTarget: instanceTarget, graphicId: aliasId, params: {data: {}}}, 404);
    const markers = () => readdir(join(template, '.casparcg-ograf-delete-history')).catch(error => {
      if (error.code !== 'ENOENT') throw error;
      return [];
    });
    const beforeDelete = (await readdir(directory)).sort();
    const beforeMarkers = (await markers()).sort();
    await request('/graphics/' + aliasId + '?force=true', {method: 'DELETE', status: 404});
    assert.deepEqual((await readdir(directory)).sort(), beforeDelete);
    assert.deepEqual((await markers()).sort(), beforeMarkers);
    assert.deepEqual((await instances(instanceTarget)).map(x => x.graphicInstanceId), [ordinary.graphicInstanceId]);
    assert.deepEqual(await readFile(targetManifest), targetBefore);
    assert.deepEqual(await readFile(disguisedManifest), disguisedBefore);
    for (const link of created) assert.ok((await lstat(link)).isSymbolicLink());
    assert.equal((await request(ordinaryPath)).headers.get('etag'), tag);
    await clearAt(instanceTarget, ordinary.graphicInstanceId);
  } finally {
    for (const link of created) await unlink(link);
  }
  assert.equal((await request(ordinaryPath)).headers.get('etag'), tag);
  await request(ordinaryPath, {method: 'DELETE'});
  await request(ordinaryPath, {status: 404});
  console.log('PASS: linked manifests stay out of REST discovery without changing their target, ETag or deletion markers');
}

async function verifyReviewCases() {
  const packageFor = async (id, program, fields = {}, assets = {}, directoryName = id) => {
    const directory = join(template, directoryName);
    await mkdir(directory, {recursive: true});
    await writeFile(join(directory, 'fixture.ograf.json'), JSON.stringify({...countless, id, main: 'entry.mjs', ...fields}));
    for (const [file, contents] of Object.entries(assets)) await writeFile(join(directory, file), contents);
    await writeFile(join(directory, fields.main ?? 'entry.mjs'), program);
  };
  const makeTarget = (layer, channel = 1) => ({channel, layer});
  const actionPath = '/renderers/casparcg/target/graphicInstance/';
  const call = (name, body, status = 200) => request(actionPath + name, {method: 'POST', body, status});
  const loadAt = async (renderTarget, graphicId, data = {}) =>
    (await call('load', {renderTarget, graphicId, params: {data}})).body;
  const clearAt = async (renderTarget, graphicInstanceId) =>
    (await action('clear', {filters: [{renderTarget, graphicInstanceId}]}, 'PUT')).graphicInstances;
  const findInRenderer = async (id) => {
    const result = (await request('/renderers/casparcg')).body;
    return result.renderer.renderTargets.find(entry =>
      entry.graphicInstances.some(graphic => graphic.graphicInstanceId === id))?.renderTarget;
  };

  const added = JSON.parse(await amcp('CG 1-41 ADD 1 zero-steps.ograf.json 0', 201)).graphicInstanceId;
  assert.deepEqual(await findInRenderer(added), makeTarget(41));
  await amcp('SWAP 1-41 1-42');
  assert.deepEqual(await findInRenderer(added), makeTarget(42));
  await amcp('SWAP 1-42 2-42');
  assert.deepEqual(await findInRenderer(added), makeTarget(42, 2));
  assert.equal((await clearAt(makeTarget(42, 2)))[0].graphicInstanceId, added);
  const checkOccupied = async renderTarget => {
    const result = await call('load', {renderTarget, graphicId: 'l3rd-name', params: {data: {}}}, 409);
    assert.match(result.body.detail, /Choose a free layer/);
    await amcp(`CG ${renderTarget.channel}-${renderTarget.layer} ADD 1 l3rd-name 0`, 403);
  };
  await checkOccupied(makeTarget(10));
  await capture('06-html-survives-rejected-ograf-load', x => x.html > 5000 && x.ograf < 100);
  await amcp('CG 1-44 ADD 1 lower-third/lower-third BADLABEL 1', 501);
  await packageFor('reject-load', `export default class extends HTMLElement {
    async load() { return {statusCode:422, statusMessage:'Fixture rejected Load'}; }
  }`);
  await amcp('CG 1-44 ADD 1 reject-load 0', 501);
  await seenInLog('Fixture rejected Load');

  execFileSync(ffmpeg, ['-v', 'error', '-f', 'lavfi', '-i', 'color=c=0x32d54f:s=1280x720:r=25',
    '-t', '2', '-c:v', 'mpeg4', join(media, 'ograf-layer-safety.mp4')]);
  const videoTarget = makeTarget(48);
  await amcp('LOADBG 1-48 ograf-layer-safety LOOP');
  await checkOccupied(videoTarget);
  await capture('06a-video-remains-queued', x => x.main < 100 && x.html > 5000);
  await amcp('PLAY 1-48');
  await capture('06b-queued-video-plays', x => x.main > 10000);
  await checkOccupied(videoTarget);
  await capture('06c-video-survives-rejected-ograf-load', x => x.main > 10000);
  await amcp('CLEAR 1-48');

  await packageFor('reject-remove', `export default class extends HTMLElement {
    async load() { this.style.background = '#32d54f'; }
    async playAction() {}
    async dispose() { return {statusCode: this.called ? 200 : (this.called = true, 409)}; }
  }`);
  await amcp('CG 1-47 ADD 1 reject-remove 1', 201);
  await capture('06d-before-cg-remove', x => x.main > 5000);
  await assertAmcpRemoveFailureFraming('CG 1-47 REMOVE 1');
  await seenInLog('CG action rejected: {"statusCode":409');
  await capture('06e-after-rejected-cg-remove', x => x.main > 5000);
  await amcp('CG 1-47 REMOVE 1', 201);
  await capture('06f-after-successful-cg-remove', x => x.main < 100 && x.html > 5000);

  await packageFor('first-play-guard', `export default class extends HTMLElement {
    async load() { this.style.background = '#32d54f'; }
    async playAction() {
      this.calls = (this.calls || 0) + 1;
      if (this.calls === 1) {
        console.log('first-play-guard-pending');
        await fetch('http://127.0.0.1:${pagePort}/release-first-play');
        return {statusCode:409,statusMessage:'Fixture rejected first Play'};
      }
      if (this.calls === 2) throw new Error('playAction timed out');
      if (this.calls === 3) return {statusCode:409,statusMessage:'Fixture rejected AMCP Play'};
      return {statusCode:200};
    }
    async dispose() {}
  }`);
  const guarded = JSON.parse(await amcp('CG 1-49 ADD 1 first-play-guard 0', 201));
  const firstPlay = call('playAction', {
    renderTarget: makeTarget(49), graphicInstanceId: guarded.graphicInstanceId, params: {},
  });
  await seenInLog('first-play-guard-pending');
  await capture('06g-first-play-visible-while-running', x => x.main > 5000);
  releaseFirstPlay();
  assert.equal((await firstPlay).body.statusCode, 409);
  await capture('06h-first-play-refusal-stays-hidden', x => x.main < 100 && x.html > 5000);
  const graphicError = await call('playAction', {
    renderTarget: makeTarget(49), graphicInstanceId: guarded.graphicInstanceId, params: {},
  }, 550);
  assert.match(graphicError.body.detail, /playAction timed out/);
  await capture('06i-first-play-exception-stays-hidden', x => x.main < 100 && x.html > 5000);
  await amcp('CG 1-49 PLAY 1', 501);
  await capture('06i2-first-play-amcp-refusal-stays-hidden', x => x.main < 100 && x.html > 5000);
  await amcp('CG 1-49 PLAY 1', 201);
  await capture('06j-first-play-success-is-visible', x => x.main > 5000);
  await amcp('CG 1-49 REMOVE 1', 201);

  await packageFor('renderer-play-timeout', `export default class extends HTMLElement {
    async load() { this.style.background = '#32d54f'; }
    async playAction() {
      // Expire only the browser's deadline, leaving time for its response to reach the server.
      const now = Date.now;
      Date.now = () => now() + 60000;
      setTimeout(() => { Date.now = now; }, 0);
      return {statusCode: 200};
    }
    async dispose() {}
  }`);
  const timeoutTarget = makeTarget(49);
  const timed = await loadAt(timeoutTarget, 'renderer-play-timeout');
  const rendererError = await call('playAction', {
    renderTarget: timeoutTarget, graphicInstanceId: timed.graphicInstanceId, params: {},
  }, 500);
  assert.match(rendererError.body.detail, /playAction timed out/);
  await capture('06k-renderer-play-timeout-stays-hidden', x => x.main < 100 && x.html > 5000);
  await clearAt(timeoutTarget, timed.graphicInstanceId);
  console.log('PASS: renderer Play timeout returns HTTP 500 and a graphic exception returns HTTP 550');
  await verifyManifestLinks({packageFor, call, loadAt, clearAt});
  await verifyParallelPlays({packageFor, loadAt, call, clearAt});

  await verifyDisposeDuringCgReplacement({packageFor, call, clearAt});
  await verifyLateSuccessfulDispose({packageFor, loadAt, call, clearAt});
  await verifyForceDeleteDuringCgPrepare({packageFor, loadAt, call, clearAt});
  await verifyForceDeleteDuringFirstPlay(packageFor);
  await verifyForceDeleteDuringMix({packageFor, loadAt, call, clearAt});

  const updatedId = 'etag-package-update';
  const updatedPath = '/graphics/' + updatedId;
  const version = (left, color) => `export default class extends HTMLElement {
    load() { this.style.cssText = 'position:absolute;top:48px;left:${left}px;width:180px;height:80px;background:${color}'; }
    playAction() {}
    dispose() {}
  }`;
  await packageFor(updatedId, version(148, '#20bfdc'));
  const stalePackageTag = (await request(updatedPath)).headers.get('etag');
  const updateTarget = makeTarget(54);
  const originalPackage = await loadAt(updateTarget, updatedId);
  await call('playAction', {renderTarget: updateTarget, graphicInstanceId: originalPackage.graphicInstanceId, params: {delta: 1}});
  const modulePath = join(template, updatedId, 'entry.mjs');
  const originalTime = await stat(modulePath);
  await writeFile(modulePath, version(390, '#32d54f'));
  await utimes(modulePath, originalTime.atime, originalTime.mtime);
  const staleDelete = () => request(updatedPath + '?force=true', {
    method: 'DELETE', headers: {'If-Match': stalePackageTag}, status: 412
  });
  await staleDelete();
  const replacementPackage = await loadAt(updateTarget, updatedId);
  await call('playAction', {renderTarget: updateTarget, graphicInstanceId: replacementPackage.graphicInstanceId, params: {delta: 1}});
  await capture('06r-both-package-versions-on-air', x => x.ograf > 5000 && x.main > 5000);
  await staleDelete();
  await capture('06s-stale-etag-keeps-both-versions-on-air', x => x.ograf > 5000 && x.main > 5000);
  assert.deepEqual((await instances(updateTarget)).map(x => x.graphicInstanceId).sort(),
    [originalPackage.graphicInstanceId, replacementPackage.graphicInstanceId].sort());
  assert.notEqual((await request(updatedPath)).headers.get('etag'), stalePackageTag);
  await clearAt(updateTarget, originalPackage.graphicInstanceId);
  await capture('06t-clear-of-old-uuid-keeps-new-package-on-air', x => x.ograf < 100 && x.main > 5000);
  await clearAt(updateTarget, replacementPackage.graphicInstanceId);
  console.log('PASS: an asset-only package change returns HTTP 412 for the old ETag and preserves both instance UUIDs');

  const shared = join(template, 'shared-revision-test');
  await mkdir(shared, {recursive: true});
  for (const id of ['shared-a', 'shared-b']) {
    await writeFile(join(shared, `${id}.ograf.json`), JSON.stringify({...countless, id, main: `${id}.mjs`}));
    await writeFile(join(shared, `${id}.mjs`), "export {default} from './shared.mjs';");
  }
  await writeFile(join(shared, 'shared.mjs'), `export default class extends HTMLElement {
    load({data}) {
      const [left, color] = data.second ? [390, '#32d54f'] : [148, '#20bfdc'];
      this.style.cssText = 'position:absolute;top:48px;width:180px;height:80px;left:' + left + 'px;background:' + color;
      return {statusCode: 200, result: this.localName};
    }
    playAction() {}
    dispose() {}
  }`);
  const loadAndPlaySibling = async graphicId => {
    const loaded = await loadAt(updateTarget, graphicId, {second: graphicId === 'shared-b'});
    assert.equal(loaded.statusCode, 200);
    assert.ok(loaded.graphicInstanceId);
    const {graphicInstanceId} = loaded;
    await call('playAction', {renderTarget: updateTarget, graphicInstanceId, params: {delta: 1}});
    return loaded;
  };
  const firstSibling = await loadAndPlaySibling('shared-a');
  const secondSibling = await loadAndPlaySibling('shared-b');
  const onAirA = firstSibling.graphicInstanceId;
  assert.notEqual(secondSibling.graphicInstanceId, onAirA);
  assert.match(firstSibling.result, /^caspar-ograf-\d+$/);
  assert.equal(firstSibling.result, secondSibling.result);
  await capture('06u-shared-class-both-instances-on-air', x => x.ograf > 5000 && x.main > 5000);
  console.log('PASS: two REST entry modules reused one registered class and played as separate instances');
  const siblingPath = '/graphics/shared-b';
  const siblingTag = (await request(siblingPath)).headers.get('etag');
  await request('/graphics/shared-a', {method: 'DELETE'});
  assert.equal((await request(siblingPath)).headers.get('etag'), siblingTag);
  const reloadedSibling = await loadAndPlaySibling('shared-b');
  assert.notEqual(secondSibling.graphicInstanceId, reloadedSibling.graphicInstanceId);
  await capture('06u-unlisted-sibling-and-unchanged-graphic-on-air', x => x.ograf > 5000 && x.main > 5000);
  await request(siblingPath + '?force=true', {method: 'DELETE', headers: {'If-Match': siblingTag}});
  await request(siblingPath, {status: 404});
  assert.deepEqual((await instances(updateTarget)).map(x => x.graphicInstanceId), [onAirA]);
  await capture('06v-force-delete-only-removes-selected-graphic', x => x.ograf > 5000 && x.main < 100);
  await clearAt(updateTarget, onAirA);
  console.log('PASS: independent manifests sharing a directory retain their ETags and Force-Delete removes only the selected graphic');

  const clearTarget = makeTarget(57);
  await packageFor('clear-selector-a', version(148, '#20bfdc'));
  await packageFor('clear-selector-b', version(390, '#32d54f'));
  const playClearFixture = graphicInstanceId =>
    call('playAction', {renderTarget: clearTarget, graphicInstanceId, params: {delta: 1}});
  const loadClearFixtures = async () => {
    const left = JSON.parse(await amcp('CG 1-57 ADD 1 clear-selector-a 0', 201)).graphicInstanceId;
    const right = JSON.parse(await amcp('CG 1-57 ADD 2 clear-selector-b 0', 201)).graphicInstanceId;
    assert.ok(left && right && left !== right);
    await playClearFixture(left);
    await playClearFixture(right);
    return [left, right];
  };
  const selectorClearPath = actionPath + 'clear';
  const [clearA, clearB] = await loadClearFixtures();
  const selectA = {renderTarget: clearTarget, graphicInstanceId: clearA};
  await capture('06w-before-invalid-clear-selector', x => x.ograf > 5000 && x.main > 5000);
  for (const [body, detail] of [
    [{filters: [selectA, {renderTarget: clearTarget, graphicInstaceId: clearB}]}, /graphicInstaceId/],
    [{filters: [selectA, {renderTarget: {...clearTarget, cgLayer: 2}}]}, /cgLayer/],
    [{filters: [], graphicInstanceId: clearA}, /graphicInstanceId/],
    [{filters: [{}], renderTarget: clearTarget}, /renderTarget/],
  ]) {
    const result = await request(selectorClearPath, {method: 'PUT', body, status: 400});
    assert.match(result.body.detail, detail);
    assert.deepEqual((await instances(clearTarget)).map(x => x.graphicInstanceId).sort(), [clearA, clearB].sort());
  }
  await capture('06x-invalid-clear-selector-keeps-both-graphics', x => x.ograf > 5000 && x.main > 5000);
  assert.equal(JSON.parse(await amcp('CG 1-57 PLAY 1', 201)).graphicInstanceId, clearA);
  assert.equal((await playClearFixture(clearB)).body.graphicInstanceId, clearB);

  assert.deepEqual(await clearAt(clearTarget, clearA), [selectA]);
  assert.deepEqual((await instances(clearTarget)).map(x => x.graphicInstanceId), [clearB]);
  await capture('06y-valid-clear-affects-only-selected-graphic', x => x.ograf < 100 && x.main > 5000);
  assert.equal(JSON.parse(await amcp('CG 1-57 PLAY 2', 201)).graphicInstanceId, clearB);

  const clearAll = async (filters, expected) => {
    const result = await request(selectorClearPath, {method: 'PUT', body: {filters}});
    const selected = result.body.graphicInstances.filter(({renderTarget}) =>
      renderTarget.channel === clearTarget.channel && renderTarget.layer === clearTarget.layer);
    assert.deepEqual(selected.map(x => x.graphicInstanceId).sort(), [...expected].sort());
    assert.deepEqual(await instances(clearTarget), []);
  };
  await clearAll([], [clearB]);
  await capture('06ya-empty-filter-list-clears-remaining-graphic',
    x => x.ograf < 100 && x.main < 100 && x.html > 5000);
  const reloaded = await loadClearFixtures();
  await capture('06yb-both-graphics-on-air-before-empty-filter', x => x.ograf > 5000 && x.main > 5000);
  await clearAll([{}], reloaded);
  await capture('06yc-empty-filter-object-clears-both-graphics',
    x => x.ograf < 100 && x.main < 100 && x.html > 5000);
  console.log('PASS: invalid Clear fields preserve both live graphics; valid UUID and deliberate clear-all requests work');

  if (process.platform === 'win32') {
    const lockedId = 'locked-manifest-before-delete';
    const directory = 'locked-manifest-Grün-字幕';
    await packageFor(lockedId, version(390, '#32d54f'), {}, {}, directory);
    const target = makeTarget(59);
    const graphicInstanceId = (await loadAt(target, lockedId)).graphicInstanceId;
    await call('playAction', {renderTarget: target, graphicInstanceId, params: {delta: 1}});
    const path = '/graphics/' + lockedId;
    const before = await request(path);
    const tag = before.headers.get('etag');
    assert.ok(tag);
    const holder = spawn('powershell.exe', ['-NoProfile', '-NonInteractive', '-Command', `
      $file = [IO.File]::Open($env:CASPARCG_OGRAF_TEST_LOCK_PATH, [IO.FileMode]::Open,
        [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
      try { [Console]::WriteLine('LOCKED'); [void][Console]::ReadLine() } finally { $file.Dispose() }
    `], {
      env: {...process.env, CASPARCG_OGRAF_TEST_LOCK_PATH: join(template, directory, 'fixture.ograf.json')},
      stdio: ['pipe', 'pipe', 'inherit'], windowsHide: true,
    });
    const exited = once(holder, 'exit');
    try {
      const [ready] = await Promise.race([
        once(holder.stdout, 'data'),
        exited.then(() => { throw new Error('Manifest lock helper exited before holding the file'); }),
      ]);
      assert.match(ready.toString(), /LOCKED/);
      const rejected = await request(path + '?force=true', {method: 'DELETE', status: 500});
      assert.match(rejected.body.detail, /Could not tombstone OGraf manifest/);
      const stillInstalled = await request(path);
      assert.equal(stillInstalled.headers.get('etag'), tag);
      assert.deepEqual(stillInstalled.body, before.body);
      assert.deepEqual((await instances(target)).map(x => x.graphicInstanceId), [graphicInstanceId]);
      await capture('06z-manifest-lock-keeps-unaccepted-delete-on-air', x => x.main > 5000);
    } finally {
      if (holder.exitCode === null) holder.stdin.end('\n');
      const [exitCode] = await exited;
      assert.equal(exitCode, 0);
    }

    await request(path + '?force=true', {method: 'DELETE'});
    await request(path, {status: 404});
    assert.deepEqual(await instances(target), []);
    await capture('06za-unlocked-unqualified-delete-clears-graphic', x => x.main < 100);
    await packageFor(lockedId, version(390, '#32d54f'), {}, {}, directory);
    await request(path + '?force=true', {method: 'DELETE', status: 409});
    console.log('PASS: a failed first Force-Delete leaves the graphic on air and succeeds without If-Match after unlock');
  }

  await writeFile(join(template, 'zero-steps.html'),
    '<div style="width:260px;height:90px;background:#a030a8"></div><script>function update(){} function play(){}</script>');
  await amcp('CG 1-43 ADD 1 zero-steps 1');
  await amcp('CLEAR 1-43');

  await packageFor('hidden', `export default class extends HTMLElement {
    async load() { this.style.background = '#35b9ff'; }
    async playAction() {}
    async dispose() {}
  }`);
  const hiddenTarget = makeTarget(22);
  const hidden = await loadAt(hiddenTarget, 'hidden');
  await capture('07-graphic-hidden-until-play', x => x.html > 5000 && x.ograf < 100);
  await call('playAction', {renderTarget: hiddenTarget, graphicInstanceId: hidden.graphicInstanceId, params: {}});
  await capture('08-graphic-visible-after-play', x => x.ograf > 5000);
  await clearAt(hiddenTarget);

  await clearAt(target);
  const first = await loadAt(target, 'l3rd-name');
  const second = await loadAt(target, 'l3rd-name');
  assert.equal((await clearAt(target, first.graphicInstanceId))[0].graphicInstanceId, first.graphicInstanceId);
  assert.deepEqual((await instances(target)).map(x => x.graphicInstanceId), [second.graphicInstanceId]);
  await clearAt(target);

  const versioned = `import value from './version.mjs';
    export default class extends HTMLElement {
      async load() { return {statusCode: 200, result: value}; }
      async updateAction() { return {statusCode: 200, result: value}; }
      async dispose() {}
    }`;
  const versionTarget = makeTarget(23);
  await packageFor('versioned', versioned, {version: '1.0'}, {'version.mjs': 'export default 1;'});
  const old = await loadAt(versionTarget, 'versioned');
  assert.equal(old.result, 1);
  await request('/graphics/versioned', {method: 'DELETE'});
  await packageFor('versioned', versioned, {version: '2.0'}, {'version.mjs': 'export default 2;'});
  const newer = await loadAt(versionTarget, 'versioned');
  assert.equal(newer.result, 2);
  const versionTag = (await request('/graphics/versioned')).headers.get('etag');
  assert.ok(versionTag);
  await request('/graphics/versioned?force=true', {method: 'DELETE', headers: {'If-Match': versionTag}});
  await request('/graphics/versioned', {status: 404});
  const updated = await call('updateAction', {renderTarget: versionTarget, graphicInstanceId: old.graphicInstanceId, params: {data: {}}});
  assert.equal(updated.body.result, 1);
  await clearAt(versionTarget);

  const simple = 'export default class extends HTMLElement { async load() {} async dispose() {} }';
  const similarAsset = 'colors.ograf.json.casparcg-ograf-tombstone-1234-0.mjs';
  await packageFor('unicode', `import './${similarAsset}';\n${simple}`, {main: 'grün.mjs'},
    {[similarAsset]: 'export {};'});
  assert.equal((await request('/graphics/unicode')).body.graphic.main, 'grün.mjs');
  await loadAt(makeTarget(24), 'unicode');
  await clearAt(makeTarget(24));
  await packageFor('minimum-cef', simple, {renderRequirements: [{engine: [{type: 'CEF', version: {min: '150.0.1'}}]}]});
  await loadAt(makeTarget(25), 'minimum-cef');
  await clearAt(makeTarget(25));

  await packageFor('combined', `export default class extends HTMLElement {
    async load() {} async dispose() {} async updateAction() {} async customAction() {}
  }`, {schema: {type: 'object', properties: {title: {type: 'string'}, picture: {type: 'string'}},
    not: {required: ['title', 'picture']}}, customActions: [{id: 'ping', name: 'Ping'}]});
  const combinedTarget = makeTarget(28);
  const combined = await loadAt(combinedTarget, 'combined', {title: 'Ada'});
  const command = {renderTarget: combinedTarget, graphicInstanceId: combined.graphicInstanceId};
  await call('updateAction', {...command, params: {data: {title: 'Updated'}}});
  await call('updateAction', {...command, params: {data: {picture: 'Example'}}}, 400);
  await call('customActions/ping', {...command, params: {}}, 400);
  await call('customActions/ping', {...command, params: {payload: null}});
  const clearPath = actionPath + 'clear';
  const clearRequest = {method: 'PUT', body: {filters: [{renderTarget: combinedTarget}]}};
  await request(clearPath, {method: 'OPTIONS', headers: {Origin: origin, 'Access-Control-Request-Method': 'PUT'}, status: 204});
  for (const denied of ['http://localhost:3001', 'https://localhost:3000', 'http://127.0.0.1:3000']) {
    await request(clearPath, {method: 'OPTIONS', headers: {Origin: denied, 'Access-Control-Request-Method': 'PUT'}, status: 403});
    await request(clearPath, {...clearRequest, headers: {Origin: denied}, status: 403});
    assert.equal((await instances(combinedTarget)).length, 1);
  }
  assert.equal((await request(clearPath, {...clearRequest, headers: {Origin: origin}})).headers.get('access-control-allow-origin'), origin);
  assert.deepEqual(await instances(combinedTarget), []);

  const failedTarget = makeTarget(26);
  const unaffected = await loadAt(failedTarget, 'l3rd-name');
  await call('playAction', {renderTarget: failedTarget, graphicInstanceId: unaffected.graphicInstanceId, params: {}});
  const greenTile = 'position:absolute;left:48px;top:48px;width:260px;height:90px;background:#32d54f';
  await packageFor('temporarily-busy', `export default class extends HTMLElement {
    async load() { this.style.cssText = '${greenTile}'; }
    async playAction() {}
    async dispose() { return {statusCode: this.called ? 200 : (this.called = true, 409)}; }
  }`);
  const original = await loadAt(failedTarget, 'temporarily-busy');
  await call('playAction', {renderTarget: failedTarget, graphicInstanceId: original.graphicInstanceId, params: {}});
  const graphicPath = '/graphics/temporarily-busy';
  const forcePath = `${graphicPath}?force=true`;
  const originalResponse = await request(graphicPath, {headers: {Origin: origin}});
  const originalTag = originalResponse.headers.get('etag');
  assert.ok(originalTag);
  assert.equal(originalResponse.headers.get('access-control-expose-headers'), 'ETag');
  const preflightHeaders = {'Access-Control-Request-Method': 'DELETE', 'Access-Control-Request-Headers': 'if-match'};
  const preflight = await request(forcePath, {method: 'OPTIONS', status: 204, headers: {...preflightHeaders, Origin: origin}});
  assert.match(preflight.headers.get('access-control-allow-headers'), /if-match/i);
  await request(forcePath, {method: 'OPTIONS', status: 403, headers: {...preflightHeaders, Origin: 'http://localhost:3001'}});
  await capture('09-before-force-delete', x => x.main > 5000);
  const incomplete = await request(forcePath, {method: 'DELETE', status: 500, headers: {Origin: origin, 'If-Match': originalTag}});
  assert.equal(incomplete.headers.get('etag'), originalTag);
  assert.match(incomplete.body.detail, /cleanup is incomplete/);
  await capture('10-hidden-after-dispose-error', x => x.main < 100 && x.ograf > 150);

  await packageFor('temporarily-busy', `export default class extends HTMLElement {
    async load() { this.style.cssText = '${greenTile}'; }
    async playAction() {}
    async dispose() {}
  }`, {version: '2.0'});
  const replacement = await loadAt(failedTarget, 'temporarily-busy');
  await call('playAction', {renderTarget: failedTarget, graphicInstanceId: replacement.graphicInstanceId, params: {}});
  const replacementTag = (await request(graphicPath)).headers.get('etag');
  assert.ok(replacementTag);
  assert.notEqual(replacementTag, originalTag);
  await capture('10a-replacement-before-retrying-old-delete', x => x.main > 5000 && x.ograf > 150);
  await request(forcePath, {method: 'DELETE', status: 409});
  await request(forcePath, {method: 'DELETE', headers: {'If-Match': originalTag}});
  await request(forcePath, {method: 'DELETE', status: 412, headers: {'If-Match': originalTag}});
  await request(forcePath, {method: 'DELETE', status: 409});
  assert.equal((await request(graphicPath)).headers.get('etag'), replacementTag);
  assert.deepEqual(new Set((await instances(failedTarget)).map(x => x.graphicInstanceId)),
    new Set([unaffected.graphicInstanceId, replacement.graphicInstanceId]));
  await capture('10b-replacement-survives-old-delete', x => x.main > 5000 && x.ograf > 150);
  await request(forcePath, {method: 'DELETE', headers: {'If-Match': replacementTag}});
  await request(graphicPath, {status: 404});
  assert.ok(!(await instances(failedTarget)).some(x => x.graphicInstanceId === original.graphicInstanceId));
  await capture('10c-explicit-delete-removes-replacement', x => x.main < 100 && x.ograf > 150);
  await clearAt(failedTarget);

  const blockedDirectoryName = 'blocked-file-cleanup-Grün-字幕';
  await packageFor('blocked-file-cleanup', `export default class extends HTMLElement {
    async load() {} async dispose() { return {statusCode: this.called ? 200 : (this.called = true, 409)}; }
  }`, {}, {}, blockedDirectoryName);
  const blocked = '/graphics/blocked-file-cleanup?force=true';
  await loadAt(failedTarget, 'blocked-file-cleanup');
  const firstDelete = await request(blocked, {method: 'DELETE', status: 500});
  const blockedTag = firstDelete.headers.get('etag');
  assert.ok(blockedTag);
  const blockedDirectory = join(template, blockedDirectoryName);
  const blockedName = (await readdir(blockedDirectory)).find(name => name.includes('.casparcg-ograf-tombstone-'));
  assert.ok(blockedName);
  const tombstone = join(blockedDirectory, blockedName);
  const backup = join(blockedDirectory, 'manifest-backup');
  await rename(tombstone, backup);
  await mkdir(tombstone);
  const blockedDelete = await request(blocked, {method: 'DELETE', status: 500, headers: {'If-Match': blockedTag}});
  assert.match(blockedDelete.body.detail, /Could not remove OGraf manifest tombstone/);
  assert.ok(blockedDelete.body.detail.includes(blockedDirectoryName));
  assert.equal(blockedDelete.headers.get('etag'), blockedTag);
  await packageFor('independent-cleanup', simple);
  await loadAt(failedTarget, 'independent-cleanup');
  await request('/graphics/independent-cleanup?force=true', {method: 'DELETE'});
  await request('/graphics/independent-cleanup', {status: 404});
  assert.deepEqual(await instances(failedTarget), []);
  await rmdir(tombstone);
  await rename(backup, tombstone);
  await request(blocked, {method: 'DELETE', headers: {'If-Match': blockedTag}});
  console.log('PASS: filesystem cleanup failure stays scoped to the selected Force-Delete revision');

  await packageFor('preparing', `export default class extends HTMLElement {
    async load() { console.log('review-async-load-began'); await fetch('http://127.0.0.1:${pagePort}/release-load'); }
    async dispose() {}
  }`);
  const pendingTarget = makeTarget(30);
  await amcp('CLEAR 1-30');
  const pending = call('load', {renderTarget: pendingTarget, graphicId: 'preparing', params: {data: {}}}, 409);
  await seenInLog('review-async-load-began');
  await request('/graphics/preparing?force=true', {method: 'DELETE', status: 500});
  releaseLoad();
  await pending;
  await request('/graphics/preparing?force=true', {method: 'DELETE'});
  assert.deepEqual(await instances(pendingTarget), []);

  await packageFor('slow-dispose', `export default class extends HTMLElement {
    async load() {} async dispose() {
      console.log('review-dispose-began');
      await new Promise(ok => setTimeout(ok, 2000));
    }
  }`);
  await writeFile(join(template, 'counter.html'), `<!doctype html>
    <div id="counter" style="position:absolute;top:30px;left:325px;width:50px;height:50px"></div>
    <script>
      function play() {}
      function update() {}
      function tick(time) {
        const red = 25 + Math.floor(time / 100) % 20 * 11;
        document.getElementById('counter').style.background = 'rgb(' + red + ',20,20)';
        requestAnimationFrame(tick);
      }
      requestAnimationFrame(tick);
    </script>`);
  await amcp('CG 1-32 ADD 1 counter 1');
  await capture('11-counter-before-dispose', x => x.counter > 8);
  await loadAt(makeTarget(31), 'slow-dispose');
  await amcp('CLEAR 1-31');
  await seenInLog('review-dispose-began');
  const started = performance.now();
  await instances(target);
  const elapsed = performance.now() - started;
  assert.ok(elapsed < 1000, 'Stage blocked by dispose: ' + elapsed);
  console.log('Stage response during slow dispose:', Math.round(elapsed), 'ms');
  const during = await capture('12-counter-during-dispose', x => x.counter > 8);
  await capture('13-counter-still-moving-during-dispose',
    x => x.counter > 8 && Math.abs(x.counter - during.counter) >= 8);
  assert.ok(performance.now() - started < 1800, 'Counter checks must complete during dispose');
  await amcp('CLEAR 1-32');
  if (exportArg) {
    await amcp('CLEAR 1-10');
    const exported = join(template, 'exported-graphic');
    await cp(resolve(exportArg), exported, {recursive: true});
    const manifestName = (await readdir(exported)).find(name => name.endsWith('.ograf.json'));
    assert.ok(manifestName, 'The exported package needs an OGraf manifest');
    const manifest = JSON.parse(await readFile(join(exported, manifestName), 'utf8'));
    const exportedTarget = makeTarget(35, 2);
    const loaded = await loadAt(exportedTarget, manifest.id);
    assert.equal(loaded.statusCode, 200);
    await capture('14-exported-package-before-play', x => x.picture < 100, 2);
    const played = await call('playAction', {
      renderTarget: exportedTarget, graphicInstanceId: loaded.graphicInstanceId, params: {delta: 1, skipAnimation: true},
    });
    assert.equal(played.body.statusCode, 200);
    const steadyFrame = await capture('15-exported-package-on-air', x => x.picture > 1000, 2);
    assert.equal((await clearAt(exportedTarget))[0].graphicInstanceId, loaded.graphicInstanceId);
    await capture('16-exported-package-cleared', x => x.picture < 100, 2);
    const animated = await loadAt(exportedTarget, manifest.id);
    let finished = false;
    const animation = call('playAction', {
      renderTarget: exportedTarget, graphicInstanceId: animated.graphicInstanceId, params: {delta: 1},
    }).finally(() => { finished = true; });
    await capture('17-exported-package-visible-during-intro',
      x => !finished && x.picture > 1000 && Math.abs(x.picture - steadyFrame.picture) > 1000, 2);
    const animationResult = await animation;
    assert.equal(animationResult.body.statusCode, 200);
    await capture('18-exported-package-after-animated-play', x => x.picture > 1000, 2);
    await clearAt(exportedTarget, animated.graphicInstanceId);
  }
  const png = await readFile(join(media, '01-html.png'));
  const bulkSize = 100;
  for (let index = 0; index < bulkSize; ++index) {
    await packageFor('catalog-' + index, simple, {thumbnails: [{file: 'thumb + one.png'}]}, {'thumb + one.png': png});
  }
  const lookupStart = clock();
  const catalog = await request('/graphics');
  assert.equal(catalog.body.graphics.filter(graphic => graphic.id.startsWith('catalog-')).length, bulkSize);
  const catalogMs = clock() - lookupStart;
  const repeatedStart = clock();
  for (let index = 0; index < 5; ++index) await request('/graphics/catalog-' + index);
  const query = new URLSearchParams({file: 'thumb + one.png'});
  const results = await Promise.all(Array.from({length: 8}, (_, index) =>
    fetch(api + '/graphics/catalog-' + index + '/thumbnail?' + query, {signal: AbortSignal.timeout(10000)})));
  for (const response of results) {
    assert.equal(response.status, 200);
    assert.deepEqual(Buffer.from(await response.arrayBuffer()), png);
  }
  console.log('Catalog initial listing:', Math.round(catalogMs), 'ms. Five lookups and eight parallel thumbnails:',
    Math.round(clock() - repeatedStart), 'ms.');
  console.log('PASS: AMCP/REST inventory and SWAP, failed loads, package generations, REST origins, and Force-Delete');
  await packageFor('temporarily-busy', simple, {version: '3.0'});
  return {graphicPath, forcePath, originalTag};
}

async function verifyServerShutdown() {
  const cleanupId = 'shutdown-cleanup';
  const otherId = 'shutdown-independent-play';
  const playTag = 'shutdown-play';
  const disposeTags = ['shutdown-dispose-1', 'shutdown-dispose-2', 'shutdown-dispose-3'];
  const cleanupPath = '/graphics/' + cleanupId;
  const forcePath = cleanupPath + '?force=true';
  for (const id of [cleanupId, otherId]) {
    const directory = join(template, id);
    await mkdir(directory, {recursive: true});
    await writeFile(join(directory, 'fixture.ograf.json'),
      JSON.stringify({...countless, id, name: id, main: 'entry.mjs', version: '1.0'}));
    await writeFile(join(directory, 'entry.mjs'), `export default class extends HTMLElement {
      async load({data}) {
        this.tag = data.tag;
        const independent = this.tag === '${playTag}';
        this.style.cssText = 'position:absolute;top:48px;width:160px;height:80px;left:' +
          (independent ? '200px;background:#32d54f' : '48px;background:#20bfdc');
      }
      async waitAt(tag) {
        const reply = await fetch('http://127.0.0.1:${pagePort}/parallel-play/' + tag);
        if (!reply.ok) throw new Error('Unexpected duplicate callback for ' + tag);
      }
      async playAction() {
        if (this.tag === '${playTag}') await this.waitAt(this.tag);
        return {statusCode: 200, result: {tag: this.tag}};
      }
      async dispose() {
        if (this.tag !== '${playTag}') await this.waitAt(this.tag);
        return {statusCode: 200};
      }
    }`);
  }

  const load = (id, renderTarget, tag) =>
    action('load', {renderTarget, graphicId: id, params: {data: {tag}}});
  for (let index = 0; index < disposeTags.length; ++index) {
    const renderTarget = {channel: 1, layer: 54 + index};
    const loaded = await load(cleanupId, renderTarget, disposeTags[index]);
    await action('playAction', {renderTarget, graphicInstanceId: loaded.graphicInstanceId, params: {}});
  }
  await capture('19-shutdown-batch-before-delete', x => x.ograf > 5000);
  const renderTarget = {channel: 1, layer: 58};
  const independent = await load(otherId, renderTarget, playTag);
  const originalTag = (await request(cleanupPath)).headers.get('etag');
  assert.ok(originalTag);
  const release = tag => {
    const gate = playGates.get(tag);
    if (gate && !gate.writableEnded) gate.writeHead(200, {'access-control-allow-origin': '*'}).end();
  };
  let partial;
  let batch;
  let shutdown;
  const playing = action('playAction', {renderTarget, graphicInstanceId: independent.graphicInstanceId, params: {}});
  playing.catch(() => {});
  try {
    await eventually(() => assert.ok(playGates.has(playTag), 'Individual Play did not enter the gate'));
    batch = request(forcePath, {method: 'DELETE', headers: {'If-Match': originalTag}, status: 500});
    batch.catch(() => {});
    const entered = await eventually(() => {
      const current = disposeTags.filter(tag => playGates.has(tag));
      assert.equal(current.length, 1, 'Expected one active Dispose in the batch');
      return current[0];
    });
    await capture('20-shutdown-batch-hidden-during-dispose', x => x.ograf < 100 && x.main > 5000);

    partial = net.createConnection(restPort, '127.0.0.1');
    await new Promise((ok, fail) => { partial.once('connect', ok); partial.once('error', fail); });
    const readClosed = new Promise(ok => { partial.once('close', () => ok(true)); });
    partial.write('GET /ograf/v1/ HTTP/1.1\r\n');
    shutdown = stopServer(child);
    shutdown.catch(() => {});
    assert.ok(await Promise.race([readClosed, delay(2000, false, {ref: false})]),
      'Shutdown left an incomplete HTTP read open');
    const refused = await new Promise((ok, fail) => {
      const probe = net.createConnection(restPort, '127.0.0.1');
      probe.once('error', ok);
      probe.once('connect', () => { probe.destroy(); fail(new Error('REST accepted a connection during shutdown')); });
    });
    assert.equal(refused.code, 'ECONNREFUSED');

    release(playTag);
    release(entered);
    const played = await playing;
    assert.equal(played.graphicInstanceId, independent.graphicInstanceId);
    assert.deepEqual(played.result, {tag: playTag});
    const incomplete = await batch;
    assert.equal(incomplete.body.type, 'urn:casparcg:ograf:server-shutdown');
    assert.equal(incomplete.headers.get('etag'), originalTag);
    await shutdown;
    assert.deepEqual(disposeTags.filter(tag => playGates.has(tag)), [entered]);
    console.log('PASS: Shutdown closes admission, finishes active Play and Dispose, and returns HTTP 500 with the original ETag for the interrupted batch');
    return {cleanupId, cleanupPath, forcePath, originalTag};
  } finally {
    partial?.destroy();
    for (const tag of [playTag, ...disposeTags]) release(tag);
    // Let fixture callbacks and the child process finish even if an assertion fails.
    await Promise.allSettled([playing, batch, shutdown]);
  }
}

try {
  await eventually(() => amcp('PING', 200), 35000);
  await seenInLog('[web] Using CEF 150.');
  await amcp('CG 1-10 ADD 1 classic 1');
  await capture('01-html', x => x.html > 5000 && x.ograf < 100);
  await verifyLoadErrorOrigin();
  const load = await action('load', {renderTarget: target, graphicId: 'l3rd-name', params: {data: {name: 'OGRAF OVER HTML'}}});
  const id = load.graphicInstanceId;
  assert.ok(id);
  const play = () => action('playAction', {renderTarget: target, graphicInstanceId: id, params: {delta: 1, skipAnimation: true}});
  assert.equal((await play()).currentStep, 0);
  assert.equal(Object.hasOwn(await play(), 'currentStep'), false);
  assert.equal((await play()).currentStep, 0);
  await capture('02-html-and-ograf', x => x.html > 5000 && x.ograf > 150);
  await amcp('CG 1-10 UPDATE 1 "{}"');
  await eventually(() => assert.ok(slowNavigationStarted, 'The child navigation did not reach the test server'));
  await amcp('CG 1-10 UPDATE 1 "<replace-slow-subframe/>"');
  await eventually(() => assert.ok(cancelledRequest, 'The in-flight child navigation must be cancelled'));
  await seenInLog('missing-subframe.html');
  await capture('02b-after-subframe-error', x => x.html > 5000 && x.ograf > 150);
  await action('clear', {filters: [{renderTarget: target, graphicInstanceId: id}]}, 'PUT');
  await capture('03-html-after-clear', x => x.html > 5000 && x.ograf < 100);

  await amcp('CG 1-30 ADD 1 main-failure 1');
  await capture('04-main-frame-loaded', x => x.main > 5000);
  await amcp('CG 1-30 UPDATE 1 "{}"');
  await seenInLog('missing-main-frame.html');
  await capture('05-main-frame-failed', x => x.main < 100 && x.html > 5000);

  const noSteps = await action('load', {renderTarget: target, graphicId: 'zero-steps', params: {data: {}}});
  const zeroPlay = await action('playAction', {renderTarget: target, graphicInstanceId: noSteps.graphicInstanceId, params: {}});
  assert.equal(zeroPlay.statusCode, 200);
  assert.equal(Object.hasOwn(zeroPlay, 'currentStep'), false);
  const cg = await amcp('CG 1-40 ADD 1 zero-steps.ograf.json 0', 201);
  assert.equal(JSON.parse(cg).currentStep, null);
  const cgPlayed = await amcp('CG 1-40 PLAY 1', 201);
  assert.equal(JSON.parse(cgPlayed).currentStep, null);
  console.log('PASS: CEF navigation failures, REST end and zero steps, AMCP null, and selective Clear');
  const {graphicPath, forcePath, originalTag} = await verifyReviewCases();
  for (let cycle = 1; cycle <= 100; ++cycle) {
    await action('clear', {filters: [{renderTarget: target}]}, 'PUT');
    const loaded = await action('load', {renderTarget: target, graphicId: 'l3rd-name', params: {data: {name: 'Cycle ' + cycle}}});
    const command = {renderTarget: target, graphicInstanceId: loaded.graphicInstanceId, params: {skipAnimation: true}};
    assert.equal((await action('playAction', command)).currentStep, 0);
    assert.equal((await action('stopAction', command)).statusCode, 200);
    await action('clear', {filters: [{renderTarget: target, graphicInstanceId: loaded.graphicInstanceId}]}, 'PUT');
    assert.deepEqual(await instances(target), []);
    if (cycle % 10 === 0) console.log('Playout cycles complete:', cycle);
  }
  await stopServer(child);
  await rename(join(media, 'playout.h264'), join(media, 'playout-before-restart.h264'));
  child = startServer('server-restarted.log');
  await eventually(() => amcp('PING', 200), 35000);
  const afterRestart = await eventually(() => request(graphicPath));
  assert.equal(afterRestart.body.graphic.version, '3.0');
  await request(forcePath, {method: 'DELETE', status: 409});
  await request(forcePath, {method: 'DELETE', status: 412, headers: {'If-Match': originalTag}});
  assert.equal((await request(graphicPath)).body.graphic.version, '3.0');
  const currentTag = afterRestart.headers.get('etag');
  assert.ok(currentTag);
  await request(forcePath, {method: 'DELETE', headers: {'If-Match': currentTag}});
  await request(graphicPath, {status: 404});
  console.log('PASS: Force-Delete protects a replacement after a server restart');

  const interrupted = await verifyServerShutdown();
  await rename(join(media, 'playout.h264'), join(media, 'playout-before-shutdown-check.h264'));
  await writeFile(join(template, interrupted.cleanupId, 'fixture.ograf.json'),
    JSON.stringify({...countless, id: interrupted.cleanupId, name: 'Reimported cleanup revision',
      main: 'entry.mjs', version: '2.0'}));
  child = startServer('server-after-batch-shutdown.log');
  await eventually(() => amcp('PING', 200), 35000);
  await request(interrupted.forcePath, {method: 'DELETE', status: 412, headers: {'If-Match': interrupted.originalTag}});
  assert.equal((await request(interrupted.cleanupPath)).body.graphic.version, '2.0');
  console.log('PASS: Restart preserves the reimported revision after a Force-Delete interrupted by shutdown');
} finally {
  pages.closeAllConnections();
  pages.close();
  await stopServer(child);
}
