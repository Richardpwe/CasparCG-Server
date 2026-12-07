import assert from 'node:assert/strict';
import {once} from 'node:events';
import {access, mkdir, writeFile} from 'node:fs/promises';
import {createServer} from 'node:http';
import {dirname, join, resolve} from 'node:path';
import {fileURLToPath} from 'node:url';
import {setTimeout as delay} from 'node:timers/promises';
import {withPlayout} from '../../web/tests/playout.mjs';

const [exe, workDir, ffmpeg] = process.argv.slice(2);
assert.ok(exe && workDir && ffmpeg, 'Usage: node amcp_module_reuse_test.mjs <casparcg> <empty output directory> <ffmpeg>');

const deep = ['a'.repeat(60), 'b'.repeat(60), 'c'.repeat(60)];
const asset = [...deep, 'late.svg'].join('/');
const svg = color => `<svg xmlns="http://www.w3.org/2000/svg" width="230" height="100"><rect width="230" height="100" fill="${color}"/></svg>`;
const manifest = (id, main = 'entry.mjs') => JSON.stringify({
    $schema: 'https://ograf.ebu.io/v1/specification/json-schemas/graphics/schema.json',
    id, name: id, supportsRealTime: true, supportsNonRealTime: false, main,
});
const cors = {'access-control-allow-origin': '*'};
const failures = [
    ['retirement-conflict', "return {statusCode: 409, statusMessage: 'Fixture refused Dispose'};"],
    ['retirement-throw', "throw new Error('Fixture threw in Dispose');"],
    ['retirement-refused', "return {statusCode: 422, statusMessage: 'Fixture rejected Dispose'};"],
];
const disposalAttempts = [];
const pages = createServer((request, response) => {
    const attemptPrefix = '/retirement-attempt/';
    if (request.url.startsWith(attemptPrefix)) {
        disposalAttempts.push(request.url.slice(attemptPrefix.length));
        return response.writeHead(200, cors).end();
    }
    switch (request.url) {
        case '/dispose': return pages.emit('fixture:dispose', response);
        case '/retirement-gate': return pages.emit('fixture:retirement-gate', response);
        case '/retirement-detached':
        case '/retirement-read':
            pages.emit('fixture:' + request.url.slice(1));
            return response.writeHead(200, cors).end();
        default: return response.writeHead(404).end();
    }
});
const disposal = once(pages, 'fixture:dispose');
const listening = once(pages, 'listening');
pages.listen(0, '127.0.0.1');
await listening;
const fixtureUrl = `http://127.0.0.1:${pages.address().port}`;
const disposeUrl = fixtureUrl + '/dispose';

function waitForFixture(event) {
    return Promise.race([
        once(pages, 'fixture:' + event),
        delay(15000, undefined, {ref: false}).then(() => { throw new Error('Missing fixture event: ' + event); }),
    ]);
}

async function waitForRemoval(path) {
    for (let attempt = 0; attempt < 100; ++attempt) {
        try { await access(path); }
        catch (error) { if (error.code === 'ENOENT') return; throw error; }
        await delay(50);
    }
    assert.fail(`Package copy was not removed: ${path}`);
}

async function setupRetirementFixtures(template) {
    const install = async (id, program, asset) => {
        const packagePath = join(template, id);
        await mkdir(packagePath);
        await writeFile(join(packagePath, 'fixture.ograf.json'), manifest(id));
        await writeFile(join(packagePath, 'entry.mjs'), program);
        if (asset) await writeFile(join(packagePath, 'late.svg'), asset);
    };
    const loadPreview =
        "this.style.cssText = 'position:absolute;left:40px;top:50px;width:230px;height:100px;background:#a030a8';";
    for (const [id, dispose] of failures) {
        const attempt = JSON.stringify(fixtureUrl + '/retirement-attempt/' + id);
        await install(id, `export default class extends HTMLElement {
            load() { ${loadPreview} return {statusCode: 200, result: import.meta.url}; }
            playAction() {}
            async dispose() {
                await fetch(${attempt});
                ${dispose}
            }
        }`);
    }
    await install('retirement-healthy', `export default class extends HTMLElement {
        load() {
            this.style.cssText = 'position:absolute;left:420px;top:50px;width:230px;height:100px;background:#a030a8';
            return {statusCode: 200, result: 'healthy'};
        }
        playAction() {}
        updateAction() {
            this.style.background = '#32d54f';
            return {statusCode: 200, result: 'healthy'};
        }
        dispose() {}
    }`);
    const url = suffix => JSON.stringify(fixtureUrl + '/retirement-' + suffix);
    await install('retirement-timeout', `export default class extends HTMLElement {
        load() {
            ${loadPreview}
            return {statusCode: 200, result: new URL('./late.svg', import.meta.url).href};
        }
        playAction() {}
        disconnectedCallback() {
            if (this.disposing) void fetch(${url('detached')});
        }
        async dispose() {
            this.disposing = true;
            await fetch(${url('gate')});
            const image = new Image();
            image.src = new URL('./late.svg', import.meta.url).href;
            await image.decode();
            await fetch(${url('read')});
        }
    }`, svg('#a030a8'));
}

