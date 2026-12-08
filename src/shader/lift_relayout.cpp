#include "shader/lift_relayout.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <string_view>

#include "shader/rdna2.h"

namespace am::shader {
namespace {
namespace rd = rdna2;
using rd::Field;
constexpr uint32_t kExecLo = 126;
}  // namespace
constexpr uint32_t kSnop = 0xBF800000u;
// The instruction after an s_getpc_b64: s_add_u32 (SOP2 op 0) adds its literal, s_sub_u32 (op 1,
// a far branch backwards) takes it away.
static int64_t pc_sign(uint32_t w) { return ((w >> 23) & 0x7Fu) == 1 ? -1 : 1; }
static bool sopp_branch(uint32_t w, int64_t at, int64_t& target, bool& uncond) {
  if ((w >> 23) != 0x17F) return false;
  const uint32_t op = (w >> 16) & 0x7F;
  if (op != 2 && !(op >= 4 && op <= 10) && op != 23 && op != 24) return false;  // s_branch, s_cbranch_*
  target = at + 1 + static_cast<int16_t>(w & 0xFFFF);
  uncond = op == 2;
  return true;
}
bool relayout_once(std::vector<uint32_t>& code, std::vector<int64_t>& origin) {
  std::vector<size_t> starts;
  std::vector<uint32_t> len;
  for (size_t i = 0; i < code.size();) {
    rd::Instruction x;
    if (rd::decode(code, i, x) != rd::DecodeStatus::Ok || !x.info) break;
    starts.push_back(i);
    len.push_back(x.dwords);
    i += x.dwords;
  }
  const auto is_start = [&](int64_t q) { return q >= 0 && std::binary_search(starts.begin(), starts.end(), static_cast<size_t>(q)); };
  // Every branch: where it is and where it goes.
  std::vector<std::pair<size_t, int64_t>> branches;
  for (size_t k = 0; k < starts.size(); ++k) {
    int64_t t;
    bool u;
    if (len[k] == 1 && sopp_branch(code[starts[k]], static_cast<int64_t>(starts[k]), t, u)) branches.push_back({starts[k], t});
  }
  for (const auto& [P, B] : branches) {
    int64_t tb;
    bool u;
    sopp_branch(code[P], static_cast<int64_t>(P), tb, u);
    if (!u || B <= static_cast<int64_t>(P) + 1 || !is_start(B)) continue;
    // H: the first instruction after P that is not s_nop.
    size_t H = P + 1;
    while (H < code.size() && code[H] == kSnop) ++H;
    if (static_cast<int64_t>(H) >= B) continue;
    // J: the first unconditional branch at or after B; its target T a block of s_nop /
    // s_waitcnt then `s_branch H`, after an s_endpgm.
    size_t J = 0;
    for (size_t k = 0; k < starts.size(); ++k) {
      int64_t t;
      bool uu;
      if (static_cast<int64_t>(starts[k]) >= B && len[k] == 1 && sopp_branch(code[starts[k]], static_cast<int64_t>(starts[k]), t, uu) && uu) {
        J = starts[k];
        break;
      }
    }
    if (!J) continue;
    int64_t T;
    sopp_branch(code[J], static_cast<int64_t>(J), T, u);
    // (Or J goes straight back to H: 6477bea8, a second if laid out so after the first's move.)
    const bool direct = T == static_cast<int64_t>(H);
    size_t tb2 = SIZE_MAX;
    if (!direct) {
      if (T <= static_cast<int64_t>(J) || !is_start(T)) continue;
      tb2 = static_cast<size_t>(T);
      while (tb2 < code.size() && (code[tb2] == kSnop || (code[tb2] >> 16) == 0xBF8C)) ++tb2;  // s_nop, s_waitcnt
      int64_t back;
      if (tb2 >= code.size() || !sopp_branch(code[tb2], static_cast<int64_t>(tb2), back, u) || !u || back != static_cast<int64_t>(H)) continue;
      // After the end: back over s_nop, s_waitcnt and the other trampolines (`s_branch`; earlier
      // steps made some s_nop) to an s_endpgm.
      size_t q = static_cast<size_t>(T);
      int64_t tt;
      bool uq = false;
      while (q > 0 && (code[q - 1] == kSnop || (code[q - 1] >> 16) == 0xBF8C ||
                       (sopp_branch(code[q - 1], static_cast<int64_t>(q - 1), tt, uq) && uq))) {
        --q;
      }
      if (q == 0 || code[q - 1] != 0xBF810000u) continue;
    }
    // The true side is entered only by P and branches only inside itself (and J); nothing else
    // goes to T (the trampoline; H itself is the skip's target).
    bool clean = true;
    for (const auto& [q, t] : branches) {
      const bool from_in = q >= static_cast<size_t>(B) && q < J, to_in = t >= B && t <= static_cast<int64_t>(J);
      if (q == P || q == J || q == tb2) continue;
      if (from_in != to_in && !(from_in && t == static_cast<int64_t>(J))) clean = false;
      if (!direct && (t == T || t == static_cast<int64_t>(tb2))) clean = false;
    }
    for (size_t q = static_cast<size_t>(B); q < J && clean; ++q) clean = code[q] != 0xBF810000u;  // no s_endpgm in it
    if (!clean) continue;
    // New layout: A | Y=[B, J) | nop (P) | X=[P+1, B) | nop (J) | Z.
    const size_t ylen = J - static_cast<size_t>(B);
    const auto map = [&](int64_t q) -> int64_t {
      if (q >= B && q < static_cast<int64_t>(J)) return static_cast<int64_t>(P) + (q - B);
      if (q == static_cast<int64_t>(P) || q == static_cast<int64_t>(J)) return static_cast<int64_t>(P + ylen);  // (to J: on to H)
      if (q > static_cast<int64_t>(P) && q < B) return q + static_cast<int64_t>(ylen);
      return q;
    };
    std::vector<uint32_t> out(code);
    for (size_t q = static_cast<size_t>(B); q < J; ++q) out[P + (q - static_cast<size_t>(B))] = code[q];
    out[P + ylen] = kSnop;
    for (size_t q = P + 1; q < static_cast<size_t>(B); ++q) out[q + ylen] = code[q];
    out[J] = kSnop;
    if (!direct) out[tb2] = kSnop;
    // Branch offsets and s_getpc_b64 + s_add_u32 literals.
    for (size_t k = 0; k < starts.size(); ++k) {
      const size_t q = starts[k];
      if (q == P || q == J || q == tb2) continue;
      const int64_t nq = map(static_cast<int64_t>(q));
      int64_t t;
      bool uu;
      if (len[k] == 1 && sopp_branch(code[q], static_cast<int64_t>(q), t, uu)) {
        const int64_t d = map(t) - (nq + 1);
        if (d < INT16_MIN || d > INT16_MAX) return false;
        out[static_cast<size_t>(nq)] = (code[q] & 0xFFFF0000u) | (static_cast<uint32_t>(d) & 0xFFFFu);
      }
      if ((code[q] & 0xFF80FFFFu) == 0xBE801F00u && nq != static_cast<int64_t>(q) && k + 1 < starts.size() && len[k + 1] == 2) {
        // s_getpc_b64 then s_add_u32 sN, sN, literal: the literal follows the move.
        const size_t lit = starts[k + 1] + 1;
        const int64_t delta = (nq - static_cast<int64_t>(q)) * 4;
        const int64_t nlit = map(static_cast<int64_t>(starts[k + 1])) + 1;
        out[static_cast<size_t>(nlit)] = static_cast<uint32_t>(static_cast<int64_t>(code[lit]) - pc_sign(code[starts[k + 1]]) * delta);
      }
    }
    {
      std::vector<int64_t> o(out.size(), -1);
      for (size_t q = 0; q < code.size(); ++q) {
        const int64_t nq = map(static_cast<int64_t>(q));
        if (nq >= 0 && static_cast<size_t>(nq) < o.size() && o[static_cast<size_t>(nq)] < 0) o[static_cast<size_t>(nq)] = origin[q];
      }
      origin = std::move(o);
    }
    code = std::move(out);
    return true;
  }
  return false;
}
// A block the back end placed after the program's end (an s_endpgm): entered by one branch P
// from the body, every way out of it a branch to one join M after P in the body. The walk goes
// forward only, so the block goes back in front of M (`s_branch` over it where the code before M
// falls through), as LLVM's code had it before block placement. Every branch's offset follows,
// and each s_getpc_b64 + s_add_u32 pair's literal is computed again (code and data after the
// block may move by the one dword).
bool relayout_tail(std::vector<uint32_t>& code, std::vector<int64_t>& origin) {
  std::vector<size_t> starts;
  std::vector<uint32_t> len;
  for (size_t i = 0; i < code.size();) {
    rd::Instruction x;
    if (rd::decode(code, i, x) != rd::DecodeStatus::Ok || !x.info) break;
    starts.push_back(i);
    len.push_back(x.dwords);
    i += x.dwords;
  }
  constexpr uint32_t kEndpgm = 0xBF810000u;
  std::vector<size_t> ends;  // the s_endpgm instructions
  for (size_t k = 0; k < starts.size(); ++k) {
    if (code[starts[k]] == kEndpgm) ends.push_back(starts[k]);
  }
  if (ends.empty()) return false;
  std::vector<std::pair<size_t, int64_t>> branches;
  for (size_t k = 0; k < starts.size(); ++k) {
    int64_t t;
    bool u;
    if (len[k] == 1 && sopp_branch(code[starts[k]], static_cast<int64_t>(starts[k]), t, u)) branches.push_back({starts[k], t});
  }
  const auto is_start = [&](int64_t q) { return q >= 0 && std::binary_search(starts.begin(), starts.end(), static_cast<size_t>(q)); };
  for (const auto& [P, T] : branches) {
    // The end the block is after: the last s_endpgm before it (an early one, e.g. a discard's
    // exit, may come before the code the block goes back to).
    const auto e = std::lower_bound(ends.begin(), ends.end(), static_cast<size_t>(std::max<int64_t>(T, 0)));
    if (e == ends.begin()) continue;
    const size_t first_end = *std::prev(e);
    if (P >= first_end || T <= static_cast<int64_t>(first_end) || !is_start(T)) continue;
    // U: the first unconditional branch at or after T (the block's end); no s_endpgm before it.
    size_t U = 0;
    bool ok = true;
    for (size_t k = 0; k < starts.size() && ok && !U; ++k) {
      if (static_cast<int64_t>(starts[k]) < T) continue;
      if (code[starts[k]] == kEndpgm) ok = false;
      int64_t t;
      bool u;
      if (len[k] == 1 && sopp_branch(code[starts[k]], static_cast<int64_t>(starts[k]), t, u) && u) U = starts[k];
    }
    if (!ok || !U) continue;
    int64_t M = -1;
    for (const auto& [q, t] : branches) {
      const bool from_in = static_cast<int64_t>(q) >= T && q <= U, to_in = t >= T && t <= static_cast<int64_t>(U);
      if (!from_in && to_in && (q != P || t != T)) ok = false;  // entered only by P, at T
      if (from_in && !to_in) {
        if (M < 0) M = t;
        else if (M != t) ok = false;  // one join
      }
    }
    if (!ok || M <= static_cast<int64_t>(P) || M > static_cast<int64_t>(first_end) || !is_start(M)) continue;
    // Whether the code before M falls through into it (then an s_branch over the block).
    size_t before = 0;
    for (size_t k = 0; k < starts.size() && static_cast<int64_t>(starts[k]) < M; ++k) before = k;
    int64_t tt;
    bool uu = false;
    const bool falls = !(code[starts[before]] == kEndpgm || (len[before] == 1 && sopp_branch(code[starts[before]], static_cast<int64_t>(starts[before]), tt, uu) && uu));
    const size_t ins = falls ? 1 : 0, blen = U + 1 - static_cast<size_t>(T);
    // New order: [0, M) | s_branch | [T, U] | [M, T) | (U, end).
    const auto map = [&](int64_t q) -> int64_t {
      if (q < M) return q;
      if (q >= T && q <= static_cast<int64_t>(U)) return M + static_cast<int64_t>(ins) + (q - T);
      if (q < T) return q + static_cast<int64_t>(ins + blen);
      return q + static_cast<int64_t>(ins);
    };
    std::vector<uint32_t> out(code.begin(), code.begin() + M);
    if (falls) out.push_back(0xBF820000u | static_cast<uint32_t>(blen));  // s_branch over the block
    out.insert(out.end(), code.begin() + T, code.begin() + static_cast<int64_t>(U) + 1);
    out.insert(out.end(), code.begin() + M, code.begin() + T);
    out.insert(out.end(), code.begin() + static_cast<int64_t>(U) + 1, code.end());
    for (size_t k = 0; k < starts.size(); ++k) {
      const size_t q = starts[k];
      const int64_t nq = map(static_cast<int64_t>(q));
      int64_t t;
      bool u;
      if (len[k] == 1 && sopp_branch(code[q], static_cast<int64_t>(q), t, u)) {
        const int64_t d = map(t) - (nq + 1);
        if (d < INT16_MIN || d > INT16_MAX) return false;
        out[static_cast<size_t>(nq)] = (code[q] & 0xFFFF0000u) | (static_cast<uint32_t>(d) & 0xFFFFu);
      }
      if ((code[q] & 0xFF80FFFFu) == 0xBE801F00u && k + 1 < starts.size() && len[k + 1] == 2) {
        // s_getpc_b64 then s_add_u32 sN, sN, literal: the address the pair made, where it is now.
        const int64_t pc = static_cast<int64_t>(q) + 1, npc = nq + 1;
        const int64_t target = pc * 4 + pc_sign(code[starts[k + 1]]) * static_cast<int32_t>(code[starts[k + 1] + 1]);
        if (target % 4 != 0) return false;
        const int64_t nlit = map(static_cast<int64_t>(starts[k + 1])) + 1;
        out[static_cast<size_t>(nlit)] = static_cast<uint32_t>(pc_sign(code[starts[k + 1]]) * (map(target / 4) * 4 - npc * 4));
      }
    }
    {
      std::vector<int64_t> o(out.size(), -1);
      for (size_t q = 0; q < code.size(); ++q) {
        const int64_t nq = map(static_cast<int64_t>(q));
        if (nq >= 0 && static_cast<size_t>(nq) < o.size() && o[static_cast<size_t>(nq)] < 0) o[static_cast<size_t>(nq)] = origin[q];
      }
      origin = std::move(o);
    }
    code = std::move(out);
    return true;
  }
  return false;
}
// Code the back end shared between two paths (LLVM's tail merging: two switch cases with the
// same body): one path ends `P: s_branch B` back into the other's copy [B, J], which leaves by
// `J: s_branch T` past P. The walk goes forward only, so the shared code is copied back in place
// of P, as DXC's program had it on each path; the branches between J and P into [B, J] (the
// second path's region ends) go to the copy. The copy's dwords keep their origin (the descriptor
// loads listed by it).
bool relayout_unshare(std::vector<uint32_t>& code, std::vector<int64_t>& origin, bool loose) {
  std::vector<size_t> starts;
  std::vector<uint32_t> len;
  for (size_t i = 0; i < code.size();) {
    rd::Instruction x;
    if (rd::decode(code, i, x) != rd::DecodeStatus::Ok || !x.info) break;
    starts.push_back(i);
    len.push_back(x.dwords);
    i += x.dwords;
  }
  constexpr uint32_t kEndpgm = 0xBF810000u;
  std::vector<std::pair<size_t, int64_t>> branches;
  for (size_t k = 0; k < starts.size(); ++k) {
    int64_t t;
    bool u;
    if (len[k] == 1 && sopp_branch(code[starts[k]], static_cast<int64_t>(starts[k]), t, u)) branches.push_back({starts[k], t});
  }
  const auto is_start = [&](int64_t q) { return q >= 0 && std::binary_search(starts.begin(), starts.end(), static_cast<size_t>(q)); };
  for (const auto& [P, B] : branches) {
    int64_t t0;
    bool u0;
    sopp_branch(code[P], static_cast<int64_t>(P), t0, u0);
    if (!u0 || B >= static_cast<int64_t>(P) || !is_start(B)) continue;
    // J: the first unconditional branch at or after B, before P, to T past P.
    size_t J = 0;
    bool ok = true;
    for (size_t k = 0; k < starts.size() && ok && !J; ++k) {
      const size_t q = starts[k];
      if (static_cast<int64_t>(q) < B) continue;
      if (q >= P || code[q] == kEndpgm || (code[q] & 0xFF80FFFFu) == 0xBE801F00u) ok = false;  // (no end, no s_getpc_b64)
      int64_t t;
      bool u;
      if (ok && len[k] == 1 && sopp_branch(code[q], static_cast<int64_t>(q), t, u) && u) J = q;
    }
    if (!ok || !J) continue;
    int64_t T;
    bool u;
    sopp_branch(code[J], static_cast<int64_t>(J), T, u);
    if (T <= static_cast<int64_t>(P)) continue;
    // The copy's branches stay inside it or go past P; nothing else goes back to B (a loop).
    for (const auto& [q, t] : branches) {
      const bool from_in = static_cast<int64_t>(q) >= B && q <= J, to_in = t >= B && t <= static_cast<int64_t>(J);
      if (from_in && !to_in && t <= static_cast<int64_t>(P)) ok = false;
      // Strict (the first layout): nothing past J goes back to B. Loose (tried where the strict
      // layout's lift fails): branches between J and P into [B, J] go to the copy (the second
      // path's other ways in); none past P.
      if (!loose && q != P && q > J && t == B) ok = false;
      if (loose && q != P && q > static_cast<size_t>(P) && t >= B && t <= static_cast<int64_t>(J)) ok = false;
    }
    if (!ok) continue;
    const size_t blen = J + 1 - static_cast<size_t>(B);
    const auto map = [&](int64_t q) -> int64_t { return q <= static_cast<int64_t>(P) ? q : q + static_cast<int64_t>(blen) - 1; };
    const auto copy = [&](int64_t q) -> int64_t { return static_cast<int64_t>(P) + (q - B); };
    std::vector<uint32_t> out(code.begin(), code.begin() + static_cast<int64_t>(P));
    out.insert(out.end(), code.begin() + B, code.begin() + static_cast<int64_t>(J) + 1);
    out.insert(out.end(), code.begin() + static_cast<int64_t>(P) + 1, code.end());
    std::vector<int64_t> o(out.size(), -1);
    for (size_t k = 0; k < starts.size(); ++k) {
      const size_t q = starts[k];
      const bool in = static_cast<int64_t>(q) >= B && q <= J;
      // The original (not P) and, for [B, J], its copy.
      for (int pass = 0; pass < (in ? 2 : 1); ++pass) {
        if (pass == 0 && q == P) continue;
        const int64_t nq = pass ? copy(static_cast<int64_t>(q)) : map(static_cast<int64_t>(q));
        for (uint32_t w = 0; w < len[k]; ++w) o[static_cast<size_t>(nq) + w] = origin[q + w];
        int64_t t;
        bool uu;
        if (len[k] == 1 && sopp_branch(code[q], static_cast<int64_t>(q), t, uu)) {
          const bool to_in = t >= B && t <= static_cast<int64_t>(J);
          const bool to_copy = to_in && (pass == 1 || (q > J && q < P));
          const int64_t d = (to_copy ? copy(t) : map(t)) - (nq + 1);
          if (d < INT16_MIN || d > INT16_MAX) return false;
          out[static_cast<size_t>(nq)] = (code[q] & 0xFFFF0000u) | (static_cast<uint32_t>(d) & 0xFFFFu);
        }
        if (pass == 0 && (code[q] & 0xFF80FFFFu) == 0xBE801F00u && k + 1 < starts.size() && len[k + 1] == 2) {
          // s_getpc_b64 then s_add_u32 sN, sN, literal: the address the pair made, where it is now.
          const int64_t pc = static_cast<int64_t>(q) + 1, npc = nq + 1;
          const int64_t target = pc * 4 + pc_sign(code[starts[k + 1]]) * static_cast<int32_t>(code[starts[k + 1] + 1]);
          if (target % 4 != 0) return false;
          out[static_cast<size_t>(map(static_cast<int64_t>(starts[k + 1]))) + 1] = static_cast<uint32_t>(pc_sign(code[starts[k + 1]]) * (map(target / 4) * 4 - npc * 4));
        }
      }
    }
    // Data after the code (no instruction starts there) keeps its origin.
    for (size_t q = 0; q < code.size(); ++q) {
      if (static_cast<int64_t>(q) > static_cast<int64_t>(P) && o[static_cast<size_t>(map(static_cast<int64_t>(q)))] < 0) o[static_cast<size_t>(map(static_cast<int64_t>(q)))] = origin[q];
    }
    origin = std::move(o);
    code = std::move(out);
    return true;
  }
  return false;
}
// A block past the program's end (as relayout_tail's) that leaves two ways: `U: s_branch M1` into
// code [M1, M2) another path runs too (no branch in it), and conditional jumps to M2, the join
// that code falls into (LLVM's tail merging of `if (a) { x = f(); if (c) body } else { if (d)
// body }`: the second body shared). The block gets its own copy of [M1, M2) in place of U, then
// `s_branch M2`, as DXC's program had it; relayout_tail then puts it back in front of M2. Every
// branch's offset and each s_getpc_b64 + s_add_u32 literal follow the code's new length.
bool relayout_tail_body(std::vector<uint32_t>& code, std::vector<int64_t>& origin) {
  std::vector<size_t> starts;
  std::vector<uint32_t> len;
  for (size_t i = 0; i < code.size();) {
    rd::Instruction x;
    if (rd::decode(code, i, x) != rd::DecodeStatus::Ok || !x.info) break;
    starts.push_back(i);
    len.push_back(x.dwords);
    i += x.dwords;
  }
  constexpr uint32_t kEndpgm = 0xBF810000u;
  std::vector<size_t> ends;
  for (size_t k = 0; k < starts.size(); ++k) {
    if (code[starts[k]] == kEndpgm) ends.push_back(starts[k]);
  }
  if (ends.empty()) return false;
  std::vector<std::pair<size_t, int64_t>> branches;
  for (size_t k = 0; k < starts.size(); ++k) {
    int64_t t;
    bool u;
    if (len[k] == 1 && sopp_branch(code[starts[k]], static_cast<int64_t>(starts[k]), t, u)) branches.push_back({starts[k], t});
  }
  const auto is_start = [&](int64_t q) { return q >= 0 && std::binary_search(starts.begin(), starts.end(), static_cast<size_t>(q)); };
  const auto is_getpc = [&](size_t q) { return (code[q] & 0xFF80FFFFu) == 0xBE801F00u; };
  for (const auto& [P, T] : branches) {
    const auto e = std::lower_bound(ends.begin(), ends.end(), static_cast<size_t>(std::max<int64_t>(T, 0)));
    if (e == ends.begin()) continue;
    const size_t first_end = *std::prev(e);
    if (P >= first_end || T <= static_cast<int64_t>(first_end) || !is_start(T)) continue;
    size_t U = 0;
    bool ok = true;
    for (size_t k = 0; k < starts.size() && ok && !U; ++k) {
      if (static_cast<int64_t>(starts[k]) < T) continue;
      if (code[starts[k]] == kEndpgm) ok = false;
      int64_t t;
      bool u;
      if (len[k] == 1 && sopp_branch(code[starts[k]], static_cast<int64_t>(starts[k]), t, u) && u) U = starts[k];
    }
    if (!ok || !U) continue;
    int64_t M1, M2 = -1;
    bool u1;
    sopp_branch(code[U], static_cast<int64_t>(U), M1, u1);
    for (const auto& [q, t] : branches) {
      const bool from_in = static_cast<int64_t>(q) >= T && q <= U, to_in = t >= T && t <= static_cast<int64_t>(U);
      if (!from_in && to_in && (q != P || t != T)) ok = false;  // entered only by P, at T
      if (from_in && !to_in && q != U) {
        if (M2 < 0) M2 = t;
        else if (M2 != t) ok = false;
      }
    }
    if (!ok || M2 < 0 || M1 <= static_cast<int64_t>(P) || M2 <= M1 || M2 > static_cast<int64_t>(first_end) || !is_start(M1) || !is_start(M2)) continue;
    // [M1, M2): straight code (no branch, end or code-table address in it).
    for (size_t k = 0; k < starts.size() && ok; ++k) {
      const size_t q = starts[k];
      if (static_cast<int64_t>(q) < M1 || static_cast<int64_t>(q) >= M2) continue;
      int64_t t;
      bool u;
      if (code[q] == kEndpgm || is_getpc(q) || (len[k] == 1 && sopp_branch(code[q], static_cast<int64_t>(q), t, u))) ok = false;
    }
    if (!ok) continue;
    const int64_t L = M2 - M1;
    const auto map = [&](int64_t q) -> int64_t { return q <= static_cast<int64_t>(U) ? q : q + L; };
    std::vector<uint32_t> out(code.begin(), code.begin() + static_cast<int64_t>(U));
    out.insert(out.end(), code.begin() + M1, code.begin() + M2);
    out.push_back(0xBF820000u);  // s_branch M2 (offset below)
    out.insert(out.end(), code.begin() + static_cast<int64_t>(U) + 1, code.end());
    std::vector<int64_t> o(out.size(), -1);
    for (size_t q = 0; q < code.size(); ++q) {
      if (q != U) o[static_cast<size_t>(map(static_cast<int64_t>(q)))] = origin[q];
    }
    for (int64_t q = M1; q < M2; ++q) o[static_cast<size_t>(static_cast<int64_t>(U) + q - M1)] = origin[static_cast<size_t>(q)];
    const size_t nb = U + static_cast<size_t>(L);
    o[nb] = origin[U];
    {
      const int64_t d = M2 - static_cast<int64_t>(nb + 1);
      if (d < INT16_MIN) return false;
      out[nb] |= static_cast<uint32_t>(d) & 0xFFFFu;
    }
    for (size_t k = 0; k < starts.size(); ++k) {
      const size_t q = starts[k];
      if (q == U) continue;
      const int64_t nq = map(static_cast<int64_t>(q));
      int64_t t;
      bool u;
      if (len[k] == 1 && sopp_branch(code[q], static_cast<int64_t>(q), t, u)) {
        const int64_t d = map(t) - (nq + 1);
        if (d < INT16_MIN || d > INT16_MAX) return false;
        out[static_cast<size_t>(nq)] = (code[q] & 0xFFFF0000u) | (static_cast<uint32_t>(d) & 0xFFFFu);
      }
      if (is_getpc(q) && k + 1 < starts.size() && len[k + 1] == 2) {
        const int64_t pc = static_cast<int64_t>(q) + 1, npc = nq + 1;
        const int64_t target = pc * 4 + pc_sign(code[starts[k + 1]]) * static_cast<int32_t>(code[starts[k + 1] + 1]);
        if (target % 4 != 0) return false;
        out[static_cast<size_t>(map(static_cast<int64_t>(starts[k + 1]))) + 1] = static_cast<uint32_t>(pc_sign(code[starts[k + 1]]) * (map(target / 4) * 4 - npc * 4));
      }
    }
    origin = std::move(o);
    code = std::move(out);
    return true;
  }
  return false;
}
// A block of a loop's body the back end placed above the loop (LLVM's block placement), X = [T, U]:
// nothing falls into it, every way in is a branch back to T from after it, and it leaves by
// `U: s_branch M1` forward past those branches, its other exits (if any) in a suffix [S, U) that
// is the same code as the instructions just before M1, [Q, M1) (LLVM's cross-jumping: an `if`
// both paths end with, its skip going to the same join). The walk goes forward only (the way in
// looked like a loop's back edge to a tail, "s_cbranch_execz in a loop's back-edge tail"): X is cut
// at S to `s_branch Q` and goes in front of Q (an s_branch over it where the code before Q falls
// through), where the two paths meet again, as DXC's program had it. Every branch's offset and each
// s_getpc_b64 + s_add_u32 literal follow.
bool relayout_cross(std::vector<uint32_t>& code, std::vector<int64_t>& origin) {
  std::vector<size_t> starts;
  std::vector<uint32_t> len;
  for (size_t i = 0; i < code.size();) {
    rd::Instruction x;
    if (rd::decode(code, i, x) != rd::DecodeStatus::Ok || !x.info) break;
    starts.push_back(i);
    len.push_back(x.dwords);
    i += x.dwords;
  }
  constexpr uint32_t kEndpgm = 0xBF810000u;
  std::vector<std::pair<size_t, int64_t>> branches;
  for (size_t k = 0; k < starts.size(); ++k) {
    int64_t t;
    bool u;
    if (len[k] == 1 && sopp_branch(code[starts[k]], static_cast<int64_t>(starts[k]), t, u)) branches.push_back({starts[k], t});
  }
  const auto index = [&](int64_t q) -> int64_t {
    const auto it = std::lower_bound(starts.begin(), starts.end(), static_cast<size_t>(std::max<int64_t>(q, 0)));
    return it != starts.end() && static_cast<int64_t>(*it) == q ? it - starts.begin() : -1;
  };
  const auto is_getpc = [&](size_t q) { return (code[q] & 0xFF80FFFFu) == 0xBE801F00u; };
  for (const auto& [P0, T] : branches) {
    if (T >= static_cast<int64_t>(P0)) continue;  // a way back
    const int64_t kt = index(T);
    if (kt <= 0) continue;
    // Nothing falls into T (s_nop between).
    {
      int64_t kb = kt - 1;
      while (kb > 0 && (code[starts[static_cast<size_t>(kb)]] >> 16) == 0xBF80u) --kb;
      const size_t b = starts[static_cast<size_t>(kb)];
      int64_t t;
      bool u = false;
      if (!(code[b] == kEndpgm || (len[static_cast<size_t>(kb)] == 1 && sopp_branch(code[b], static_cast<int64_t>(b), t, u) && u))) continue;
    }
    // U: the first unconditional branch at or after T (no end, no code-table address before it).
    size_t ku = 0;
    bool ok = true;
    for (size_t k = static_cast<size_t>(kt); k < starts.size() && ok; ++k) {
      if (code[starts[k]] == kEndpgm || is_getpc(starts[k])) ok = false;
      int64_t t;
      bool u;
      if (ok && len[k] == 1 && sopp_branch(code[starts[k]], static_cast<int64_t>(starts[k]), t, u) && u) {
        ku = k;
        break;
      }
    }
    if (!ok || !ku) continue;
    const size_t U = starts[ku];
    int64_t M1;
    bool u1;
    sopp_branch(code[U], static_cast<int64_t>(U), M1, u1);
    const int64_t km1 = index(M1);
    if (km1 < 0 || M1 <= static_cast<int64_t>(U)) continue;
    // Every way in: a branch from after U to T, before M1; the last of them P.
    size_t P = 0;
    for (const auto& [q, t] : branches) {
      const bool from_in = static_cast<int64_t>(q) >= T && q <= U, to_in = t >= T && t <= static_cast<int64_t>(U);
      if (!from_in && to_in && (t != T || q <= U || static_cast<int64_t>(q) >= M1)) ok = false;
      if (!from_in && to_in) P = std::max(P, q);
    }
    if (!ok || !P) continue;
    // The suffix [S, U) the same as [Q, M1), holding every other way out of X.
    size_t ks = ku, kq = static_cast<size_t>(km1);
    const auto nop = [&](size_t k) { return (code[starts[k]] >> 16) == 0xBF80u; };  // s_nop (hazard fillers differ)
    for (;;) {
      while (ks > static_cast<size_t>(kt) && nop(ks - 1)) --ks;
      while (kq > 0 && nop(kq - 1)) --kq;
      if (!(ks > static_cast<size_t>(kt) && kq > 0 && len[ks - 1] == len[kq - 1])) break;
      const size_t a = starts[ks - 1], b = starts[kq - 1];
      int64_t ta = 0, tb = 0;
      bool ua, ub;
      const bool ba = len[ks - 1] == 1 && sopp_branch(code[a], static_cast<int64_t>(a), ta, ua);
      const bool bb = len[kq - 1] == 1 && sopp_branch(code[b], static_cast<int64_t>(b), tb, ub);
      if (ba != bb) break;
      if (ba ? ((code[a] >> 16) != (code[b] >> 16) || ta != tb) : !std::equal(code.begin() + a, code.begin() + a + len[ks - 1], code.begin() + b)) break;
      if (is_getpc(a)) break;
      --ks;
      --kq;
    }
    const size_t S = starts[ks], Q = starts[kq];
    if (static_cast<int64_t>(Q) <= static_cast<int64_t>(P)) continue;
    for (const auto& [q, t] : branches) {
      if (static_cast<int64_t>(q) >= T && q < S && (t < T || t >= static_cast<int64_t>(S))) ok = false;  // [T, S) leaves only at its end
    }
    if (!ok) continue;
    // Cut: [T, S) then `s_branch Q` (in place of S; [S+1, U] dropped). New order:
    // [0, T) | (U, Q) | s_branch over (if it falls) | [T, S) s_branch | [Q, end).
    size_t before = static_cast<size_t>(kq - 1);
    int64_t tt;
    bool uu = false;
    const bool falls = !(code[starts[before]] == kEndpgm || (len[before] == 1 && sopp_branch(code[starts[before]], static_cast<int64_t>(starts[before]), tt, uu) && uu));
    const int64_t ins = falls ? 1 : 0, blen = static_cast<int64_t>(S) - T + 1, clen = static_cast<int64_t>(Q) - static_cast<int64_t>(U) - 1;
    const auto map = [&](int64_t q) -> int64_t {
      if (q < T) return q;
      if (q <= static_cast<int64_t>(S)) return T + clen + ins + (q - T);  // (S: the cut's branch; all of X may be the suffix)
      if (q <= static_cast<int64_t>(U)) return -1;  // dropped
      if (q < static_cast<int64_t>(Q)) return q - (static_cast<int64_t>(U) + 1 - T);
      return q - (static_cast<int64_t>(U) + 1 - T) + ins + blen;
    };
    std::vector<uint32_t> out(code.begin(), code.begin() + T);
    out.insert(out.end(), code.begin() + static_cast<int64_t>(U) + 1, code.begin() + static_cast<int64_t>(Q));
    if (falls) out.push_back(0xBF820000u | static_cast<uint32_t>(blen));
    out.insert(out.end(), code.begin() + T, code.begin() + static_cast<int64_t>(S));
    out.push_back(0xBF820000u);  // s_branch Q: the next dword
    out.insert(out.end(), code.begin() + static_cast<int64_t>(Q), code.end());
    std::vector<int64_t> o(out.size(), -1);
    for (size_t q = 0; q < code.size(); ++q) {
      const int64_t nq = map(static_cast<int64_t>(q));
      if (nq >= 0) o[static_cast<size_t>(nq)] = origin[q];
    }
    o[static_cast<size_t>(T + clen + ins + blen - 1)] = origin[U];
    if (falls) o[static_cast<size_t>(T + clen)] = origin[U];
    for (size_t k = 0; k < starts.size(); ++k) {
      const size_t q = starts[k];
      const int64_t nq = map(static_cast<int64_t>(q));
      if (nq < 0) continue;
      int64_t t;
      bool u;
      if (len[k] == 1 && sopp_branch(code[q], static_cast<int64_t>(q), t, u)) {
        // (Into the dropped suffix: none, [T, S) leaves only at its end.)
        const int64_t nt = t == T && (q > U) ? map(T) : map(t);
        if (nt < 0) return false;
        const int64_t d = nt - (nq + 1);
        if (d < INT16_MIN || d > INT16_MAX) return false;
        out[static_cast<size_t>(nq)] = (code[q] & 0xFFFF0000u) | (static_cast<uint32_t>(d) & 0xFFFFu);
      }
      if (is_getpc(q) && k + 1 < starts.size() && len[k + 1] == 2) {
        const int64_t pc = static_cast<int64_t>(q) + 1, npc = nq + 1;
        const int64_t target = pc * 4 + pc_sign(code[starts[k + 1]]) * static_cast<int32_t>(code[starts[k + 1] + 1]);
        if (target % 4 != 0 || map(target / 4) < 0) return false;
        out[static_cast<size_t>(map(static_cast<int64_t>(starts[k + 1]))) + 1] = static_cast<uint32_t>(pc_sign(code[starts[k + 1]]) * (map(target / 4) * 4 - npc * 4));
      }
    }
    code = std::move(out);
    origin = std::move(o);
    return true;
  }
  return false;
}
// A rotated loop whose first test the back end also put on the way in (LLVM's loop rotation and
// tail duplication): the way in ends `C; s_cbranch_X A; s_branch B` and the back-edge tail above
// the loop's code ends with the same `C; s_cbranch_Y B'` falling into F, where {A, B} and {F, B'}
// are the same two places (X and Y of one condition). The test is the loop's header: the way in
// becomes `s_branch` to the tail's C (the rest s_nop, the length kept), so the tail's start is
// only the latches' (Lifter::lift_tail) and the test is lifted once.
bool relayout_rotate(std::vector<uint32_t>& code, std::vector<int64_t>&) {
  std::vector<size_t> starts;
  std::vector<uint32_t> len;
  for (size_t i = 0; i < code.size();) {
    rd::Instruction x;
    if (rd::decode(code, i, x) != rd::DecodeStatus::Ok || !x.info) break;
    starts.push_back(i);
    len.push_back(x.dwords);
    i += x.dwords;
  }
  const auto opcode = [&](size_t k) -> int {
    if (len[k] != 1 || (code[starts[k]] >> 23) != 0x17F) return -1;
    return static_cast<int>((code[starts[k]] >> 16) & 0x7F);
  };
  // s_cbranch_scc0 4, scc1 5, vccz 6, vccnz 7: the opposite of each.
  const auto flip = [](int op) { return op == 4 ? 5 : op == 5 ? 4 : op == 6 ? 7 : op == 7 ? 6 : -1; };
  const auto target = [&](size_t k) { return static_cast<int64_t>(starts[k]) + 1 + static_cast<int16_t>(code[starts[k]] & 0xFFFF); };
  const auto is_nop = [&](size_t k) { return (code[starts[k]] >> 16) == 0xBF80u; };
  for (size_t kl = 0; kl < starts.size(); ++kl) {
    const int ol = opcode(kl);
    if (ol != 2 && !(ol >= 4 && ol <= 10)) continue;
    const int64_t T = target(kl);
    if (T >= static_cast<int64_t>(starts[kl])) continue;  // a latch: back to T
    const auto it = std::lower_bound(starts.begin(), starts.end(), static_cast<size_t>(std::max<int64_t>(T, 0)));
    if (it == starts.end() || static_cast<int64_t>(*it) != T || it == starts.begin()) continue;
    const size_t kt = static_cast<size_t>(it - starts.begin());
    // The way in, before T (s_nop between): C1; s_cbranch_X A; s_branch B.
    size_t k = kt - 1;
    while (k > 0 && is_nop(k)) --k;
    if (opcode(k) != 2 || k < 2) continue;
    const size_t kb = k, kx = k - 1;
    const int ox = opcode(kx);
    if (flip(ox) < 0) continue;
    size_t kc1 = kx - 1;
    while (kc1 > 0 && is_nop(kc1)) --kc1;
    // (Places compared past s_nop.)
    const auto real = [&](int64_t q) {
      auto w = std::lower_bound(starts.begin(), starts.end(), static_cast<size_t>(std::max<int64_t>(q, 0)));
      while (w != starts.end() && static_cast<int64_t>(*w) == q && is_nop(static_cast<size_t>(w - starts.begin()))) q = static_cast<int64_t>(*++w);
      return q;
    };
    const int64_t A = real(target(kx)), B = real(target(kb));
    // The tail's test: the first conditional branch of those kinds after T, before the latch.
    size_t ky = 0;
    for (size_t q = kt; q < kl; ++q) {
      const int o = opcode(q);
      if (o == 2 || o == 8 || o == 9 || o == 10 || o == 1 /* s_endpgm */) break;
      if (flip(o) >= 0) {
        ky = q;
        break;
      }
    }
    if (!ky || ky + 1 >= starts.size()) continue;
    size_t kc2 = ky - 1;
    while (kc2 > kt && is_nop(kc2)) --kc2;
    if (kc2 < kt || len[kc1] != len[kc2] || !std::equal(code.begin() + starts[kc1], code.begin() + starts[kc1] + len[kc1], code.begin() + starts[kc2])) continue;
    const int oy = opcode(ky);
    const int64_t Bp = real(target(ky)), F = real(static_cast<int64_t>(starts[ky + 1]));
    const bool same_way = (oy == ox && A == Bp && B == F) || (oy == flip(ox) && A == F && B == Bp);
    if (!same_way) continue;
    // The way in: `s_branch C2` at C1, the rest up to T s_nop.
    const int64_t d = static_cast<int64_t>(starts[kc2]) - static_cast<int64_t>(starts[kc1] + 1);
    if (d < INT16_MIN || d > INT16_MAX) continue;
    code[starts[kc1]] = 0xBF820000u | (static_cast<uint32_t>(d) & 0xFFFFu);
    for (size_t w = starts[kc1] + 1; w < static_cast<size_t>(T); ++w) code[w] = 0xBF800000u;
    return true;
  }
  return false;
}
// A POPS program's wait for the overlapping waves (Lifter::pops): `s_cbranch_vccnz L` past
// `S: s_sleep ... s_cbranch_scc0 S` right before L, the loop on src_pops_exiting_wave_id. DXIL has
// no wait (its UAVs are rasterizer ordered): the jump becomes `s_branch L` and the loop s_nops (the
// length kept, so no offset moves).
// A merged ES or GS program run as one vertex or primitive an invocation (as the reference's
// gs_patches, reterrydavis--revictory native.rs): the prologue's EXEC from s3's lane count
// (`s_bfm_b64 exec, sN, 0`, `s_cselect_b64 exec, -1, exec`) goes, every lane runs; a GS's load of
// its GS-VS ring offset from the driver's table (`s_load_dword sN, s[..], 0xb8`) reads 0; an ES's
// jump to the GS half at its end (`s_barrier`, `s_setpc_b64`) goes, the program ends there.
void merged_patches(HwStage stage, std::vector<uint32_t>& code) {
  bool ring_load = false;
  size_t count = 0;
  for (size_t i = 0; i < code.size(); ++count) {
    rd::Instruction x;
    if (rd::decode(code, i, x) != rd::DecodeStatus::Ok || !x.info) return;
    const std::string_view n = x.info->name;
    const bool prologue = count < 12;
    if (prologue && (n == "s_bfm_b64" || n == "s_bfm_b32" || n == "s_cselect_b64" || n == "s_cselect_b32") && x.field(Field::SDST) == kExecLo) {
      for (uint32_t k = 0; k < x.dwords; ++k) code[i + k] = 0xBF800000u;
    } else if (stage == HwStage::Es && (n == "s_barrier" || n == "s_setpc_b64")) {
      for (uint32_t k = 0; k < x.dwords; ++k) code[i + k] = 0xBF800000u;
    } else if (stage == HwStage::Gs && !ring_load && n == "s_load_dword" && x.field(Field::OFFSET) == 0xB8 && x.dwords == 2) {
      code[i] = 0xBE800380u | (x.field(Field::SDATA) << 16);  // s_mov_b32 sN, 0
      code[i + 1] = 0xBF800000u;
      ring_load = true;
    }
    i += x.dwords;
  }
}

void pops_unwait(std::vector<uint32_t>& code) {
  std::vector<size_t> starts;
  for (size_t i = 0; i < code.size();) {
    rd::Instruction x;
    if (rd::decode(code, i, x) != rd::DecodeStatus::Ok || !x.info) break;
    starts.push_back(i);
    i += x.dwords;
  }
  for (size_t k = 0; k + 1 < starts.size(); ++k) {
    rd::Instruction br, sl;
    size_t q = starts[k], q2 = starts[k + 1];
    if (rd::decode(code, q, br) != rd::DecodeStatus::Ok || !br.info || std::string_view(br.info->name) != "s_cbranch_vccnz") continue;
    if (rd::decode(code, q2, sl) != rd::DecodeStatus::Ok || !sl.info || std::string_view(sl.info->name) != "s_sleep") continue;
    const int64_t L = static_cast<int64_t>(starts[k]) + 1 + static_cast<int16_t>(code[starts[k]] & 0xFFFF);
    // The instruction before L: s_cbranch_scc0 back to the s_sleep.
    const auto at = std::lower_bound(starts.begin(), starts.end(), static_cast<size_t>(std::max<int64_t>(L, 0)));
    if (L <= static_cast<int64_t>(starts[k + 1]) || at == starts.end() || static_cast<int64_t>(*at) != L) continue;
    const size_t last = *std::prev(at);
    int64_t t;
    bool u;
    if (!sopp_branch(code[last], static_cast<int64_t>(last), t, u) || ((code[last] >> 16) & 0x7F) != 4 || t != static_cast<int64_t>(starts[k + 1])) continue;
    code[starts[k]] = 0xBF820000u | (code[starts[k]] & 0xFFFFu);  // s_branch L
    for (size_t w = starts[k + 1]; w < static_cast<size_t>(L); ++w) code[w] = kSnop;
  }
  // The section's end: `s_mov_b32 m0, 0` (waits between) and `s_sendmsg MSG_ORDERED_PS_DONE`.
  for (size_t k = 0; k < starts.size(); ++k) {
    rd::Instruction x;
    size_t q = starts[k];
    if (rd::decode(code, q, x) != rd::DecodeStatus::Ok || !x.info || std::string_view(x.info->name) != "s_sendmsg" || (x.field(Field::SIMM16) & 0xF) != 7) continue;
    code[starts[k]] = kSnop;
    for (size_t j = k; j-- > 0;) {
      rd::Instruction y;
      size_t q2 = starts[j];
      if (rd::decode(code, q2, y) != rd::DecodeStatus::Ok || !y.info) break;
      const std::string_view n = y.info->name;
      if (n.starts_with("s_waitcnt") || n == "s_nop") continue;
      if (n == "s_mov_b32" && y.field(Field::SDST) == 124 && y.dwords == 1) code[starts[j]] = kSnop;
      break;
    }
  }
}
// The fallback where the special moves above leave a loop entered under a partial EXEC (blocks of
// several regions interleaved by LLVM's block placement: 78ea1c71's `if (tid == 0)` body after
// the code that follows it, holding that code's loop tail): every block laid out again after
// the blocks that reach it (a topological order of the CFG without its back edges, the edges to
// a block that dominates; the original order where nothing says otherwise), a loop's tail laid
// out above its header (loop-top placement, which the walk takes) kept there. An `s_branch` is
// added where a fall-through no longer follows, dropped where its target now does; every
// branch's offset and each s_getpc_b64 + s_add_u32 literal (the constant data after the code
// moves with the code's new length) are computed again.
bool relayout_rpo(std::vector<uint32_t>& code, std::vector<int64_t>& origin) {
  constexpr size_t kFirst = 6;  // (the program's hash first)
  constexpr uint32_t kEndpgm = 0xBF810000u;
  // The code's end: before the constant data (two s_endpgm, its count, the data, an s_endpgm) or
  // the s_code_end padding.
  size_t e = code.size();
  while (e && code[e - 1] == 0xBF9F0000u) --e;
  size_t code_end = e;
  if (e >= 4 && code[e - 1] == kEndpgm) {
    for (size_t i = e - 3; i >= 2 && e - i <= 0x10000; --i) {
      if (code[i] == kEndpgm && code[i - 1] == kEndpgm && code[i + 1] == e - 1 - (i + 2)) {
        code_end = i + 1;
        break;
      }
    }
  }
  if (code_end <= kFirst) return false;
  std::vector<size_t> starts;
  std::vector<uint32_t> len;
  for (size_t i = kFirst; i < code_end;) {
    rd::Instruction x;
    if (rd::decode(code, i, x) != rd::DecodeStatus::Ok || !x.info) return false;
    const std::string_view nm = x.info->name;
    if (nm == "s_setpc_b64" || nm == "s_swappc_b64" || nm.starts_with("s_cbranch_cdbg") || nm == "s_cbranch_join" || nm == "s_cbranch_g_fork" || nm == "s_cbranch_i_fork") return false;
    starts.push_back(i);
    len.push_back(x.dwords);
    i += x.dwords;
  }
  const auto index_of = [&](int64_t q) -> int64_t {
    const auto it = std::lower_bound(starts.begin(), starts.end(), static_cast<size_t>(std::max<int64_t>(q, 0)));
    return it != starts.end() && static_cast<int64_t>(*it) == q ? it - starts.begin() : -1;
  };
  // Blocks: from each leader (the start, a branch's target, what follows a branch or an end).
  const size_t n = starts.size();
  std::vector<char> leader(n + 1, 0);
  leader[0] = 1;
  leader[n] = 1;
  for (size_t k = 0; k < n; ++k) {
    int64_t t = 0;
    bool u = false;
    const bool br = len[k] == 1 && sopp_branch(code[starts[k]], static_cast<int64_t>(starts[k]), t, u);
    if (br) {
      const int64_t ti = index_of(t);
      if (ti < 0) return false;
      leader[static_cast<size_t>(ti)] = 1;
    }
    if (br || code[starts[k]] == kEndpgm) leader[k + 1] = 1;
  }
  std::vector<size_t> first;  // each block's first instruction (index)
  std::vector<size_t> block_of(n + 1, 0);
  for (size_t k = 0; k < n; ++k) {
    if (leader[k]) first.push_back(k);
    block_of[k] = first.size() - 1;
  }
  const size_t nb = first.size();
  first.push_back(n);
  // Each block's ending: its last instruction a branch (taken: target; conditional: falls
  // through too), an end, or neither (falls through).
  std::vector<int64_t> taken(nb, -1), fall(nb, -1);
  std::vector<char> uncond(nb, 0);
  for (size_t b = 0; b < nb; ++b) {
    const size_t last = first[b + 1] - 1;
    int64_t t = 0;
    bool u = false;
    if (len[last] == 1 && sopp_branch(code[starts[last]], static_cast<int64_t>(starts[last]), t, u)) {
      taken[b] = static_cast<int64_t>(block_of[static_cast<size_t>(index_of(t))]);
      uncond[b] = u;
      if (!u && b + 1 < nb) fall[b] = static_cast<int64_t>(b + 1);
      if (!u && b + 1 >= nb) return false;
    } else if (code[starts[last]] != kEndpgm) {
      if (b + 1 >= nb) return false;
      fall[b] = static_cast<int64_t>(b + 1);
    }
  }
  // Reverse post-order from the entry (the taken successor first), for the dominators.
  std::vector<char> seen(nb, 0);
  std::vector<size_t> post;
  std::vector<std::pair<size_t, int>> stack{{0, 0}};
  seen[0] = 1;
  while (!stack.empty()) {
    auto& [b, step] = stack.back();
    const int64_t next = step == 0 ? taken[b] : step == 1 ? fall[b] : -2;
    if (next == -2) {
      post.push_back(b);
      stack.pop_back();
      continue;
    }
    ++step;
    if (next >= 0 && !seen[static_cast<size_t>(next)]) {
      seen[static_cast<size_t>(next)] = 1;
      stack.push_back({static_cast<size_t>(next), 0});
    }
  }
  std::vector<size_t> rpo_num(nb, SIZE_MAX);
  for (size_t k = 0; k < post.size(); ++k) rpo_num[post[post.size() - 1 - k]] = k;
  std::vector<std::vector<size_t>> preds(nb);
  for (size_t b = 0; b < nb; ++b) {
    if (!seen[b]) continue;
    for (const int64_t t : {taken[b], fall[b]}) {
      if (t >= 0) preds[static_cast<size_t>(t)].push_back(b);
    }
  }
  // Dominators (Cooper, Harvey and Kennedy).
  std::vector<size_t> idom(nb, SIZE_MAX);
  idom[0] = 0;
  for (bool changed = true; changed;) {
    changed = false;
    for (size_t k = 1; k < post.size(); ++k) {
      const size_t b = post[post.size() - 1 - k];
      size_t nd = SIZE_MAX;
      for (const size_t pb : preds[b]) {
        if (idom[pb] == SIZE_MAX) continue;
        if (nd == SIZE_MAX) {
          nd = pb;
          continue;
        }
        size_t x = pb, y = nd;
        while (x != y) {
          while (rpo_num[x] > rpo_num[y]) x = idom[x];
          while (rpo_num[y] > rpo_num[x]) y = idom[y];
        }
        nd = x;
      }
      if (nd != idom[b]) {
        idom[b] = nd;
        changed = true;
      }
    }
  }
  const auto dominates = [&](size_t a, size_t b) {
    if (!seen[b] || !seen[a]) return false;
    for (size_t x = b;; x = idom[x]) {
      if (x == a) return true;
      if (x == 0 || idom[x] == SIZE_MAX) return false;
    }
  };
  // A loop's tail laid out right above its header (LLVM's loop-top placement: the walk takes it,
  // lift_tail) stays glued there; every other block goes after what reaches it (back edges, to a
  // block that dominates, aside), in the original order where nothing says otherwise.
  std::vector<size_t> glue(nb, SIZE_MAX);
  std::vector<char> glued(nb, 0);
  for (size_t b = 0; b + 1 < nb; ++b) {
    const bool only_next = (fall[b] == static_cast<int64_t>(b + 1) && taken[b] < 0) || (uncond[b] && taken[b] == static_cast<int64_t>(b + 1));
    if (only_next && seen[b] && dominates(b + 1, b)) {
      glue[b + 1] = b;
      glued[b] = 1;
    }
  }
  std::vector<size_t> indeg(nb, 0);
  const auto dag = [&](size_t u, int64_t v) { return v >= 0 && !glued[static_cast<size_t>(v)] && !dominates(static_cast<size_t>(v), u); };
  for (size_t b = 0; b < nb; ++b) {
    for (const int64_t t : {taken[b], fall[b]}) {
      if (dag(b, t)) ++indeg[static_cast<size_t>(t)];
    }
  }
  std::set<size_t> ready;
  for (size_t b = 0; b < nb; ++b) {
    if (!glued[b] && indeg[b] == 0) ready.insert(b);
  }
  std::vector<size_t> order;
  while (!ready.empty()) {
    const size_t b = *ready.begin();
    ready.erase(ready.begin());
    if (glue[b] != SIZE_MAX) order.push_back(glue[b]);
    order.push_back(b);
    for (const int64_t t : {taken[b], fall[b]}) {
      if (dag(b, t) && --indeg[static_cast<size_t>(t)] == 0) ready.insert(static_cast<size_t>(t));
    }
  }
  if (order.size() != nb) return false;  // (a cycle not a loop: irreducible)
  bool same_order = true;
  for (size_t k = 0; k < nb; ++k) same_order = same_order && order[k] == k;
  if (same_order) return false;
  // Lay the blocks out; branches to fix: (new place, the block it goes to).
  std::vector<uint32_t> out(code.begin(), code.begin() + kFirst);
  std::vector<int64_t> o(origin.begin(), origin.begin() + kFirst);
  std::vector<size_t> at(nb, 0);
  std::vector<std::pair<size_t, size_t>> fix;
  std::vector<std::pair<size_t, size_t>> pcs;  // (old s_getpc_b64 instruction index, its new place)
  for (size_t k = 0; k < order.size(); ++k) {
    const size_t b = order[k];
    const int64_t next_b = k + 1 < order.size() ? static_cast<int64_t>(order[k + 1]) : -1;
    at[b] = out.size();
    for (size_t i = first[b]; i < first[b + 1]; ++i) {
      const bool last = i + 1 == first[b + 1];
      if (last && taken[b] >= 0) {
        if (uncond[b] && taken[b] == next_b) break;  // (its target follows now)
        fix.push_back({out.size(), static_cast<size_t>(taken[b])});
      }
      if ((code[starts[i]] & 0xFF80FFFFu) == 0xBE801F00u) pcs.push_back({i, out.size()});
      for (uint32_t d = 0; d < len[i]; ++d) {
        out.push_back(code[starts[i] + d]);
        o.push_back(origin[starts[i] + d]);
      }
    }
    if (fall[b] >= 0 && fall[b] != next_b) {
      fix.push_back({out.size(), static_cast<size_t>(fall[b])});
      out.push_back(0xBF820000u);  // s_branch
      o.push_back(origin[starts[first[b + 1] - 1]]);
    }
  }
  for (const auto& [q, b] : fix) {
    const int64_t d = static_cast<int64_t>(at[b]) - static_cast<int64_t>(q + 1);
    if (d < INT16_MIN || d > INT16_MAX) return false;
    out[q] = (out[q] & 0xFFFF0000u) | (static_cast<uint32_t>(d) & 0xFFFFu);
  }
  // The data after the code, moved by the code's new length.
  const int64_t shift = static_cast<int64_t>(out.size()) - static_cast<int64_t>(code_end);
  for (const auto& [i, nq] : pcs) {
    if (i + 1 >= n || len[i + 1] != 2) continue;
    const int64_t pc = static_cast<int64_t>(starts[i]) + 1;
    const int64_t target = pc * 4 + pc_sign(code[starts[i + 1]]) * static_cast<int32_t>(code[starts[i + 1] + 1]);
    if (target < static_cast<int64_t>(code_end) * 4) return false;  // (code addressed as data: not moved)
    out[nq + 2] = static_cast<uint32_t>(target + shift * 4 - static_cast<int64_t>(nq + 1) * 4);
  }
  for (size_t q = code_end; q < code.size(); ++q) {
    out.push_back(code[q]);
    o.push_back(origin[q]);
  }
  code = std::move(out);
  origin = std::move(o);
  return true;
}

}  // namespace am::shader

