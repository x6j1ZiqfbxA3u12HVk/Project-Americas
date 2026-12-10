// Fitting one structure walk to D3D's rules (walk_fit.h; docs/notes/decompile-rt.md).
//
// The structure every run walks: a top level whose root is one instance (kind 6) over a bottom
// level that is one triangle node, or a box node over two. The layout is the GDK's
// (rt-hardware-design, rt-xdxr): nodes at (pointer >> 3) << 6 past the level's base, the
// instance's ID and mask at +48, contribution and flags at +52, the bottom level's root and base
// at +56 and +60, its world-to-object transform at +64; a triangle node's geometry index and
// opacity at +48 and its primitive indices at +52 and +56. A triangle test gives (t, denominator,
// i, j) with every part but the denominator's sign scaled by it; the denominator is positive for
// a clockwise triangle, D3D's front.

#include "shader/dxil/walk_fit.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <vector>

#include "shader/dxil/walk_run.h"

namespace am::shader::dxil {

namespace {

constexpr uint32_t kTop = 0x10000, kBottom = 0x20000, kInst = kTop + 0x100;
constexpr uint32_t kNode = kBottom + 0x100, kTriA = kBottom + 0x200, kTriB = kBottom + 0x300;

// D3D12_RAY_FLAG_* and D3D12_RAYTRACING_INSTANCE_FLAG_*.
constexpr uint32_t kForceOpaque = 0x1, kForceNonOpaque = 0x2, kAcceptFirst = 0x4, kCullBack = 0x10, kCullFront = 0x20,
                   kCullOpaque = 0x40, kCullNonOpaque = 0x80, kSkipTriangles = 0x100;
constexpr uint32_t kInstCullDisable = 0x1, kInstFrontCcw = 0x2, kInstForceOpaque = 0x4, kInstForceNonOpaque = 0x8;

uint32_t node_ptr(uint32_t offset, uint32_t kind) { return ((offset >> 6) << 3) | kind; }
uint32_t fbits(float f) {
  uint32_t u;
  std::memcpy(&u, &f, 4);
  return u;
}
float bitsf(uint32_t u) {
  float f;
  std::memcpy(&f, &u, 4);
  return f;
}

struct Scene {
  bool back = false;        // the triangle is counterclockwise as seen along the ray
  uint32_t inst_flags = 0;  // the instance's D3D flags
  bool opaque = true;       // the geometry's opaque flag
  uint32_t inst_mask = 0xFF;
  bool two = false;  // two triangles under a box node, at t and t + 1
  float t = 2.0f;
  float i = 0.25f, j = 0.125f;  // the barycentrics
  bool hit = true;
  bool other = false;  // other instance and triangle fields (the getters' probe)
};

WalkWorld lay_out(const WalkWorld& base, const Scene& s) {
  WalkWorld w = base;
  w.descriptor[0] = kTop;
  w.memory[kTop + 48] = node_ptr(0x100, 6);
  const uint32_t o = s.other ? 1 : 0;
  w.memory[kInst + 48] = (7u + 2 * o) | (s.inst_mask & 0xFF) << 24;  // InstanceID 7 (9)
  w.memory[kInst + 52] = (3u + 3 * o) | (s.inst_flags & 0xFF) << 24;  // contribution 3 (6)
  w.memory[kInst + 56] = s.two ? node_ptr(0x100, 5) : node_ptr(0x100, 0);
  w.memory[kInst + 60] = kBottom >> 8;
  for (uint32_t k = 0; k < 3; ++k) w.memory[kInst + 64 + 20 * k] = 0x3F800000;  // identity (3x4, rows)
  w.memory[kInst + 112] = 5 + 3 * o;  // InstanceIndex 5 (8)
  const auto triangle = [&](uint32_t at, uint32_t index, float t) {
    w.memory[at + 48] = (2u + index + 2 * o) << 8 | (s.opaque ? 1u : 0u);  // GeometryIndex 2 (3; 4)
    w.memory[at + 52] = 11 + index + 2 * o;                                // PrimitiveIndex 11 (12; 13)
    w.memory[at + 56] = 21 + index + 2 * o;
    const float d = s.back ? -1.0f : 1.0f;
    w.tests[at] = s.hit ? std::array<uint32_t, 4>{fbits(t * d), fbits(d), fbits(s.i * d), fbits(s.j * d)}
                        : std::array<uint32_t, 4>{0x7F800000, 0x3F800000, 0, 0};
  };
  w.tests[kInst] = {0x7F800000, 0x3F800000, 0, 0};
  if (s.two) {
    w.tests[kNode] = {node_ptr(0x200, 0), node_ptr(0x300, 0), 0xFFFFFFFF, 0xFFFFFFFF};
    triangle(kTriA, 0, s.t);
    triangle(kTriB, 0, s.t + 1.0f);
  } else {
    triangle(kNode, 0, s.t);
  }
  return w;
}

struct Obs {
  bool ok = false;
  std::string error;
  bool differ = false;     // outputs not those of a miss
  bool committed = false;  // a triangle committed (ended traversal or shortened the ray's extent)
  bool body = false;       // an any-hit body ran (read a resource, or changed state without committing)
  uint32_t triangles = 0;
};

bool operator==(const Obs& a, const Obs& b) {
  return a.differ == b.differ && a.committed == b.committed && a.body == b.body && a.triangles == b.triangles;
}

// What D3D does with the scene's one triangle for ray flags `f`: culled, committed as opaque, or
// given to the any-hit body.
enum class Fate { Culled, Opaque, AnyHit };
Fate fate(const Scene& s, uint32_t f) {
  if (f & kSkipTriangles) return Fate::Culled;
  const bool front = !s.back != ((s.inst_flags & kInstFrontCcw) != 0);
  if (!(s.inst_flags & kInstCullDisable) && (((f & kCullBack) && !front) || ((f & kCullFront) && front))) return Fate::Culled;
  bool opaque = s.opaque;
  if (s.inst_flags & kInstForceOpaque) opaque = true;
  if (s.inst_flags & kInstForceNonOpaque) opaque = false;
  if (f & kForceOpaque) opaque = true;
  if (f & kForceNonOpaque) opaque = false;
  if (((f & kCullOpaque) && opaque) || ((f & kCullNonOpaque) && !opaque)) return Fate::Culled;
  return opaque ? Fate::Opaque : Fate::AnyHit;
}

struct Model {
  uint32_t flags = 0;
  // The body's decision for a candidate by its D3D facing (HitKind front or back): the title's
  // own code decides by it (ref\larp-main sites\table.rs: bodies that commit one facing).
  bool accepts_front = false, accepts_back = false, state = false;
};

bool front_of(const Scene& s) { return !s.back != ((s.inst_flags & kInstFrontCcw) != 0); }

// Whether the model predicts an observation (one triangle). `body_seen`: whether the walk's body
// is observable at all (some run read a resource). A body read means the body ran; a body that
// ran need not read (its own code can decide without, e.g. by facing).
bool predicts(const Model& md, const Scene& s, const Obs& o, bool body_seen) {
  const Fate f = fate(s, md.flags);
  const bool ran = f == Fate::AnyHit;
  const bool committed = f == Fate::Opaque || (ran && (front_of(s) ? md.accepts_front : md.accepts_back));
  if (o.committed != committed) return false;
  if (body_seen && o.body && !ran) return false;
  return o.differ == (committed || (ran && md.state));
}

int popcount(uint32_t x) { return std::popcount(x); }

}  // namespace

WalkFit fit_walk(const Module& m, const std::set<Block>& walk, Block entry, Block pred, const std::array<Value, 7>& ray,
                 const std::map<Value, uint64_t>& limits, const std::set<Value>& outputs, bool report) {
  WalkFit fit;
  const WalkRun runner(m, walk, entry, pred);
  WalkWorld base;
  base.forced = limits;
  base.inputs[ray[0]] = fbits(1000.0f);  // t max
  for (size_t k = 1; k < 7; ++k) base.inputs[ray[k]] = k == 6 ? 0x3F800000 : 0;  // from 0 along +z
  std::string failed;
  const auto observe = [&](const WalkWorld& b, const Scene& s) {
    Obs o;
    const WalkTrace t = runner.run(lay_out(b, s));
    Scene ms = s;
    ms.hit = false;
    const WalkTrace u = runner.run(lay_out(b, ms));
    if (!t.ok || !u.ok) {
      o.error = !t.ok ? t.error : "(the miss) " + u.error;
      if (failed.empty()) failed = o.error;
      return o;
    }
    o.ok = true;
    for (const Value v : outputs) {
      const auto a = t.values.find(v), c = u.values.find(v);
      if ((a == t.values.end()) != (c == u.values.end()) || (a != t.values.end() && a->second != c->second)) o.differ = true;
    }
    std::vector<float> tri_extents;
    for (size_t i = 0; i < t.tested.size(); ++i) {
      const uint64_t at = t.tested[i];
      if (at == kTriA || at == kTriB || (!s.two && at == kNode)) {
        ++o.triangles;
        tri_extents.push_back(t.extents[i]);
      }
    }
    o.committed = s.two ? (o.triangles == 1 || (o.triangles >= 2 && tri_extents[1] < tri_extents[0])) : o.differ;
    o.body = t.resources > u.resources || (o.differ && !o.committed);
    return o;
  };
  const auto fail = [&](const std::string& why) {
    fit.error = "ray queries: " + why + (failed.empty() ? "" : " (a run: " + failed + ")");
    return fit;
  };
  // The title's values the walk's reads from before it come from, that the world does not set:
  // where the title's own flags, mask or t min can be. (A value the run computes from others, such
  // as the flags word with bits added, is not one: setting its source sets it.)
  const auto candidates = [&](const WalkWorld& b) { return runner.outside_candidates(b.inputs); };

  // The instance mask: which of the instance's mask bits let its triangle be tested.
  {
    const Obs o = observe(base, Scene{});
    if (!o.ok) return fail("the first run stopped");
    if (!o.triangles) {
      const auto acts_as_mask = [&](Value c) {
        for (uint32_t k = 0; k < 8; ++k) {
          WalkWorld b = base;
          b.inputs[c] = uint64_t{1} << k;
          Scene in, out;
          in.inst_mask = 1u << k;
          out.inst_mask = ~(1u << k) & 0xFF;
          if (!observe(b, in).triangles || observe(b, out).triangles) return false;
        }
        return true;
      };
      for (const Value c : candidates(base)) {
        WalkWorld b = base;
        b.inputs[c] = 0xFFFFFFFF;
        const Obs p = observe(b, Scene{});
        if (p.ok && p.triangles && acts_as_mask(c)) {
          fit.dyn_mask = c;
          break;
        }
      }
      if (fit.dyn_mask == kNone) return fail("a walk that tests no triangle with every mask bit");
      base.inputs[fit.dyn_mask] = 0xFF;
    } else {
      fit.mask = 0;
      for (uint32_t k = 0; k < 8; ++k) {
        Scene s;
        s.inst_mask = 1u << k;
        if (observe(base, s).triangles) fit.mask |= 1u << k;
      }
      Scene none;
      none.inst_mask = 0;
      if (observe(base, none).triangles) return fail("a walk that tests an instance whose mask is 0");
    }
  }

  // The battery: facing, instance flags and geometry opacity.
  std::vector<Scene> battery;
  for (uint32_t f = 0; f < 16; ++f) {
    if ((f & kInstForceOpaque) && (f & kInstForceNonOpaque)) continue;
    for (const bool back : {false, true}) {
      for (const bool opaque : {true, false}) {
        Scene s;
        s.back = back;
        s.inst_flags = f;
        s.opaque = opaque;
        s.two = true;
        battery.push_back(s);
      }
    }
  }
  const auto run_battery = [&](const WalkWorld& b, std::vector<Obs>& obs) {
    obs.clear();
    for (const Scene& s : battery) {
      obs.push_back(observe(b, s));
      if (!obs.back().ok) return false;
    }
    return true;
  };
  std::vector<Obs> obs;
  if (!run_battery(base, obs)) return fail("a battery run stopped");
  const auto none_differ = [](const std::vector<Obs>& ob) {
    return std::none_of(ob.begin(), ob.end(), [](const Obs& o) { return o.differ; });
  };
  if (none_differ(obs)) {
    // Nothing commits: a t min from before the walk that the world left past every hit. The one
    // that, at 0, lets hits commit (it is checked as t min below).
    for (const Value c : candidates(base)) {
      WalkWorld b = base;
      b.inputs[c] = 0;
      std::vector<Obs> ob;
      if (run_battery(b, ob) && !none_differ(ob)) {
        fit.dyn_tmin = c;
        base = b;
        obs = ob;
        break;
      }
    }
  }
  const auto any_body = [](const std::vector<Obs>& ob) {
    return std::any_of(ob.begin(), ob.end(), [](const Obs& o) { return o.body; });
  };
  bool body_seen = any_body(obs);
  // The flags D3D allows together: at most one of each pair.
  std::vector<uint32_t> flag_sets;
  for (const uint32_t a : {0u, kForceOpaque, kForceNonOpaque}) {
    for (const uint32_t c : {0u, kCullBack, kCullFront}) {
      for (const uint32_t o : {0u, kCullOpaque, kCullNonOpaque}) flag_sets.push_back(a | c | o);
    }
  }
  flag_sets.push_back(kSkipTriangles);
  const auto fits_at = [&](const std::vector<Obs>& ob, const Model& md, bool seen) {
    for (size_t k = 0; k < battery.size(); ++k) {
      if (!predicts(md, battery[k], ob[k], seen)) return false;
    }
    return true;
  };
  // The body's decisions, the plainest first: by facing only when no single decision fits.
  const std::pair<bool, bool> decisions[] = {{true, true}, {false, false}, {true, false}, {false, true}};
  const auto fit_model = [&](const std::vector<Obs>& ob, bool seen, Model& out) {
    bool ok = false;
    for (const uint32_t f : flag_sets) {
      for (const auto& [front, back] : decisions) {
        for (const bool state : {false, true}) {
          const Model md{f, front, back, state};
          if (!fits_at(ob, md, seen)) continue;
          if (!ok || popcount(f) < popcount(out.flags)) out = md;
          ok = true;
        }
      }
    }
    return ok;
  };
  Model model;
  const bool found = fit_model(obs, body_seen, model);
  if (!found) {
    if (report) {
      for (size_t k = 0; k < battery.size(); ++k) {
        std::fprintf(stderr, "  RT fit scene %s inst %x %s: differ %d committed %d body %d triangles %u\n", battery[k].back ? "back" : "front",
                     battery[k].inst_flags, battery[k].opaque ? "opaque" : "non-opaque", obs[k].differ, obs[k].committed, obs[k].body, obs[k].triangles);
      }
    }
    return fail("a walk no D3D ray flags predict");
  }
  fit.body = body_seen;
  fit.flags = model.flags;
  fit.accepts_front = model.accepts_front;
  fit.accepts_back = model.accepts_back;
  fit.body_state = model.state;
  // Whether the fitted walk commits a scene's triangle.
  const auto commits_scene = [&](const Scene& s) {
    const Fate f = fate(s, fit.flags);
    return f == Fate::Opaque || (f == Fate::AnyHit && (front_of(s) ? fit.accepts_front : fit.accepts_back));
  };

  if (report && none_differ(obs)) {
    // (Report: a walk that commits nothing anywhere; the conditions it took and what it read.)
    const WalkTrace t = runner.run(lay_out(base, Scene{}));
    std::fprintf(stderr, "RT never commits; branches:");
    for (const auto& [c, v] : t.branches) std::fprintf(stderr, " %%%u=%d", c, v ? 1 : 0);
    std::fprintf(stderr, "\n  outside:");
    for (const Value v : t.defaulted) std::fprintf(stderr, " %%%u", v);
    std::fprintf(stderr, "\n");
  }

  // The title's own flags word: a value from before the walk that changes what the walk does.
  // Tested from `c = 0` (since a pure `select` before the walk may otherwise evaluate non-zero),
  // each D3D flag in it, alone, must act as D3D's flag (or not at all: a bit the title clears).
  const std::vector<Scene> screen(battery.begin(), battery.begin() + 8);  // instance flags 0 and 1
  std::vector<Obs> screened;
  for (const Scene& s : screen) screened.push_back(observe(base, s));
  const uint32_t words[] = {kForceOpaque, kForceNonOpaque, kCullBack, kCullFront, kCullOpaque, kCullNonOpaque, kSkipTriangles};
  const uint32_t probe_words[] = {0u, kForceOpaque, kForceNonOpaque, kCullBack, kCullFront, kCullOpaque, kCullNonOpaque, kSkipTriangles};
  struct FlagCand {
    Value v;
    uint32_t pass;
    Model m0;
    bool seen;
  };
  std::vector<FlagCand> as_flags;
  std::vector<std::pair<Value, std::string>> non_flags;
  for (const Value c : candidates(base)) {
    bool changes = false;
    for (const uint32_t w : probe_words) {
      WalkWorld b = base;
      b.inputs[c] = w;
      for (size_t k = 0; k < screen.size() && !changes; ++k) {
        const Obs o = observe(b, screen[k]);
        changes = !o.ok || !(o == screened[k]);
      }
      if (changes) break;
    }
    if (!changes) continue;
    WalkWorld b0 = base;
    b0.inputs[c] = 0;
    std::vector<Obs> ob0;
    Model m0 = model;
    bool seen0 = body_seen;
    if (!run_battery(b0, ob0)) {
      std::string why = "a run stopped with it 0";
      for (const Obs& o : ob0) {
        if (!o.ok) why += ": " + o.error;
      }
      non_flags.push_back({c, why});
      continue;
    }
    seen0 = seen0 || any_body(ob0);
    if (!fit_model(ob0, seen0, m0)) {
      non_flags.push_back({c, "no D3D ray flags predict it at 0"});
      continue;
    }
    uint32_t pass = 0;
    std::string why;
    for (const uint32_t w : words) {
      WalkWorld b = base;
      b.inputs[c] = w;
      std::vector<Obs> ob;
      if (!run_battery(b, ob)) {
        why = "a run stopped with it " + std::to_string(w);
        for (const Obs& o : ob) {
          if (!o.ok) why += ": " + o.error;
        }
        break;
      }
      const bool seen = seen0 || any_body(ob);
      Model mw = m0;
      mw.flags |= w;
      if (fits_at(ob, mw, seen)) {
        pass |= w;
        seen0 = seen;
      } else if (!fits_at(ob, m0, seen)) {
        why = "not D3D's ray flag " + std::to_string(w);
        break;
      }
    }
    if (!why.empty()) {
      non_flags.push_back({c, why});
      continue;
    }
    if (!pass) continue;
    if (report) std::fprintf(stderr, "  RT title value %%%u acts as ray flags %x\n", c, pass);
    as_flags.push_back({c, pass, m0, seen0});
  }
  // A derived expression of the flags word (such as `flags | 0x204` before the walk) depends on it.
  std::vector<FlagCand> root_flags;
  for (const FlagCand& y : as_flags) {
    bool derived = false;
    for (const FlagCand& x : as_flags) {
      if (runner.depends_on(y.v, x.v)) derived = true;
    }
    if (!derived) root_flags.push_back(y);
  }
  if (root_flags.size() > 1) return fail("a walk with " + std::to_string(root_flags.size()) + " values that act as ray flags");
  if (!root_flags.empty()) {
    fit.dyn_flags = root_flags[0].v;
    fit.dyn_pass = root_flags[0].pass;
    model = root_flags[0].m0;
    fit.flags = model.flags;
    fit.body = fit.body || root_flags[0].seen;
    fit.accepts_front = model.accepts_front;
    fit.accepts_back = model.accepts_back;
    fit.body_state = model.state;
    base.inputs[fit.dyn_flags] = 0;
  }
  if (report) {
    for (const auto& [c, why] : non_flags) {
      if (fit.dyn_flags != kNone && runner.depends_on(c, fit.dyn_flags)) continue;
      std::fprintf(stderr, "  RT title value %%%u acts on the walk: %s\n", c, why.c_str());
    }
  }

  // First hit: two triangles in a scene whose first commits as opaque; a walk that ends with the
  // first tests one.
  {
    size_t k = 0;
    while (k < battery.size() && fate(battery[k], fit.flags) != Fate::Opaque) ++k;
    if (k == battery.size()) {
      k = 0;
      while (k < battery.size() && !(fate(battery[k], fit.flags) == Fate::AnyHit && commits_scene(battery[k]))) ++k;
    }
    if (k < battery.size()) {
      Scene s = battery[k];
      s.two = true;
      const Obs o = observe(base, s);
      if (!o.ok) return fail("a run over two triangles stopped");
      if (o.triangles == 1) {
        fit.flags |= kAcceptFirst;
      } else if (o.triangles != 2) {
        if (report) {
          const WalkTrace t = runner.run(lay_out(base, s));
          std::fprintf(stderr, "  RT two triangles: ok %d steps %u left %u->%u, tested:", t.ok, t.steps, t.from, t.to);
          for (const uint64_t at : t.tested) std::fprintf(stderr, " %llx", static_cast<unsigned long long>(at));
          std::fprintf(stderr, "\n");
        }
        return fail("a walk that tests " + std::to_string(o.triangles) + " of two triangles");
      } else if (fit.dyn_flags != kNone) {
        WalkWorld b = base;
        b.inputs[fit.dyn_flags] = kAcceptFirst;
        const Obs p = observe(b, s);
        if (p.ok && p.triangles == 1) fit.dyn_pass |= kAcceptFirst;
      }
    }

    // t min and t max, in a scene that commits.
    if (k < battery.size()) {
      Scene s = battery[k];
      const auto commits = [&](const WalkWorld& b, float t) {
        Scene x = s;
        x.two = false;
        x.t = t;
        const Obs o = observe(b, x);
        return o.ok && o.differ;
      };
      const ValueInfo& tv = m.value(ray[0]);
      const float tmax = tv.kind == ValueKind::Float || tv.kind == ValueKind::Int ? bitsf(static_cast<uint32_t>(tv.bits)) : 1000.0f;
      if (commits(base, tmax * 2)) return fail("a walk that commits a hit past t max");
      const auto acts_as_tmin = [&](Value c) {
        WalkWorld b = base;
        b.inputs[c] = fbits(5.0f);
        return !commits(b, 2.0f) && commits(b, 8.0f);
      };
      if (fit.dyn_tmin != kNone && !acts_as_tmin(fit.dyn_tmin)) return fail("a title value that stops every hit but is not t min");
      for (const Value c : candidates(base)) {
        if (fit.dyn_tmin == kNone && acts_as_tmin(c)) {
          fit.dyn_tmin = c;
          base.inputs[c] = 0;
        }
      }
      if (fit.dyn_tmin == kNone && !commits(base, 1e-30f)) {
        uint32_t lo = fbits(1e-30f), hi = fbits(2.0f);  // lo misses, hi commits
        while (hi - lo > 1) {
          const uint32_t mid = lo + (hi - lo) / 2;
          (commits(base, bitsf(mid)) ? hi : lo) = mid;
        }
        fit.tmin = hi;
      }
    }
    fit.body = fit.body || model.state || (model.accepts_front != model.accepts_back);
    // A walk without an any-hit body that commits non-opaque triangles has FORCE_OPAQUE, unless
    // the title's dynamic flags pass CULL_NON_OPAQUE (which FORCE_OPAQUE would override).
    if (!fit.body && fit.accepts_front && fit.accepts_back && !(fit.dyn_pass & kCullNonOpaque) &&
        !(fit.flags & (kForceOpaque | kForceNonOpaque | kSkipTriangles))) {
      fit.flags |= kForceOpaque;
    }
  }
  // What each output holds: its values in a committing scene and in that scene varied one
  // getter at a time (t, barycentrics, facing, the instance's and triangle's fields), and in a
  // miss.
  if (report) {
    const auto commits = [&](const Scene& s) { return commits_scene(s); };
    const Scene* pick = nullptr;
    for (const Scene& s : battery) {
      Scene b = s;
      b.back = !s.back;
      if (commits(s) && commits(b) && !s.back) {
        pick = &s;
        break;
      }
    }
    for (const Scene& s : battery) {
      if (!pick && commits(s)) pick = &s;
    }
    if (pick) {
      Scene single = *pick;
      single.two = false;
      std::vector<Scene> probes(6, single);
      probes[1].t = 3.0f;
      probes[2].i = 0.375f;
      probes[2].j = 0.0625f;
      probes[3].back = !pick->back;
      probes[4].other = true;
      probes[5].hit = false;
      std::vector<WalkTrace> traces;
      for (const Scene& s : probes) traces.push_back(runner.run(lay_out(base, s)));
      std::fprintf(stderr, "RT getters probe: inst flags %x %s %s%s\n", pick->inst_flags, pick->opaque ? "opaque" : "non-opaque", pick->back ? "back" : "front",
                   commits(probes[3]) ? "" : " (the other facing is culled)");
      for (const Value v : outputs) {
        std::fprintf(stderr, "  RT out %%%u:", v);
        for (const WalkTrace& t : traces) {
          const auto it = t.values.find(v);
          if (it == t.values.end()) std::fprintf(stderr, " -");
          else std::fprintf(stderr, " %llx", static_cast<unsigned long long>(it->second));
        }
        std::fprintf(stderr, "\n");
      }
    }
  }
  if (report) {
    std::fprintf(stderr, "RT fit: flags %x", fit.flags);
    if (fit.dyn_flags != kNone) std::fprintf(stderr, " | (%%%u & %x)", fit.dyn_flags, fit.dyn_pass);
    std::fprintf(stderr, ", mask ");
    if (fit.dyn_mask != kNone) std::fprintf(stderr, "%%%u", fit.dyn_mask);
    else std::fprintf(stderr, "%x", fit.mask);
    std::fprintf(stderr, ", t min ");
    if (fit.dyn_tmin != kNone) std::fprintf(stderr, "%%%u", fit.dyn_tmin);
    else std::fprintf(stderr, "%g", bitsf(fit.tmin));
    std::fprintf(stderr, ", body %d accepts front %d back %d state %d\n", fit.body, fit.accepts_front, fit.accepts_back, fit.body_state);
  }
  fit.ok = true;
  return fit;
}

}  // namespace am::shader::dxil
