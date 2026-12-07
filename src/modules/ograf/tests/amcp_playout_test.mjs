import assert from 'node:assert/strict';
import {execFileSync} from 'node:child_process';
import {cp, readFile, readdir, writeFile} from 'node:fs/promises';
import {join, resolve} from 'node:path';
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
