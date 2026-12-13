#pragma once

// americas --compile [lifted | lifted-used]: the lifted compute pipelines the game will ask for,
// made before a game run, with a live view of the progress (done, of how many, failed, what is
// being compiled now, the time left). `lifted`: every installed lifted compute program with the
// title root signatures runs used; `lifted-used` (the default): only the programs game runs
// dispatched (cache\d3d12\used.txt). Graphics and mesh pipelines are made by the runs.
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
