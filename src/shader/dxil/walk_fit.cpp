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
#include <functional>
#include <optional>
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
  bool other = false;       // other instance and triangle fields (the getters' probe)
  int prior_commit = 0;     // 1: an opaque front triangle at t + 1 committed first; 2: back
};

WalkWorld lay_out(const WalkWorld& base, const Scene& s) {
  WalkWorld w = base;
  w.descriptor[0] = kTop;
  w.memory[kTop + 48] = node_ptr(0x100, 6);
  const uint32_t o = s.other ? 1 : 0;
  w.memory[kInst + 48] = (7u + 2 * o) | (s.inst_mask & 0xFF) << 24;  // InstanceID 7 (9)
  w.memory[kInst + 52] = (3u + 3 * o) | (s.inst_flags & 0xFF) << 24;  // contribution 3 (6)
  w.memory[kInst + 56] = (s.two || s.prior_commit) ? node_ptr(0x100, 5) : node_ptr(0x100, 0);
  w.memory[kInst + 60] = kBottom >> 8;
  for (uint32_t k = 0; k < 3; ++k) w.memory[kInst + 64 + 20 * k] = 0x3F800000;  // identity (3x4, rows)
  w.memory[kInst + 112] = 5 + 3 * o;  // InstanceIndex 5 (8)
  const auto triangle = [&](uint32_t at, uint32_t index, float t, bool opaque, bool back) {
    w.memory[at + 48] = (2u + index + 2 * o) << 8 | (opaque ? 1u : 0u);  // GeometryIndex 2 (3; 4)
    w.memory[at + 52] = 11 + index + 2 * o;                              // PrimitiveIndex 11 (12; 13)
    w.memory[at + 56] = 21 + index + 2 * o;
    const float d = back ? -1.0f : 1.0f;
    w.tests[at] = s.hit ? std::array<uint32_t, 4>{fbits(t * d), fbits(d), fbits(s.i * d), fbits(s.j * d)}
                        : std::array<uint32_t, 4>{0x7F800000, 0x3F800000, 0, 0};
  };
  w.tests[kInst] = {0x7F800000, 0x3F800000, 0, 0};
  if (s.prior_commit) {
    const bool ccw = (s.inst_flags & kInstFrontCcw) != 0;
    const bool prior_back = (s.prior_commit != 1) != ccw;
    w.tests[kNode] = {node_ptr(0x200, 0), node_ptr(0x300, 0), 0xFFFFFFFF, 0xFFFFFFFF};
    triangle(kTriA, 1, s.t + 1.0f, true, prior_back);
    triangle(kTriB, 0, s.t, s.opaque, s.back);
  } else if (s.two) {
    w.tests[kNode] = {node_ptr(0x200, 0), node_ptr(0x300, 0), 0xFFFFFFFF, 0xFFFFFFFF};
    triangle(kTriA, 0, s.t, s.opaque, s.back);
    triangle(kTriB, 0, s.t + 1.0f, s.opaque, s.back);
  } else {
    triangle(kNode, 0, s.t, s.opaque, s.back);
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
    const auto pick_mask_root = [&](const std::vector<Value>& found) -> Value {
      for (const Value y : found) {
        bool derived = false;
        for (const Value x : found) {
          if (runner.depends_on(y, x)) derived = true;
        }
        if (!derived) return y;
      }
      return kNone;
    };
    const Obs o = observe(base, Scene{});
    if (!o.ok) return fail("the first run stopped");
    if (!o.triangles) {
      std::vector<Value> found;
      for (const Value c : candidates(base)) {
        WalkWorld b = base;
        b.inputs[c] = 0xFFFFFFFF;
        const Obs p = observe(b, Scene{});
        if (p.ok && p.triangles && acts_as_mask(c)) found.push_back(c);
      }
      fit.dyn_mask = pick_mask_root(found);
      if (fit.dyn_mask == kNone) return fail("a walk that tests no triangle with every mask bit");
      base.inputs[fit.dyn_mask] = 0xFF;
    } else {
      // A dynamic mask built by a `select` (e.g. `select(cbuf == 2, 0xc5, 0xd5)`) evaluates
      // non-zero at `outside = 0`; testing `c = 0` finds it.
      std::vector<Value> found;
      for (const Value c : candidates(base)) {
        WalkWorld b = base;
        b.inputs[c] = 0;
        const Obs p = observe(b, Scene{});
        if (p.ok && !p.triangles && acts_as_mask(c)) found.push_back(c);
      }
      fit.dyn_mask = pick_mask_root(found);
      if (fit.dyn_mask != kNone) {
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
  // getter at a time (t, barycentrics, facing, the instance's and triangle's fields), in a miss,
  // and in a miss whose inputs all differ (what the miss value comes from).
  {
    const Scene* pick = nullptr;
    for (const Scene& s : battery) {
      Scene b = s;
      b.back = !s.back;
      if (!pick && commits_scene(s) && commits_scene(b) && !s.back) pick = &s;
    }
    for (const Scene& s : battery) {
      if (!pick && commits_scene(s)) pick = &s;
    }
    if (!pick) return fail("a walk that commits in no probe");
    Scene single = *pick;
    single.two = false;
    std::vector<Scene> probes(6, single);
    probes[1].t = 3.0f;
    probes[2].i = 0.375f;
    probes[2].j = 0.0625f;
    probes[3].back = !pick->back;
    probes[4].other = true;
    probes[5].hit = false;
    const bool facing = commits_scene(probes[3]);
    std::vector<WalkTrace> traces;
    for (const Scene& s : probes) {
      traces.push_back(runner.run(lay_out(base, s)));
      if (!traces.back().ok) return fail("a getters probe stopped");
    }
    // The miss again with every input changed, and the hit over two triangles (what changes
    // there and with no getter is the walk's own count).
    WalkWorld moved = base;
    for (auto& [v, x] : moved.inputs) x ^= 0x00A5A500;
    moved.outside = 0x5A5A5A5A;
    const WalkTrace miss2 = runner.run(lay_out(moved, probes[5]));
    Scene two = single;
    two.two = true;
    const WalkTrace twice = runner.run(lay_out(base, two));
    // The edges: the same in every hit, and in every miss.
    for (size_t k = 0; k < traces.size(); ++k) {
      if (k == 3 && !facing) continue;
      Block& from = k == 5 ? fit.miss_from : fit.hit_from;
      Block& to = k == 5 ? fit.miss_to : fit.hit_to;
      if (from == kNone) {
        from = traces[k].from;
        to = traces[k].to;
      } else if (from != traces[k].from || to != traces[k].to) {
        return fail("a walk that leaves by different edges for the same outcome");
      }
    }
    const auto at = [&](const WalkTrace& t, Value v) -> std::optional<uint64_t> {
      const auto it = t.values.find(v);
      if (it == t.values.end()) return std::nullopt;
      return it->second;
    };
    for (const Value v : outputs) {
      WalkFit::Meaning mn;
      std::array<std::optional<uint64_t>, 6> h;
      for (size_t k = 0; k < 6; ++k) h[k] = at(traces[k], v);
      // Without a commit.
      const auto m2 = at(miss2, v);
      if (!h[5]) {
        mn.miss = WalkFit::Src::Unknown;
      } else if (miss2.ok && m2 && *m2 == *h[5]) {
        mn.miss = WalkFit::Src::Const;
        mn.miss_c = *h[5];
      } else {
        mn.miss = WalkFit::Src::Entry;
        for (const auto& [x, val] : base.inputs) {
          if (val == *h[5] && miss2.ok && m2 && moved.inputs.at(x) == *m2) {
            mn.miss = WalkFit::Src::Input;
            mn.miss_v = x;
          }
        }
      }
      // After a commit.
      bool all = true;
      for (size_t k = 0; k < 5; ++k) all = all && h[k];
      if (!all) {
        mn.hit = WalkFit::Src::Unknown;
      } else {
        const auto is = [&](uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e) {
          return *h[0] == a && *h[1] == b && *h[2] == c && (!facing || *h[3] == d) && *h[4] == e;
        };
        const uint64_t f2 = fbits(2.0f), f3 = fbits(3.0f);
        const auto fi = [&](float x) { return static_cast<uint64_t>(fbits(x)); };
        const bool front = !single.back;
        const auto tw = at(twice, v);
        if (is(f2, f3, f2, f2, f2)) mn.hit = WalkFit::Src::RayT;
        else if (is(fi(0.25f), fi(0.25f), fi(0.375f), fi(0.25f), fi(0.25f))) mn.hit = WalkFit::Src::BaryX;
        else if (is(fi(0.125f), fi(0.125f), fi(0.0625f), fi(0.125f), fi(0.125f))) mn.hit = WalkFit::Src::BaryY;
        else if (is(5, 5, 5, 5, 8)) mn.hit = WalkFit::Src::InstanceIndex;
        else if (is(7, 7, 7, 7, 9)) mn.hit = WalkFit::Src::InstanceID;
        else if (is(3, 3, 3, 3, 6)) mn.hit = WalkFit::Src::Contribution;
        else if (is(2, 2, 2, 2, 4)) mn.hit = WalkFit::Src::GeometryIndex;
        else if (is(11, 11, 11, 11, 13)) mn.hit = WalkFit::Src::PrimitiveIndex;
        else if (facing && is(front ? 1 : 0, front ? 1 : 0, front ? 1 : 0, front ? 0 : 1, front ? 1 : 0)) mn.hit = WalkFit::Src::FrontFace;
        else if (facing && is(front ? 0xFE : 0xFF, front ? 0xFE : 0xFF, front ? 0xFE : 0xFF, front ? 0xFF : 0xFE, front ? 0xFE : 0xFF)) mn.hit = WalkFit::Src::HitKind;
        else if (is(*h[0], *h[0], *h[0], *h[0], *h[0]) && *h[0] != 0 && h[5] && *h[5] == 0) {
          mn.hit = WalkFit::Src::Pointer;  // a node's pointer after a commit, 0 without
          mn.hit_c = *h[0];
        } else if (is(*h[0], *h[0], *h[0], *h[0], *h[0]) && tw && *tw != *h[0]) {
          mn.hit = WalkFit::Src::Count;  // the same in every probe but not over two triangles
          mn.hit_c = *h[0];
        } else if (is(*h[0], *h[0], *h[0], *h[0], *h[0]) && h[5] && *h[0] == *h[5]) {
          mn.hit = WalkFit::Src::Same;
        } else if (m.type_of(v) == m.i1() && is(*h[0], *h[0], *h[0], *h[0], *h[0]) && tw && *tw == *h[0]) {
          mn.hit = WalkFit::Src::Const;
          mn.hit_c = *h[0];
        }
      }
      if (mn.hit == WalkFit::Src::Count && mn.miss == WalkFit::Src::Const) mn.miss = WalkFit::Src::Count;
      if (mn.hit == WalkFit::Src::Pointer && mn.miss == WalkFit::Src::Const) mn.miss_c = 0;
      fit.meanings[v] = mn;
      if (report) {
        std::fprintf(stderr, "  RT out %%%u:", v);
        for (const auto& x : h) {
          if (x) std::fprintf(stderr, " %llx", static_cast<unsigned long long>(*x));
          else std::fprintf(stderr, " -");
        }
        std::fprintf(stderr, " | hit %s, miss %s\n", src_name(mn.hit), src_name(mn.miss));
      }
    }
    if (report) {
      std::fprintf(stderr, "RT edges: hit %u->%u, miss %u->%u%s\n", fit.hit_from, fit.hit_to, fit.miss_from, fit.miss_to,
                   facing ? "" : " (the other facing is culled)");
    }
    // (Report, for the body's design: the blocks run when the candidate goes to the body and not
    // when it is opaque, or not in a miss.)
    if (report && fit.body) {
      for (const Scene& s : battery) {
        if (fate(s, fit.flags) != Fate::AnyHit) continue;
        Scene op = s, miss = s;
        op.inst_flags = (s.inst_flags | kInstForceOpaque) & ~kInstForceNonOpaque;
        op.opaque = true;
        miss.hit = false;
        const WalkTrace a = runner.run(lay_out(base, s)), o = runner.run(lay_out(base, op)), mr = runner.run(lay_out(base, miss));
        const auto print = [&](const char* what, const WalkTrace& x, const WalkTrace& y) {
          std::fprintf(stderr, "  RT body %s:", what);
          for (Block b : x.visited) {
            if (!y.visited.count(b)) std::fprintf(stderr, " %u", b);
          }
          std::fprintf(stderr, "\n");
        };
        std::fprintf(stderr, "RT body probe: inst %x %s %s (opaque fate %d)\n", s.inst_flags, s.opaque ? "opaque" : "non-opaque", s.back ? "back" : "front",
                     static_cast<int>(fate(op, fit.flags)));
        print("any-hit minus opaque", a, o);
        print("opaque minus any-hit", o, a);
        print("any-hit minus miss", a, mr);
        break;
      }
    }
  }
  // The any-hit body (docs/notes/decompile-rt.md, "Walks with an any-hit body"): its blocks, the
  // decision it makes, and what it reads from the walk and the candidate's nodes, as getters.
  if (fit.body) {
    // The run beside it: the same triangle opaque; where every triangle goes to the body
    // (FORCE_NON_OPAQUE) the same triangle missed, so the body starts where the hit's code does.
    const Scene* any = nullptr;
    bool opaque_twin = false;
    for (const Scene& s : battery) {
      Scene op = s;
      op.inst_flags = (s.inst_flags | kInstForceOpaque) & ~kInstForceNonOpaque;
      op.opaque = true;
      if (fate(s, fit.flags) != Fate::AnyHit) continue;
      if (fate(op, fit.flags) == Fate::Opaque) {
        any = &s;
        opaque_twin = true;
        break;
      }
      if (!any) any = &s;
    }
    if (!any) return fail("an any-hit body that no scene enters");
    Scene op = *any;
    if (opaque_twin) {
      op.inst_flags = (any->inst_flags | kInstForceOpaque) & ~kInstForceNonOpaque;
      op.opaque = true;
    } else {
      op.hit = false;
    }
    const WalkTrace a = runner.run(lay_out(base, *any)), o = runner.run(lay_out(base, op));
    if (!a.ok || !o.ok) return fail("a body probe stopped");
    // The entry: the first block run for the body and not for the opaque triangle (a block of
    // the opaque path before it). The body: what is reached from it before the walk's blocks
    // that the opaque path runs too (where the body rejoins it), including its branches the
    // probe did not take.
    const auto succ_of = [&](Block b) {
      const Inst& t = m.inst(m.block_info(b).insts.back());
      std::vector<Block> out;
      if (t.op == Op::Br) out = {t.ops[0]};
      else if (t.op == Op::CondBr) out = {t.ops[1], t.ops[2]};
      else if (t.op == Op::Switch) {
        out.push_back(t.ops[1]);
        for (size_t k = 3; k < t.ops.size(); k += 2) out.push_back(t.ops[k]);
      }
      return out;
    };
    for (Block b : a.visited) {
      if (o.visited.count(b)) continue;
      for (Block p : m.block_info(b).preds) {
        if (!o.visited.count(p)) continue;
        if (fit.body_entry != kNone && fit.body_entry != b) return fail("an any-hit body with two entries");
        fit.body_entry = b;
      }
    }
    if (fit.body_entry == kNone) return fail("an any-hit body without an entry");
    {
      std::vector<Block> stack{fit.body_entry};
      while (!stack.empty()) {
        const Block b = stack.back();
        stack.pop_back();
        if (!fit.body_blocks.insert(b).second) continue;
        for (Block x : succ_of(b)) {
          if (!walk.count(x)) return fail("an any-hit body that leaves the walk");
          if (!o.visited.count(x)) stack.push_back(x);
        }
      }
    }
    const std::set<Block>& body = fit.body_blocks;
    // One entry, one exit edge.
    for (Block b : body) {
      for (Block p : m.block_info(b).preds) {
        if (body.count(p)) continue;
        if (b != fit.body_entry) return fail("an any-hit body entered in two places");
      }
      const Inst& t = m.inst(m.block_info(b).insts.back());
      std::vector<Block> succ;
      if (t.op == Op::Br) succ = {t.ops[0]};
      else if (t.op == Op::CondBr) succ = {t.ops[1], t.ops[2]};
      else return fail("an any-hit body block that does not end in a branch");
      for (Block s : succ) {
        if (body.count(s)) continue;
        if (fit.body_exit_from != kNone && (fit.body_exit_from != b || fit.body_exit_to != s)) return fail("an any-hit body with two exits");
        fit.body_exit_from = b;
        fit.body_exit_to = s;
      }
    }
    if (fit.body_entry == kNone || fit.body_exit_from == kNone) return fail("an any-hit body without an entry or an exit");
    if (report) {
      std::fprintf(stderr, "RT body at: entry %u, exit %u->%u, opaque twin %d, blocks", fit.body_entry, fit.body_exit_from, fit.body_exit_to, opaque_twin);
      for (Block b : body) std::fprintf(stderr, " %u", b);
      std::fprintf(stderr, "\n");
    }
    // Where each value is made, in the body.
    std::map<Value, uint32_t> made;  // value -> instruction
    std::map<Value, Block> made_in;  // value -> block
    for (Block b : body) {
      for (const auto* list : {&m.block_info(b).phis, &m.block_info(b).insts}) {
        for (uint32_t ii : *list) {
          const Inst& in = m.inst(ii);
          if (in.result != kNone && m.resolve(in.result) == in.result) {
            made[in.result] = ii;
            made_in[in.result] = b;
          }
        }
      }
    }
    // A path through the body to `target`, each branch condition taken one way along it (the same
    // condition can branch twice): the conditions to force in `taken`.
    const auto path_to = [&](Block target, std::map<Value, bool>& taken) -> bool {
      std::set<Block> on_path;
      size_t steps = 0;
      std::function<bool(Block)> reach = [&](Block b) -> bool {
        if (b == target) return true;
        if (!body.count(b) || !on_path.insert(b).second || ++steps > 100000) return false;
        const Inst& t = m.inst(m.block_info(b).insts.back());
        bool found = false;
        if (t.op == Op::Br) {
          found = reach(t.ops[0]);
        } else if (t.op == Op::CondBr) {
          const Value c = m.resolve(t.ops[0]);
          const bool cond = m.value(c).kind == ValueKind::Inst;
          for (const bool way : {true, false}) {
            const auto it = taken.find(c);
            if (cond && it != taken.end() && it->second != way) continue;
            const bool fresh = cond && it == taken.end();
            if (fresh) taken[c] = way;
            if (reach(way ? t.ops[1] : t.ops[2])) {
              found = true;
              break;
            }
            if (fresh) taken.erase(c);
          }
        }
        on_path.erase(b);
        return found;
      };
      return reach(fit.body_entry);
    };
    const auto forcing = [&](const std::map<Value, bool>& taken) {
      WalkWorld w = base;
      for (const auto& [c, way] : taken) w.forced[c] = way ? 1 : 0;
      return w;
    };
    // The decision: an i1 of the body's exit block that, forced, commits the candidate or not; or,
    // where the body's paths decide differently (a body holding the walk's commit, told apart from
    // a miss), one for each edge into its exit block: the last i1 of the block before it that
    // decides, or always or never.
    Scene two = *any;
    two.two = true;
    const auto decides = [&](const WalkWorld& w, Value v, bool& commits) {
      WalkWorld w1 = w, w0 = w;
      w1.forced[v] = 1;
      w0.forced[v] = 0;
      const Obs c1 = observe(w1, two), c0 = observe(w0, two);
      if (!c1.ok || !c0.ok || c1.committed == c0.committed) return false;
      commits = c1.committed;
      return true;
    };
    for (uint32_t ii : m.block_info(fit.body_exit_from).phis) {
      const Value v = m.inst(ii).result;
      bool c = false;
      if (v == kNone || m.type_of(v) != m.i1() || !decides(base, v, c)) continue;
      if (fit.decision != kNone) return fail("an any-hit body with two decisions");
      fit.decision = v;
      fit.decision_commits = c;
    }
    if (fit.decision == kNone) {
      for (uint32_t ii : m.block_info(fit.body_exit_from).insts) {
        const Value v = m.inst(ii).result;
        bool c = false;
        if (v == kNone || m.type_of(v) != m.i1() || fit.decision != kNone || !decides(base, v, c)) continue;
        fit.decision = v;
        fit.decision_commits = c;
      }
    }
    if (fit.decision == kNone && fit.body_exit_from != fit.body_entry) {
      for (Block p : m.block_info(fit.body_exit_from).preds) {
        if (!body.count(p)) return fail("an any-hit body whose exit block is entered from outside it");
        std::map<Value, bool> taken;
        if (!path_to(p, taken)) return fail("an any-hit body block no path reaches");
        const Inst& t = m.inst(m.block_info(p).insts.back());
        if (t.op == Op::CondBr && m.value(m.resolve(t.ops[0])).kind == ValueKind::Inst) {
          const Value c = m.resolve(t.ops[0]);
          const bool way = t.ops[1] == fit.body_exit_from;
          if (taken.count(c) && taken[c] != way) return fail("an any-hit body edge no path takes");
          taken[c] = way;
        }
        const WalkWorld w = forcing(taken);
        const Obs ob = observe(w, two);
        if (!ob.ok) return fail("a body probe stopped");
        WalkFit::DecisionEdge e;
        e.from = p;
        e.commits = ob.committed;
        const auto& insts = m.block_info(p).insts;
        for (auto it = insts.rbegin(); it != insts.rend() && e.v == kNone; ++it) {
          const Value v = m.inst(*it).result;
          bool c = false;
          if (v != kNone && m.type_of(v) == m.i1() && !taken.count(m.resolve(v)) && decides(w, v, c)) {
            e.v = v;
            e.commits = c;
          }
        }
        fit.decision_edges.push_back(e);
      }
    }
    if (fit.decision == kNone && fit.decision_edges.empty() && report) {
      // (Report: the body, and what forcing each i1 of it does.)
      std::fprintf(stderr, "RT body blocks (entry %u, exit %u->%u, opaque twin %d):", fit.body_entry, fit.body_exit_from, fit.body_exit_to, opaque_twin);
      for (Block b : body) std::fprintf(stderr, " %u", b);
      std::fprintf(stderr, "\n");
      const Obs plain = observe(base, two);
      std::fprintf(stderr, "  RT two-triangle run: ok %d committed %d\n", plain.ok, plain.committed);
      for (Block b : body) {
        for (const auto* list : {&m.block_info(b).phis, &m.block_info(b).insts}) {
          for (uint32_t ii : *list) {
            const Value v = m.inst(ii).result;
            if (v == kNone || m.type_of(v) != m.i1()) continue;
            WalkWorld w1 = base, w0 = base;
            w1.forced[v] = 1;
            w0.forced[v] = 0;
            const Obs c1 = observe(w1, two), c0 = observe(w0, two);
            std::fprintf(stderr, "  RT force %%%u (block %u): 1 -> ok %d committed %d, 0 -> ok %d committed %d\n", v, b, c1.ok, c1.committed, c0.ok, c0.committed);
          }
        }
      }
    }
    if (fit.decision == kNone && fit.decision_edges.empty()) return fail("an any-hit body whose decision was not found");
    if (report && fit.decision == kNone) {
      std::fprintf(stderr, "RT body decides by edge:");
      for (const WalkFit::DecisionEdge& e : fit.decision_edges) {
        if (e.v == kNone) std::fprintf(stderr, " from %u %s", e.from, e.commits ? "commits" : "rejects");
        else std::fprintf(stderr, " from %u by %%%u commits when %d", e.from, e.v, e.commits);
      }
      std::fprintf(stderr, "\n");
    }
    // The probes the body runs in: the getters changed one at a time, and the instance's flags
    // (its +52 holds them above the contribution): cull disable, counter-clockwise front, forced
    // opacity. Those the walk sends elsewhere (not to the body) are not used.
    // (One triangle: a value's last value is then the candidate's.)
    Scene one = *any;
    one.two = false;
    std::vector<Scene> probes(9, one);
    probes[1].t = 3.0f;
    probes[2].i = 0.375f;
    probes[2].j = 0.0625f;
    probes[3].back = !one.back;
    probes[4].other = true;
    probes[5].inst_flags = one.inst_flags ^ kInstCullDisable;
    probes[6].inst_flags = one.inst_flags ^ kInstFrontCcw;
    probes[7].inst_flags = (one.inst_flags | kInstForceOpaque) & ~kInstForceNonOpaque;
    probes[8].inst_flags = (one.inst_flags | kInstForceNonOpaque) & ~kInstForceOpaque;
    for (const int pc : {1, 2}) {
      Scene p = one;
      p.prior_commit = pc;
      p.inst_flags = (one.inst_flags | kInstCullDisable) & ~(kInstForceOpaque | kInstForceNonOpaque);
      probes.push_back(p);
    }
    const size_t np = probes.size();
    std::vector<bool> use(np);
    for (size_t k = 0; k < np; ++k) {
      if (probes[k].prior_commit != 0) {
        Scene prior = probes[k];
        prior.opaque = true;
        const bool ccw = (prior.inst_flags & kInstFrontCcw) != 0;
        prior.back = (probes[k].prior_commit != 1) != ccw;
        use[k] = !(fit.flags & kAcceptFirst) && fate(prior, fit.flags) == Fate::Opaque && fate(probes[k], fit.flags) == Fate::AnyHit;
      } else {
        use[k] = fate(probes[k], fit.flags) == Fate::AnyHit;
      }
    }
    if (!use[0]) return fail("an any-hit body its own probe does not enter");
    std::vector<WalkTrace> runs;
    for (size_t k = 0; k < np; ++k) {
      runs.push_back(runner.run(lay_out(base, probes[k])));
      if (use[k] && !runs.back().ok) return fail("a body probe stopped");
    }
    // A body block the probes do not reach (its branches read the title's own data): the probes
    // again, with the body's branches on a path to it forced.
    std::map<Block, std::vector<WalkTrace>> forced_runs;
    const auto runs_reaching = [&](Block target) -> const std::vector<WalkTrace>* {
      if (runs[0].visited.count(target)) return &runs;
      if (const auto it = forced_runs.find(target); it != forced_runs.end()) return it->second.empty() ? nullptr : &it->second;
      std::vector<WalkTrace>& out = forced_runs[target];
      std::map<Value, bool> taken;
      if (!path_to(target, taken)) return nullptr;
      const WalkWorld w = forcing(taken);
      for (size_t k = 0; k < np; ++k) {
        out.push_back(runner.run(lay_out(w, probes[k])));
        if (use[k] && (!out.back().ok || !out.back().visited.count(target))) {
          if (report) {
            std::fprintf(stderr, "  RT body block %u not reached by probe %zu (%s)\n", target, k, out.back().ok ? "another path" : out.back().error.c_str());
          }
          out.clear();
          return nullptr;
        }
      }
      return &out;
    };
    using Values = std::vector<uint64_t>;
    const auto values = [&](Value v, Values& out) {
      out.assign(np, 0);
      const auto in = made_in.find(v);
      const std::vector<WalkTrace>* rs = in == made_in.end() ? &runs : runs_reaching(in->second);
      if (!rs) return false;
      for (size_t k = 0; k < np; ++k) {
        if (!use[k]) continue;
        const auto it = (*rs)[k].values.find(v);
        if (it == (*rs)[k].values.end()) return false;
        out[k] = it->second;
      }
      return true;
    };
    // What each getter gives in a probe (lay_out's fields).
    const auto expect = [&](WalkFit::Src s, const Scene& p) -> uint64_t {
      const uint64_t o = p.other ? 1 : 0;
      using S = WalkFit::Src;
      switch (s) {
        case S::RayT: return fbits(p.t);
        case S::BaryX: return fbits(p.i);
        case S::BaryY: return fbits(p.j);
        case S::InstanceIndex: return 5 + 3 * o;
        case S::InstanceID: return 7 + 2 * o;
        case S::Contribution: return 3 + 3 * o;
        case S::GeometryIndex: return 2 + 2 * o;
        case S::PrimitiveIndex: return 11 + 2 * o;
        case S::FrontFace: return front_of(p) ? 1 : 0;
        case S::HitKind: return front_of(p) ? 0xFE : 0xFF;
        case S::CommittedHitKind: return p.prior_commit == 1 ? 0xFE : p.prior_commit == 2 ? 0xFF : 0;
        default: return 0;
      }
    };
    // A getter: the value each used probe gives it, varying among them.
    const auto getter = [&](Value v, WalkFit::Input& in, uint64_t mask = ~uint64_t{0}) {
      Values x;
      if (!values(v, x)) return false;
      using S = WalkFit::Src;
      for (const S s : {S::RayT, S::BaryX, S::BaryY, S::InstanceIndex, S::InstanceID, S::Contribution, S::GeometryIndex, S::PrimitiveIndex,
                        S::FrontFace, S::HitKind, S::CommittedHitKind}) {
        bool all = true, varies = false;
        for (size_t k = 0; k < np && all; ++k) {
          if (!use[k]) continue;
          all = (x[k] & mask) == expect(s, probes[k]);
          varies = varies || expect(s, probes[k]) != expect(s, probes[0]);
        }
        if (all && varies) {
          in.s = s;
          return true;
        }
      }
      return false;
    };
    // The same in every used probe.
    const auto constant = [&](Value v, uint64_t& c) {
      Values x;
      if (!values(v, x)) return false;
      for (size_t k = 0; k < np; ++k) {
        if (use[k] && x[k] != x[0]) return false;
      }
      c = x[0];
      return true;
    };
    const auto zero = [&](Value v) {
      uint64_t c = 1;
      return m.constant_int(m.resolve(v), c) && c == 0;
    };
    const auto callee = [&](const Inst& in) -> std::string {
      if (in.op != Op::Call || m.value(in.ops[0]).kind != ValueKind::Function) return {};
      return m.functions()[m.value(in.ops[0]).bits].name;
    };
    const auto pure = [&](const Inst& in) {
      return in.op == Op::Bin || in.op == Op::Cast || in.op == Op::Cmp || in.op == Op::Select || in.op == Op::Phi || in.op == Op::Extract;
    };
    // What depends on the walk or the candidate's nodes (a value of the walk, or an am.rt.load).
    std::map<Value, bool> memo;
    std::function<bool(Value)> structural = [&](Value v) -> bool {
      v = m.resolve(v);
      if (const auto it = memo.find(v); it != memo.end()) return it->second;
      memo[v] = false;
      const ValueInfo& vi = m.value(v);
      if (vi.kind != ValueKind::Inst) return false;
      const auto mk = made.find(v);
      if (mk == made.end()) return memo[v] = walk.count([&] {
               for (Block b : walk) {
                 for (const auto* list : {&m.block_info(b).phis, &m.block_info(b).insts}) {
                   for (uint32_t ii : *list) {
                     if (ii == vi.bits) return b;
                   }
                 }
               }
               return kNone;
             }()) != 0;
      const Inst& in = m.inst(mk->second);
      if (callee(in) == "am.rt.load" || callee(in) == "am.rt.desc") return memo[v] = true;
      if (!pure(in)) return false;
      bool s = false;
      for (size_t k = 0; k < in.ops.size(); k += in.op == Op::Phi ? 2 : 1) {
        if (in.op == Op::Extract && k > 0) break;
        s = s || structural(in.ops[k]);
      }
      return memo[v] = s;
    };
    // A walk phi of state only the body changes: the walk's phis it is made of (through phis'
    // incoming values) take each other, the body's value at its exit edge, or (in the walk's
    // entry, from before the walk) one value on entry. (By values, not by the lifter's variables:
    // a register copy merges two variables' phis.)
    std::map<Value, Block> walk_phi;  // a walk phi (not the body's) -> its block
    for (Block b : walk) {
      if (body.count(b)) continue;
      for (uint32_t ii : m.block_info(b).phis) {
        const Inst& in = m.inst(ii);
        if (in.result != kNone && m.resolve(in.result) == in.result) walk_phi[in.result] = b;
      }
    }
    std::vector<Value> work;
    std::vector<bool> soft;  // (per work item: from the body's exit only, see below)
    bool now_soft = false;   // (the item being looked at is)
    std::string state_why;  // (report: why a walk phi is not the body's state)
    const auto state_var = [&](Value v, bool require_exit = false) -> int {
      const auto no = [&](const std::string& why) {
        state_why = why;
        return -1;
      };
      if (!walk_phi.count(v)) return no("not a phi of the walk");
      for (size_t k = 0; k < fit.body_state_vars.size(); ++k) {
        if (fit.body_state_vars[k].phis.count(v)) return static_cast<int>(k);
      }
      WalkFit::StateVar sv;
      std::vector<Value> stack{v};
      while (!stack.empty()) {
        const Value p = stack.back();
        stack.pop_back();
        if (!sv.phis.insert(p).second) continue;
        const Block b = walk_phi.at(p);
        const Inst& in = m.inst(static_cast<uint32_t>(m.value(p).bits));
        for (size_t k = 0; k + 1 < in.ops.size(); k += 2) {
          const Value x = m.resolve(in.ops[k]);
          const Block from = in.ops[k + 1];
          if (!walk.count(from)) {
            if (b != entry || (sv.entry != kNone && sv.entry != x)) return no("entered in block " + std::to_string(b) + " (the walk's entry " + std::to_string(entry) + ")");
            sv.entry = x;
          } else if (walk_phi.count(x)) {
            stack.push_back(x);
          } else if (b == fit.body_exit_to && from == fit.body_exit_from && made.count(x) && (sv.exit == kNone || sv.exit == x)) {
            sv.exit = x;
          } else {
            return no("phi %" + std::to_string(p) + " takes %" + std::to_string(x) + " from block " + std::to_string(from));
          }
        }
      }
      if (sv.entry == kNone) return no("no value on entry");
      if (require_exit && sv.exit == kNone) return no("not changed by the body");
      fit.body_state_vars.push_back(sv);
      if (sv.exit != kNone) {
        work.push_back(sv.exit);
        soft.push_back(now_soft);
      }
      return static_cast<int>(fit.body_state_vars.size() - 1);
    };
    // Whether the body reads `v` only within `mask`: through `and` with a constant inside it, or
    // a right shift by a constant read so in turn.
    std::map<Value, std::vector<uint32_t>> body_readers;
    for (const auto& [r, ii] : made) {
      const Inst& in = m.inst(ii);
      for (size_t k = in.op == Op::Call ? 1 : 0; k < in.ops.size(); k += in.op == Op::Phi ? 2 : 1) body_readers[m.resolve(in.ops[k])].push_back(ii);
    }
    for (Block b : body) {
      const Inst& t = m.inst(m.block_info(b).insts.back());
      if (t.op == Op::CondBr) body_readers[m.resolve(t.ops[0])].push_back(m.block_info(b).insts.back());
    }
    std::function<bool(Value, uint64_t)> below = [&](Value v, uint64_t mask) -> bool {
      for (uint32_t ii : body_readers[m.resolve(v)]) {
        const Inst& in = m.inst(ii);
        uint64_t c = 0;
        if (in.op != Op::Bin || !(m.constant_int(m.resolve(in.ops[1]), c) || (static_cast<Bin>(in.code) == Bin::And && m.constant_int(m.resolve(in.ops[0]), c)))) {
          return false;
        }
        const Bin op = static_cast<Bin>(in.code);
        if (op == Bin::And && (c & ~mask) == 0) continue;
        if (op == Bin::LShr && c < 32 && below(in.result, mask >> c)) continue;
        return false;
      }
      return true;
    };
    // The slice the body's effects, branches and loop-carried state updates read, from the
    // decision, body-updated state outputs, and every operand of what is not pure; each
    // structural value of it a getter, a node pointer's test, or made of such.
    if (fit.decision != kNone) work.push_back(fit.decision);
    for (const WalkFit::DecisionEdge& e : fit.decision_edges) {
      if (e.v != kNone) work.push_back(e.v);
    }
    for (const auto& [v, ii] : made) {
      const Inst& in = m.inst(ii);
      if (!pure(in) && callee(in) != "am.rt.load" && callee(in) != "am.rt.desc") {
        for (size_t k = 1; k < in.ops.size(); ++k) work.push_back(in.ops[k]);
      }
    }
    for (Block b : body) {
      const Inst& t = m.inst(m.block_info(b).insts.back());
      if (t.op == Op::CondBr) work.push_back(t.ops[0]);
    }
    for (const Value out_v : outputs) {
      const auto it = fit.meanings.find(out_v);
      if (it == fit.meanings.end() || it->second.hit == WalkFit::Src::Same || it->second.hit == WalkFit::Src::Unknown) {
        state_var(out_v, true);
      }
    }
    // And what the body leaves at its exit (the hit record it commits: t, barycentrics, facing,
    // the node), read after the walk: mapped where it is a getter or state; the rest the
    // replacement makes dead (the committed getters stand for it after the walk), or the
    // replacement's own check finds it.
    const size_t hard = work.size();
    soft.resize(hard, false);
    for (uint32_t ii : m.block_info(fit.body_exit_to).phis) {
      const Inst& in = m.inst(ii);
      for (size_t k = 0; k + 1 < in.ops.size(); k += 2) {
        if (in.ops[k + 1] == fit.body_exit_from && made.count(m.resolve(in.ops[k]))) {
          work.insert(work.begin(), in.ops[k]);
          soft.insert(soft.begin(), true);
        }
      }
    }
    std::set<Value> seen, seen_soft;
    while (!work.empty()) {
      const Value v = m.resolve(work.back());
      const bool is_soft = soft.back();
      now_soft = is_soft;
      work.pop_back();
      soft.pop_back();
      if (seen.count(v) || !(is_soft ? seen_soft : seen).insert(v).second || !structural(v)) continue;
      WalkFit::Input in;
      if (report) {
        Values x;
        const bool have = values(v, x);
        const auto mk = made.find(v);
        std::fprintf(stderr, "  RT slice %%%u %s:", v, mk == made.end() ? "walk" : "body");
        if (have) {
          for (size_t k = 0; k < np; ++k) std::fprintf(stderr, use[k] ? " %llx" : " -", static_cast<unsigned long long>(x[k]));
        } else {
          std::fprintf(stderr, " (not run)");
        }
        if (const int64_t d = m.value(v).kind == ValueKind::Inst ? static_cast<int64_t>(m.value(v).bits) : -1; d >= 0 && mk == made.end()) {
          // (A walk value: its operands in the first probe.)
          const Inst& dx = m.inst(static_cast<uint32_t>(d));
          std::fprintf(stderr, " = op %d code %u of", static_cast<int>(dx.op), static_cast<unsigned>(dx.code));
          for (uint32_t op_v : dx.ops) {
            const auto it = runs[0].values.find(m.resolve(op_v));
            if (it != runs[0].values.end()) std::fprintf(stderr, " %%%u=%llx", m.resolve(op_v), static_cast<unsigned long long>(it->second));
            else std::fprintf(stderr, " %%%u", m.resolve(op_v));
          }
        }
        std::fprintf(stderr, "\n");
      }
      if (getter(v, in)) {
        fit.body_inputs[v] = in;
        continue;
      }
      const auto mk = made.find(v);
      if (mk == made.end()) {
        if (const int sv = state_var(v); sv >= 0) {
          fit.body_inputs[v] = {WalkFit::Src::State, static_cast<uint64_t>(sv)};
          continue;
        }
        // The committed hit's kind (XboxRayQuery keeps it for the committed getters; GDK
        // rt-standalone.md, larp-main sites.rs Meaning::HitKind): walk phis that are 0 on entry and
        // take the candidate's kind where a candidate commits (the walk's opaque commit, the body's
        // exit). Where the walk accepts the first hit, no probe can commit before the body runs: the
        // phis' incoming values decide it.
        {
          std::set<Value> seen_phis;
          std::vector<Value> stack{v};
          bool kind = walk_phi.count(v) != 0;
          while (kind && !stack.empty()) {
            const Value p = stack.back();
            stack.pop_back();
            if (!seen_phis.insert(p).second) continue;
            const Inst& pi = m.inst(static_cast<uint32_t>(m.value(p).bits));
            for (size_t k = 0; kind && k + 1 < pi.ops.size(); k += 2) {
              const Value x = m.resolve(pi.ops[k]);
              uint64_t c = 1;
              if (!walk.count(pi.ops[k + 1])) kind = m.constant_int(x, c) && c == 0;
              else if (walk_phi.count(x)) stack.push_back(x);
              else {
                // The candidate's kind in every probe that enters the body (not required to vary:
                // where the walk culls back faces, only front faces reach it).
                Values xs;
                kind = values(x, xs);
                for (size_t q = 0; kind && q < np; ++q) kind = !use[q] || xs[q] == expect(WalkFit::Src::HitKind, probes[q]);
              }
            }
          }
          if (kind) {
            fit.body_inputs[v] = {WalkFit::Src::CommittedHitKind, 0};
            continue;
          }
        }
        // The committed hit's kind (XboxRayQuery keeps it for the committed getters; GDK
        // rt-standalone.md, larp-main sites.rs Meaning::HitKind): walk phis that take one value on
        // entry (0, or the kind an earlier query of the program left) and otherwise the candidate's
        // kind where a candidate commits (the walk's opaque commit, the body's exit), or the
        // constant kind every candidate that reaches the body has. Not required to vary: where the
        // walk culls back faces only front faces reach the body, and with the first hit accepted no
        // probe commits before it.
        std::string not_kind;
        {
          std::set<Value> seen_phis;
          std::vector<Value> stack{v};
          Value on_entry = kNone;
          if (!walk_phi.count(v)) not_kind = "not a phi of the walk";
          while (not_kind.empty() && !stack.empty()) {
            const Value p = stack.back();
            stack.pop_back();
            if (!seen_phis.insert(p).second) continue;
            const Inst& pi = m.inst(static_cast<uint32_t>(m.value(p).bits));
            for (size_t k = 0; not_kind.empty() && k + 1 < pi.ops.size(); k += 2) {
              const Value x = m.resolve(pi.ops[k]);
              uint64_t c = 0;
              Values xs;
              if (!walk.count(pi.ops[k + 1])) {
                if (on_entry != kNone && on_entry != x) not_kind = "two values on entry";
                on_entry = x;
              } else if (walk_phi.count(x)) {
                stack.push_back(x);
              } else if (m.constant_int(x, c)) {
                for (size_t q = 0; not_kind.empty() && q < np; ++q) {
                  if (use[q] && c != expect(WalkFit::Src::HitKind, probes[q])) not_kind = "a constant %" + std::to_string(x) + " not the candidate's kind";
                }
              } else if (!values(x, xs)) {
                not_kind = "%" + std::to_string(x) + " not run";
              } else {
                for (size_t q = 0; not_kind.empty() && q < np; ++q) {
                  if (use[q] && xs[q] != expect(WalkFit::Src::HitKind, probes[q])) not_kind = "%" + std::to_string(x) + " not the candidate's kind";
                }
              }
            }
          }
          if (not_kind.empty() && on_entry == kNone) not_kind = "no value on entry";
          if (not_kind.empty()) {
            uint64_t c = 1;
            WalkFit::Input in_kind{WalkFit::Src::CommittedHitKind, 0, kNone};
            if (!(m.constant_int(on_entry, c) && c == 0)) in_kind.v = on_entry;
            fit.body_inputs[v] = in_kind;
            continue;
          }
        }
        // The candidate's triangle pointer (the walk's node in every probe, the pointer a commit
        // leaves): D3D has no node pointers, and the query's hit stands for one (larp-main sites.rs:
        // "A candidate's triangle pointer: 1"). Only where the body passes it on (select, phi) or
        // tests it against 0; the outputs it reaches are read only as hit or not (ray_query.cpp).
        std::string not_ptr;
        {
          uint64_t ptr = 0;
          for (const auto& [ov, mn] : fit.meanings) {
            if (mn.hit == WalkFit::Src::Pointer) ptr = mn.hit_c;
          }
          Values xs;
          if (ptr == 0) not_ptr = "the walk leaves no pointer";
          else if (!values(v, xs)) not_ptr = "not run";
          for (size_t q = 0; not_ptr.empty() && q < np; ++q) {
            if (use[q] && xs[q] != ptr) not_ptr = "not the pointer in probe " + std::to_string(q);
          }
          std::set<Value> through{v};
          std::vector<Value> users{v};
          while (not_ptr.empty() && !users.empty()) {
            const Value u = users.back();
            users.pop_back();
            for (Block b : body) {
              for (const auto* list : {&m.block_info(b).phis, &m.block_info(b).insts}) {
                for (uint32_t ii : *list) {
                  const Inst& ui = m.inst(ii);
                  if (ui.op == Op::Read || ui.op == Op::Write) continue;  // (the lifter's variables, gone in SSA)
                  if (ui.result != kNone && m.resolve(ui.result) != ui.result) continue;
                  bool reads = false;
                  for (size_t k = 0; k < ui.ops.size(); k += ui.op == Op::Phi ? 2 : 1) {
                    if (ui.op == Op::Br || ((ui.op == Op::CondBr || ui.op == Op::Switch) && k > 0)) break;
                    if (m.resolve(ui.ops[k]) == u) reads = true;
                  }
                  if (!reads) continue;
                  const bool passes = ui.op == Op::Phi || (ui.op == Op::Select && m.resolve(ui.ops[0]) != u);
                  const bool tests = ui.op == Op::Cmp && (zero(ui.ops[0]) || zero(ui.ops[1])) &&
                                     (static_cast<Pred>(ui.code) == Pred::IEq || static_cast<Pred>(ui.code) == Pred::INe);
                  if (passes) {
                    if (through.insert(ui.result).second) users.push_back(ui.result);
                  } else if (!tests && not_ptr.empty()) {
                    not_ptr = "read by %" + std::to_string(ui.result) + " (op " + std::to_string(static_cast<int>(ui.op)) + ")";
                  }
                }
              }
            }
          }
          if (not_ptr.empty()) {
            fit.body_inputs[v] = {WalkFit::Src::Const, ptr, kNone};
            continue;
          }
        }
        if (is_soft) continue;
        return fail("an any-hit body reading a value of the walk that is no getter (%" + std::to_string(v) + (state_why.empty() ? "" : ": " + state_why) +
                    "; not the committed kind: " + not_kind + "; not the candidate's pointer: " + not_ptr + ")");
      }
      const Inst& x = m.inst(mk->second);
      // A node pointer's test against 0: true for every candidate.
      if (x.op == Op::Cmp && (zero(x.ops[0]) || zero(x.ops[1]))) {
        uint64_t c = 0;
        if (constant(v, c) && !made.count(m.resolve(zero(x.ops[0]) ? x.ops[1] : x.ops[0]))) {
          fit.body_inputs[v] = {WalkFit::Src::Const, c};
          continue;
        }
      }
      // A node word that holds a getter in its low 24 bits (the instance's ID and contribution,
      // their mask and flags above), read only below bit 24.
      if (callee(x) == "am.rt.load" && getter(v, in, 0xFFFFFF) && below(v, 0xFFFFFF)) {
        fit.body_inputs[v] = in;
        continue;
      }
      if (callee(x) == "am.rt.load" || callee(x) == "am.rt.desc") {
        if (is_soft) continue;
        return fail("an any-hit body reading structure memory that no getter gives (%" + std::to_string(v) + ")");
      }
      // A bit field of a value of the walk (a word it packs for the instance: the opacity the ray
      // flags force, the instance's flags) the same in every probe: the instance's flags and
      // facing vary among them.
      {
        uint64_t c = 0, mask = 0;
        if (x.op == Op::Bin && static_cast<Bin>(x.code) == Bin::And && m.constant_int(m.resolve(x.ops[1]), mask)) {
          Value w = m.resolve(x.ops[0]);
          for (;;) {
            const ValueInfo& wi = m.value(w);
            if (wi.kind != ValueKind::Inst || !made.count(w)) break;
            const Inst& sh = m.inst(static_cast<uint32_t>(wi.bits));
            uint64_t k = 0;
            const Bin sop = static_cast<Bin>(sh.code);
            if (sh.op != Op::Bin || (sop != Bin::LShr && sop != Bin::AShr && sop != Bin::Shl) || !m.constant_int(m.resolve(sh.ops[1]), k)) break;
            w = m.resolve(sh.ops[0]);
          }
          if (!made.count(w) && structural(w) && constant(v, c)) {
            fit.body_inputs[v] = {WalkFit::Src::Const, c};
            continue;
          }
        }
      }
      for (size_t k = 0; k < x.ops.size(); k += x.op == Op::Phi ? 2 : 1) {
        if (x.op == Op::Extract && k > 0) break;
        work.push_back(x.ops[k]);
        soft.push_back(is_soft);
      }
    }
    if (!fit.body_state_vars.empty()) fit.body_state = true;
    if (report) {
      std::fprintf(stderr, "RT body: %zu blocks, entry %u, exit %u->%u, decision %%%u commits when %d, inputs", body.size(), fit.body_entry,
                   fit.body_exit_from, fit.body_exit_to, fit.decision, fit.decision_commits);
      for (const auto& [v, in] : fit.body_inputs) std::fprintf(stderr, " %%%u=%s", v, src_name(in.s));
      std::fprintf(stderr, "\n");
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
  // (Not the body's: it reads the candidate's nodes by descriptors of its own.)
  std::set<Value> in_body;
  for (Block b : fit.body_blocks) {
    for (uint32_t ii : m.block_info(b).insts) {
      if (m.inst(ii).result != kNone) in_body.insert(m.inst(ii).result);
    }
  }
  for (const Scene& s : battery) {
    const WalkTrace t = runner.run(lay_out(base, s));
    for (const Value d : t.descs) {
      if (!in_body.count(d)) fit.descs.insert(d);
    }
  }
  fit.ok = true;
  return fit;
}

const char* src_name(WalkFit::Src s) {
  static const char* const names[] = {"unknown",        "same",         "const",         "input",            "entry",
                                      "count",          "RayT",         "BaryX",         "BaryY",            "InstanceIndex",
                                      "InstanceID",     "Contribution", "GeometryIndex", "PrimitiveIndex",   "FrontFace",
                                      "HitKind",        "CommittedHitKind", "pointer",   "state",            "Position",
                                      "ObjectToWorld"};
  return names[static_cast<size_t>(s)];
}

}  // namespace am::shader::dxil
