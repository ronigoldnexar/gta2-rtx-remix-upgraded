# The Remix bridge data-ring stall (19-20 Nov 2026, HANG-3, 5090 QA r80)

Release blocker: r80 soak A, 41.1 min, 2 s after a first person -> classic switch. The game thread waited 28 s in
`bridge_util::NamedSemaphore::wait` under `Command::Command` (called from `remixapi_CreateLight`), no device loss, no nvlddmkm
event, the server "stopped consuming". The in-game watchdog (10 s) is not the fix: this is the root cause.

## Where the thread waits (symbols from the shipped d3d9.pdb, Remix Plus 1.5.1, md5 62ee57c9 = the 5090's and the 6000's)

`d3d9+0x78B68 NamedSemaphore::wait(DWORD)` < `0x78D9B wait()` < `0x669A3 Bridge<Device>::syncDataQueue` (util_bridgecommand.cpp:114, the
`handleOverwriteCondition` lambda, line 77 `while (RESULT_FAILURE(dataSemaphore->wait()) && numRetries++ < maxRetries)`) inlined in
`Command::Command:296` < `send_data` < `remixapi::serializeAndSend` < `remixapi_CreateLight`. Line numbers match NVIDIAGameWorks/bridge-remix
(`src/util/util_bridgecommand.cpp`) exactly. CreateLight is only the first command of the frame (lights are applied first).
It is NOT the command queue and NOT a Remix API lock (s_mutex, EmitCs, light manager checked: nothing there blocks).

## The mechanism

The client protects unread data in the shared data ring: when a write would overrun what the server has not read it sets
`clientDataExpectedPos` and waits on `dataSemaphore`. The server only looks at that field after it finishes a command (main.cpp ~3167)
and releases only when `serverDataPos > clientDataExpectedPos && !serverResetPosRequired`. `serverResetPosRequired` is raised by the
client whenever a write rolls the ring over and lowered by the server when a read rolls it over (`DeviceBridge::get_data*`
checks `get_data_pos() < prevPos`). If the flag stays up, the client's next command that starts with the server caught up takes the
overwrite wait (condition `curBatchStart <= serverDataPos && serverResetPosRequired`) and no command is left to release it: the
server took everything (it spins in `peek`), the client cannot send the next command. It waits commandTimeout x commandRetries
(1 s x 300 = 5 min), the harness / watchdog kills the game first. That is "the server stopped consuming".

Ways to leave the flag up (reading the bridge source): (a) `get_data` is bypassed by raw `data->pull(&ptr)` in the server's
`RemixApi_SetConfigVariable` (two strings) and `Bridge_DebugMessage`: a rollover inside one never lowers the flag; we call
SetConfigVariable every frame the clock runs (sun angles) and in bursts at a view switch (district_style rows, motion blur);
(b) the lowering test `new pos < old pos` misses a rollover whose blob is longer than the position it rolled over at (blobs larger
than half the ring; reproduced below with a small ring); (c) client and server write the flag without synchronisation.
The data are in the table below: (b) and the wedge itself are reproduced; (a) is the best-supported production route
(r80's view switch is a SetConfigVariable burst, 100 %-consistent timing) but is not isolated.

## Reproduction (RTX 6000 under Wine, same d3d9.dll / NvRemixBridge.exe as the 5090; rig /gta2/bridge_race/run.sh)

V-switch stress (qa_stress2_switch), `.trex\bridge.conf` clientChannelMemSize shrunk so the ring laps quickly. The report line of the
first run (br4, ring 48 MB, nudge off) is the r80 signature with the state the server can no longer fix:

    serverDataPos 3926045, clientDataExpectedPos 3926044, serverResetPosRequired 1, dataSemaphore count 0,
    command queue indices 916/916 (empty: the server took everything)
    client in the data-ring overwrite wait for 5504 ms ... the server took every command and the flag is stale
    HANG: game thread ... d3d9+0x78B68 < 0x78D9B ...   (blocked, 0 cycles)

| run | ring | SetConfig/frame | nudge | result |
|---|---|---|---|---|
| br4 | 48 MB | 200 | off | stale-flag wedge, 6 s watchdog |
| br5 | 48 MB | 0 | off | same wedge (storm not needed at this ring) |
| br6/br7/br8 | 48 MB | 200/0/200 | on | wedge released after 25-41 ms, "overwrite condition resolved"; the run then dies of the ring being too small for one batch (bridge: "tried to write data larger than clientChannelMemSize"), not related |
| br9 | 80 MB | 300 | off | 30 laps, 0 overwrite waits |
| br10 | 80 MB | 0 | off | 28 laps, 0 overwrite waits |
| br11 | 80 MB | 2000 | off | 29 laps, 0 overwrite waits (the raw-pull route was NOT reproduced) |
| br12 | 80 MB | 2000 | on | 80 MB ring, storm, nudge on: see /gta2/out/br12 (no wait occurred in br9-br11) |

## The fix (dll/src/crash_safe.cpp, "HANG-3")

A thread of its own (no heap, no lock, 4 ms poll) maps the Device Client2Server channel read-only (name from the GUID in
`rtx-remix\logs\bridge32.log`), reads `serverDataPos`, `clientDataExpectedPos`, `serverResetPosRequired` and the command queue's two
indices, and opens `dataSemaphore`. When the client has been in the wait for `bridge_ring_nudge_ms` (24) and the queue is empty (or the
server's own release condition is already true) it does the missing `ReleaseSemaphore`: with every pushed command taken there is no
unread data to protect (the batch being written is invisible to the server), so waiting is pointless. The client resets the flag itself
when it leaves the wait. A token the client did not need is drained again. Cost: a one-frame hitch (about 25 ms) instead of 5 minutes.
`[devtools] bridge_ring_probe=1 / bridge_ring_nudge=1 / bridge_ring_nudge_ms=24 / bridge_ring_wait_ms=1500`; the hang report (`HANG:`
lines) carries the ring state; a 30 s `BRIDGE-RING: summary` line counts laps, waits, nudges. `bridge_setconfig_storm=N` is the repro.
Proper fixes belong in the bridge (use `DeviceBridge::get_data` in the two raw pulls; newer dxvk-remix replaces the flag by absolute
positions: `syncDataQueue` in dxvk-remix/bridge/src/util/util_bridgecommand.cpp) - a Remix Plus build with that would remove the need.

## 5090 verification (tools/bridge_ring_*.ps1, copy to C:\gta2\rc)

1. `bridge_ring_chain_stress.ps1` (~1 h): A nudge off, 48 MB ring, storm: expect the stale-flag HANG; B nudge on: nudges > 0, 0 HANG; C shipped config 20 min.
2. `bridge_ring_soak8h.ps1 -Hours 8`: 50-minute view-switch segments, shipped config, summary csv; fail on any HANG/FAULT line.
3. `python3 bridge_ring_an.py <tdr dirs>` summarises BRIDGE-RING lines.
Pass criteria: 0 HANG, 0 stalls > 1 s from the ring (BRIDGE-RING 'client waiting' lines); nudges are allowed and counted.
Note: the small-ring runs end with the bridge's "buffer too large" message box when one batch exceeds the ring: use 80 MB+ for anything long.