namespace am::shader {
// A whole-wave section (`s_or_saveexec sS, -1` ... `s_mov exec, sS`: a wave reduction) that ends
// in `s_branch T` into another section's tail (LLVM's tail merge of `c ? WaveActiveMax(x) :
// WaveActiveMin(x)`: the last v_readlane and the s_mov exec shared): the tail [T, E), up to and
// with that s_mov exec, copied in place of the branch, then `s_branch E`, so each section is whole.
bool relayout_wwm_tail(std::vector<uint32_t>& code, std::vector<int64_t>& origin) {
  std::vector<size_t> starts;
  std::vector<uint32_t> len;
  std::vector<std::string_view> names;
  for (size_t i = 0; i < code.size();) {
    rd::Instruction x;
    if (rd::decode(code, i, x) != rd::DecodeStatus::Ok || !x.info) break;
    starts.push_back(i);
    len.push_back(x.dwords);
    names.push_back(x.info->name);
    i += x.dwords;
  }
  const auto exec_restore = [&](size_t k) {
    if (names[k] != "s_mov_b64" && names[k] != "s_mov_b32") return false;
    rd::Instruction x;
    return rd::decode(code, starts[k], x) == rd::DecodeStatus::Ok && x.field(Field::SDST) == kExecLo;
  };
  for (size_t k0 = 0; k0 < starts.size(); ++k0) {
    if (names[k0] != "s_or_saveexec_b64" && names[k0] != "s_or_saveexec_b32") continue;
    rd::Instruction sx;
    if (rd::decode(code, starts[k0], sx) != rd::DecodeStatus::Ok || sx.field(Field::SSRC0) != 193) continue;
    // The section's instructions up to its end or a branch.
    size_t kp = k0 + 1;
    for (; kp < starts.size() && kp < k0 + 64; ++kp) {
      int64_t t;
      bool u;
      if (exec_restore(kp) || (len[kp] == 1 && sopp_branch(code[starts[kp]], static_cast<int64_t>(starts[kp]), t, u))) break;
    }
    if (kp >= starts.size() || exec_restore(kp)) continue;
    const size_t P = starts[kp];
    int64_t T;
    bool u;
    sopp_branch(code[P], static_cast<int64_t>(P), T, u);
    if (!u || T <= static_cast<int64_t>(P) || !std::binary_search(starts.begin(), starts.end(), static_cast<size_t>(T))) continue;
    // [T, E): no branch, end or s_getpc_b64, ending with the s_mov exec.
    size_t kt = static_cast<size_t>(std::lower_bound(starts.begin(), starts.end(), static_cast<size_t>(T)) - starts.begin());
    size_t E = 0;
    bool ok = true;
    for (size_t k = kt; k < starts.size() && k < kt + 8 && ok && !E; ++k) {
      int64_t t2;
      bool u2;
      if (code[starts[k]] == 0xBF810000u || (code[starts[k]] & 0xFF80FFFFu) == 0xBE801F00u ||
          (len[k] == 1 && sopp_branch(code[starts[k]], static_cast<int64_t>(starts[k]), t2, u2))) ok = false;
      else if (exec_restore(k)) E = starts[k] + len[k];
    }
    if (!ok || !E) continue;
    const int64_t blen = static_cast<int64_t>(E) - T;  // the copy; the s_branch stays after it
    const auto map = [&](int64_t q) -> int64_t { return q < static_cast<int64_t>(P) ? q : q + blen; };
    std::vector<uint32_t> out(code.begin(), code.begin() + static_cast<int64_t>(P));
    out.insert(out.end(), code.begin() + T, code.begin() + static_cast<int64_t>(E));
    out.insert(out.end(), code.begin() + static_cast<int64_t>(P), code.end());
    std::vector<int64_t> o(out.size(), -1);
    for (int64_t q = T; q < static_cast<int64_t>(E); ++q) o[static_cast<size_t>(static_cast<int64_t>(P) + (q - T))] = origin[static_cast<size_t>(q)];
    for (size_t k = 0; k < starts.size(); ++k) {
      const size_t q = starts[k];
      const int64_t nq = map(static_cast<int64_t>(q));
      for (uint32_t w = 0; w < len[k]; ++w) o[static_cast<size_t>(nq) + w] = origin[q + w];
      int64_t t;
      bool uu;
      if (len[k] == 1 && sopp_branch(code[q], static_cast<int64_t>(q), t, uu)) {
        // (The section's own branch: past the copy, to E.)
        const int64_t to = q == P ? map(static_cast<int64_t>(E)) : (t == static_cast<int64_t>(P) ? static_cast<int64_t>(P) : map(t));
        const int64_t d = to - (nq + 1);
        if (d < INT16_MIN || d > INT16_MAX) return false;
        out[static_cast<size_t>(nq)] = (code[q] & 0xFFFF0000u) | (static_cast<uint32_t>(d) & 0xFFFFu);
      }
      if ((code[q] & 0xFF80FFFFu) == 0xBE801F00u && k + 1 < starts.size() && len[k + 1] == 2) {
        const int64_t pc = static_cast<int64_t>(q) + 1, npc = nq + 1;
        const int64_t target = pc * 4 + pc_sign(code[starts[k + 1]]) * static_cast<int32_t>(code[starts[k + 1] + 1]);
        if (target % 4 != 0) return false;
        out[static_cast<size_t>(map(static_cast<int64_t>(starts[k + 1]))) + 1] = static_cast<uint32_t>(pc_sign(code[starts[k + 1]]) * (map(target / 4) * 4 - npc * 4));
      }
    }
    for (size_t q = 0; q < code.size(); ++q) {
      if (o[static_cast<size_t>(map(static_cast<int64_t>(q)))] < 0) o[static_cast<size_t>(map(static_cast<int64_t>(q)))] = origin[q];
    }
    origin = std::move(o);
    code = std::move(out);
    return true;
  }
  return false;
}
}  // namespace am::shader

