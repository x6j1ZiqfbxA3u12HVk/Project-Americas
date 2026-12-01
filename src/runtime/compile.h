#pragma once

// americas --compile [all]: every shader and pipeline the game needs, made before a game run, in
// one program, in one order of priority, with a live view of the progress by kind (shaders,
// compute, graphics and mesh pipelines: done, of how many, failed, what is being compiled now and
// its size, the time left).
//
// The order: (1) the shaders the game's pipelines use (those runs waited for first, then the
// largest), (2) the compute pipelines (those runs waited for, then those they dispatched),
// (3) the graphics and mesh pipelines runs made (in the order they were first made); with
// `all`, then every other shader and compute program. A pipeline is built after its shaders, so
// none is left waiting for one.
//
// Pipelines are built in this executable: AMD's driver caches compiled pipelines per executable,
// so only builds in americas.exe serve game runs. Its compiler can crash the process on a
// pipeline: the program supervises itself (a worker process of the same executable does the
// work); after a crash it tries the pipelines that were being built one at a time, puts the one
// that crashes on cache\d3d12\prebuild-skip.txt and goes on. A worker whose private memory
// passes the PC's physical memory is ended the same way (the item it was on is skipped).
//
// Log: logs\compile.log.

#include <filesystem>
#include <string>

namespace am::rt {

int compile_everything(const std::string& mode, const std::filesystem::path& cache_dir, const std::filesystem::path& logs_dir);

}  // namespace am::rt
