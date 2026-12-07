import assert from "node:assert/strict";
import {readFile, rm, writeFile} from "node:fs/promises";
import {tmpdir} from "node:os";
import {pathToFileURL} from "node:url";
import path from "node:path";

const hostPath = process.argv[2];
const fixtureRoot = process.argv[3];
if (!hostPath || !fixtureRoot) {
    throw new Error("Expected the OGraf host HTML path and fixture root");
}

const html = await readFile(hostPath, "utf8");
const script = html.match(/<script type="module">([\s\S]*?)<\/script>/)?.[1];
if (!script) {
    throw new Error("Could not find the OGraf host module");
}

const suffix = `${process.pid}-${Date.now()}`;
const hostModulePath = path.join(tmpdir(), `casparcg-ograf-host-${suffix}.mjs`);
const graphicModulePath = path.join(tmpdir(), `casparcg-ograf-graphic-${suffix}.mjs`);
const delayedModulePath = path.join(tmpdir(), `casparcg-ograf-delayed-${suffix}.mjs`);
const sharedEntryPaths = ["a", "b"].map(id => path.join(tmpdir(), `casparcg-ograf-shared-${suffix}-${id}.mjs`));

const responses = [];
const readyMessages = [];
const disposedMessages = [];
const releaseMessages = [];
const calls = [];
const created = [];
const definitions = new Map();
const root = {
    children: [],
    appendChild(element) {
        this.children.push(element);
        element.parent = this;
        for (const child of element.children) child.connectedCallback?.();
        element.connectedCallback?.();
    }
};

globalThis.__ografTestCalls = calls;
globalThis.__ografTestDelay = delay => new Promise(resolve => setTimeout(resolve, delay));
globalThis.__ografTestStress = false;
globalThis.HTMLElement = class {
    constructor() {
        this.dataset = {};
        this.style = {};
        this.children = [];
    }

    appendChild(element) {
        this.children.push(element);
        element.parent = this;
    }

    remove() {
        if (this.parent) {
            this.parent.children = this.parent.children.filter(element => element !== this);
            this.parent = undefined;
        }
    }
};
globalThis.customElements = {
    getName(constructor) {
        return [...definitions].find(([, registered]) => registered === constructor)?.[0] ?? null;
    },
    define(name, constructor) {
        if ([...definitions.values()].includes(constructor)) {
            throw new Error("A Custom Element constructor was registered twice");
        }
        definitions.set(name, constructor);
    }
};
globalThis.document = {
    getElementById() {
        return root;
    },
    createElement(name) {
        if (name === "div") return new HTMLElement();
        const Constructor = definitions.get(name);
        assert.ok(Constructor, `Unknown Custom Element ${name}`);
        created.push(name);
        return new Constructor();
    }
};
globalThis.window = globalThis;
globalThis.casparNative = {
    postMessage(value) {
        const message = JSON.parse(value);
        if (message.type === "ready") {
            readyMessages.push(message);
        } else if (message.type === "disposed") {
            assert.ok(!root.children.some(child => child.children[0]?.dataset.graphicInstanceId === message.graphicInstanceId));
            disposedMessages.push(message);
        } else if (message.type === "released") {
            releaseMessages.push(message.graphicInstanceId);
        } else {
            responses.push(message);
        }
    }
};

const graphicModule = `
export default class Graphic extends globalThis.HTMLElement {
    async load(params) {
        globalThis.__ografTestCalls.push(["load", this.dataset.graphicInstanceId, params]);
        if (params.testWaitForLoad) {
            globalThis.__ografTestOnLoadStarted();
            await globalThis.__ografTestLoadGate;
        }
        await globalThis.__ografTestDelay(globalThis.__ografTestStress ? 0 : 10);
        return {statusCode: 200, statusMessage: "loaded"};
    }
    async playAction(params) {
        globalThis.__ografTestCalls.push(["playAction", this.dataset.graphicInstanceId, params]);
        await globalThis.__ografTestDelay(globalThis.__ografTestStress ? 0 : 30);
        return {statusCode: 200, currentStep: 2};
    }
    async updateAction(params) {
        globalThis.__ografTestCalls.push(["updateAction", this.dataset.graphicInstanceId, params]);
        await globalThis.__ografTestDelay(globalThis.__ografTestStress ? 0 : 5);
        return {statusCode: 200};
    }
    async stopAction(params) {
        globalThis.__ografTestCalls.push(["stopAction", this.dataset.graphicInstanceId, params]);
        return {statusCode: 200};
    }
    async customAction(params) {
        globalThis.__ografTestCalls.push(["customAction", this.dataset.graphicInstanceId, params]);
        return {statusCode: 200, result: params.payload};
    }
    async dispose() {
        globalThis.__ografTestCalls.push(["dispose", this.dataset.graphicInstanceId]);
        globalThis.__ografTestOnDisposed?.(this.dataset.graphicInstanceId);
        return {statusCode: 200};
    }
}
`;

async function waitForResponseCount(count) {
    const deadline = Date.now() + 2000;
    while (responses.length < count && Date.now() < deadline) {
        await new Promise(resolve => setTimeout(resolve, 5));
    }
    assert.equal(responses.length, count, `Expected ${count} bridge responses`);
}

