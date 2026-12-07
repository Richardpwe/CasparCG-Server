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

## Graphic packages

Place an OGraf manifest ending in `.ograf.json` anywhere below `template-path`.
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
