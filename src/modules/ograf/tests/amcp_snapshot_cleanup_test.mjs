import assert from 'node:assert/strict';
import {spawn} from 'node:child_process';
import {once} from 'node:events';
import {mkdir, readFile, readdir, writeFile} from 'node:fs/promises';
import {basename, dirname, join} from 'node:path';
import {createInterface} from 'node:readline';
import {setTimeout as delay} from 'node:timers/promises';
import {fileURLToPath} from 'node:url';
import {withPlayout} from '../../web/tests/playout.mjs';

const [exe, workDir, ffmpeg] = process.argv.slice(2);
assert.ok(exe && workDir && ffmpeg,
    'Usage: node amcp_snapshot_cleanup_test.mjs <casparcg> <empty output directory> <ffmpeg>');
if (process.platform !== 'win32') {
    console.log('Windows sharing-lock snapshot test skipped on this platform');
    process.exit(0);
}

const assetName = id => id + '.txt';
const opts = {exe, ffmpeg, videoMode: '720p2500', async setup({template}) {
    for (const id of ['locked-snapshot', 'cleanup-sentinel']) {
        const packagePath = join(template, id);
        await mkdir(packagePath);
        await writeFile(join(packagePath, 'fixture.ograf.json'), JSON.stringify({
            $schema: 'https://ograf.ebu.io/v1/specification/json-schemas/graphics/schema.json',
            id, name: id, supportsRealTime: true, supportsNonRealTime: false, main: 'entry.mjs'
        }));
        await writeFile(join(packagePath, assetName(id)), id);
        await writeFile(join(packagePath, 'entry.mjs'), [
            'export default class extends HTMLElement {',
            '    load() { return {statusCode: 200, result: new URL(' +
                        JSON.stringify('./' + assetName(id)) + ', import.meta.url).href}; }',
            '    playAction() {}',
            '    updateAction() {}',
            '    dispose() {}',
            '}'
        ].join('\n'));
    }
}};

const deadline = (promise, message) => Promise.race([
    promise, delay(6000, undefined, {ref: false}).then(() => { throw new Error(message); })
]);

async function holdWithoutDelete(path) {
    const script = [
        "$ErrorActionPreference = 'Stop'",
        '$handle = [System.IO.File]::Open($env:OGRAF_FIXTURE_LOCK_PATH, [System.IO.FileMode]::Open,',
        '    [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)',
        'try { [Console]::WriteLine("LOCKED"); [void][Console]::ReadLine() }',
        'finally { $handle.Dispose() }'
    ].join('\n');
    const child = spawn('powershell.exe', ['-NoProfile', '-NonInteractive', '-EncodedCommand',
        Buffer.from(script, 'utf16le').toString('base64')], {
        env: {...process.env, OGRAF_FIXTURE_LOCK_PATH: path},
        stdio: ['pipe', 'pipe', 'pipe'],
        windowsHide: true
    });
    let stderr = '';
    child.stderr.setEncoding('utf8');
    child.stderr.on('data', chunk => { stderr += chunk; });
    const output = createInterface({input: child.stdout});
    const closed = once(child, 'close');
    try {
        const [line] = await deadline(Promise.race([
            once(output, 'line'),
            closed.then(([code]) => { throw new Error('Locker exited: ' + code + ' ' + stderr); })
        ]), 'Timed out acquiring staged file lock');
        assert.equal(line, 'LOCKED');
    } catch (error) {
        child.kill();
        await closed.catch(() => {});
        throw error;
    } finally {
        output.close();
    }

    return async () => {
        child.stdin.end('\n');
        try {
            const [exitCode] = await deadline(closed, 'Timed out releasing staged file lock');
            assert.equal(exitCode, 0, stderr);
        } catch (error) {
            child.kill();
            await closed.catch(() => {});
            throw error;
        }
    };
}

