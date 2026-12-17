// am-rmv: records and reads Radeon Memory Visualizer traces (docs/notes/memory-plan.md, step 3).
#pragma once

#include <cstddef>
#include <cstdio>

// Writes where the trace's process had its video memory at the end of the trace, the moment of the
// dump (report.cpp); with `made_within` > 0 also what was made in its last `made_within` seconds.
// Returns 0, or 1 when RMV cannot read the trace.
int report(const char* path, size_t top, double made_within, std::FILE* out);

// Records a trace of one run of `process` (record.cpp): AMD's RadeonDeveloperPanelCLI at `cli`, in
// `mode` (L"memory": a Radeon Memory Visualizer trace; L"profiling": a Radeon GPU Profiler capture
// of one frame), under a pseudo console. <trace>.ready appears once it traces programs that start;
// <trace>.dump (made by scripts\stop-run-when.ps1) has it dump the trace while the program still
// runs (for a profile: the frame after it is captured). A memory trace's report goes to
// <trace minus .rmv>.txt; the CLI's words go to .cli.txt. Returns 0 when a trace was saved.
int record(const wchar_t* cli, const wchar_t* trace, const wchar_t* process, unsigned minutes, const wchar_t* mode);
