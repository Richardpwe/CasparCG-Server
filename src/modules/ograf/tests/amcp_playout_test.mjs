import assert from 'node:assert/strict';
import {execFileSync, spawnSync} from 'node:child_process';
import {cp, mkdir, readFile, readdir, rename, writeFile} from 'node:fs/promises';
import {dirname, join, resolve} from 'node:path';
import {withPlayout} from '../../web/tests/playout.mjs';

const [exe, workDir, ffmpeg, exportDir] = process.argv.slice(2);
assert.ok(exe && workDir && ffmpeg && exportDir,
    'Usage: node amcp_playout_test.mjs <casparcg> <empty output directory> <ffmpeg> <Ferryman headline export directory>');

const manifests = (await readdir(exportDir)).filter(name => name.endsWith('.ograf.json'));
assert.equal(manifests.length, 1, 'Expected one exported graphic');
const manifest = JSON.parse(await readFile(join(exportDir, manifests[0]), 'utf8'));
const graphicPath = 'export/' + manifests[0];
const skip = JSON.stringify(JSON.stringify({delta: 1, skipAnimation: true}));

await withPlayout({exe, workDir, ffmpeg, videoMode: '1080p5000', async setup({template, media}) {
    await cp(resolve(exportDir), join(template, 'export'), {recursive: true});
    await writeFile(join(template, 'classic.html'), `<!doctype html>
<div style="width:300px;height:120px;background:#a030a8"></div><script>function play() {}</script>`);
    await writeFile(join(template, 'refusal.ograf.json'), JSON.stringify({
        $schema: 'https://ograf.ebu.io/v1/specification/json-schemas/graphics/schema.json',
        id: 'refusal', name: 'Refused first Play', main: 'refusal.mjs', supportsRealTime: true, supportsNonRealTime: false,
    }));
    await writeFile(join(template, 'refusal.mjs'), `export default class extends HTMLElement {
        async load() { this.style.background = '#32d54f'; }
        async playAction() { return {statusCode: 409, statusMessage: 'Fixture refused first Play'}; }
        async dispose() {}
    }`);
    execFileSync(ffmpeg, ['-v', 'error', '-f', 'lavfi', '-i', 'color=c=0x32d54f:s=320x180:r=25',
        '-t', '1', '-c:v', 'mpeg4', join(media, 'layer-safety.mp4')], {windowsHide: true});
}}, async ({amcp, capture, seenInLog}) => {
    const addExport = () => amcp(`CG 1-20 ADD 1 "${graphicPath}" 0`, 201).then(JSON.parse);
    await amcp('CG 1-10 ADD 1 classic 1');
    await capture('01-classic', pixels => pixels.magenta > 500);
    await amcp(`CG 1-10 ADD 1 "${manifest.id}" 0`, 403);
    await capture('02-classic-survives-occupied-layer', pixels => pixels.magenta > 500);

    await amcp('LOADBG 1-30 layer-safety LOOP');
    await amcp(`CG 1-30 ADD 1 "${graphicPath}" 0`, 403);
    await capture('02a-video-stays-queued', pixels => pixels.magenta > 500 && pixels.green < 10);
    await amcp('PLAY 1-30');
    await capture('02b-queued-video-plays', pixels => pixels.green > 50000);
    await amcp(`CG 1-30 ADD 1 "${graphicPath}" 0`, 403);
    await capture('02c-active-video-is-preserved', pixels => pixels.green > 50000);
    await amcp('CLEAR 1-30');

    await amcp('CG 1-20 ADD 1 refusal.ograf.json 0', 201);
    await amcp('CG 1-20 PLAY 1', 501);
    await seenInLog(/Fixture refused first Play/);
    await capture('03-rejected-play-is-hidden', pixels => pixels.magenta > 500 && pixels.green < 10);
    await amcp('CG 1-20 REMOVE 1', 201);
    await amcp('CLEAR 1-10');

    const reference = await addExport();
    assert.ok(reference.graphicInstanceId, 'Expected exported graphic to load via AMCP');
    await capture('04-export-hidden-before-play', pixels => pixels.picture < 10);
    assert.equal(JSON.parse(await amcp('CG 1-20 PLAY 1 ' + skip, 201)).statusCode, 200);
    const steady = await capture('05-export-reference', pixels => pixels.picture > 1000);
    await amcp('CG 1-20 REMOVE 1', 201);
    await capture('06-export-removed', pixels => pixels.picture < 10);
    const animated = await addExport();
    assert.notEqual(animated.graphicInstanceId, reference.graphicInstanceId);
    let completed = false;
    const play = amcp('CG 1-20 PLAY 1', 201).finally(() => { completed = true; });
    const intro = capture('07-export-during-intro', pixels =>
        !completed && pixels.picture > 100 && pixels.picture < steady.picture - 100);
    const [, response] = await Promise.all([intro, play]);
    assert.equal(JSON.parse(response).statusCode, 200);
    await capture('08-export-after-play', pixels => Math.abs(pixels.picture - steady.picture) < steady.picture * 0.1);
    await amcp('CG 1-20 REMOVE 1', 201);
    await capture('09-export-removed', pixels => pixels.picture < 10);
    console.log('Passed AMCP-only playout for', manifest.name, manifest.version);
});