async function findStagedAsset(file) {
    const cache = dirname(dirname(file));
    const files = await readdir(cache, {recursive: true}).catch(error => {
        if (error.code === 'ENOENT') return [];
        throw error;
    });
    const asset = files.find(item => basename(item) === basename(file));
    return asset === undefined ? undefined : join(cache, asset);
}

async function waitForRemoval(file) {
    const stop = Date.now() + 8000;
    for (;;) {
        if (!await findStagedAsset(file)) return;
        assert.ok(Date.now() < stop, 'Snapshot asset still exists: ' + file);
        await delay(25);
    }
}

async function load(amcp, layer, id) {
    const reply = JSON.parse(await amcp('CG 1-20 ADD ' + layer + ' ' + id + ' 0', 201));
    const path = fileURLToPath(reply.result);
    assert.equal(await readFile(path, 'utf8'), id);
    await amcp('CG 1-20 PLAY ' + layer, 201);
    return {path, uuid: reply.graphicInstanceId};
}

const remove = (amcp, layer) => amcp('CG 1-20 REMOVE ' + layer, 201);
await withPlayout({...opts, workDir: join(workDir, 'running')}, async ({amcp}) => {
    const sentinel = async () => {
        // A later job on the single cleanup worker must finish while the first file is locked.
        const {path} = await load(amcp, 2, 'cleanup-sentinel');
        await remove(amcp, 2);
        await waitForRemoval(path);
    };
    const locked = await load(amcp, 1, 'locked-snapshot');
    const release = await holdWithoutDelete(locked.path);
    try {
        await remove(amcp, 1);
        await sentinel();
        assert.equal(await findStagedAsset(locked.path), locked.path);
    } finally {
        await release();
    }
    await waitForRemoval(locked.path);
    console.log('PASS: locked snapshot removed after release without clearing the producer or stopping the server');

    const old = await load(amcp, 1, 'locked-snapshot');
    const releaseOld = await holdWithoutDelete(old.path);
    let current;
    try {
        await remove(amcp, 1);
        await sentinel();
        current = await load(amcp, 1, 'locked-snapshot');
        assert.equal(current.path, old.path);
        assert.notEqual(current.uuid, old.uuid);
    } finally {
        await releaseOld();
    }
    // Leave time for the scheduled attempt and put another job through the cleanup queue.
    await delay(250);
    await sentinel();
    assert.equal(await readFile(current.path, 'utf8'), 'locked-snapshot');
    await amcp('CG 1-20 UPDATE 1 {}', 201);
    await remove(amcp, 1);
    await waitForRemoval(current.path);
    console.log('PASS: a retry cannot remove the reacquired snapshot generation');
});

const exitDir = join(workDir, 'exit');
let locked;
let release;
let siblingAsset;
try {
    await withPlayout({...opts, workDir: exitDir}, async ({amcp}) => {
        locked = await load(amcp, 1, 'locked-snapshot');
        const sibling = join(dirname(dirname(dirname(locked.path))), 'fixture-unrelated-cache');
        await mkdir(sibling);
        siblingAsset = join(sibling, 'untouched.txt');
        await writeFile(siblingAsset, 'independent cache');
        release = await holdWithoutDelete(locked.path);
        await remove(amcp, 1);
    });
    const surviving = await findStagedAsset(locked.path);
    assert.ok(surviving, 'Shutdown must preserve the file as long as Windows denies deletion');
    assert.equal(await readFile(siblingAsset, 'utf8'), 'independent cache');
    const log = await readFile(join(exitDir, 'server.log'), 'utf8');
    const privateCache = dirname(dirname(locked.path));
    assert.ok(log.split(/\r?\n/).some(line =>
        line.includes('Could not finish cleaning private package cache: ' + privateCache) && /\((5|32|33)\)/.test(line)),
        'Shutdown must identify the private cache and sharing error in the warning');
    console.log('PASS: shutdown finishes with a concrete warning while the file remains locked');
} finally {
    if (release) await release();
}
