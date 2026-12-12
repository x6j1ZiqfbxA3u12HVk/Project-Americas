#pragma once

#include <filesystem>
#include <set>
#include <string>

namespace am::tools {

// Every console program of the corpus through the RDNA 2 decoder; counts, failures by reason,
// instruction histogram, written as JSON.
int survey(const std::filesystem::path& pack_dir, const std::filesystem::path& out_json);

// A listing of one container's programs (`wanted`: a hash prefix). With `raw_dir`, each
// program's code is also written there as <hash>_<n>.bin.
int disasm(const std::string& wanted, const std::filesystem::path& pack_dir, const std::filesystem::path& raw_dir);

// The markers of every program with an instruction whose name starts with `prefix` (reached
// code only), one a line on stdout, the count on stderr: which programs a translator change to
// that instruction touches (e.g. image_bvh: the ray-tracing programs).
int uses(const std::string& prefix, const std::filesystem::path& pack_dir);

// Where the descriptors of the programs a run used come from (`used_file`: cache\d3d12\used.txt):
// per use of a T#, S# or V#, a table or heap at a fixed or computed place, a root address, memory,
// or each lane its own. How far binding the host's views directly (as the references do) reaches.
int intent(const std::filesystem::path& used_file, const std::filesystem::path& pack_dir);

// The decompile (shader/lift.h): the programs of the containers whose names start with `wanted`
// (or with "cs", every compute program) lifted back to DXIL, assembled and validated, written
// to `out_dir` as <container>_<n>.dxil with its root signature (.rs) and the game's program
// (.game.bin) for the round trip; lift.tsv and a summary of what is refused, by reason.
int lift(const std::string& wanted, const std::filesystem::path& pack_dir, const std::filesystem::path& out_dir);
// pso <compute dxil>: this PC's D3D12 driver compiles it, timed (pso_cmd.cpp; a lab measure).
int pso(const std::wstring& path);
// --install: validated PC forms also into <cache>/shaders/lifted, by marker (lift_cmd.cpp).
void lift_install(bool on, const std::filesystem::path& pack_dir);
// install-rs: each lift directory's root signatures (<name>.rs) into <cache>/shaders/lifted as
// <marker>.rs, beside the installed program when it is the very one that lift made.
int install_root_signatures(const std::vector<std::filesystem::path>& raw_dirs, const std::filesystem::path& pack_dir);

}  // namespace am::tools

namespace am::tools {

// One container's programs through the translator: HLSL written to `out_dir`, each compiled
// with DXC, failures named.
int translate(const std::string& wanted, const std::filesystem::path& pack_dir, const std::filesystem::path& out_dir);
// Lab (--slots): every program this run translates takes the slot form (TranslateInput::slot_map),
// listed in slot-form.txt or not.
void slot_form_for_all();

// Every program through the translator: what translates, by stage; which instructions hold
// the rest up; DXC on a sample of `compile_sample` translations.
int image_survey(const std::filesystem::path& pack_dir);
// Compiles, with the runtime's binding, the programs the game's saved pipelines use (or every
// program with `all`) to <out>\<marker>.dxil, where the runtime looks them up. Resumable: what
// is there is skipped. With `refresh` programs already compiled are translated again, and only
// those whose source changed (a translator fix) are compiled again. Compiled DXIL is also kept
// by its source's content key (dxil\by-source): no source is ever compiled twice, under any
// marker or translator version. Files from before content keys are adopted as they are.
// The shader service: compiles what the running game waits for first, then the rest.
int invalidate_loops(const std::filesystem::path& pack_dir, const std::filesystem::path& runtime_dir,
                     const std::filesystem::path& out_dir, bool apply);
int serve(const std::filesystem::path& pack_dir, const std::filesystem::path& runtime_dir, const std::filesystem::path& out_dir,
          unsigned jobs,
          const std::filesystem::path& log = {}, bool everything = false);
int precompile(const std::filesystem::path& pack_dir, const std::filesystem::path& runtime_dir,
               const std::filesystem::path& out_dir, bool all, const std::filesystem::path& hlsl_dir = {},
               bool refresh = false, const std::set<std::string>* only = nullptr);
// Every program through our own compiler (goto form, shader/dxil) and the validator; one container in `every`.
int ours_survey(const std::filesystem::path& pack_dir, const std::filesystem::path& out_json, size_t every);
int translation_survey(const std::filesystem::path& pack_dir, const std::filesystem::path& out_json, size_t compile_sample,
                       const std::filesystem::path& hlsl_dir = {});

}  // namespace am::tools