if (process.platform === 'win32') {
    const policy = spawnSync('reg.exe', ['query', 'HKLM\\SYSTEM\\CurrentControlSet\\Control\\FileSystem',
        '/v', 'LongPathsEnabled'], {encoding: 'utf8', windowsHide: true});
    const mode = policy.stdout?.match(/LongPathsEnabled\s+REG_DWORD\s+(\S+)/)?.[1];
    console.log('Windows LongPathsEnabled:', mode ?? 'not configured');

    // Keep the config, logs and PRINT files short. The snapshot destination
    // beneath data must exceed MAX_PATH even when the caller uses C:\temp.
    const maxPath = 260;
    let deepWork = join(resolve(workDir), 'windows-long-path');
    const snapshotAsset = base => join(base, 'data', 'ograf-runtime', 'packages',
        '0'.repeat(36), '0'.repeat(36), manifest.main);
    while (snapshotAsset(deepWork).length < maxPath + 10) deepWork = join(deepWork, 'Produktion');
    const template = join(deepWork, 'template');
    const original = join(template, 'export');
    let deepSource = 'Grafik für Köln';
    while (join(template, deepSource, manifest.main).length < maxPath + 10) {
        deepSource += '/Untertitel';
    }

    await withPlayout({exe, workDir: deepWork, ffmpeg, videoMode: '1080p5000', async setup() {
        await cp(resolve(exportDir), original, {recursive: true});
    }}, async ({amcp, capture}) => {
        async function render(manifestPath, label, checkPicture) {
            const added = JSON.parse(await amcp(`CG 1-20 ADD 1 "${manifestPath}" 0`, 201));
            assert.equal(added.statusCode, 200);
            assert.ok(added.graphicInstanceId);
            await capture(label + '-hidden', pixels => pixels.picture < 10);
            assert.equal(JSON.parse(await amcp('CG 1-20 PLAY 1 ' + skip, 201)).statusCode, 200);
            await capture(label + '-on-air', checkPicture);
            await amcp('CG 1-20 REMOVE 1', 201);
            await capture(label + '-removed', pixels => pixels.picture < 10);
        }

        console.log('Legacy snapshot entry path length:', snapshotAsset(deepWork).length);
        const headlineVisible = pixels => pixels.picture > 1000;
        await render('export/' + manifests[0], '01-long-destination', headlineVisible);
        // Moving the fixture preserves every exported byte and keeps exactly
        // one manifest with this graphic ID in the template directory.
        const destination = join(template, deepSource);
        await mkdir(dirname(destination), {recursive: true});
        await rename(original, destination);
        console.log('Export source entry path length:', join(destination, manifest.main).length);
        const alternateDirectorySpelling = deepSource.replace('Köln', 'KÖLN');
        await render(alternateDirectorySpelling + '/' + manifests[0], '02-long-source-and-destination', headlineVisible);

        // These paths exceed MAX_PATH inside the package alone. Shortening a
        // temporary root cannot make a missing browser subresource pass.
        const probe = join(template, 'asset-probe');
        let nested = 'Bühne';
        while (nested.length <= maxPath) nested += '/Bilder und Untertitel';
        await mkdir(join(probe, nested), {recursive: true});
        await writeFile(join(probe, 'Bühne.ograf.json'), JSON.stringify({
            $schema: 'https://ograf.ebu.io/v1/specification/json-schemas/graphics/schema.json',
            id: 'long-path-probe', name: 'Long path browser probe', main: 'entry.mjs',
            supportsRealTime: true, supportsNonRealTime: false,
        }));
        await writeFile(join(probe, 'entry.mjs'), `import {imageURL} from './${nested}/mÓDUL.mjs';
export default class extends HTMLElement {
    async load() {
        const partial = await fetch(imageURL, {headers: {Range: 'bytes=1-3'}});
        if (partial.status !== 206 || await partial.text() !== 'svg') throw new Error('Could not read the asset byte range');
        const image = new Image();
        image.src = imageURL;
        await image.decode();
        this.append(image);
    }
    async playAction() {}
    async dispose() {}
}`);
        await writeFile(join(probe, nested, 'Módul.mjs'),
            "export const imageURL = new URL('./grünes%20Bild%23%252F%2B.svg?frame=1#paint', import.meta.url).href;");
        await writeFile(join(probe, nested, 'Grünes Bild#%2F+.svg'),
            '<svg xmlns="http://www.w3.org/2000/svg" width="480" height="240"><rect width="480" height="240" fill="#32d54f"/></svg>');
        await render('asset-probe/BÜHNE.OGRAF.JSON', '03-deep-import-and-image', pixels => pixels.green > 2000);
    });
}