async function verifyReplacementRetirement({amcp, capture}) {
    const select = id => amcp('CG 1-20 ADD 1 ' + id + ' 0', 201).then(JSON.parse);
    const play = async () => { await amcp('CG 1-20 PLAY 1', 201); };
    const verifyHealthy = async (graphic, frame) => {
        assert.equal(graphic.result, 'healthy');
        await play();
        const update = JSON.stringify(JSON.stringify({retirement: frame}));
        const reply = JSON.parse(await amcp('CG 1-20 UPDATE 1 ' + update, 201));
        assert.equal(reply.graphicInstanceId, graphic.graphicInstanceId);
        assert.equal(reply.result, 'healthy');
        await capture(frame, x => x.green > 500 && x.magenta < 50);
    };
    const replaced = [];
    for (const [id] of failures) {
        const graphic = await select(id);
        const snapshot = dirname(fileURLToPath(graphic.result));
        await access(snapshot);
        replaced.push({instance: graphic.graphicInstanceId, snapshot});
        await play();
    }
    const healthy = await select('retirement-healthy');
    assert.equal(new Set([...replaced.map(old => old.instance), healthy.graphicInstanceId]).size, 4);
    assert.equal(new Set(replaced.map(old => old.snapshot)).size, 3);
    await verifyHealthy(healthy, '07-healthy-after-three-rejected-retirements');
    await Promise.all(replaced.map(old => waitForRemoval(old.snapshot)));
    assert.deepEqual(disposalAttempts.sort(), failures.map(([id]) => id).sort());

    const delayed = await select('retirement-timeout');
    const stagedAsset = fileURLToPath(delayed.result);
    await play();
    const gate = waitForFixture('retirement-gate');
    const detached = waitForFixture('retirement-detached');
    const read = waitForFixture('retirement-read');
    // Keep diagnostic timeouts handled if an earlier assertion aborts the fixture.
    for (const notification of [gate, detached, read]) notification.catch(() => {});
    const next = await select('retirement-healthy');
    assert.notEqual(next.graphicInstanceId, healthy.graphicInstanceId);
    const [held] = await gate;
    try {
        await verifyHealthy(next, '08-healthy-with-older-dispose-pending');
        await detached;
        await access(stagedAsset);
    } finally {
        held.writeHead(200, cors).end();
    }
    await read;
    await waitForRemoval(dirname(stagedAsset));
    await verifyHealthy(next, '09-healthy-after-late-asset-read');
    await amcp('CG 1-20 REMOVE 1', 201);
    console.log('PASS: rejected replacement Dispose callbacks retired their snapshots, and late Dispose retained its assets');
}

