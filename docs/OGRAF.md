# Native OGraf v1 graphics

CasparCG supports OGraf v1 real-time graphics and classic HTML templates side by
side. HTML support is not deprecated and existing HTML commands keep their
responses and behavior.

Build with `-DENABLE_OGRAF=ON` to enable OGraf. For a build without classic HTML
templates, also pass `-DENABLE_HTML=OFF -DENABLE_WEB=ON`.

## Build options

- `ENABLE_WEB` controls the shared CEF renderer.
- `ENABLE_HTML` controls classic HTML templates.
- `ENABLE_OGRAF` controls native OGraf support.

The supported combinations are:

| Build | CMake options | `WEB` | `HTML` | `OGRAF` |
| --- | --- | --- | --- | --- |
| Classic HTML only (default) | none | on | on | off |
| HTML and OGraf | `-DENABLE_OGRAF=ON` | on | on | on |
| OGraf only | `-DENABLE_HTML=OFF -DENABLE_WEB=ON -DENABLE_OGRAF=ON` | on | off | on |
| No web rendering | `-DENABLE_WEB=OFF` | off | off | off |
| Compatible HTML-off invocation | `-DENABLE_HTML=OFF` | off | off | off |

`ENABLE_WEB=OFF` always disables both web-based graphic modules, even if a
module option is explicitly enabled. For compatibility, a new build configured
with `ENABLE_HTML=OFF` and no explicit `ENABLE_WEB` value also disables web
rendering. An explicit `ENABLE_WEB` value takes precedence over that compatibility
behavior and is therefore required for an OGraf-only build.

### Windows distribution with REST

