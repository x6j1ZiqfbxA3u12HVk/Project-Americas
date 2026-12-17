# Benchmark: a camera flight through the city (design, 2026-12-17)

The user's ask: a repeatable benchmark run, not free play, so every change is measured against the
same work. The reference for it is ref\pengvin (user, 2026-12-17: "the best of the best"): its
`pengvin benchmark` flies a scripted camera along a fixed route through the dense city and reports
the frame times of the measured stretch. ref\vodka has no camera flight (its `camFirstPersonOrFreeCam`
note: the class ships no metadata). It benchmarks the prologue cutscene and 120 s of the city
instead.

pengvin is GPL-3 and Linux/Vulkan. What we take is how the title is driven, which is facts about
game_scarlett_master.exe 1.0.2.1 (PE timestamp 1794606036, the same as our dump's). Their code and
their route file are not copied: we write our own C++ in our own detour framework
(src/runtime/title_hooks.cpp) and author our own route.

## How pengvin drives the title (read in crates/pengvin-loader/src/script_hook.rs, route/flight.rs)

1. **A tick on the script thread.** A detour on the script VM's call entry (`script_call`,
   title+0x3de1f10; the interpreter at +0x3de2550). Once per title frame (the frame counter at
   +0xa9437ac), on an outermost call, a tick runs on that thread. During the tick:
   - the title's TLS block (script thread at +0x1478, script id at +0xf38, VM ready at +0xf48) is
     set to that script thread, and restored after;
   - the thread's instance is read at thread+8, its id at instance+0x348, and the calls under way
     at thread+0x60 (no tick while the VM is inside a call).
2. **Natives called directly.** A native handler is `void(Context*)`, with Context
   {args*, ret*, argc, retc}. Each handler is found from its hash: the unique `mov rcx, <hash>` in
   .text, inside a .pdata function that starts with the handler shape `cmp dword [rcx+0x10], 0`
   and then `js`.
   - Used: PLAYER_PED_ID, GET_ENTITY_COORDS, the engine's teleport (START/UPDATE/IS/STOP
     _PLAYER_TELEPORT), REQUEST_COLLISION_AT_COORD, SET_CLOCK_TIME, SET_WEATHER_TYPE,
     SET_MAX_WANTED_LEVEL, SET_ENTITY_INVINCIBLE.
   - Camera natives: SET_CAM_ACTIVE, DOES_CAM_EXIST, SET_CAM_COORD, SET_CAM_ROT (radians, order 2),
     SET_CAM_FOV, GET_FINAL_RENDERED_CAM_COORD/ROT.
3. **A scripted camera without a script.**
   - The camera director comes from title+0x4ee7630.
   - The camera is made by CreateCamera's body (+0x5a734c0 + 0xf), past the allowed-byte check
     (+0xab7f998, 0 in the world), under the script lock (enter +0x4b40, leave +0x4d9dab0, lock
     +0xaad44e0). Its kind is DEFAULT_SCRIPTED_CAMERA (0x019286a9).
   - It is rendered with start (+0x5b7edc0) and destroyed with +0x57f3240.
   - The title's own stop of the script camera (+0x18edfa0), called from +0x18edde6 when its list
     of rendering scripts is empty, is held back by a detour while the flight runs.
4. **Streaming follows the camera.** A focus at the camera's position and velocity (+0x275ff60;
   cleared with +0x5885500), so the world loads where the camera flies, not around the player.
5. **The player is teleported once**, under the route's start. pengvin's note: setting the
   coordinates every tick blocked the title after ~175 calls and its watchdog crashed it.
6. **Fixed conditions:** clock 12:00, sunny, wanted level 0, invincible. These make runs comparable.
7. **The route:** waypoints `name x y z heading pitch seconds` in world metres, with markers for
   warmup, measured and cooldown. It is interpolated per frame.
   - Qualification: 6-8 km, mean speed 32 m/s or more, more than two thirds inside the dense city
     (downtown (-1300,-900)-(520,1200), beach and retail (950,200)-(2250,2350)).
   - Smoothness: lateral acceleration 10 m/s² or less, jerk 50 m/s³ or less, yaw acceleration
     20 °/s² or less.
8. **Statistics:** over frame intervals between adjacent presents inside the measured segment
   (boundaries excluded).
   - Rates: mean fps = intervals / sum. The 1% and 0.1% lows are the reciprocal of the mean of the
     slowest 1% and 0.1%.
   - Frame times: median, p99 and p99.9 (nearest rank), and the max.
   - Validity: at least 100 intervals for the 1% figures, 1,000 for the 0.1% figures.
   - Per frame: CPU (presenting thread, return to call) and GPU busy.
   - Verdict reasons: device lost, camera retaken, route aborted, a compile in the measured
     window, focus lost, memory pressure.

## Ours

- **Switch:** `run-game.ps1 -Bench` (AMERICAS_BENCH=<route file>; ours in `config\bench-city.txt`).
  It implies -Mute and no input after the world loads; FIND_REMOVAL and other perturbing
  diagnostics are refused (they slowed every view make ~3x in run 1217-1747).
