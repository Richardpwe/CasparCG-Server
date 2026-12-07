import assert from 'node:assert/strict';
import {once} from 'node:events';
import {access, mkdir, readdir, stat, writeFile} from 'node:fs/promises';
import {createServer} from 'node:http';
import {join, resolve} from 'node:path';
import {setTimeout as delay} from 'node:timers/promises';
import {withPlayout} from '../../web/tests/playout.mjs';

const [exe, workDir, ffmpeg, option] = process.argv.slice(2);
assert.ok(exe && workDir && ffmpeg && (option === undefined || option === '--teardown'),
    'Usage: node amcp_smoke_test.mjs <casparcg> <empty output directory> <ffmpeg> [--teardown]');

const packageName = 'Bühne für Köln';
const manifestName = 'Farbfläche.ograf.json';
const assetName = 'Farbfläche.svg';
const manifestPath = `${packageName}/${manifestName}`;
const assetPadding = 'x'.repeat(2 * 1024 * 1024);
const work = resolve(workDir);
const packageCache = join(work, 'data', 'ograf-runtime', 'packages');
const fixturePackage = join(work, 'template', packageName);

async function writeAsset(directory, color, padding = '') {
    await writeFile(join(directory, assetName), `<svg xmlns="http://www.w3.org/2000/svg" width="260" height="100">
<rect width="260" height="100" fill="${color}"/><!--${padding}--></svg>`);
}

async function writeGraphic(template, dispose = '') {
    const directory = join(template, packageName);
    await mkdir(directory);
    await writeFile(join(directory, manifestName), JSON.stringify({
        $schema: 'https://ograf.ebu.io/v1/specification/json-schemas/graphics/schema.json',
        id: 'casparcg.amcp-smoke', name: 'CasparCG AMCP smoke', main: 'entry.mjs',
        supportsRealTime: true, supportsNonRealTime: false,
    }));
    await writeFile(join(directory, 'entry.mjs'), `export default class extends HTMLElement {
    async load({data}) {
        this.style.cssText = 'position:absolute;top:80px;left:' + (data?.right ? '440px' : '40px');
    }
    async playAction() {
        const image = new Image();
        image.src = new URL('./${assetName}', import.meta.url).href;
        await image.decode();
        this.replaceChildren(image);
        return {statusCode: 200, currentStep: 0};
    }
    async dispose() { ${dispose} }
}`);
    return directory;
}

async function snapshotParent() {
    const targets = await readdir(packageCache);
    assert.equal(targets.length, 1, 'Both CG layers must share one OGraf producer');
    return join(packageCache, targets[0]);
}

async function waitForRemoval(path) {
    const deadline = Date.now() + 5000;
    for (;;) {
        try {
            await access(path);
        } catch (error) {
            if (error.code === 'ENOENT') return;
            throw error;
        }
        assert.ok(Date.now() < deadline, 'Disposed snapshot still exists: ' + path);
        await delay(50);
    }
}