namespace am::shader {
// A far branch (the back end's long-branch expansion, past an s_cbranch's 16-bit reach:
// `s_getpc_b64 sX`, `s_add_u32 sX, sX, lit`, `s_addc_u32 sX+1, sX+1, 0`, `s_setpc_b64 sX`) to an
// s_endpgm: the program's end, so `s_endpgm` in its place (s_nop after it, the length kept).
// drop_empty (not pixel programs, where the end with no thread left is a discard's): the ends
// where EXEC is empty go, no thread runs past them.
void far_endpgm(std::vector<uint32_t>& code, bool drop_empty) {
  const auto has_scalar_stores = [&] {
    for (size_t q = 0; q < code.size();) {
      rd::Instruction x;
      if (rd::decode(code, q, x) != rd::DecodeStatus::Ok || !x.info) break;
      const std::string_view n = x.info->name;
      if (n.starts_with("s_store") || n.starts_with("s_buffer_store") || n.starts_with("s_atomic") || n.starts_with("s_buffer_atomic")) return true;
      q += x.dwords;
    }
    return false;
  };
  // `s_cbranch_execz E; s_branch L; E: s_endpgm; L:` (end where no thread is left): with EXEC
  // empty no thread runs the rest, so the three go (as below).
  int stores = -1;
  for (size_t i = 0; i + 3 <= code.size(); ++i) {
    if (code[i] != 0xBF880001u || (code[i + 1] >> 16) != 0xBF82 || code[i + 2] != 0xBF810000u) continue;
    const uint32_t k = code[i + 1] & 0xFFFFu;  // (s_nop padding after the s_endpgm)
    if (k < 1 || k > 8 || i + 2 + k > code.size()) continue;
    bool pad = true;
    for (uint32_t q = 1; q < k; ++q) pad = pad && (code[i + 2 + q] & 0xFFFF0000u) == kSnop;
    if (!pad) continue;
    if (!drop_empty) break;
    if (stores < 0) stores = has_scalar_stores() ? 1 : 0;
    if (stores) break;
    for (uint32_t q = 0; q < 2 + k; ++q) code[i + q] = kSnop;
  }
  for (size_t i = 0; i + 5 <= code.size(); ++i) {
    const uint32_t w = code[i];
    if ((w & 0xFF80FFFFu) != 0xBE801F00u) continue;  // s_getpc_b64
    const uint32_t sx = (w >> 16) & 0x7F;
    // s_add_u32 sX, sX, literal (SOP2 op 0: 0x80 | sdst << 16 | ssrc1 255 << 8 | ssrc0)
    if (code[i + 1] != (0x80000000u | (sx << 16) | (0xFFu << 8) | sx)) continue;
    // s_addc_u32 sX+1, sX+1, 0 (SOP2 op 4) and s_setpc_b64 sX (SOP1 op 0x20)
    if (code[i + 3] != (0x82000000u | ((sx + 1) << 16) | (0x80u << 8) | (sx + 1))) continue;
    if (code[i + 4] != (0xBE802000u | sx)) continue;
    const int64_t target = (static_cast<int64_t>(i) + 1) * 4 + static_cast<int32_t>(code[i + 2]);
    if (target % 4 || target < 0 || static_cast<size_t>(target / 4) >= code.size() || code[static_cast<size_t>(target / 4)] != 0xBF810000u) continue;
    // `s_cbranch_execnz past; <far branch to the end>` (the long form of `s_cbranch_execz end`):
    // with EXEC empty no thread runs the rest (the program has no scalar stores), so both go.
    const bool execnz_over = i >= 1 && (code[i - 1] >> 16) == 0xBF89 && static_cast<int16_t>(code[i - 1] & 0xFFFF) == 5;
    bool scalar_stores = false;
    if (execnz_over && drop_empty) {
      for (size_t q = 0; q < code.size() && !scalar_stores;) {
        rd::Instruction x;
        if (rd::decode(code, q, x) != rd::DecodeStatus::Ok || !x.info) break;
        const std::string_view n = x.info->name;
        scalar_stores = n.starts_with("s_store") || n.starts_with("s_buffer_store") || n.starts_with("s_atomic") || n.starts_with("s_buffer_atomic");
        q += x.dwords;
      }
    }
    if (execnz_over && drop_empty && !scalar_stores) code[i - 1] = kSnop, code[i] = kSnop;
    else code[i] = 0xBF810000u;
    for (size_t k = 1; k < 5; ++k) code[i + k] = kSnop;
    i += 4;
  }
}
}  // namespace am::shader