- **Steps, each measured before the next:**
  1. The script tick and native calls (title_hooks.cpp: a detour on +0x3de1f10, the tick once a
     frame, the TLS swap, handlers found by hash at install and checked against the shape). Test:
     log PLAYER_PED_ID and GET_ENTITY_COORDS each second of a normal run.
  2. The fixed conditions and the teleport to the route's start, with collision awaited.
  3. The camera: the director, create, start, stop held back, the focus. Per tick: the pose
     interpolated from the route; SET_CAM_COORD and SET_CAM_ROT. Lost camera = the run
     does not count.
  4. The statistics at our present (present/): intervals by present, our CPU per frame, the GPU
     busy from the existing timing, draws per frame, and compiles in the window. A result block in
     the log and `logs\bench-<stamp>.json`.
  5. Our route: authored by flying it (a recorder writes `x y z heading pitch` from
     GET_FINAL_RENDERED_CAM_COORD/ROT once a second), smoothed by a script that checks the same
     limits (`scripts\bench-route.py`).
## Read in our dump (2026-12-17, capstone over game_scarlett_master.exe), before the code

- `script_call` (+0x3de1f10) takes six integer arguments (rcx the script thread, rdx, r8d, r9,
  and two on the stack: it reads [rsp+0x90] and [rsp+0x98] after 0x68 bytes of frame). Its first 14
  bytes (seven pushes, `sub rsp, 30h`) are whole instructions with nothing relative, so a C++ hook
  with six `uint64_t` parameters forwards it exactly. It reads the title's TLS block as
  `gs:[58h]` then `[rax]`, which is index 0 (our launcher's slot, runtime/tls.cpp), and it itself
  stores the thread at +0x1478 and the id at +0xf38 around the interpreter.
- The frame counter +0xa9437ac: one `inc dword [rip]` (+0x24747c0), 140 reads.
- The natives: each handler is `push; ...; cmp dword [rcx+10h], 0; js` (the negative count is the
  registration path that writes the hash), takes the script lock itself (+0x4b40 / +0x4d9dab0) and
  reads 8-byte cells: an entity is two cells (16 bytes), a vector x|y then z (two cells), a bool or
  int one. Each hash's `mov rcx, imm64` occurs once in the image, inside its handler. Cells read:
  SET_CAM_COORD cam, vector, bool; SET_CAM_ROT cam, vector, order, bool; SET_CAM_FOV cam, float;
  SET_CAM_ACTIVE cam, bool; SET_CLOCK_TIME h, m, s, bool; SET_WEATHER_TYPE hash, 3 bools, float,
  int, bool; START_PLAYER_TELEPORT player byte, vector, heading, five flags (9 cells).
- The camera sites, disassembled: the director getter is `mov rax, [rip]; ret`; CreateCamera checks
  a byte (`cmp byte [rip], 1; jne`) then its body at +0xf (`mov rdi, rcx; mov ecx, edx`); start and
  stop write the director's +0x258 (1 start, 3 stop) for a zero blend; the one stop held back is
  called at +0x18edde1 (returns to +0x18edde6); the focus setter stores 2 in +0xab56f20 and the two
  16-byte vectors; the clear stores 0 there.

## Our design (2026-12-17)

- `src/runtime/bench.{h,cpp}`: the route parser, the pose on the timeline, the statistics (all
  pure, unit-tested) and the title side: installed only when AMERICAS_BENCH names a route, every
  site checked against the bytes above first (any mismatch: nothing hooked, logged).
- The route file is pengvin's format (`area`, `player x y z`, `name x y z heading pitch seconds`;
  an area's first pose's seconds are a hold, not measured), read at run time from the path given,
  so the user's own copy of a route is flown and nothing of theirs enters our repo. Ours is
  recorded later (step 5).
- The tick: the `script_call` hook, on a new title frame, on an outermost call (the thread's calls
  0, the VM ready byte set), swaps the TLS script thread and id, runs the state machine, restores.
  States: wait (the player's ped set for 20 s), begin (camera, conditions), fly (pose by our clock,
  per-area teleport of the player during the hold, retake check), end (stop, destroy, clear focus,
  unfreeze), done.
- The statistics: the present thread records an interval only when both presents fall in the same
  measured segment (an area's moving part); per area and in total: frames, mean fps, 1% and 0.1%
  lows, median, p99, p99.9 and max frame time, process CPU seconds per frame (GetProcessTimes),
  pipelines compiled in the window, and the verdict. One `bench: result {json}` line in the run log,
  then `bench: done`, on which `run-game.ps1 -Bench <route>` ends the run (-StopWhen).

- **Before code:** read the GDKX pages on the title's input and presentation timing where the
  statistics touch them (PresentX), and the title's handler of each native (as pengvin did), to
  confirm each address in our dump before it is called.
