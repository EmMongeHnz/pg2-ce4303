# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project state

AstreaView has finished the software side of **M0** (viability spikes and repo skeleton). Spikes 0a (Record3D over USB) and 0b (ArUco ring pose) passed on real hardware. The remaining hardware-bound checks (raylib DRM fps on the Pi 3, reflection test, skeleton build on worker B and the Pi) are pending; their steps and results live in `docs/m0/spike-report.md` (local only, `docs/` is not versioned).

- `especificacion.md`: the course assignment (Principios de SO, Proyecto Grupal 2). It defines the four required areas: a custom kernel driver (GPIO preferred), hardware with movement or interesting processing, distributed processing on ≥3 nodes (no shared directories), and encryption of all network traffic. It also defines the IEEE-Trans documentation sections and the required diagrams (architecture, components, sequence, features).
- `plan/implementation-plan.md`: the approved design and the source of truth for architecture, planned repo layout, protocol, phases and acceptance criteria. Read it before proposing or writing code.
- `plan/milestones-and-actions.md`: milestones M0–M8 with their tasks (`Mn.k`), dependencies and acceptance criteria. `plan/` holds only these two files.
- `docs/`: only what the user explicitly asks for (reports, guides, diagrams such as `docs/block-diagram.dot` → `docs/block-diagram.pdf`). It is git-ignored: never create, edit or track anything there unless asked, and add files to the repo only on demand (`git add -f`).

## Commands

```
uv sync --extra record3d --extra reconstruction
                                          # Python deps; always pass the extras you use, a plain `uv sync` removes them
uv run pytest                             # unit tests (tests/unit)
uv run astrea-stream-viewer               # live RGB + depth view of the Record3D USB stream (q or Ctrl+C to quit; --ring adds the ArUco pose overlay)
uv run astrea-capture --name <scan>        # scan capture: ArUco pose, keyframe every ~10°, session in out/scans/<scan>/ (--r3d replays an export)
uv run astrea-reconstruct out/scans/<scan> # preprocess + TSDF + meshing + LODs; writes model/lod-{full,high,low}.glb and report.json (--refine-poses turntable|azimuth|icp, --voxel-mm)
cmake -S renderer -B renderer/build -DCMAKE_BUILD_TYPE=Release && cmake --build renderer/build -j
                                          # GLBs from astrea-reconstruct are z-up: run the renderer with --up-axis z (--rotate-z <deg> spins about that axis)
                                          # add -DRENDERER_PLATFORM=DRM on the Pi, -DOPENGL_VERSION="ES 2.0" to test GLES2 shaders on a PC
make -C driver/holo-io                    # kernel module, needs kernel headers (Pi)
make help                                 # root Makefile: one target per step of the full run (capture SCAN=, worker NAME= (runs the C worker), reconstruct SCAN=, models, host-service, viewer, agent, hologram, monitor, build, test, test-san); every target runs in the foreground, one per terminal
make -C libholo                           # libholo.a, the C library that is the only user-space code talking to the driver, and build/holo-reader (libholo/tools/check-presses.sh 100 checks N presses = N events)
make -C net                               # secure network in C: build/astrea-netd (TLS daemon of every node) and build/astrea-device-agent; needs build-essential and libssl-dev
make -C net SAN=1                         # the same with AddressSanitizer and UndefinedBehaviorSanitizer (build-san/); run the tests against it with ASTREA_NETD / ASTREA_DEVICE_AGENT / ASTREA_FUSE / ASTREA_WORKER (`make test-san` does it; the dispatcher is ASTREA_DISPATCH, the host service ASTREA_HOST and its test tool ASTREA_CAMERA_REPLAY)
make -C fusion                            # libastrea-fusion.a (preprocessing, weights, TSDF in C) and build/astrea-fuse, the single-node fusion program
make -C host/dispatcher                   # build/astrea-dispatch, the C coordinator of the distributed fusion (hub, round robin, failover, exact merge); also builds jobs/ (libastrea-jobs.a, shared with the worker)
make -C worker                            # build/astrea-worker, the fusion worker node in C; needs libssl-dev and libzstd-dev
make -C host/service                      # build/astrea-host (the host service in C: camera state, viewer socket, one <id>.glb per model pushed to the Pi) and build/camera-replay (test tool)
host/service/build/astrea-host --models-dir out/models   # host service (runs next to astrea-dispatch); `make host-service`
uv run astrea-device-agent --name pi --models-dir out/models
                                          # Pi: the C agent; forwards /dev/holo-input to the host and feeds the hologram renderer (--renderer-socket, --prefer-chacha20 is the default there)
dot -Tpdf docs/block-diagram.dot -o docs/block-diagram.pdf
```