namespace am::shader {
// A loop's latch block above its header: the way in `s_branch H` jumps over L = [L0, H) (the
// latch: EXEC restored, the counter stepped; no branch in it), which falls into H, and only
// branches from below H (the back edges) go to L0, the last an `s_branch` at J. L is moved down:
// a copy in place of J's branch, then `s_branch H`; every back edge goes to the copy; the old L
// becomes s_nop. The latch is then below the loop's code, where the walk takes back edges.
bool relayout_latch_above(std::vector<uint32_t>& code, std::vector<int64_t>& origin) {
  std::vector<size_t> starts;
  std::vector<uint32_t> len;
  for (size_t i = 0; i < code.size();) {
    rd::Instruction x;
    if (rd::decode(code, i, x) != rd::DecodeStatus::Ok || !x.info) break;
    starts.push_back(i);
    len.push_back(x.dwords);
    i += x.dwords;
  }
  std::vector<std::pair<size_t, int64_t>> branches;
  for (size_t k = 0; k < starts.size(); ++k) {
    int64_t t;
    bool u;
    if (len[k] == 1 && sopp_branch(code[starts[k]], static_cast<int64_t>(starts[k]), t, u)) branches.push_back({starts[k], t});
  }
  const auto is_nop = [&](size_t q) { return (code[q] >> 16) == 0xBF80u; };
  for (size_t kb = 0; kb + 1 < starts.size(); ++kb) {
    const size_t P0 = starts[kb];
    int64_t H;
    bool u;
    if (len[kb] != 1 || !sopp_branch(code[P0], static_cast<int64_t>(P0), H, u) || !u || H <= static_cast<int64_t>(P0) + 1 || H - static_cast<int64_t>(P0) > 24) continue;
    // L0: the first instruction after P0 that is not an s_nop; L = [L0, H), no branch, no end.
    size_t k = kb + 1;
    while (k < starts.size() && starts[k] < static_cast<size_t>(H) && is_nop(starts[k])) ++k;
    if (k >= starts.size() || starts[k] >= static_cast<size_t>(H)) continue;
    const size_t L0 = starts[k];
    bool ok = true;
    for (size_t q = k; q < starts.size() && starts[q] < static_cast<size_t>(H) && ok; ++q) {
      int64_t t;
      bool uu;
      if (code[starts[q]] == 0xBF810000u || (code[starts[q]] & 0xFF80FFFFu) == 0xBE801F00u ||
          (len[q] == 1 && sopp_branch(code[starts[q]], static_cast<int64_t>(starts[q]), t, uu))) ok = false;
    }
    if (!ok || !std::binary_search(starts.begin(), starts.end(), static_cast<size_t>(H))) continue;
    // Branches into [P0 + 1, H): only to L0, only from below H; the last an s_branch at J.
    size_t J = 0;
    for (const auto& [q, t] : branches) {
      if (t > static_cast<int64_t>(P0) && t < H) {
        if (t != static_cast<int64_t>(L0) || q < static_cast<size_t>(H)) ok = false;
        J = std::max(J, q);
      }
    }
    if (!ok || !J || (code[J] >> 16) != 0xBF82u) continue;
    // Nothing between H and J leaves the loop to before P0 or enters [P0, H) otherwise (checked).
    const int64_t blen = static_cast<int64_t>(H) - static_cast<int64_t>(L0);  // the copy; J's s_branch stays after it
    const auto map = [&](int64_t q) -> int64_t { return q < static_cast<int64_t>(J) ? q : q + blen; };
    std::vector<uint32_t> out(code.begin(), code.begin() + static_cast<int64_t>(J));
    out.insert(out.end(), code.begin() + static_cast<int64_t>(L0), code.begin() + H);
    out.insert(out.end(), code.begin() + static_cast<int64_t>(J), code.end());
    for (size_t q = L0; q < static_cast<size_t>(H); ++q) out[q] = kSnop;
    std::vector<int64_t> o(out.size(), -1);
    for (int64_t q = static_cast<int64_t>(L0); q < H; ++q) o[static_cast<size_t>(static_cast<int64_t>(J) + (q - static_cast<int64_t>(L0)))] = origin[static_cast<size_t>(q)];
    for (size_t kk = 0; kk < starts.size(); ++kk) {
      const size_t q = starts[kk];
      const int64_t nq = map(static_cast<int64_t>(q));
      for (uint32_t w = 0; w < len[kk]; ++w) o[static_cast<size_t>(nq) + w] = origin[q + w];
      int64_t t;
      bool uu;
      if (len[kk] == 1 && sopp_branch(code[q], static_cast<int64_t>(q), t, uu)) {
        const int64_t to = q == J ? H : (t == static_cast<int64_t>(L0) && q > static_cast<size_t>(H) ? static_cast<int64_t>(J) : map(t));
        const int64_t d = to - (nq + 1);
        if (d < INT16_MIN || d > INT16_MAX) return false;
        out[static_cast<size_t>(nq)] = (code[q] & 0xFFFF0000u) | (static_cast<uint32_t>(d) & 0xFFFFu);
      }
      if ((code[q] & 0xFF80FFFFu) == 0xBE801F00u && kk + 1 < starts.size() && len[kk + 1] == 2) {
        const int64_t pc = static_cast<int64_t>(q) + 1, npc = nq + 1;
        const int64_t target = pc * 4 + pc_sign(code[starts[kk + 1]]) * static_cast<int32_t>(code[starts[kk + 1] + 1]);
        if (target % 4 != 0) return false;
        out[static_cast<size_t>(map(static_cast<int64_t>(starts[kk + 1]))) + 1] = static_cast<uint32_t>(pc_sign(code[starts[kk + 1]]) * (map(target / 4) * 4 - npc * 4));
      }
    }
    for (size_t q = 0; q < code.size(); ++q) {
      if (o[static_cast<size_t>(map(static_cast<int64_t>(q)))] < 0) o[static_cast<size_t>(map(static_cast<int64_t>(q)))] = origin[q];
    }
    origin = std::move(o);
    code = std::move(out);
    return true;
  }
  return false;
}
}  // namespace am::shader