await withPlayout({exe, workDir, ffmpeg, videoMode: '720p2500', async setup({template}) {
    await writeGraphic(template);
    await writeAsset(fixturePackage, '#a030a8', assetPadding);
}}, async ({amcp, capture}) => {
    const add = async (layer, data) => {
        const amcpData = JSON.stringify(JSON.stringify(data));
        const result = JSON.parse(await amcp(`CG 1-20 ADD ${layer} "${manifestPath}" 0 ${amcpData}`, 201));
        assert.equal(result.statusCode, 200);
        assert.ok(result.graphicInstanceId, 'CG ADD must return an instance UUID');
        return result.graphicInstanceId;
    };
    const play = async (layer, expectedId) => {
        const result = JSON.parse(await amcp(`CG 1-20 PLAY ${layer}`, 201));
        assert.equal(result.statusCode, 200);
        assert.equal(result.graphicInstanceId, expectedId);
    };

    const oldId = await add(1, {});
    const parent = await snapshotParent();
    const [oldName, ...other] = await readdir(parent);
    assert.ok(oldName && other.length === 0, 'Initial load must retain one snapshot');
    const oldSnapshot = join(parent, oldName);
    assert.ok((await stat(join(oldSnapshot, assetName))).size > 2 * 1024 * 1024);

    await writeAsset(fixturePackage, '#32d54f', assetPadding);
    const newId = await add(2, {right: true});
    assert.notEqual(newId, oldId);
    assert.equal(await snapshotParent(), parent);
    const generations = await readdir(parent);
    assert.equal(generations.length, 2, 'The old and new package generation must coexist');
    assert.ok(generations.includes(oldName));
    const newSnapshot = join(parent, generations.find(name => name !== oldName));
    assert.ok((await stat(join(newSnapshot, assetName))).size > 2 * 1024 * 1024);

    // Neither image was requested during Load; the first Play must read its own generation.
    await play(1, oldId);
    await capture('01-old-asset-after-update', pixels => pixels.magenta > 1000 && pixels.green < 10);
    await play(2, newId);
    await capture('02-both-asset-generations', pixels => pixels.magenta > 1000 && pixels.green > 1000);

    assert.equal(JSON.parse(await amcp('CG 1-20 REMOVE 1', 201)).graphicInstanceId, oldId);
    await waitForRemoval(oldSnapshot);
    await access(join(newSnapshot, assetName));
    await play(2, newId);
    await capture('03-new-asset-survives-old-dispose', pixels => pixels.magenta < 10 && pixels.green > 1000);
    await amcp('CG 1-20 REMOVE 2', 201);
    await waitForRemoval(newSnapshot);
    await capture('04-removed-generations', pixels => pixels.picture < 10);
    console.log('PASS: AMCP retained each asset generation until its GraphicInstance was removed');
});

if (option === '--teardown') {
    const pages = createServer((request, response) => {
        if (request.url === '/classic') {
            response.writeHead(200, {'content-type': 'text/html'});
            response.flushHeaders();
            response.once('close', () => pages.emit('fixture:classic-closed'));
            pages.emit('fixture:classic-requested');
        } else if (request.url === '/dispose') {
            pages.emit('fixture:dispose-requested', response);
        } else {
            response.writeHead(404).end();
        }
    });
    const classicRequested = once(pages, 'fixture:classic-requested');
    const classicClosed = once(pages, 'fixture:classic-closed');
    const disposeRequested = once(pages, 'fixture:dispose-requested');
    const listening = once(pages, 'listening');
    pages.listen(0, '127.0.0.1');
    await listening;
    const fixtureUrl = 'http://127.0.0.1:' + pages.address().port;
    const within = (event, description) => Promise.race([
        event,
        delay(3000, undefined, {ref: false}).then(() => { throw new Error(description); }),
    ]);

    try {
        await withPlayout({exe, workDir: join(work, 'teardown'), ffmpeg, videoMode: '720p2500',
            async setup({template}) {
                await writeFile(join(template, 'classic.html'), `<iframe src="${fixtureUrl}/classic"></iframe>`);
                const directory = await writeGraphic(template, `await fetch('${fixtureUrl}/dispose');`);
                await writeAsset(directory, '#a030a8');
            },
        }, async ({amcp}) => {
            await amcp('PLAY 1-10 [HTML] classic');
            await within(classicRequested, 'Classic HTML did not request its iframe');
            await amcp(`CG 1-20 ADD 1 "${manifestPath}" 0`, 201);
            await amcp('CLEAR 1-20');
            const [dispose] = await within(disposeRequested, 'OGraf did not begin its gated Dispose');
            try {
                await amcp('CLEAR 1-10');
                await within(classicClosed, 'Classic HTML cleanup waited for OGraf Dispose');
            } finally {
                dispose.writeHead(200, {'access-control-allow-origin': '*'}).end();
            }
            console.log('PASS: classic HTML was released while an OGraf Dispose was still pending');
        });
    } finally {
        pages.closeAllConnections();
        await new Promise(ok => pages.close(ok));
    }
}