Spike scripts live in `tests/spikes/<spike>/` and are run with `uv run <script> --help`. The M3 synthetic test is `tests/spikes/m3-synthetic/` (`fetch-bunny.py` once, then `run-bunny-test.py`); the bunny is downloaded to `out/datasets/` and never versioned, and must be credited to the Stanford Computer Graphics Laboratory.

Generated files are not versioned (see `.gitignore`): `out/`, build directories, `renderer/models/*.glb` (regenerate with `tests/spikes/0c-renderer/make-test-glb.py`), `*.r3d`, `.vscode/settings.json` and private keys under `pki/`. Example certificates for the delivery are the only exception and are added explicitly (see M2.8 in `plan/milestones-and-actions.md`).

Keep `plan/milestones-and-actions.md` current: when a task or acceptance criterion is completed or partially advanced, tick its checkbox or annotate its status in the same change that advances it. Do not tick a criterion that still depends on pending hardware checks.

Whenever a change alters a design decision (inputs, protocol values, topology, who owns a component, constants shared across languages), update `plan/implementation-plan.md`, `plan/milestones-and-actions.md` and `docs/protocol.md` in the same change, and tell the user which other artifacts (for example `docs/block-diagram.dot`) are now out of date. Do not leave the old wording behind.

Always edit the `.dot` source, never the PDF. The N1–N4 / H1–H3 edge tags are defined in the diagram legend and must stay consistent with the protocol messages in `plan/implementation-plan.md`.

## Code layout