// ---- The last resort's layout (lift.cpp tries it only where every other layout fails) ----
namespace am::shader {
namespace {
// The code's instructions: where each starts and its length.
struct Starts {
  std::vector<size_t> at;
  std::vector<uint32_t> len;
  explicit Starts(const std::vector<uint32_t>& code) {
    for (size_t i = 0; i < code.size();) {
      rd::Instruction x;
      if (rd::decode(code, i, x) != rd::DecodeStatus::Ok || !x.info) break;
      at.push_back(i);
      len.push_back(x.dwords);
      i += x.dwords;
    }
  }
  int64_t index(int64_t q) const {
    const auto it = std::lower_bound(at.begin(), at.end(), static_cast<size_t>(std::max<int64_t>(q, 0)));
    return it != at.end() && static_cast<int64_t>(*it) == q ? it - at.begin() : -1;
  }
  bool branch(const std::vector<uint32_t>& code, size_t k, int64_t& target, bool& uncond) const {
    return len[k] == 1 && sopp_branch(code[at[k]], static_cast<int64_t>(at[k]), target, uncond);
  }
};
// A piece of the new layout: old code [from, to), or (from < 0) a new `s_branch` to old `target`.
struct Piece {
  int64_t from, to;
  int64_t target = -1;
  int64_t origin_of = 0;  // a new branch's origin: that old dword's
  bool copy = false;      // a second copy of straight code (no branch in it): its places stay the first's
  int64_t place = -1;     // an old place (a dropped branch to it) that is now this piece's start
};
// The code laid out again from `pieces` (every old dword at most once). A branch (or s_getpc_b64 +
// s_add_u32 address) to an old place goes to that place's new one; `redirect` first sends some
// old places elsewhere (a dropped instruction's: where it went). Fails where a target has no place.
bool rebuild(std::vector<uint32_t>& code, std::vector<int64_t>& origin, const std::vector<Piece>& pieces,
             const std::map<int64_t, int64_t>& redirect = {}) {
  const Starts st(code);
  std::vector<int64_t> pos(code.size() + 1, -1);
  std::vector<char> kept(code.size(), 0);  // placed (not only a copy)
  int64_t n = 0;
  for (const Piece& p : pieces) {
    if (p.place >= 0) pos[static_cast<size_t>(p.place)] = n;
    if (p.from < 0) {
      ++n;
      continue;
    }
    if (p.copy) {
      n += p.to - p.from;
      continue;
    }
    for (int64_t q = p.from; q < p.to; ++q) kept[static_cast<size_t>(q)] = 1, pos[static_cast<size_t>(q)] = n++;
  }
  pos[code.size()] = n;
  const auto map = [&](int64_t q) -> int64_t {
    for (int guard = 0; guard < 8; ++guard) {
      const auto it = redirect.find(q);
      if (it == redirect.end()) break;
      q = it->second;
    }
    return q >= 0 && static_cast<size_t>(q) <= code.size() ? pos[static_cast<size_t>(q)] : -1;
  };
  std::vector<uint32_t> out(static_cast<size_t>(n));
  std::vector<int64_t> o(static_cast<size_t>(n), -1);
  int64_t w = 0;
  for (const Piece& p : pieces) {
    if (p.from < 0) {
      const int64_t d = map(p.target) - (w + 1);
      if (map(p.target) < 0 || d < INT16_MIN || d > INT16_MAX) return false;
      out[static_cast<size_t>(w)] = 0xBF820000u | (static_cast<uint32_t>(d) & 0xFFFFu);
      o[static_cast<size_t>(w)] = origin[static_cast<size_t>(p.origin_of)];
      ++w;
      continue;
    }
    for (int64_t q = p.from; q < p.to; ++q, ++w) {
      out[static_cast<size_t>(w)] = code[static_cast<size_t>(q)];
      o[static_cast<size_t>(w)] = origin[static_cast<size_t>(q)];
    }
  }
  for (size_t k = 0; k < st.at.size(); ++k) {
    const size_t q = st.at[k];
    const int64_t nq = pos[q];
    if (nq < 0 || !kept[q]) continue;
    int64_t t;
    bool u;
    if (st.branch(code, k, t, u)) {
      const int64_t nt = map(t), d = nt - (nq + 1);
      if (nt < 0 || d < INT16_MIN || d > INT16_MAX) return false;
      out[static_cast<size_t>(nq)] = (code[q] & 0xFFFF0000u) | (static_cast<uint32_t>(d) & 0xFFFFu);
    }
    if ((code[q] & 0xFF80FFFFu) == 0xBE801F00u && k + 1 < st.at.size() && st.len[k + 1] == 2) {
      // s_getpc_b64 then s_add_u32 sN, sN, literal: the address the pair made, where it is now.
      const int64_t pc = static_cast<int64_t>(q) + 1, npc = nq + 1;
      const int64_t target = pc * 4 + pc_sign(code[st.at[k + 1]]) * static_cast<int32_t>(code[st.at[k + 1] + 1]);
      if (target % 4 != 0 || map(target / 4) < 0 || pos[st.at[k + 1]] < 0) return false;
      out[static_cast<size_t>(pos[st.at[k + 1]]) + 1] = static_cast<uint32_t>(pc_sign(code[st.at[k + 1]]) * (map(target / 4) * 4 - npc * 4));
    }
  }
  code = std::move(out);
  origin = std::move(o);
  return true;
}
// Whether nothing falls into instruction k (the one before it, s_nop aside, an s_branch or s_endpgm).
bool no_fall(const std::vector<uint32_t>& code, const Starts& st, int64_t k) {
  int64_t kb = k - 1;
  while (kb > 0 && (code[st.at[static_cast<size_t>(kb)]] >> 16) == 0xBF80u) --kb;
  if (kb < 0) return false;
  int64_t t;
  bool u = false;
  return code[st.at[static_cast<size_t>(kb)]] == 0xBF810000u || (st.branch(code, static_cast<size_t>(kb), t, u) && u);
}
}  // namespace

// A block of a loop's body the back end placed above the loop's header (e64e1a81: `if (c) X` at
// the loop's end, X laid out above the header, leaving by `s_branch` back into the back-edge tail
// above it): X = [T, U] is entered only by one `P: s_branch T` after it, nothing falls into it, U
// its first unconditional branch (no s_endpgm before). X goes in place of P, as DXC's program
// had it. The same where X is after P (forward).
bool relayout_body_above(std::vector<uint32_t>& code, std::vector<int64_t>& origin) {
  const Starts st(code);
  std::vector<std::pair<size_t, int64_t>> branches;
  for (size_t k = 0; k < st.at.size(); ++k) {
    int64_t t;
    bool u;
    if (st.branch(code, k, t, u)) branches.push_back({st.at[k], t});
  }
  for (const auto& [P, T] : branches) {
    int64_t t0;
    bool u0;
    sopp_branch(code[P], static_cast<int64_t>(P), t0, u0);
    if (!u0 || T == static_cast<int64_t>(P) + 1) continue;
    const bool fwd = T > static_cast<int64_t>(P);
    const int64_t kt = st.index(T);
    if (kt <= 0 || !no_fall(code, st, kt)) continue;
    size_t ku = 0;
    bool ok = true;
    for (size_t k = static_cast<size_t>(kt); k < st.at.size() && ok; ++k) {
      if (code[st.at[k]] == 0xBF810000u || (code[st.at[k]] & 0xFF80FFFFu) == 0xBE801F00u) ok = false;
      int64_t t;
      bool u;
      if (ok && st.branch(code, k, t, u) && u) {
        ku = k;
        break;
      }
    }
    if (!ok || !ku) continue;
    const size_t U = st.at[ku];
    if (!fwd && U >= P) continue;
    for (const auto& [q, t] : branches) {
      const bool from_in = static_cast<int64_t>(q) >= T && q <= U, to_in = t >= T && t <= static_cast<int64_t>(U);
      if (!from_in && to_in && q != P) ok = false;
    }
    if (!ok) continue;
    // Forward (31e6c3ec: a loop's then side laid out past the latch, jumping back to the else's
    // flip): [0, P) | X | (P, T) | (U, end).
    if (fwd) {
      return rebuild(code, origin,
                     {{0, static_cast<int64_t>(P)}, {T, static_cast<int64_t>(U) + 1}, {static_cast<int64_t>(P) + 1, T},
                      {static_cast<int64_t>(U) + 1, static_cast<int64_t>(code.size())}},
                     {{static_cast<int64_t>(P), T}});
    }
    // [0, T) | (U, P) | X | (P, end); a branch to P goes to T.
    if (!rebuild(code, origin,
                 {{0, T}, {static_cast<int64_t>(U) + 1, static_cast<int64_t>(P)}, {T, static_cast<int64_t>(U) + 1},
                  {static_cast<int64_t>(P) + 1, static_cast<int64_t>(code.size())}},
                 {{static_cast<int64_t>(P), T}})) {
      return false;
    }
    return true;
  }
  return false;
}
// A block the back end placed out of line (after the program's end, as relayout_tail's, or among
// other such blocks) that is entered by several branches from the body, at any of its places, and holds its own branches (a loop):
// Y = [T, U], U an unconditional branch, every branch out of Y to the body, after every way in
// (3c0cd32b: a then side's uniform `if` whose loop goes on to the else's flip; 6f126182: two
// exits, at a join's EXEC restore and right past it). Y goes in front of M, the first of its
// exits (an `s_branch M` over it where the code before M falls through).
bool relayout_tail_multi(std::vector<uint32_t>& code, std::vector<int64_t>& origin) {
  const Starts st(code);
  constexpr uint32_t kEndpgm = 0xBF810000u;
  std::vector<std::pair<size_t, int64_t>> branches;
  for (size_t k = 0; k < st.at.size(); ++k) {
    int64_t t;
    bool u;
    if (st.branch(code, k, t, u)) branches.push_back({st.at[k], t});
  }
  for (size_t kt = 1; kt < st.at.size(); ++kt) {
    const int64_t T = static_cast<int64_t>(st.at[kt]);
    if (code[st.at[kt - 1]] != kEndpgm && !no_fall(code, st, static_cast<int64_t>(kt))) continue;
    // A branch from before T into it (no s_endpgm needed before T: 1a703579's block sits among
    // other out-of-line code).
    bool entered = false;
    for (const auto& [q, t] : branches) entered = entered || (t == T && static_cast<int64_t>(q) < T);
    if (!entered) continue;
    // U: the first unconditional branch past every forward branch from [T, U] that stays after T
    // (none to the program's end; no code-table address).
    int64_t far = T;
    bool ok = true;
    size_t ku = 0;
    for (size_t k = kt; k < st.at.size() && ok; ++k) {
      const int64_t q = static_cast<int64_t>(st.at[k]);
      if (code[st.at[k]] == kEndpgm || (code[st.at[k]] & 0xFF80FFFFu) == 0xBE801F00u) ok = false;
      int64_t t;
      bool u = false;
      if (!ok || !st.branch(code, k, t, u)) continue;
      if (t > far) far = t;
      if (u && q >= far) {
        ku = k;
        break;
      }
    }
    if (!ok || !ku) continue;
    const int64_t U = static_cast<int64_t>(st.at[ku]);
    // Every way out to one M before T; every way in from before M.
    int64_t M = -1;
    for (const auto& [q0, t] : branches) {
      const int64_t q = static_cast<int64_t>(q0);
      const bool from_in = q >= T && q <= U, to_in = t >= T && t <= U;
      if (from_in && !to_in) {
        if (t >= T) ok = false;
        else if (M < 0 || t < M) M = t;
      }
    }
    if (!ok || M < 0 || st.index(M) < 0) continue;
    for (const auto& [q0, t] : branches) {
      const int64_t q = static_cast<int64_t>(q0);
      if ((q < T || q > U) && t >= T && t <= U && q >= M) ok = false;
    }
    // (The code after U is not fallen into from Y: U is unconditional.)
    if (!ok) continue;
    const int64_t km = st.index(M);
    int64_t tt;
    bool uu = false;
    const size_t before = static_cast<size_t>(km - 1);
    const bool falls = km > 0 && !(code[st.at[before]] == kEndpgm || (st.branch(code, before, tt, uu) && uu));
    std::vector<Piece> pieces{{0, M}};
    if (falls) pieces.push_back({-1, -1, M, M});
    pieces.push_back({T, U + 1});
    pieces.push_back({M, T});
    pieces.push_back({U + 1, static_cast<int64_t>(code.size())});
    return rebuild(code, origin, pieces);
  }
  return false;
}
// Straight code two paths end with, shared forward (LLVM's cross-jumping of two switch cases'
// `if (c) A else B`: one case's else jumps into the other's copy of B, 7b8b4e23): `P: s_branch B`
// forward, B entered by nothing else (the code before it falls in), [B, J) without branches, J
// the first place after B that a branch goes to. P becomes a copy of [B, J) and `s_branch J`, as
// DXC's program had it on each path.
bool relayout_unshare_forward(std::vector<uint32_t>& code, std::vector<int64_t>& origin) {
  const Starts st(code);
  constexpr uint32_t kEndpgm = 0xBF810000u;
  std::vector<std::pair<size_t, int64_t>> branches;
  std::set<int64_t> targets;
  for (size_t k = 0; k < st.at.size(); ++k) {
    int64_t t;
    bool u;
    if (st.branch(code, k, t, u)) branches.push_back({st.at[k], t}), targets.insert(t);
  }
  for (const auto& [P, B] : branches) {
    int64_t t0;
    bool u0;
    sopp_branch(code[P], static_cast<int64_t>(P), t0, u0);
    const int64_t kb = st.index(B);
    if (!u0 || B <= static_cast<int64_t>(P) + 1 || kb <= 0 || no_fall(code, st, kb)) continue;
    // The code falling into B writes EXEC last (s_nop and waits aside): B starts a region there
    // (an else's or an if's body), which no branch from outside may enter.
    bool ok = false;
    for (int64_t k = kb - 1; k >= 0; --k) {
      rd::Instruction y;
      if (rd::decode(code, st.at[static_cast<size_t>(k)], y) != rd::DecodeStatus::Ok || !y.info) break;
      const std::string_view n = y.info->name;
      if (n == "s_nop" || n.starts_with("s_waitcnt")) continue;
      ok = n.starts_with("v_cmpx") || (y.has_field(Field::SDST) && y.field(Field::SDST) == kExecLo && n.starts_with("s_"));
      break;
    }
    int64_t J = -1;
    for (size_t k = static_cast<size_t>(kb); k < st.at.size() && ok; ++k) {
      const int64_t q = static_cast<int64_t>(st.at[k]);
      if (q != B && targets.count(q)) {
        J = q;
        break;
      }
      int64_t t;
      bool u;
      if (code[st.at[k]] == kEndpgm || (code[st.at[k]] & 0xFF80FFFFu) == 0xBE801F00u || st.branch(code, k, t, u)) ok = false;
    }
    if (!ok || J < 0) continue;
#pragma warning(suppress : 4996)
    if (std::getenv("AMERICAS_LIFT_EXTRA_TRACE")) std::fprintf(stderr, "unshare forward P %zu B %lld J %lld\n", P, static_cast<long long>(B), static_cast<long long>(J));
    return rebuild(code, origin,
                   {{0, static_cast<int64_t>(P)},
                    {B, J, -1, 0, true, static_cast<int64_t>(P)},
                    {-1, -1, J, static_cast<int64_t>(P)},
                    {static_cast<int64_t>(P) + 1, static_cast<int64_t>(code.size())}});
  }
  return false;
}
// A shared tail reached backwards (255ca6d7: `v_cmpx a` falls into T, and further on `v_cmpx b;
// s_branch T`; [T, U) is straight code under that EXEC, ending in an s_branch out or at the next
// branch target). No loop: the back end merged two paths' tails. The backward branch P takes its
// own copy of [T, U) and a branch to where it ends, so each path runs it under its own EXEC.
static bool writes_exec_before(const std::vector<uint32_t>& code, const Starts& st, int64_t k) {
  for (--k; k >= 0; --k) {
    rd::Instruction y;
    if (rd::decode(code, st.at[static_cast<size_t>(k)], y) != rd::DecodeStatus::Ok || !y.info) return false;
    const std::string_view n = y.info->name;
    if (n == "s_nop" || n.starts_with("s_waitcnt")) continue;
    return n.starts_with("v_cmpx") || (y.has_field(Field::SDST) && y.field(Field::SDST) == kExecLo && n.starts_with("s_"));
  }
  return false;
}
bool relayout_unshare_backward(std::vector<uint32_t>& code, std::vector<int64_t>& origin) {
  const Starts st(code);
  constexpr uint32_t kEndpgm = 0xBF810000u;
  std::set<int64_t> targets;
  for (size_t k = 0; k < st.at.size(); ++k) {
    int64_t t;
    bool u;
    if (st.branch(code, k, t, u)) targets.insert(t);
  }
  for (size_t kp = 0; kp < st.at.size(); ++kp) {
    const size_t P = st.at[kp];
    int64_t T;
    bool u0;
    if (!st.branch(code, kp, T, u0) || !u0 || T >= static_cast<int64_t>(P)) continue;
    const int64_t kt = st.index(T);
    if (kt <= 0 || no_fall(code, st, kt) || !writes_exec_before(code, st, kt) || !writes_exec_before(code, st, static_cast<int64_t>(kp))) continue;
    int64_t end = -1, dest = -1;
    for (size_t k = static_cast<size_t>(kt); k < st.at.size(); ++k) {
      const int64_t q = static_cast<int64_t>(st.at[k]);
      if (q != T && targets.count(q)) {
        end = dest = q;
        break;
      }
      int64_t t;
      bool u;
      if (code[st.at[k]] == kEndpgm || (code[st.at[k]] & 0xFF80FFFFu) == 0xBE801F00u) break;
      if (st.branch(code, k, t, u)) {
        if (u) end = q, dest = t;
        break;
      }
    }
    if (end < 0 || end > static_cast<int64_t>(P) || dest == T) continue;
#pragma warning(suppress : 4996)
    if (std::getenv("AMERICAS_LIFT_EXTRA_TRACE")) std::fprintf(stderr, "unshare backward P %zu T %lld end %lld to %lld\n", P, static_cast<long long>(T), static_cast<long long>(end), static_cast<long long>(dest));
    return rebuild(code, origin,
                   {{0, static_cast<int64_t>(P)},
                    {T, end, -1, 0, true, static_cast<int64_t>(P)},
                    {-1, -1, dest, static_cast<int64_t>(P)},
                    {static_cast<int64_t>(P) + 1, static_cast<int64_t>(code.size())}});
  }
  return false;
}
// A latch turned round (02eeb74f: `s_cbranch_scc0 A; s_branch B`, both back, A < B: the loop's
// lanes all gone goes to the outer loop's header A, the loop goes on at its header B): the branch
// to the nearer header B is the latch, so the pair becomes `s_cbranch_scc1 B; s_branch A` (the
// same two ways, the conditional one now the loop's back edge, as the back end's usual form).
bool relayout_latch_turn(std::vector<uint32_t>& code, std::vector<int64_t>&) {
  const Starts st(code);
#pragma warning(suppress : 4996)
  if (std::getenv("AMERICAS_LIFT_EXTRA_TRACE")) std::fprintf(stderr, "latch_turn: %zu starts of %zu dwords\n", st.at.size(), code.size());
  for (size_t k = 0; k + 1 < st.at.size(); ++k) {
    const size_t P = st.at[k];
    int64_t a, b;
    bool ua, ub;
    if (!st.branch(code, k, a, ua) || ua || !st.branch(code, k + 1, b, ub) || !ub) continue;
    const uint32_t op = (code[P] >> 16) & 0x7F;
    if (op != 4 && op != 5) continue;  // s_cbranch_scc0 / scc1
    if (!(a < b && b < static_cast<int64_t>(P))) continue;
    const size_t Q = st.at[k + 1];
    const int64_t db = b - (static_cast<int64_t>(P) + 1), da = a - (static_cast<int64_t>(Q) + 1);
    if (db < INT16_MIN || da < INT16_MIN) continue;
    code[P] = 0xBF800000u | ((op == 4 ? 5u : 4u) << 16) | (static_cast<uint32_t>(db) & 0xFFFFu);
    code[Q] = 0xBF820000u | (static_cast<uint32_t>(da) & 0xFFFFu);
    return true;
  }
  return false;
}
bool relayout_extra(std::vector<uint32_t>& code, std::vector<int64_t>& origin) {
  const int which = relayout_body_above(code, origin) ? 1 : relayout_tail_multi(code, origin) ? 2 : relayout_unshare_forward(code, origin) ? 3 : relayout_latch_turn(code, origin) ? 4 : relayout_unshare_backward(code, origin) ? 5 : 0;
#pragma warning(suppress : 4996)
  if (which && std::getenv("AMERICAS_LIFT_EXTRA_TRACE")) std::fprintf(stderr, "extra step %d, %zu dwords\n", which, code.size());
  return which != 0;
}
}  // namespace am::shader
