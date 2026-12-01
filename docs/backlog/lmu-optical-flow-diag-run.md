# LMU optical flow: what NvOFExecute's CPU time is (one log-only launch)

Build: `E:\Development\ReverseEngineer\ace-quadview-optical-flow\build\Release\sim-qvfr-launcher.exe`

Already set in `build\Release\sim-qvfr.ini`: `[dlss] on=1`, `car_vectors=1`, `car_motion=flow`; `[quad] car_light=0`;
`[experiment] lmu_mvr_timing=1`, `lmu_dlss_flow_diag=1`.

Run: launch LMU, about 3 minutes on track with an AI field, quit. Nothing to judge in the headset.

The log (`build\Release\logs\`, newest session) gives, every 900 frames, alternating:
`lmu dlss flow: diag, a Flush first: ...` and `lmu dlss flow: diag, no Flush: ...`, each with the Flush's and the
call's ms a call and how busy the thread was in them (near 100% working or spinning, near 0 asleep or waiting), and
how often our work before the call was done on the GPU before it and right after it.

How to read it:
- The call drops to a fraction when a Flush goes first and the Flush takes the difference: the driver was flushing
  our context; the cost is the submission's, not the flow's.
- The call is mostly asleep and our work is done right after it (not before): it waits for the GPU to catch up.
- The call is busy near 100% either way, with or without a Flush: the driver's own CPU work; nothing on our side
  changes it.