- **The driver, the secure network, the fusion worker, the distributed coordinator (`astrea-dispatch`) and the host service (`astrea-host`) are written in C** (the first two are a course requirement). `fusion/` is the numeric core (`libastrea-fusion.a`: depth clean-up, per-pixel weights, TSDF integration, exact block merge; built with `-ffp-contract=off` so every architecture gives the same volume) and `worker/` is `astrea-worker`, which links `libastrea-net.a` directly and the fusion core. `host/dispatcher/` is `astrea-dispatch`, the coordinator of the distributed fusion (links the same `jobs/` codec as the worker), and `host/service/` is `astrea-host` (`camera-control.c` is the camera state machine, `viewer-link.c` the viewer's Unix socket, `astrea-host.c` the device hub, the model push and the tick that sends every new state to both viewers). The kernel module is in `driver/holo-io/`, the library `libholo/` (`libholo.a`: the only code that opens `/dev/holo-input`, issues its ioctls or reads its sysfs files; the agent and `holo-reader` go through it and a test enforces it), and everything that touches the network in `net/` (OpenSSL TLS 1.3 mutual auth, framing, msgpack subset, heartbeats, hub and node links, config parser) as the static library `libastrea-net.a`, the daemon `astrea-netd` and the device agent `astrea-device-agent`. Python never opens a network socket: `astrea_common.link` (`HubServer`, `NodeClient`, `Connection`) starts `astrea-netd` and talks to it over a Unix socket (see `docs/protocol.md`). Message fields are defined and validated in Python (`astrea_common.messages`); the C side only needs the frame type, HELLO and HEARTBEAT, and the fields of the messages the agent consumes.
- Python is a single uv project (`pyproject.toml` at the root). Each component keeps its package under `<component>/src/<package>/` and is mapped in `[tool.setuptools.package-dir]`: `astrea_common`, `capture_service`, `coordinator`, `device_agent`.
- The TSDF core is C (`fusion/`) and `astrea_common.fusion` is its Python face: it writes views in the raw `.avw` format (`WriteRawView`), runs `astrea-fuse` (`FuseViews`, `CleanedDepthsMm`, `ViewWeights`) and reads the raw volume back into `astrea_common.tsdf.TsdfVolume`, a plain container (grid, tsdf, weight, color) that works in millimetres in the plate frame. Meshing, post-processing (Taubin, quadric decimation with `fast-simplification`, vertex colour, GLB + zstd) and metrics (`scikit-image`, `scipy`, extra `reconstruction`) live in `coordinator`; zstd helpers for network payloads are in `astrea_common.compression`. Integration uses per-observation weights (incidence angle and depth, computed per view) with no cap, and colour is a float32 weighted mean, so partial volumes still merge exactly. `coordinator.distributed` only starts `astrea-dispatch` (`DispatchRun`, `FuseDistributed`) and reads `volume.json`/`dispatch.json`; the job codec is `jobs/` and `tests/unit/job_parts.py` is a test-only Python encoder used to send the worker hostile jobs.
- The ArUco ring geometry (`astrea_common.aruco_ring.RingLayout`) is shared by the generator and the pose estimator; never duplicate it.
- `renderer/` fetches raylib 5.5 with CMake FetchContent. Shaders are written once with macros for GLSL 330 and GLSL ES 100.

## Architecture (planned)

Three processing nodes that talk only over TCP with TLS 1.3 mutual auth (own CA, one cert per node, ChaCha20-Poly1305 offered first with `--prefer-chacha20` because the Pi 3 has no AES acceleration), implemented in C:

1. **Host PC**: `capture-service` (Record3D RGB-D over USB, pose from an ArUco ring on a manual turntable, automatic keyframes every ~10°), `coordinator` (splits views across workers, exact weighted TSDF merge, meshing, LOD export to GLB), a `worker`, `astrea-host` (permanent service on its own hub port, `hub.device-port`: owns the camera state, receives the Pi's button events and sends `CAMERA_STATE` and `MODEL_PUSH`), and `renderer --mode viewer`.
2. **Worker B** (second team laptop): `astrea-worker` (partial TSDF fusion, C).
3. **Raspberry Pi 3**: `holo-io` kernel module exposing `/dev/holo-input` (5 GPIO buttons; optional ZX gesture sensor and `/dev/turntable` later), `device-agent` (C, mTLS client), a light `astrea-worker`, and `renderer --mode hologram` (DRM/GLES2) feeding a Pepper's Ghost display.

Key cross-cutting rules from the plan:

- **The host is the source of truth for camera state.** It sends `CameraState` (yaw, pitch fixed at 20°, zoom, modelId) to the Pi, and the Pi renders the model it received once. Video is never streamed.
- **Distributed reconstruction must match single-node output.** The merge is `D = Σ wᵢ·dᵢ / Σ wᵢ` on a fixed common voxel grid.
- **Wire framing** is `[u32 length][u8 type][msgpack payload]`, done by the C network code. The renderer talks to its local Python process over a Unix socket, which has no encryption because it never touches the network.
- `/dev/holo-input` is the single input interface for every device. New sources add a `source` value to `struct HoloEvent`, so the agent never needs a new device node.
- Optional work (motorized turntable, ZX sensor) is phase 8. Its interfaces exist from the start but stay disabled.

## General coding preferences

### Language
- Everything related to source code (including comments, filenames, etc) must be in english, external docs might be in a different language, ask user if unclear and save the preference here or in memory.

### Code conventions
- If a project does not specify a local naming convention, it must follow:
    - `UPPER_CASE` for constants, defines, enum, and similar.
    - `camelCase` for variables, function arguments and similar.
    - `kebab-case` for filenames, folders, CLI parameters and similar.
    - `PascalCase` for function or object names.
- Local exceptions forced by the toolchain: importable Python modules and packages use `snake_case` filenames (hyphens cannot be imported) and tests follow pytest's `test_*.py`; CLI scripts that are not imported stay kebab-case. Kernel code in `driver/` follows the Linux kernel coding style (`snake_case` functions, tabs).

### Comments
- Don't write comments that explain what or how the code works. If code needs explaining, refactor: rename, extract a function, or simplify the logic.
- Extract complex blocks into functions named after what the comment would have said.
- Only comment the why, when it can't be expressed in code: non-obvious business rules, workarounds for third-party bugs, or performance decisions that look wrong but aren't.
- API contracts, architecture decisions, and onboarding guides belong in external docs or declaration-level docstrings, not inline comments.
- The only "general comment" allowed is to add headers in files to briefly describe its contents or usage (for CLI's for example).

## Project conventions

- The IEEE paper and the planning documents are in Spanish.
- Keep the `holo-*` identifiers (`holo-io`, `/dev/holo-input`, `HoloEvent`, `--mode hologram`) as they are. They describe the hologram/IO function, not the old project name.
- Phases go risk-first: run the viability spikes (phase 0) before building the components that depend on them.