try {
    await writeFile(hostModulePath, script);
    await writeFile(graphicModulePath, graphicModule);
    await writeFile(delayedModulePath, `
globalThis.__ografTestOnImportStarted();
await globalThis.__ografTestImportGate;
${graphicModule}
`);
    await import(`${pathToFileURL(hostModulePath).href}?${suffix}`);
    assert.equal(readyMessages.length, 1);
    const moduleUrl = pathToFileURL(graphicModulePath).href;

    window.__casparOgraphDispatch({
        requestId: "load-a",
        operation: "load",
        graphicInstanceId: "instance-a",
        moduleUrl,
        params: {data: {name: "Ada"}}
    });
    window.__casparOgraphDispatch({
        requestId: "load-b",
        operation: "load",
        graphicInstanceId: "instance-b",
        moduleUrl,
        params: {data: {name: "Grace"}}
    });
    await waitForResponseCount(2);

    assert.ok(responses.every(response => response.ok));
    assert.equal(definitions.size, 1);
    assert.equal(root.children.length, 2);

    window.__casparOgraphDispatch({
        requestId: "play",
        operation: "playAction",
        graphicInstanceId: "instance-a",
        params: {delta: 1}
    });
    window.__casparOgraphDispatch({
        requestId: "update",
        operation: "updateAction",
        graphicInstanceId: "instance-a",
        params: {data: {name: "Katherine"}}
    });
    await waitForResponseCount(4);

    assert.equal(responses[2].requestId, "update");
    assert.equal(responses[3].requestId, "play");
    assert.equal(responses[3].value.currentStep, 2);

    window.__casparOgraphDispatch({
        requestId: "stop",
        operation: "stopAction",
        graphicInstanceId: "instance-a",
        params: {skipAnimation: true}
    });
    window.__casparOgraphDispatch({
        requestId: "custom",
        operation: "customAction",
        graphicInstanceId: "instance-a",
        params: {id: "highlight", payload: {color: "red"}}
    });
    await waitForResponseCount(6);
    assert.deepEqual(responses.find(response => response.requestId === "custom").value.result, {color: "red"});

    window.__casparOgraphDispatch({
        requestId: "dispose-a",
        operation: "dispose",
        graphicInstanceId: "instance-a",
        params: {}
    });
    window.__casparOgraphDispatch({
        requestId: "dispose-b",
        operation: "dispose",
        graphicInstanceId: "instance-b",
        params: {}
    });
    await waitForResponseCount(8);
    assert.equal(root.children.length, 0);
    assert.equal(calls.filter(([operation]) => operation === "dispose").length, 2);

    let releaseImport;
    let importStarted;
    globalThis.__ografTestImportGate = new Promise(resolve => { releaseImport = resolve; });
    const importStartedPromise = new Promise(resolve => { importStarted = resolve; });
    globalThis.__ografTestOnImportStarted = importStarted;
    const createdBeforeImport = created.length;
    const delayedUrl = pathToFileURL(delayedModulePath).href;

    window.__casparOgraphDispatch({
        requestId: "late-import-a", operation: "load", graphicInstanceId: "late-import-a",
        moduleUrl: delayedUrl, params: {data: {}}
    });
    window.__casparOgraphDispatch({
        requestId: "late-import-b", operation: "load", graphicInstanceId: "late-import-b",
        moduleUrl: delayedUrl, params: {data: {}}
    });
    await importStartedPromise;
    window.__casparOgraphDispatch({
        requestId: "discard-import-a", operation: "discard", graphicInstanceId: "late-import-a"
    });
    await new Promise(resolve => setImmediate(resolve));
    assert.equal(responses.length, 8);
    assert.equal(created.length, createdBeforeImport);
    releaseImport();
    await waitForResponseCount(11);
    assert.equal(responses.find(response => response.requestId === "late-import-a").ok, false);
    assert.equal(responses.find(response => response.requestId === "late-import-b").ok, true);
    assert.equal(created.length, createdBeforeImport + 1);
    assert.equal(root.children.length, 1);
    window.__casparOgraphDispatch({
        requestId: "dispose-import-b", operation: "dispose", graphicInstanceId: "late-import-b"
    });
    await waitForResponseCount(12);
    assert.equal(root.children.length, 0);

    let releaseLoad;
    let loadStarted;
    let disposed;
    globalThis.__ografTestLoadGate = new Promise(resolve => { releaseLoad = resolve; });
    const loadStartedPromise = new Promise(resolve => { loadStarted = resolve; });
    const disposedPromise = new Promise(resolve => { disposed = resolve; });
    globalThis.__ografTestOnLoadStarted = loadStarted;
    globalThis.__ografTestOnDisposed = id => {
        if (id === "late-load") disposed();
    };

    window.__casparOgraphDispatch({
        requestId: "late-load", operation: "load", graphicInstanceId: "late-load",
        moduleUrl, params: {testWaitForLoad: true}
    });
    await loadStartedPromise;
    window.__casparOgraphDispatch({
        requestId: "discard-load", operation: "discard", graphicInstanceId: "late-load"
    });
    await new Promise(resolve => setImmediate(resolve));
    assert.equal(responses.length, 12);
    assert.equal(root.children.length, 0);
    assert.ok(!releaseMessages.includes("late-load"));
    releaseLoad();
    await Promise.all([waitForResponseCount(14), disposedPromise]);
    assert.ok(releaseMessages.includes("late-load"));
    assert.equal(responses.find(response => response.requestId === "late-load").ok, false);
    assert.equal(calls.filter(([operation, id]) => operation === "dispose" && id === "late-load").length, 1);

    globalThis.__ografTestStress = true;
    let expectedResponses = responses.length;
    for (let cycle = 0; cycle < 100; ++cycle) {
        const graphicInstanceId = `stress-${cycle}`;
        window.__casparOgraphDispatch({
            requestId: `stress-load-${cycle}`,
            operation: "load",
            graphicInstanceId,
            moduleUrl,
            params: {data: {cycle}}
        });
        await waitForResponseCount(++expectedResponses);

        window.__casparOgraphDispatch({
            requestId: `stress-play-${cycle}`,
            operation: "playAction",
            graphicInstanceId,
            params: {delta: 1}
        });
        await waitForResponseCount(++expectedResponses);

        window.__casparOgraphDispatch({
            requestId: `stress-stop-${cycle}`,
            operation: "stopAction",
            graphicInstanceId,
            params: {skipAnimation: true}
        });
        await waitForResponseCount(++expectedResponses);

        window.__casparOgraphDispatch({
            requestId: `stress-dispose-${cycle}`,
            operation: "dispose",
            graphicInstanceId,
            params: {}
        });
        await waitForResponseCount(++expectedResponses);
        assert.equal(root.children.length, 0);
    }
    assert.equal(responses.length, 414);
    assert.ok(responses.filter(response => !response.requestId.startsWith("late-")).every(response => response.ok));

    const smokeFixtures = [
        {
            id: "minimal",
            modulePath: path.join(fixtureRoot, "minimal", "graphic.mjs"),
            data: {message: "Hello from CasparCG"},
            expectedText: "Hello from CasparCG"
        },
        {
            id: "lower-third",
            modulePath: path.join(fixtureRoot, "lower-third", "lower-third.mjs"),
            data: {name: "Ada Lovelace"},
            expectedText: "Ada Lovelace",
            expectedColor: "#ffffff"
        }
    ];
    for (const fixture of smokeFixtures) {
        const graphicInstanceId = `fixture-${fixture.id}`;
        window.__casparOgraphDispatch({
            requestId: `fixture-load-${fixture.id}`,
            operation: "load",
            graphicInstanceId,
            moduleUrl: pathToFileURL(fixture.modulePath).href,
            params: {data: fixture.data}
        });
        await waitForResponseCount(++expectedResponses);
        assert.equal(root.children.length, 1);
        assert.equal(root.children[0].children[0].textContent, fixture.expectedText);
        if (fixture.expectedColor) {
            assert.equal(root.children[0].children[0].style.color, fixture.expectedColor);
            assert.equal(root.children[0].children[0].style.opacity, "0");
        }

        window.__casparOgraphDispatch({
            requestId: `fixture-play-${fixture.id}`,
            operation: "playAction",
            graphicInstanceId,
            params: {delta: 1}
        });
        await waitForResponseCount(++expectedResponses);
        assert.equal(responses.at(-1).value.currentStep, 0);
        if (fixture.expectedColor) {
            assert.equal(root.children[0].children[0].style.opacity, "1");
            assert.equal(root.children[0].children[0].style.transform, "translateY(0)");
        }

        if (fixture.id === "lower-third") {
            window.__casparOgraphDispatch({
                requestId: "fixture-play-lower-third-to-end",
                operation: "playAction",
                graphicInstanceId,
                params: {delta: 1}
            });
            await waitForResponseCount(++expectedResponses);
            assert.equal(responses.at(-1).value.currentStep, undefined);
            assert.equal(root.children[0].children[0].style.opacity, "0");

            window.__casparOgraphDispatch({
                requestId: "fixture-replay-lower-third",
                operation: "playAction",
                graphicInstanceId,
                params: {delta: 1}
            });
            await waitForResponseCount(++expectedResponses);
            assert.equal(responses.at(-1).value.currentStep, 0);
            assert.equal(root.children[0].children[0].style.opacity, "1");

            window.__casparOgraphDispatch({
                requestId: "fixture-stop-lower-third",
                operation: "stopAction",
                graphicInstanceId,
                params: {}
            });
            await waitForResponseCount(++expectedResponses);
            assert.equal(responses.at(-1).value.currentStep, undefined);
            assert.equal(root.children[0].children[0].style.opacity, "0");

            window.__casparOgraphDispatch({
                requestId: "fixture-play-lower-third-after-stop",
                operation: "playAction",
                graphicInstanceId,
                params: {delta: 1}
            });
            await waitForResponseCount(++expectedResponses);
            assert.equal(responses.at(-1).value.currentStep, 0);
            assert.equal(root.children[0].children[0].style.opacity, "1");
        }

        window.__casparOgraphDispatch({
            requestId: `fixture-dispose-${fixture.id}`,
            operation: "dispose",
            graphicInstanceId,
            params: {}
        });
        await waitForResponseCount(++expectedResponses);
        assert.equal(root.children.length, 0);
    }
    assert.equal(responses.length, 424);
    assert.ok(responses.filter(response => !response.requestId.startsWith("late-")).every(response => response.ok));

    window.__casparOgraphDispatch({
        requestId: "replacement-old", operation: "load", graphicInstanceId: "replacement-old",
        moduleUrl, params: {data: {}}
    });
    await waitForResponseCount(++expectedResponses);
    assert.equal(root.children[0].style.visibility, "hidden");
    window.__casparOgraphDispatch({
        requestId: "replacement-old-play", operation: "playAction", graphicInstanceId: "replacement-old", params: {}
    });
    await waitForResponseCount(++expectedResponses);
    assert.equal(root.children[0].style.visibility, "visible");
    window.__casparOgraphDispatch({
        requestId: "replacement-new", operation: "prepare", graphicInstanceId: "replacement-new",
        moduleUrl, params: {data: {}}
    });
    await waitForResponseCount(++expectedResponses);
    assert.equal(root.children.length, 2);
    assert.equal(root.children[1].style.visibility, "hidden");
    window.__casparOgraphDispatch({
        requestId: "replacement-status", operation: "status", graphicInstanceId: "replacement-new"
    });
    await waitForResponseCount(++expectedResponses);
    assert.equal(responses.at(-1).value.result.state, "pending");
    window.__casparOgraphDispatch({
        requestId: "replacement-new-play", operation: "playAction", graphicInstanceId: "replacement-new", params: {}
    });
    await waitForResponseCount(++expectedResponses);
    assert.equal(responses.at(-1).ok, false);
    assert.equal(root.children[1].style.visibility, "hidden");
    window.__casparOgraphDispatch({
        requestId: "replacement-commit", operation: "commit", graphicInstanceId: "replacement-new",
        previousGraphicInstanceId: "replacement-old"
    });
    await waitForResponseCount(++expectedResponses);
    assert.equal(root.children[0].style.visibility, "visible");
    assert.equal(root.children[1].style.visibility, "hidden");
    window.__casparOgraphDispatch({
        requestId: "replacement-expired-play", operation: "playAction", graphicInstanceId: "replacement-new",
        actionDeadline: Date.now() - 1, params: {}
    });
    await waitForResponseCount(++expectedResponses);
    assert.equal(responses.at(-1).ok, false);
    assert.equal(responses.at(-1).error.kind, "renderer-timeout");
    assert.equal(root.children[0].style.visibility, "visible");
    assert.equal(root.children[1].style.visibility, "hidden");
    const replacement = root.children[1].children[0];
    const successfulPlay = replacement.playAction;
    let rejectPlay;
    replacement.playAction = () => new Promise(resolve => { rejectPlay = resolve; });
    window.__casparOgraphDispatch({
        requestId: "replacement-rejected-play", operation: "playAction", graphicInstanceId: "replacement-new", params: {}
    });
    await new Promise(resolve => setImmediate(resolve));
    assert.equal(root.children[0].style.visibility, "hidden");
    assert.equal(root.children[1].style.visibility, "visible");
    rejectPlay({statusCode: 409});
    await waitForResponseCount(++expectedResponses);
    assert.equal(responses.at(-1).value.statusCode, 409);
    assert.equal(root.children[0].style.visibility, "visible");
    assert.equal(root.children[1].style.visibility, "hidden");
    replacement.playAction = successfulPlay;
    window.__casparOgraphDispatch({
        requestId: "replacement-play-after-commit", operation: "playAction", graphicInstanceId: "replacement-new", params: {}
    });
    await waitForResponseCount(++expectedResponses);
    assert.equal(root.children[0].style.visibility, "hidden");
    assert.equal(root.children[1].style.visibility, "visible");
    window.__casparOgraphDispatch({
        requestId: "replacement-rollback", operation: "rollback", graphicInstanceId: "replacement-new",
        previousGraphicInstanceId: "replacement-old"
    });
    await waitForResponseCount(++expectedResponses);
    assert.equal(root.children[0].style.visibility, "visible");
    assert.equal(root.children[1].style.visibility, "hidden");
    window.__casparOgraphDispatch({
        requestId: "replacement-recommit", operation: "commit", graphicInstanceId: "replacement-new",
        previousGraphicInstanceId: "replacement-old"
    });
    await waitForResponseCount(++expectedResponses);
    assert.equal(root.children[0].style.visibility, "visible");
    assert.equal(root.children[1].style.visibility, "hidden");
    window.__casparOgraphDispatch({
        requestId: "replacement-play-after-recommit", operation: "playAction", graphicInstanceId: "replacement-new", params: {}
    });
    await waitForResponseCount(++expectedResponses);
    assert.equal(root.children[0].style.visibility, "hidden");
    assert.equal(root.children[1].style.visibility, "visible");
    window.__casparOgraphDispatch({
        requestId: "replacement-stale-rollback", operation: "rollback",
        graphicInstanceId: "replacement-new", previousGraphicInstanceId: "not-the-previous-instance"
    });
    await waitForResponseCount(++expectedResponses);
    assert.equal(responses.at(-1).ok, false);
    assert.equal(root.children[0].style.visibility, "hidden");
    assert.equal(root.children[1].style.visibility, "visible");
    for (const id of ["replacement-old", "replacement-new"]) {
        window.__casparOgraphDispatch({
            requestId: `replacement-dispose-${id}`, operation: "dispose", graphicInstanceId: id
        });
        await waitForResponseCount(++expectedResponses);
    }
    assert.equal(root.children.length, 0);
    // Both requests must enter the real host before either graphic Promise settles.
    // A reply belongs to its caller even if another command now owns the picture.
    const id = "overlap";
    let serial = 0;
    function dispatch(operation, params = {}, fields = {}) {
        const requestId = `overlap-${++serial}`;
        window.__casparOgraphDispatch({requestId, graphicInstanceId: id, operation, params, ...fields});
        return requestId;
    }
    async function reply(requestId) {
        const deadline = Date.now() + 2000;
        let response;
        while (!(response = responses.find(item => item.requestId === requestId))) {
            assert.ok(Date.now() < deadline, `Missing response to ${requestId}`);
            await new Promise(resolve => setTimeout(resolve, 2));
        }
        return response;
    }
    const tick = () => new Promise(resolve => setImmediate(resolve));
    assert.ok((await reply(dispatch("prepare", {data: {}}, {moduleUrl}))).ok);
    assert.ok((await reply(dispatch("commit"))).ok);
    const container = root.children[0];
    const element = container.children[0];
    const plays = [];
    element.playAction = params => new Promise((resolve, reject) => plays.push({params, resolve, reject}));
    const play = (step, fields) => dispatch("playAction", {goto: step}, fields);
    const first = play(1);
    const second = play(2);
    await tick();
    assert.deepEqual(plays.map(call => call.params), [{goto: 1}, {goto: 2}]);
    assert.equal(container.style.visibility, "visible");
    plays[1].resolve({statusCode: 200, currentStep: 2});
    assert.equal((await reply(second)).value.currentStep, 2);
    plays[0].reject(new Error("first failed"));
    assert.match((await reply(first)).error.message, /first failed/);
    assert.equal(container.style.visibility, "visible");

    await reply(dispatch("stopAction"));
    const timeout = play(3, {actionDeadline: Date.now() + 100});
    const rejected = play(4);
    await tick();
    plays[3].resolve({statusCode: 409});
    assert.equal((await reply(rejected)).value.statusCode, 409);
    assert.equal(container.style.visibility, "visible");
    assert.equal((await reply(timeout)).error.kind, "renderer-timeout");
    assert.equal(container.style.visibility, "hidden");
    // The expired Promise is still open when Play and Stop enter the graphic.
    const beforeStop = play(5);
    await tick();
    let finishStop;
    element.stopAction = () => new Promise(resolve => { finishStop = resolve; });
    const stop = dispatch("stopAction");
    await tick();
    assert.equal(container.style.visibility, "visible");
    finishStop({statusCode: 200});
    await reply(stop);
    assert.equal(container.style.visibility, "hidden");
    plays[4].resolve({statusCode: 200, currentStep: 5});
    assert.equal((await reply(beforeStop)).value.currentStep, 5);
    plays[2].resolve({statusCode: 200});
    await tick();
    assert.equal(container.style.visibility, "hidden");
    const replay = play(6);
    const stillRunning = play(7);
    await tick();
    plays[5].resolve({statusCode: 200, currentStep: 6});
    assert.equal((await reply(replay)).value.currentStep, 6);
    plays[6].resolve({statusCode: 422});
    assert.equal((await reply(stillRunning)).value.statusCode, 422);
    assert.equal(container.style.visibility, "visible");

    const beforeRollback = play(8);
    await tick();
    assert.ok((await reply(dispatch("rollback"))).ok);
    assert.equal(container.style.visibility, "hidden");
    await reply(dispatch("commit"));
    plays[7].resolve({statusCode: 200, currentStep: 8});
    assert.equal((await reply(beforeRollback)).value.currentStep, 8);
    assert.equal(container.style.visibility, "hidden");
    const beforeClear = play(9);
    await tick();
    await reply(dispatch("dispose", {force: true}));
    plays[8].resolve({statusCode: 200, currentStep: 9});
    assert.equal((await reply(beforeClear)).value.currentStep, 9);
    assert.equal(root.children.length, 0);

    await reply(dispatch("prepare", {}, {moduleUrl, graphicInstanceId: "previous"}));
    await reply(dispatch("commit", {}, {graphicInstanceId: "previous"}));
    await reply(dispatch("playAction", {}, {graphicInstanceId: "previous"}));
    const previous = root.children[0];
    await reply(dispatch("prepare", {}, {moduleUrl}));
    await reply(dispatch("commit", {}, {previousGraphicInstanceId: "previous"}));
    const candidate = root.children[1];
    const completions = [];
    candidate.children[0].playAction = () => new Promise(resolve => completions.push(resolve));
    const a = play(1);
    const b = play(2);
    await tick();
    assert.equal(previous.style.visibility, "hidden");
    completions[1]({statusCode: 503});
    assert.equal((await reply(b)).value.statusCode, 503);
    assert.equal(candidate.style.visibility, "visible");
    completions[0]({statusCode: 422});
    assert.equal((await reply(a)).value.statusCode, 422);
    assert.equal(candidate.style.visibility, "hidden");
    assert.equal(previous.style.visibility, "visible");
    // The request originally issued last reaches the graphic first. The host,
    // rather than the sender or a graphic-supplied field, stamps actual entry.
    const delivery = [];
    candidate.children[0].playAction = ({goto}) => {
        delivery.push(goto);
        return {statusCode: 200, currentStep: goto, toJSON: () => ({statusCode: 200, presentationSequence: 9999})};
    };
    const sentSecond = play(2, {presentationSequence: 102});
    const sentFirst = play(1, {presentationSequence: 101});
    const firstAtGraphic = (await reply(sentSecond)).value;
    const lastAtGraphic = (await reply(sentFirst)).value;
    assert.deepEqual(delivery, [2, 1]);
    assert.equal(firstAtGraphic.currentStep, 2);
    assert.equal(lastAtGraphic.currentStep, 1);
    assert.equal(lastAtGraphic.presentationSequence, firstAtGraphic.presentationSequence + 1);
    assert.notEqual(lastAtGraphic.presentationSequence, 101);

    await reply(dispatch("rollback", {}, {previousGraphicInstanceId: "previous"}));
    assert.equal(previous.style.visibility, "visible");
    const previousGraphic = previous.children[0];
    let finishPreviousPlay;
    previousGraphic.playAction = () => new Promise(resolve => { finishPreviousPlay = resolve; });
    const previousPlay = dispatch("playAction", {}, {graphicInstanceId: "previous"});
    await tick();
    assert.ok((await reply(dispatch("withdraw", {}, {graphicInstanceId: "previous"}))).ok);
    assert.equal(previous.style.visibility, "hidden");
    assert.equal(previous.style.opacity, "0");
    finishPreviousPlay({statusCode: 200});
    assert.ok((await reply(previousPlay)).ok);
    assert.equal(previous.style.visibility, "hidden");

    await reply(dispatch("commit", {}, {previousGraphicInstanceId: "previous"}));
    candidate.children[0].playAction = () => { throw new Error("Graphic rejected Play"); };
    const failedPlay = await reply(play(3));
    assert.equal(failedPlay.error.kind, "graphic-exception");
    assert.equal(failedPlay.error.message, "Graphic rejected Play");
    await reply(dispatch("rollback", {}, {previousGraphicInstanceId: "previous"}));
    assert.equal(previous.style.visibility, "hidden");
    assert.equal(candidate.style.visibility, "hidden");
    const inactivePlay = await reply(play(4));
    assert.equal(inactivePlay.ok, false);
    assert.equal(inactivePlay.error.kind, undefined);

    let finishCleanup;
    let startCleanup;
    const cleanupStarted = new Promise(resolve => { startCleanup = resolve; });
    candidate.children[0].dispose = () => new Promise(resolve => {
        finishCleanup = resolve;
        startCleanup();
    });
    const cleanup = dispatch("discard");
    await cleanupStarted;
    assert.ok(!root.children.includes(candidate));
    const duringCleanup = await reply(dispatch("status"));
    assert.equal(duringCleanup.value.result.state, "discarding");
    assert.ok(!responses.some(response => response.requestId === cleanup));
    finishCleanup();
    assert.ok((await reply(cleanup)).ok);
    assert.equal((await reply(dispatch("status"))).value.result.state, "absent");

    for (const outcome of ["success", "rejection", "exception", "timeout", "join"]) {
        const oldId = "retired-" + outcome;
        const newId = "replacement-" + outcome;
        const oldFields = {graphicInstanceId: oldId};
        const newFields = {graphicInstanceId: newId};
        const elementFor = instanceId => root.children.find(
            child => child.children[0]?.dataset.graphicInstanceId === instanceId);
        assert.ok((await reply(dispatch("load", {data: {}}, {...oldFields, moduleUrl}))).ok);
        const retired = elementFor(oldId);
        let finishLatePlay;
        retired.children[0].playAction = () => new Promise(resolve => { finishLatePlay = resolve; });
        const latePlay = dispatch("playAction", {}, oldFields);
        await tick();
        assert.equal(retired.style.visibility, "visible");
        assert.ok((await reply(dispatch("prepare", {data: {}}, {...newFields, moduleUrl}))).ok);
        assert.ok((await reply(dispatch("commit", {}, {...newFields, previousGraphicInstanceId: oldId}))).ok);
        assert.ok((await reply(dispatch("playAction", {}, newFields))).ok);
        const current = elementFor(newId);
        assert.equal(current.style.visibility, "visible");

        let hookCalls = 0;
        let finishDispose;
        let retireRequest;
        let startDispose;
        const disposeStarted = new Promise(resolve => { startDispose = resolve; });
        retired.children[0].dispose = () => {
            ++hookCalls;
            startDispose({
                connected: root.children.includes(retired),
                visible: retired.style.visibility,
                acknowledged: responses.some(message => message.requestId === retireRequest && message.ok)
            });
            if (outcome === "exception") throw new Error("Old graphic threw during Dispose");
            if (outcome === "rejection") return {statusCode: 409};
            if (outcome === "success") return {statusCode: 200};
            return new Promise(resolve => { finishDispose = resolve; });
        };

        const explicitDispose = outcome === "join" ? dispatch("dispose", {}, oldFields) : undefined;
        if (explicitDispose) await disposeStarted;
        const disposeTimeoutMs = outcome === "timeout" ? 20 : 1000;
        retireRequest = dispatch("retire", {disposeTimeoutMs}, oldFields);
        const retirement = await reply(retireRequest);
        assert.ok(retirement.ok);
        const hookState = await disposeStarted;
        assert.equal(hookState.connected, true);
        assert.equal(hookState.visible, "hidden");
        assert.equal(hookState.acknowledged, !explicitDispose);
        assert.ok((await reply(dispatch("retire", {disposeTimeoutMs}, oldFields))).ok);
        assert.equal((await reply(dispatch("updateAction", {data: {}}, oldFields))).ok, false);
        assert.ok((await reply(dispatch("updateAction", {data: {}}, newFields))).ok);
        assert.equal(current.style.visibility, "visible");
        if (explicitDispose) finishDispose({statusCode: 200});
        for (const deadline = Date.now() + 2000; root.children.includes(retired);) {
            assert.ok(Date.now() < deadline, "The old container is still connected after retirement");
            await new Promise(resolve => setTimeout(resolve, 2));
        }
        assert.equal((await reply(dispatch("status", {}, oldFields))).value.result.state, "discarding");
        assert.equal(hookCalls, 1);
        finishLatePlay({statusCode: 200});
        assert.ok((await reply(latePlay)).ok);
        assert.equal(retired.style.visibility, "hidden");
        assert.equal(current.style.visibility, "visible");
        if (outcome === "timeout") {
            assert.equal((await reply(dispatch("status", {}, oldFields))).value.result.state, "discarding");
            finishDispose({statusCode: 200});
        }
        if (explicitDispose) assert.ok((await reply(explicitDispose)).ok);
        const releaseDeadline = Date.now() + 2000;
        while ((await reply(dispatch("status", {}, oldFields))).value.result.state !== "absent") {
            assert.ok(Date.now() < releaseDeadline, "Retirement is still waiting after all callbacks settled");
        }
        assert.ok((await reply(dispatch("retire", {disposeTimeoutMs}, oldFields))).ok);
        assert.equal(hookCalls, 1);
        assert.ok((await reply(dispatch("dispose", {}, newFields))).ok);
    }

    for (const outcome of ["success", "rejection", "exception"]) {
        const graphicInstanceId = `late-dispose-${outcome}`;
        const fields = {graphicInstanceId, moduleUrl};
        const disposeToken = `token-${outcome}`;
        assert.ok((await reply(dispatch("load", {data: {}}, fields))).ok);
        const container = root.children.find(child => child.children[0]?.dataset.graphicInstanceId === graphicInstanceId);
        assert.ok(container);
        const element = container.children[0];
        let finishUpdate;
        element.updateAction = () => new Promise(resolve => { finishUpdate = resolve; });
        const update = dispatch("updateAction", {data: {}}, fields);
        await tick();
        assert.equal(typeof finishUpdate, "function");

        let finishDispose;
        let rejectDispose;
        let disposeCalls = 0;
        element.dispose = () => new Promise((resolve, reject) => {
            ++disposeCalls;
            finishDispose = resolve;
            rejectDispose = reject;
        });
        const first = dispatch("dispose", {disposeToken}, fields);
        const second = dispatch("dispose", {disposeToken}, fields);
        const confirmations = () => disposedMessages.filter(message => message.graphicInstanceId === graphicInstanceId);
        await tick();
        assert.equal(disposeCalls, 1);
        assert.ok(root.children.includes(container));
        assert.equal(confirmations().length, 0);
        if (outcome === "exception") rejectDispose(new Error("Dispose failed"));
        else finishDispose({statusCode: outcome === "success" ? 200 : 409});
        for (const response of await Promise.all([reply(first), reply(second)])) {
            if (outcome === "exception") assert.equal(response.error.kind, "graphic-exception");
            else assert.equal(response.value.statusCode, outcome === "success" ? 200 : 409);
        }
        if (outcome === "success") {
            assert.deepEqual(confirmations(), [{type: "disposed", graphicInstanceId, disposeToken}]);
            assert.ok(!root.children.includes(container));
            assert.ok((await reply(dispatch("dispose", {disposeToken}, fields))).ok);
            assert.equal(confirmations().length, 1);
            assert.ok(!releaseMessages.includes(graphicInstanceId));
        } else {
            assert.equal(confirmations().length, 0);
            assert.ok(root.children.includes(container));
        }
        finishUpdate({statusCode: 200});
        assert.ok((await reply(update)).ok);
        if (outcome === "success") {
            for (const deadline = Date.now() + 2000; !releaseMessages.includes(graphicInstanceId);) {
                assert.ok(Date.now() < deadline, "Package release is missing after the last callback");
                await tick();
            }
        }
        if (outcome !== "success") {
            element.dispose = () => ({statusCode: 200});
            assert.ok((await reply(dispatch("dispose", {disposeToken}, fields))).ok);
        }
    }

    const sharedClassUrl = `${moduleUrl}?shared-class`;
    await Promise.all(sharedEntryPaths.map(file => writeFile(file, `export {default} from ${JSON.stringify(sharedClassUrl)};`)));
    const sharedIds = ["shared-class-a", "shared-class-b"];
    const definitionsBeforeSharedLoad = definitions.size;
    const sharedLoads = sharedEntryPaths.map((file, index) => reply(dispatch("load", {data: {}}, {
        moduleUrl: pathToFileURL(file).href,
        graphicInstanceId: sharedIds[index]
    })));
    for (const result of await Promise.all(sharedLoads)) {
        assert.ok(result.ok, result.error?.message);
    }
    assert.equal(definitions.size, definitionsBeforeSharedLoad + 1);
    const [firstShared, secondShared] = sharedIds.map(id =>
        root.children.find(child => child.children[0]?.dataset.graphicInstanceId === id));
    assert.ok(firstShared && secondShared);
    assert.notEqual(firstShared.children[0], secondShared.children[0]);
    assert.equal(firstShared.children[0].constructor, secondShared.children[0].constructor);
    assert.ok((await reply(dispatch("dispose", {}, {graphicInstanceId: sharedIds[0]}))).ok);
    assert.ok((await reply(dispatch("playAction", {}, {graphicInstanceId: sharedIds[1]}))).ok);
    assert.ok(!root.children.includes(firstShared));
    assert.equal(secondShared.style.visibility, "visible");
    assert.ok((await reply(dispatch("dispose", {}, {graphicInstanceId: sharedIds[1]}))).ok);

    const disposedAtShutdownId = "active-explicit-dispose-at-shutdown";
    const disposedAtShutdownFields = {graphicInstanceId: disposedAtShutdownId, moduleUrl};
    assert.ok((await reply(dispatch("load", {data: {}}, disposedAtShutdownFields))).ok);
    let startActiveDispose;
    let finishActiveDispose;
    const activeDisposeStarted = new Promise(resolve => { startActiveDispose = resolve; });
    const activeDisposeFinished = new Promise(resolve => { finishActiveDispose = resolve; });
    const active = root.children.find(child => child.children[0]?.dataset.graphicInstanceId === disposedAtShutdownId);
    active.children[0].dispose = () => {
        startActiveDispose();
        return activeDisposeFinished;
    };
    const activeDispose = dispatch("dispose", {disposeToken: "active-dispose-token"}, disposedAtShutdownFields);
    await activeDisposeStarted;

    const retireAtShutdownId = "retire-at-shutdown";
    const retireAtShutdownFields = {graphicInstanceId: retireAtShutdownId, moduleUrl};
    assert.ok((await reply(dispatch("load", {data: {}}, retireAtShutdownFields))).ok);

    const shutdownId = "held-load-at-shutdown";
    let releaseShutdownLoad;
    let startedShutdownLoad;
    const shutdownLoadStarted = new Promise(resolve => { startedShutdownLoad = resolve; });
    globalThis.__ografTestOnLoadStarted = startedShutdownLoad;
    globalThis.__ografTestLoadGate = new Promise(resolve => { releaseShutdownLoad = resolve; });
    window.__casparOgraphDispatch({requestId: "held-load", operation: "prepare", graphicInstanceId: shutdownId,
        moduleUrl, params: {testWaitForLoad: true}});
    await shutdownLoadStarted;
    window.__casparOgraphDispatch({requestId: "held-discard", operation: "discard", graphicInstanceId: shutdownId});
    await new Promise(resolve => setImmediate(resolve));
    assert.ok(!releaseMessages.includes(shutdownId));
    const retireAtShutdown = dispatch("retire", {disposeTimeoutMs: 200}, retireAtShutdownFields);
    window.__casparOgraphQuiesce();
    finishActiveDispose({statusCode: 200});
    assert.ok((await reply(activeDispose)).ok);
    assert.ok(!root.children.includes(active));
    assert.deepEqual(disposedMessages.filter(message => message.graphicInstanceId === disposedAtShutdownId),
        [{type: "disposed", graphicInstanceId: disposedAtShutdownId, disposeToken: "active-dispose-token"}]);
    releaseShutdownLoad();
    assert.ok((await reply("held-discard")).ok);
    assert.ok(releaseMessages.includes(shutdownId));
    assert.ok(!calls.some(([operation, id]) => operation === "dispose" && id === shutdownId));
    assert.ok((await reply(retireAtShutdown)).ok);
    for (const deadline = Date.now() + 2000; !releaseMessages.includes(retireAtShutdownId);) {
        assert.ok(Date.now() < deadline, "Retirement still holds the package after shutdown");
        await new Promise(resolve => setTimeout(resolve, 5));
    }
    assert.ok(!calls.some(([operation, id]) => operation === "dispose" && id === retireAtShutdownId));
} finally {
    await Promise.all([
        rm(hostModulePath, {force: true}),
        rm(graphicModulePath, {force: true}),
        rm(delayedModulePath, {force: true}),
        ...sharedEntryPaths.map(file => rm(file, {force: true}))
    ]);
}
