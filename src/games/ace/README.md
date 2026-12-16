# Assetto Corsa EVO

Kunos's own engine, D3D12, OpenXR VR with `-vr`. QVFR is the API path: ACE renders its own two eyes with its own
single-pass stereo (the one flag the layer writes, found by name), and the focus views are replayed from ACE's command
lists at the Direct3D 12 level. No address of any one build is used: whether the API path runs on the build in use is
decided at run time by its fingerprints (`fingerprint.h`), so a game update that leaves those alone changes nothing.

| File | What it does |
| --- | --- |
| `game.h` | Identity: exe, Steam app id 3058630, the SHA-256 of the build Sim-QVFR was tested on (a log label) |
| `adapter.cpp` | ACE's `GameAdapter`: the focus mask and the fixation distance of the API path |
| `fingerprint.h` | The fingerprints, pure: root signature layouts, the scene and pass expectations, the gate |
| `fingerprint.cpp`, `fingerprint_gate.h` | The gate at run time: the facts, the log lines, a failure remembered per exe |
| `stereo_flag.cpp` | ACE's `single_pass_stereo` flag: found by its name and bool registration, then turned on |
| `replay_*.cpp` | The API path (`replay_internal.h` has the file map) |

## The fingerprints

Each is checked before anything that depends on it is written, hooked into or bound, and any that fails turns the API
path off with an `ace fingerprint: <name> FAILED (<why>)` line; the game then renders as without Sim-QVFR and the
headset shows the "Sim-QVFR is off" notice.

- `exe`, `stereo_flag`: at instance creation (`layer/config.cpp`), before ACE gets its eyes' sizes. A failure here is a
  launch as `mode=off`.
- `scene_root_signature`: every root signature ACE makes is read (an early `CreateRootSignature` hook); until the scene
  one is seen and matches, the replay hooks pass every call straight through. None within 900 frames of the replay's
  start: failed.
- `pass_layout`: each named pass's root signature at its first dispatch or draw, before it is captured or patched. A
  mismatch quarantines that pass kind for the session (`ace repair: pass <name>: QUARANTINED`): an optional one (focus
  culling, `ace_fp::pass_optional`) is left as ACE made it and the focus views stay; a must-have one turns the API path
  off as above. A new pipeline of a quarantined kind (a reload) checks it again.

A failure that is about the build (not a test, not "never seen") is counted for that exe in `ace-fingerprints.ini`
(`[failures]`) next to the layer. The same failure in two launches in a row is remembered: its next launches start as
`mode=off`. One launch whose fingerprints all pass, a Sim-QVFR with other fingerprints (`ace_fp::kRevision`) or 7 days
clear it (`ace repair: this exe:` lines). On the build in `game.h` a mismatch of `scene_root_signature` or `pass_layout`
is logged as the expectation's mistake and the path runs as tested. `[experiment] ace_fingerprint_fail=<name>` (a test)
acts as if that fingerprint failed, on any build, and `ace_fingerprint_quarantine=<pass name or kind>` as if that
pass's layout mismatched; neither is remembered.

The old 4views path (ACE's renderer patched at one build's addresses: `abi.h`, `views4.cpp`, `views3.cpp`,
`double_render.cpp`, `batch_watch.cpp`, `dlss_extent.cpp`, the engine probes) is on the branch
`deprecate/ace-abi-addresses`.

The static-analysis notes (`docs/recon-ace.md`) are kept out of the repository.
