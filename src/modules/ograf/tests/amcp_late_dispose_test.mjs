import assert from 'node:assert/strict';
import {once} from 'node:events';
import {access, mkdir, writeFile} from 'node:fs/promises';
import {createServer} from 'node:http';
import {join} from 'node:path';
import {fileURLToPath} from 'node:url';
import {setTimeout as delay} from 'node:timers/promises';
import {withPlayout} from '../../web/tests/playout.mjs';

const [exe, workDir, ffmpeg] = process.argv.slice(2);
assert.ok(exe && workDir && ffmpeg, 'Expected the server, an empty output directory and ffmpeg');

const cors = {'access-control-allow-origin': '*'};
const held = new Map();
const pages = createServer((request, response) => {
    if (request.url === '/dispose' || request.url === '/update') {
        held.set(request.url, response);
        pages.emit(request.url);
        return;
    }
    response.writeHead(200, cors).end();
    pages.emit(request.url);
});
const listening = once(pages, 'listening');
pages.listen(0, '127.0.0.1');
await listening;
const origin = `http://127.0.0.1:${pages.address().port}`;

function waitFor(event) {
    return Promise.race([
        once(pages, event),
        delay(15000, undefined, {ref: false}).then(() => { throw new Error(`Missing browser event ${event}`); }),
    ]);
}

async function setup({template}) {
    const install = async (id, program) => {
        const path = join(template, id);
        await mkdir(path);
        await writeFile(join(path, 'fixture.ograf.json'), JSON.stringify({
            $schema: 'https://ograf.ebu.io/v1/specification/json-schemas/graphics/schema.json',
            id, name: id, main: 'entry.mjs', supportsRealTime: true, supportsNonRealTime: false,
        }));
        await writeFile(join(path, 'entry.mjs'), program);
        return path;
    };
    await install('late-dispose-peer', `export default class extends HTMLElement {
        load() {
            this.style.cssText = 'position:absolute;left:420px;top:50px;width:230px;height:100px;background:#32d54f';
        }
        playAction() {}
        updateAction() { return {statusCode:200, result:'peer'}; }
        dispose() {}
    }`);
    const path = await install('late-explicit-dispose', `
        const asset = new URL('./late.svg', import.meta.url).href;
        export default class extends HTMLElement {
            load() {
                this.style.cssText = 'position:absolute;left:40px;top:50px;width:230px;height:100px;background:#a030a8';
                return {statusCode:200, result:asset};
            }
            playAction() {}
            async updateAction() {
                await fetch(${JSON.stringify(`${origin}/update`)});
                const image = new Image();
                image.src = asset;
                await image.decode();
                await fetch(${JSON.stringify(`${origin}/read`)});
            }
            async dispose() { await fetch(${JSON.stringify(`${origin}/dispose`)}); }
            disconnectedCallback() { void fetch(${JSON.stringify(`${origin}/detached`)}); }
        }
    `);
    await writeFile(join(path, 'late.svg'),
        '<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"><rect width="64" height="64" fill="magenta"/></svg>');
}

try {
    await withPlayout({exe, workDir, ffmpeg, videoMode: '720p2500', setup,
        ografTimeouts: {actionMs: 2500, disposeMs: 2500}}, async ({amcp, otherAmcp, capture}) => {
        const peer = JSON.parse(await amcp('CG 1-20 ADD 8 late-dispose-peer 1', 201));
        const old = JSON.parse(await amcp('CG 1-20 ADD 1 late-explicit-dispose 0', 201));
        const asset = fileURLToPath(old.result);
        await amcp('CG 1-20 PLAY 1', 201);
        await capture('01-both-graphics-on-air', x => x.magenta > 500 && x.green > 500);

        const updateEntered = waitFor('/update');
        const update = amcp('CG 1-20 UPDATE 1 "{}"', 501);
        update.catch(() => {});
        await updateEntered;
        const disposeEntered = waitFor('/dispose');
        const dispose = otherAmcp('CG 1-20 REMOVE 1', 501);
        dispose.catch(() => {});
        await disposeEntered;
        try {
            await Promise.all([update, dispose]);
            await capture('02-timeouts-before-dispose-finishes', x => x.magenta > 500 && x.green > 500);

            const detached = waitFor('/detached');
            held.get('/dispose').writeHead(200, cors).end();
            await detached;
            await capture('03-disposed-graphic-detached-peer-on-air', x => x.magenta < 50 && x.green > 500);
            const positive = JSON.parse(await amcp('CG 1-20 UPDATE 8 "{}"', 201));
            assert.equal(positive.graphicInstanceId, peer.graphicInstanceId);
            assert.equal(positive.result, 'peer');

            // A successful repeat Remove here would mean the old mapping survived the timeout.
            await amcp('CG 1-20 REMOVE 1', 501);
            await access(asset);
            const read = waitFor('/read');
            held.get('/update').writeHead(200, cors).end();
            await read;

            for (const end = Date.now() + 5000; ;) {
                try { await access(asset); }
                catch (error) { if (error.code === 'ENOENT') break; throw error; }
                assert.ok(Date.now() < end, 'The package copy survived the last callback');
                await delay(50);
            }
        } finally {
            for (const response of held.values()) {
                if (!response.writableEnded) response.writeHead(200, cors).end();
            }
        }
        await amcp('CG 1-20 REMOVE 8', 201);
        console.log('PASS: late explicit Dispose cleared its CG mapping and retained assets through the last callback');
    });
} finally {
    pages.closeAllConnections();
    await new Promise(resolve => pages.close(resolve));
}
