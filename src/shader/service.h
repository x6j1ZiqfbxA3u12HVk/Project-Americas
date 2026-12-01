#pragma once

// What the shader service (`am-shaders serve`) and the runtime that starts it agree on.

namespace am::shader {

// Held by the running service: one service at a time.
inline constexpr wchar_t kServiceMutex[] = L"Local\\AmericasShaderService";
// Set to ask the running service to stop (the runtime does, when a newer am-shaders.exe exists).
inline constexpr wchar_t kServiceStopEvent[] = L"Local\\AmericasShaderServiceStop";
// <cache>\shaders\service\running.txt: the full path of the executable the service runs from,
// written by the service when it starts.
inline constexpr wchar_t kServiceFolder[] = L"service";
inline constexpr wchar_t kServiceRunningFile[] = L"running.txt";
// <dxil dir>\current-form.txt: programs (markers, or "<ps>~<ms>") a pipeline uses that AMD's
// compiler crashed on (the compile's pipeline step lists them). They take today's translation;
// every other program keeps DXIL made from an older but equivalent form (TranslateInput's
// entry_wqm_quad_reads), so such a change does not compile thousands of programs again.
inline constexpr wchar_t kCurrentFormFile[] = L"current-form.txt";

}  // namespace am::shader