try {
await withPlayout({exe, workDir, ffmpeg, videoMode: '720p2500', async setup({template}) {
    await setupRetirementFixtures(template);
    const anchor = join(template, 'anchor');
    const probe = join(template, 'reuse');
    await mkdir(anchor, {recursive: true});
    await mkdir(join(probe, ...deep), {recursive: true});
    await writeFile(join(anchor, 'anchor.ograf.json'), manifest('reuse-anchor'));
    await writeFile(join(anchor, 'entry.mjs'), `export default class extends HTMLElement {
        load() { this.style.cssText = 'position:absolute;left:40px;top:50px;width:230px;height:100px;background:#32d54f'; }
        playAction() {}
        dispose() {}
    }`);
    const blocker = join(template, 'blocker');
    await mkdir(blocker);
    await writeFile(join(blocker, 'blocker.ograf.json'), manifest('cleanup-blocker'));
    await writeFile(join(blocker, 'entry.mjs'), `export default class extends HTMLElement {
        load() { return {statusCode: 200, result: import.meta.url}; }
        async dispose() { await fetch(${JSON.stringify(disposeUrl)}); }
    }`);
    const shared = join(template, 'shared-class');
    await mkdir(shared);
    for (const id of ['shared-class-a', 'shared-class-b']) {
        await writeFile(join(shared, `${id}.ograf.json`), manifest(id, `${id}.mjs`));
        await writeFile(join(shared, `${id}.mjs`), "export {default} from './shared.mjs';");
    }
    await writeFile(join(shared, 'shared.mjs'), `export default class extends HTMLElement {
        load({data}) {
            const [left, color] = data.second ? [420, '#32d54f'] : [40, '#a030a8'];
            this.style.cssText = 'position:absolute;top:50px;width:230px;height:100px;left:' + left + 'px;background:' + color;
            return {statusCode: 200, result: this.localName};
        }
        playAction() {}
        dispose() {}
    }`);
    await writeFile(join(probe, 'reuse.ograf.json'), manifest('module-reuse'));
    await writeFile(join(probe, 'version.mjs'), 'export const version = 1;');
    await writeFile(join(probe, ...deep, 'late.svg'), svg('#a030a8'));
    await writeFile(join(probe, 'entry.mjs'), `import {version} from './version.mjs';
        const imports = (globalThis.fixtureImports ?? 0) + 1;
        globalThis.fixtureImports = imports;
        const asset = new URL(${JSON.stringify(asset)}, import.meta.url).href;
        export default class extends HTMLElement {
            load() { return {statusCode: 200, result: {asset, imports, version, element: this.localName}}; }
            async playAction() {
                const image = new Image();
                image.src = asset;
                await image.decode();
                image.style.cssText = 'position:absolute;left:' + (version === 1 ? 420 : 770) + 'px;top:50px';
                this.replaceChildren(image);
                return {statusCode: 200};
            }
            dispose() {}
        }`);
}}, async ({amcp, capture}) => {
    const uuids = new Set();
    const load = async layer => {
        const reply = JSON.parse(await amcp(`CG 1-20 ADD ${layer} module-reuse 0`, 201));
        assert.ok(reply.graphicInstanceId);
        assert.ok(!uuids.has(reply.graphicInstanceId));
        uuids.add(reply.graphicInstanceId);
        await amcp(`CG 1-20 PLAY ${layer}`, 201);
        return reply.result;
    };
    const remove = layer => amcp(`CG 1-20 REMOVE ${layer}`, 201);
    await amcp('CG 1-20 ADD 8 reuse-anchor 1', 201);
    const first = await load(1);
    assert.equal(first.imports, 1);
    const path = fileURLToPath(first.asset);
    if (process.platform === 'win32') assert.ok(path.length > 260);
    await capture('01-first-asset-and-anchor', x => x.magenta > 500 && x.green > 500);
    await remove(1);
    await waitForRemoval(path);

    for (let cycle = 0; cycle < 6; ++cycle) {
        const reloaded = await load(1);
        assert.deepEqual(reloaded, first);
        if (cycle === 0) await capture('02-restaged-asset-and-anchor', x => x.magenta > 500 && x.green > 500);
        await remove(1);
        if (cycle < 2) await waitForRemoval(path);
    }
    console.log('PASS: unchanged package retained one module and loaded assets again after physical removal');

    const old = await load(1);
    const blocker = JSON.parse(await amcp('CG 1-30 ADD 1 cleanup-blocker 0', 201));
    await amcp('CLEAR 1-30');
    const [held] = await Promise.race([disposal, delay(3000, undefined, {ref: false}).then(() => {
        throw new Error('Cleanup worker did not enter the gated Dispose');
    })]);
    try {
        await remove(1);
        await access(path);
        assert.deepEqual(await load(1), old);
    } finally {
        held.writeHead(200, {'access-control-allow-origin': '*'}).end();
    }
    await waitForRemoval(fileURLToPath(blocker.result));
    await access(path);
    await amcp('CG 1-20 PLAY 1', 201);
    await capture('02b-stale-cleanup-keeps-reacquired-assets', x => x.magenta > 500 && x.green > 500);
    console.log('PASS: queued cleanup left the reacquired snapshot and its file permissions intact');

    const peer = await load(2);
    assert.deepEqual(peer, old);
    await remove(1);
    await access(path);
    const packagePath = join(resolve(workDir), 'template', 'reuse');
    await writeFile(join(packagePath, 'version.mjs'), 'export const version = 2;');
    await writeFile(join(packagePath, ...deep, 'late.svg'), svg('#32d54f'));
    const changed = await load(3);
    assert.equal(changed.imports, 2);
    assert.equal(changed.version, 2);
    assert.notEqual(changed.asset, first.asset);
    assert.notEqual(changed.element, first.element);
    await amcp('CG 1-20 PLAY 2', 201);
    await capture('03-old-asset-survives-new-generation', x => x.magenta > 500 && x.green > 500);
    await remove(2);
    await waitForRemoval(path);
    await capture('04-new-asset-and-anchor', x => x.green > 2500 && x.magenta < 50);
    await remove(3);
    await waitForRemoval(fileURLToPath(changed.asset));
    await remove(8);
    console.log('PASS: shared snapshot stayed valid for its second instance and changed assets imported independently');

    const loadShared = async (id, layer, second) => {
        const data = JSON.stringify(JSON.stringify({second}));
        const reply = JSON.parse(await amcp(`CG 1-20 ADD ${layer} ${id} 0 ${data}`, 201));
        await amcp(`CG 1-20 PLAY ${layer}`, 201);
        return reply;
    };
    const sharedA = await loadShared('shared-class-a', 1, false);
    const sharedB = await loadShared('shared-class-b', 2, true);
    assert.ok(sharedA.graphicInstanceId && sharedB.graphicInstanceId);
    assert.notEqual(sharedA.graphicInstanceId, sharedB.graphicInstanceId);
    assert.match(sharedA.result, /^caspar-ograf-\d+$/);
    assert.equal(sharedA.result, sharedB.result);
    await capture('05-shared-class-both-instances-on-air', x => x.magenta > 500 && x.green > 500);
    await remove(1);
    await capture('06-shared-class-second-instance-still-on-air', x => x.magenta < 50 && x.green > 500);
    await remove(2);
    console.log('PASS: two AMCP entry modules reused one registered class and played as separate instances');
    await verifyReplacementRetirement({amcp, capture});
});
} finally {
    pages.closeAllConnections();
    await new Promise(ok => pages.close(ok));
}
