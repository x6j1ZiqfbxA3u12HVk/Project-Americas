# GPU resets (0x887a0007): what was in flight (read-only analysis, 2026-12-03)

Runs read (C:\Project Americas\logs): 1203-0139, 0203, 0250, 0259 (resets); 0245 (no loss) and
0237 (forced loss only) for comparison; 0108 and the 1202-20xx..1203-0105 runs (hung, 0x887a0006);
lab 1202-2123 (the first reset). Also read: the WATCHDOG live dumps in
C:\Windows\LiveKernelReports\WATCHDOG (opened with kdX64 `!analyze -v`, copies in a scratch
folder), the GraphicsDrivers registry values (`reg query`, read only), the GPU engine names from
the "GPU Engine" performance counters, and RAM and pagefile from WMI. Nothing was built or run, and
no cache files were touched.

## 0. In short

- **There are two kinds of reset, not one.**
  - **A. 0259, both resets.** Our host fence stopped for 2 s or more ("lists still running after
    2 s", lines 3739 and 3896). Then Windows reset an engine: WATCHDOG 0x141 live dumps at
    03:02:58 and 03:03:08.
  - **B. 0139, 0203, 0250, and lab 1202-2123.** Before these resets our fence never waited 2 s:
    the run logged 0 to 3 of its 4 allowed "lists still running" lines, and none just before the
    loss. **No live dump was written** for any of them: there is none between 01:23 and 03:02, and
    none near 21:35 on 12-02.

  So B is not a timeout of our queue.
- **Every reset (A and B) came with video memory over or at the budget on a PC with 15.9 GiB of RAM.**
  - GPU local: 14.3 to 14.6 GiB of a 14.0 to 14.5 GiB budget.
  - Shared: 5.9 to 6.8 GiB of 7.3 GiB.
  - Our process: working set 4 to 7 GiB, commit 22 to 34 GiB.
  - Shared GPU memory comes out of that same 15.9 GiB of RAM. The pagefile has peaked at 6.9 GiB.

  Windows' TDR page says that when an engine reset hits a *paging* packet, "all devices that own
  allocations referenced by that paging packet are put in the error state as well". The page also
  says the scheduler may put a device in error "even though the packet eventually completed".
  Our device being reset as a bystander of video memory manager (VidMm) paging fits RESET: we
  are reset, but no context of ours is blamed (that would be HUNG). It also fits the empty DRED
  ("0 lists looked at").
- **Most likely cause:** heavy video-memory over-commit (local over budget, shared near budget,
  RAM short). It makes VidMm page constantly. Our frames slow to seconds (kind A: a timeout on
  long work). Or a paging operation that touches our allocations is reset or fails (kind B: our
  device reset as a bystander).
- **The cheapest diagnostic:** one log line at the loss (section 5). Before any run, the user
  can also query three event logs from an elevated prompt, which covers the past resets (section 5).

## 1. Facts about this PC (read only)

| What | Value | Source |
|---|---|---|
| TdrDelay | **8 s** (not 2 s; our "2 s" is our own wait in `ValueWriter`, list.cpp) | `reg query HKLM\SYSTEM\CurrentControlSet\Control\GraphicsDrivers` |
| TdrDdiDelay | not set (default 5 s) | same |
| TdrLevel | 3 (recover) | same |
| TdrLimitCount / TdrLimitTime | not set (defaults 5 / 60 s) | same |
| HwSchMode | 2 (hardware-accelerated GPU scheduling on) | same |
| RAM | 15.9 GiB; commit limit 63.9 GiB; pagefile 48 GiB, **peak use 6.9 GiB** | Win32_ComputerSystem, Win32_PageFileUsage |
| GPU | AMD Radeon RX 9060 XT, driver 32.0.32029.2010. Engines: 0 3D, 1 Copy, 2 Compute 0, 3 Copy, 4 Timer 0, 5 Security 1, 6 Video JPEG, 7 Video Codec | Win32_VideoController; "GPU Engine" counter instances (luid 0x9AF5) |
| Our queues | **one** D3D12 DIRECT queue (`host_gpu.cpp`, `qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT`). Title queues are held and replayed onto it. No copy queue, no compute queue. | source |
| DirectStorage | emulated on the CPU (`storage/dstorage.cpp`, zlib on the CPU). No GPU queue. | source, "dstorage: zlib stream" lines |
| BVH builder | off in every run ("ray-tracing structure builder (off)" in the skip counts) | logs |

## 2. What was in flight before each reset

| Run, line | Frame | GPU local / budget | Shared / budget | Our fence stalled ≥2 s just before? | Live dump | Just before the reset |
|---|---|---|---|---|---|---|
| lab 1202-2123, 4251 | ~2066 | 13.7-14.6 / 14.3 | 6.6-6.7 / 7.3 | no (0 lines in the run) | **none** | A draw at 703 ms per call (1478 ms in 3 calls), slow GPU timing overall |
| 0139, 4532 | ~2562 | 14.3-14.4 / 14.2 (bindings) | 5.9 / 7.2 | **no**. Its 3 lines (4477, 4483, 4484) were about 50 lines and 2 script captures earlier, and those lists finished | **none** | "the card has 0 B free, its shared memory none either" ×4. "a heap of lazy-pool tiles in system memory not made" ×4 (only this run). 13 pipelines refused. Commit 31.7-33.8 GiB |
| 0203, 3312 | ~1690-1720 | 14.4-14.6 / 14.5 | 6.0-6.3 / 7.3 | no (0 lines) | **none** | 24ea80d5 split dispatches: 31 parts, 8 rounds, 80 MiB scratch, 14.4-14.9 ms each. Mesh pipelines compiled in 3.5 s. A held wait let go |
| 0250, 3328 | 1501 | 14.3 / 14.5 | 6.7 / 7.3 | no (0 lines) | **none** | "card 0 B free" ×4. **24ea80d5 took 34.3 ms twice** (13.9 ms right after; 14-15 ms in other runs): the GPU was slowing. Waits let go at presents |
| 0259 #1, 3776 | ~1500 | 14.5 / 14.5 (bindings; frame 1500: 13.3) | 6.8 / 7.3 | **yes**, line 3739: fence 4403 of 4404. A held queue let go after 3015 ms | **03:02:58** | Split rounds cut to 6 and then 3 of 8. 614a80d5 refused (0x80004005, 808 KB of DXIL). Dispatches waiting for its pipeline |
| 0259 #2, 3902 | (second device) | (new device) | | **yes**, line 3896: fence 4457 of 4458 | **03:03:08** | 24ea80d5's 31-part split program made again, and the 128 MiB split scratch set up (main session's reading) |
| 0245, no loss | 1500-1537 | 13.7-14.2 / 14.4 | 5.8-6.8 / 7.3 | no | none | Same 24ea80d5 splits and "card 0 B free" ×4. **Same pressure, survived** |
| 0237, forced loss only | 1740-1800 | 12.0-14.4 / 14.4 | 6.1-6.8 / 7.3 | no | none | Mostly lower local use |
| 0108 (hung) | 3000-3369 | 13.9 / 14.5 | 6.2 / 7.3 | yes (4 lines) | 01:22:56 + 01:23:00 | Page fault (868f80d5 family) |

Other things in flight:
- **Uploads:** about 0.9 to 1.7 GiB per 5 s before every reset (texture uploads "made", "GPU
  write/map", "live check"). That is the same in 0108 and 0245, so it does not tell the runs apart.
- **Lazy-pool tiles in system memory:** 256 MiB in 0108, 448 to 704 MiB later (0245 included).
- **Page-table flushes:** nothing unusual logged before any reset.

The stalled submissions name only their **first 16** programs (`programs_between` stops at 16), so
the long dispatch inside them is not named. The same heads recur:
- `dcaa80d5 dedb80d5 e6cc80d5 ffcd80d5 a10380d5 287980d5 ...` (sometimes after `f12a80d5`) in
  0108 (4510, 4974), 0139 (4483) and 0259 #1 (3739).
- `f5cf80d5 85d880d5 42be80d5 72aa80d5 9a2880d5 ...` in 0139 (4477) and 0259 #2 (3896).

These are fixed stages of the frame, not one bad program. In 0139 the same stalled stage
**finished** about a minute before the reset.

## 3. Step 2: what is new since 0108

| Candidate | In 0108 and earlier? | In 0245 (no loss)? | Verdict |
|---|---|---|---|
| Split programs' scratch (u3, 80-128 MiB), 24ea80d5 31 parts | yes: 8 split lines in every run since 1202-2006 | yes | Not new. It is in flight before 0203, 0250 and 0259, but it is a frame-long constant, and in 0250 it slowed down (34 ms) rather than caused the stall |
| Video memory at or over the budget | yes (0108: 13.9/14.5; lab 2123: 14.6/14.3) | yes | Not new, and present at **every** reset |
| "No room for more lazy-pool tiles: 0 B free, shared none either" | no (once in 1202-2205) | yes | New from 0139, but 0245 survived it |
| Copy queue | none; one DIRECT queue | | Ruled out on our side. VidMm's own paging runs on the copy engines regardless |
| BVH builder | off | off | Ruled out |
| DirectStorage | CPU-side | | Ruled out |
| Commit cap 32 GiB → "what Windows has free" (95bc22d, from 0139) | 0108 hit the 32 GiB cap 254 times | | Only 0139 went past 32 GiB (33.8). 0203/0250/0259 were at 22-25 GiB. More commit means more RAM pressure, not a trigger |
| Reattach (42cc89d and later) | | | After the loss. It is not a cause, except that 0259's second device reset too |

## 4. What the docs say

- DXGI_ERROR page (learn.microsoft.com/windows/win32/direct3ddxgi/dxgi-error):
  - HUNG: "The application's device failed due to badly formed commands sent by the application."
    It is a design-time issue.
  - RESET: "The device failed due to a badly formed command. This is a run-time issue; The
    application should destroy and recreate the device."
- D3DKMT_DEVICEEXECUTION_STATE (the kernel's device states behind them) lists RESET ("The device
  is reset") as separate from HUNG ("unable to continue"), ERROR_OUTOFMEMORY ("could not page-in
  all of the required allocations into video memory at the same time"), ERROR_DMAFAULT and
  ERROR_DMAPAGEFAULT. Our past page faults came back as HUNG with a DRED page fault. These come
  back as RESET with nothing.
- TDR (display/timeout-detection-and-recovery, tdr-registry-keys, tdr-changes-in-windows-8):
  - TdrDelay is "the number of seconds that the GPU can delay the preempt request from the GPU
    scheduler".
  - Engine timeouts (bug check 0x141) "don't contribute to the GPU hang count".
  - Engine-level reset: render packets of other devices are resubmitted. But "if the engine reset
    affected a paging packet, the GPU scheduler follows the engine reset with an adapter-wide
    reset. All devices that own allocations referenced by that paging packet are put in the error
    state as well".
  - A packet the scheduler sees as aborted puts its device in error "even though the packet
    eventually completed".
  - An adapter-wide reset purges all allocations from video memory.
- Console SDK docs (gdkx-docs): Xbox titles never see DEVICE_REMOVED or RESET; only the PC
  samples handle them at Present. There is nothing to model from the console here.

## 5. The live dumps, and the cheapest diagnostic

**The WATCHDOG dumps** are kernel-generated triage minidumps: registers and stack only, and
`dxgkrnl!_TDR_RECOVERY_CONTEXT` is not in public symbols. All are 0x141, bucket
`LKD_0x141_IMAGE_amdkmdag.sys`, and all have the same stack: `dxgmms2!VidSchiWorkerThread` →
`VidSchiCheckHwProgress` → `VidSchiResetEngines` → `VidSchiResetHwEngine` →
`dxgkrnl!TdrCollectDbgInfoStage1`. So the GPU scheduler saw an engine make no progress and reset
it. They cannot name the process.
- Some hung losses left **two** dumps, 4 s apart, with two different scheduler node objects
  (`…d7000` arg 1, then `…ea000` arg 4): 0053/0054 (run 0051) and 0122/0123 (run 0108). 2236/2237
  are 10 s apart; only 2237 was opened (`…ea000`, 4). Others left one: 0101 (run 0059) and 0105
  (run 0102), both `…d7000`, 1.
- 0259's are 0302 (`…ea000`, 4) and 0303 (`…d7000`, 1). They may be one reset each, or both from
  the first reset. Without timestamps in our log, this cannot be told apart.

**The one cheapest diagnostic** (a log line the main session adds; no switch, no extra run):

> At the loss, next to "the device was lost (0x…)", log one line:
> - the **wall-clock time** (hh:mm:ss.mmm);
> - the host fence: completed value, last signaled value, and **ms since the completed value last
>   changed** (keep the time of the last change in `ValueWriter` or `HostGpu::done`);
> - `QueryVideoMemoryInfo` for LOCAL and NON_LOCAL (usage, budget);
> - `GlobalMemoryStatusEx` (**available RAM** of total, available commit);
> - the split and sliced programs among the unfinished submissions (all of them, not the first 16).
>
> Add the wall-clock time to the "lists still running after 2 s" line too.

How to read the next reset:
- **Fence unchanged for about 8 s or more, and a live dump at that time:** kind A. Our own work
  (or work slowed by paging) exceeds TdrDelay. Find the long dispatch from the full program list.
- **Fence changed less than 2 s ago, no dump, local over budget and RAM nearly gone:** kind B. Our
  device was reset as a bystander of paging. The fix direction is to stay inside what the system
  reports:
  - the DXGI local budget, which we exceed now (14.4 of 14.2, 14.6 of 14.5);
  - the non-local budget;
  - available RAM. Shared GPU memory takes RAM from the 15.9 GiB.

  These are all reported values, not invented caps.

**Free check on the past resets (the user, elevated PowerShell; no run needed).** Our account is
refused these logs.
```
Get-WinEvent -LogName Microsoft-Windows-DxgKrnl-Admin, Microsoft-Windows-DxgKrnl-Operational, Microsoft-Windows-Kernel-LiveDump/Operational -MaxEvents 2000 |
  Where-Object { $_.TimeCreated -ge '2026-12-03 01:35' -and $_.TimeCreated -le '2026-12-03 03:05' } |
  Format-List TimeCreated, LogName, Id, Message
```
Any TDR, engine reset or skipped live dump between 01:39-02:02 (0139), 02:03-02:07 (0203) and
02:50-02:55 (0250) settles whether kind B had a reset somewhere on the adapter.

## 6. What this does not explain

0245 ran at the same video memory, shared memory and "0 B free", with the same split program and
uploads, and survived. Over-commit makes a reset likely; it does not make one certain. Kind B's
trigger (which paging packet, on which engine) needs the event logs above or a GPUView/WPR capture
(`wpr -start GPU -filemode`, then `wpr -stop gpu.etl`, run by the user during a run). The
capture is heavier than the log line, so it is the second step, not the first.
