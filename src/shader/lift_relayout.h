#pragma once
// The lift's layout passes (lift.cpp): the console compiler's code laid out again, as DXC's
// program had its blocks, before the walk (each its comment in lift_relayout.cpp); and the
// patches a program gets first (merged ES / GS prologues, POPS waits). `origin`: each dword's place
// in the original code, kept with it.

#include <cstdint>
#include <vector>

#include "shader/console_program.h"

namespace am::shader {

bool relayout_once(std::vector<uint32_t>& code, std::vector<int64_t>& origin);
bool relayout_tail(std::vector<uint32_t>& code, std::vector<int64_t>& origin);
bool relayout_unshare(std::vector<uint32_t>& code, std::vector<int64_t>& origin, bool loose = false);
bool relayout_tail_body(std::vector<uint32_t>& code, std::vector<int64_t>& origin);
bool relayout_cross(std::vector<uint32_t>& code, std::vector<int64_t>& origin);
bool relayout_rotate(std::vector<uint32_t>& code, std::vector<int64_t>& origin);
bool relayout_rpo(std::vector<uint32_t>& code, std::vector<int64_t>& origin);
bool relayout_wwm_tail(std::vector<uint32_t>& code, std::vector<int64_t>& origin);
bool relayout_latch_above(std::vector<uint32_t>& code, std::vector<int64_t>& origin);
// The last resort's steps (tried only where every other layout fails).
bool relayout_body_above(std::vector<uint32_t>& code, std::vector<int64_t>& origin);
bool relayout_latch_turn(std::vector<uint32_t>& code, std::vector<int64_t>& origin);
// Any of them (the first that moves code).
bool relayout_extra(std::vector<uint32_t>& code, std::vector<int64_t>& origin);
void merged_patches(HwStage stage, std::vector<uint32_t>& code);
void pops_unwait(std::vector<uint32_t>& code);
void far_endpgm(std::vector<uint32_t>& code, bool drop_empty);

}  // namespace am::shader