Follow the [Windows distribution instructions](../BUILDING.md#windows-distribution-with-ograf).
With `CASPARCG_ENABLE_OGRAF=ON`, `build.bat` requires Node.js and npm on `PATH`.
It runs `npm ci` to install the pinned OpenAPI contract test dependencies.
Windows CI uses Node.js 22.

## Graphic packages

Place a regular OGraf manifest file ending in `.ograf.json` below `template-path`.
CasparCG skips symbolic links to manifests. To migrate a linked package,
install regular copies of its manifest and package files below the template
path and address the graphic by its manifest ID or its installed path.
Its `main` entry must be a relative path that remains inside the directory
containing the manifest. Manifests are validated against the pinned OGraf v1
schema when discovered. CasparCG rejects non-real-time graphics and
`renderRequirements` that the renderer cannot satisfy.

Graphics can be selected by manifest ID or relative manifest path:

- `foo.ograf.json` selects OGraf.
- `foo.html` selects classic HTML.
- `foo` selects OGraf when only the OGraf manifest exists.
- `foo` continues to select HTML when both variants exist.

One CasparCG stage layer is one OGraf RenderTarget. A RenderTarget can contain
multiple GraphicInstances, each with a UUID. AMCP CG layers identify instances
within that RenderTarget.

## AMCP

OGraf uses the existing `CG` command family with optional JSON parameters:

```text
CG <channel[-stage-layer]> ADD <cg-layer> <graphic.ograf.json> [start-label] <play-on-load> [data-json]
CG <channel[-stage-layer]> PLAY <cg-layer> [play-params-json]
CG <channel[-stage-layer]> NEXT <cg-layer> [options-json]
CG <channel[-stage-layer]> UPDATE <cg-layer> <data-json> [options-json]
CG <channel[-stage-layer]> STOP <cg-layer> [options-json]
CG <channel[-stage-layer]> INVOKE <cg-layer> <custom-action-id> [custom-params-json]
CG <channel[-stage-layer]> REMOVE <cg-layer>
```

`PLAY` accepts `goto` or `delta` plus `skipAnimation`. `NEXT` always advances
by one step. `UPDATE`, `STOP`, and `INVOKE` accept their OGraf v1 parameters,
including `skipAnimation`. A non-empty Flash `STARTLABEL` is invalid for OGraf.

Successful OGraf actions return `201 CG OK` followed by a JSON object containing
`statusCode`, `statusMessage`, `result`, `currentStep`, and
`graphicInstanceId`. A graphic that rejects an action returns a single
`501 CG FAILED` line. Look for its OGraf status and message in the server log.
An OGraf `CG ADD` on a layer occupied by another source returns `403 CG FAILED`.

## Playout lifecycle

On Windows, OGraf supports package files and their staged assets beyond the
legacy 260-character path limit.

Loads prepare the graphic off-stage. The first Play, including Play requested
by `CG ADD`, starts visibly after the destination is accepted. CasparCG
forwards each overlapping Play to the graphic with its own parameters and
returns its individual result. The graphic decides how to handle an action
while its intro is running. A completed Stop or Clear takes precedence over a
Play that was already running.

If the first Play is rejected or times out, CasparCG withdraws the graphic
unless another Play is still running or has already succeeded. CasparCG
preserves a previous instance that is still active. Frames already output
during the transition stay on air for their original duration.

The Stage snapshot is checked before a new instance goes on air. A conflicting
Clear, Load, Swap, background change, or format change rejects the candidate.
For a CG replacement, the previous instance is disposed only after acceptance.
If a commit or discard acknowledgement is lost, the renderer reconciles with
the host before accepting another graphic action. The renderer does not replay
mutating requests to infer their outcome.

## Native settings and playout tests

The `<ograf>` configuration contains `action-timeout-ms` and
`dispose-timeout-ms`, which default to 30000 and 5000. Graphics use local
resources and loopback URLs by default. Allow public internet requests with
`access-to-public-internet` only for trusted graphics that need those requests.

Run the AMCP smoke test from the repository root with Node.js, a Release
server, FFmpeg and a fresh output directory:

```text
node src/modules/ograf/tests/amcp_smoke_test.mjs <casparcg> <output-directory> <ffmpeg> [--teardown]
```

The separate Ferryman playout test takes a real exported graphic as its fourth
argument. It verifies the first intro at 1080p50 and exercises long paths on
Windows.

```text
node src/modules/ograf/tests/amcp_playout_test.mjs <casparcg> <output-directory> <ffmpeg> <exported-graphic-directory>
```

Prefix both commands with `xvfb-run -a` on Linux without a display.

## Server API

The OGraf Server REST API is disabled by default. Configure it in
`casparcg.config`:

```xml
<ograf>
    <server>
        <enabled>false</enabled>
        <host>127.0.0.1</host>
        <port>8080</port>
        <base-path>/ograf/v1</base-path>
    </server>
    <action-timeout-ms>30000</action-timeout-ms>
    <dispose-timeout-ms>5000</dispose-timeout-ms>
    <access-to-public-internet>false</access-to-public-internet>
</ograf>
```

The process exposes one renderer named `casparcg`. RenderTargets use:

```json
{"channel": 1, "layer": 20}
```

The API implements the pinned OGraf v1 OpenAPI operations for server, graphic,
renderer, and RenderTarget information; Load, Clear, Play, Update, Stop, and
CustomAction; and graphic Delete. REST and AMCP address the same live
GraphicInstances.

Choose a free layer or a layer already running OGraf. A different source in
the foreground or a queued source in the background is preserved. REST Load
returns `409` for an occupied target. To change the source intentionally, clear
the layer first or choose a different target.

### Find and play a graphic

Use the configured API base path, `/ograf/v1` by default. Call `GET /graphics`
and select the graphic's `id`. With a free stage layer, use the following
requests. Replace `GRAPHIC_ID` and pass the initial data required by that
graphic. Replace `INSTANCE_ID` with the `graphicInstanceId` returned by Load.

```text
POST /renderers/casparcg/target/graphicInstance/load
{"renderTarget":{"channel":1,"layer":20},"graphicId":"GRAPHIC_ID","params":{"data":{}}}

POST /renderers/casparcg/target/graphicInstance/playAction
{"renderTarget":{"channel":1,"layer":20},"graphicInstanceId":"INSTANCE_ID","params":{"delta":1}}

PUT /renderers/casparcg/target/graphicInstance/clear
{"filters":[{"renderTarget":{"channel":1,"layer":20},"graphicInstanceId":"INSTANCE_ID"}]}
```

Clear removes the selected live instances. The request body accepts only
`filters`. Combine selectors in one filter to narrow the selection. Separate
filters match alternatives. Use `[]` or `[{}]`
only when you intend to clear all instances. CasparCG returns HTTP `400` before
applying any filters if the request has an extra field or an unknown selector.
Delete acts on the package in the catalog.

Errors use RFC 7807 problem objects. To enable browser controllers, add their
exact origins to `configuration.ograf.server.allowed-origins`:

```xml
<allowed-origins>
    <origin>http://localhost:3000</origin>
</allowed-origins>
```

The scheme, hostname and port must match. The default list is empty. The
listener checks the origin on both the preflight and the actual request. Native
REST clients without an Origin header use the existing endpoint. An origin
allowlist is a browser control and does not authenticate native clients. Binding
to a non-loopback address logs a warning.

Problem objects use the `application/json` media type declared by the pinned
OpenAPI contract. `GET /graphics/{graphicId}` returns both `graphic` and its
`manifest` alias: the contract lists both as required even though it only
describes `graphic` in `properties`. Normal graphic method results are returned
with outer HTTP `200`; their own `statusCode`, `statusMessage`, `result`, UUID,
and optional step remain in the JSON body. Exceptions from the graphic use HTTP
`550`. Server or renderer errors, including browser host timeouts, use HTTP `500`.

The REST listener admits up to four concurrent general operations. When all
four are active, it immediately returns HTTP `500` with the problem type
`urn:casparcg:ograf:request-capacity` before sending the command to the
renderer. Stop, Clear, and renderer status each have a separate slot. Catalog
and thumbnail reads share eight separate slots.

The listener also limits open HTTP sessions to 32. It gives each request read
and response write five seconds. At the session limit the listener closes
new connections before it can read a request.

At shutdown, CasparCG closes the listener before releasing the graphics
runtime. Incomplete requests are closed. Already started graphic actions
keep their existing deadlines. A Clear or Force-Delete batch stops starting
additional Dispose calls once shutdown begins. An interrupted batch returns
HTTP `500` with problem type `urn:casparcg:ograf:server-shutdown` when the
client is still connected. Force-Delete keeps the selected revision hidden
and returns its original ETag for a retry of the remaining cleanup.

The OpenAPI contract test (`ograf.openapi`) parses the pinned YAML and validates
compiled-router results plus an actual HTTP response with test-only, locked
`yaml` and Ajv dependencies. REST PlayAction includes `currentStep` as a
number when the graphic reports a step and omits the field when the step is
undefined. Test dependencies are
installed with `npm ci --prefix src/modules/ograf/tests` and are not installed
or shipped with the server.

OGraf manifest validation uses header-only jsoncons 1.9.0 (Boost Software
License 1.0), fetched only when OGraf is enabled. Its release archive is pinned
to SHA-256 `f1017b36e4e034acd5c0f5f616bacf5d7a161d6d3a43ff9ddb73fd8dca4d3cd9`.
The development headers and jsoncons tests are not part of server packages.

The [pinned EBU snapshot](../src/modules/ograf/spec/v1/README.md) includes the
PlayAction response clarification and the thumbnail API.

Delete only removes the selected manifest. It never deletes its directory or
shared assets. The manifest is first renamed atomically to a tombstone. Without
`force=true`, existing instances continue until removed. With `force=true`,
the matching instances are hidden and disposed, including live outgoing OGraf
instances during an AMCP transition. Other instances on the same layer keep
playing. A frame already frozen by the Stage remains until the Stage replaces it.

For Force-Delete, read the `ETag` from `GET /graphics/{graphicId}` and send it,
including the quotation marks, in `If-Match` on `DELETE /graphics/{graphicId}?force=true`.
HTTP `500` with the incomplete-cleanup problem means the operation may still
have work to do. When that response includes an `ETag`, use it to retry the
same revision. HTTP `200` confirms cleanup. HTTP `412` means that revision
is no longer installed or pending cleanup. Check the catalog before selecting
any other revision. CasparCG accepts one strong tag per request.

A package file change can create a new revision even when the manifest is
unchanged. A first Delete with the previous ETag returns `412` and leaves the
current package and the playing instances in place. To only remove a playing
instance, use Clear with its `graphicInstanceId`. An already accepted deletion
can still be resumed using its original ETag.
Manifests in the same directory have independent revisions. Shared resource
files remain part of the revision of each graphic in that package directory.
A new delete starts with a fresh tag from the catalog. Keep the original tag
when retrying an earlier delete.

Force-Delete without `If-Match` is accepted when the target is unambiguous.
When a previously deleted ID is installed again, an unqualified Force-Delete
returns `409`, including after a server restart. Delete needs write access to
`template-path` to retain that protection in `.casparcg-ograf-delete-history`.
Keep this directory when moving or restoring that template tree. The server
cleans orphaned tombstones at startup. On allowed browser origins, preflight
permits `If-Match` and responses expose `ETag`.
An incomplete cleanup response applies only to the selected revision. A
filesystem error while finishing that revision includes its `ETag` for retry.

### Graphic thumbnails

The optional OGraf thumbnail API is part of the official OGraf v1 contract
merged through [EBU OGraf PR #68](https://github.com/ebu/ograf/pull/68).
`GET /graphics` includes each
manifest's ordered `thumbnails` array when present.

A controller retrieves a declared local thumbnail with the exact manifest
value, URL-encoded once:

```text
GET <base-path>/graphics/<graphic-id>/thumbnail?file=images%2Fpreview.png
```

The endpoint serves PNG, JPEG, GIF, and WebP files up to 8 MiB. The declared
extension and image signature must agree. Relative paths are resolved from the
manifest directory; local absolute paths are accepted only inside
`template-path`. Traversal, symlink or junction escapes, UNC/device paths, and
undeclared files are rejected. HTTP(S) thumbnail references are not proxied by
CasparCG and must be loaded directly by the controller.

Responses include the image media type and length, short private cache
metadata, `ETag`, `Last-Modified`, and `X-Content-Type-Options: nosniff`.
Thumbnail failures do not invalidate the manifest or affect graphic playout.
After Delete has unlisted a manifest, its thumbnail endpoint returns `404` even
when a no-force live instance is still rendering.

## Network access

OGraf blocks public HTTP, HTTPS, WebSocket, and other external requests by
default. Embedded resources, local files, and loopback URLs remain available.
Set `<access-to-public-internet>true</access-to-public-internet>` only for
trusted graphics that require external services. This setting does not change
classic HTML network behavior.

Only OGraf v1 real-time rendering is in scope. Non-real-time rendering, graphic
upload, marketplace integration, remote package management, and HTML
deprecation are not included.

For a native playout regression run, point Node.js at a Release server and
FFmpeg, and use an empty output directory:

```text
node src/modules/ograf/tests/playout_test.mjs <casparcg> <output-directory> <ffmpeg> [exported-graphic-directory]
```

The test uses ANGLE/D3D11 on Windows and disables HTML GPU rendering on Linux.
On Linux without an active X display, run it under `xvfb-run -a`. Set a UTF-8
locale such as `C.UTF-8` when testing international filenames in a container.
The Ubuntu 24.04 container profile was tested with 512 MiB of shared memory
(`--shm-size=512m` for `docker run`). The default 64 MiB container allocation
was insufficient for the playout suite in that profile.
The optional real export is tested on a 1080p50 channel.
