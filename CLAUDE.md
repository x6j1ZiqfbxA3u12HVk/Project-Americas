# Project Americas: start here

Before doing anything else, read [docs/HANDOFF.md](docs/HANDOFF.md) in full (it is short). Its
section 1, the ground rules, binds every agent and overrides your own habits; section 2 is the only
way to build, test, run the game, run the shader service and prebuild; section 4 is the current state.

The four principles (user, 2026-12-09), for every change, always:
1. **The best part is no part.** Question why each component, conversion and step exists; remove
   what is not needed instead of optimizing it.
2. **Build the final product.** Production quality from the start: no temporary fixes, placeholders
   or code already known to need rewriting.
3. **Measure, don't assume.** Prove a change with numbers and against reference outputs; reject
   what has no measured or justified benefit.
4. **Sources of truth, in order: the GDK docs, then the reference, then research, then our own
   work.** Read the GDKX page first (`C:\Project Americas\tools\gdkx-docs`; it could be wrong, but
   rarely is), then how the reference in `ref\` does it (it may be wrong), then search for it; only
   when none answers, work it out ourselves. Judge every finding: if it does not make sense, look
   for what is wrong. Read the whole feature in each source (every file, every site in the title's
   code) before writing any code, and write the design down first.

The essentials, so they are never missed:
- **The references are `ref\larp` and `ref\vodka`, and only these two** (user, 2026-12-12). `larp`
  (LarpCity) runs on AMD, this PC's card: look there first. `vodka` is a fork of larp for NVIDIA
  cards only (frame rate, VRAM stability). Every earlier reference (victory-xmem, revictory, vesper,
  larp-main and the rest) is retired; old notes and commits that name them are history.
- Ask the user before every game run (user, 2026-12-09).
- Use the procedures in HANDOFF section 2 (scripts in `scripts\`); do not invent new ways or new
  one-off run scripts.
- When a cause is unclear, a fix did not work, or before modelling a console feature: read the
  console SDK docs' page on it (`C:\Project Americas\tools\gdkx-docs`) and how the reference in
  `ref\` does it, before guessing (HANDOFF rule 3). Never copy either; naming them (repo, file, function) in notes, HANDOFF and commits is fine
  (user, 2026-12-01).
- No invented caps on memory, video memory, threads or time: use what the system reports.
- Do not move, delete or mass-invalidate the shader cache (`C:\Project Americas\cache\shaders\dxil\rt6`).
- At the end of a session: stop runs, restore diagnostic shader variants, commit (never push).
  HANDOFF section 4 is no longer rewritten each session (user, 2026-12-08: one agent does the work
  now); keep section 2 current when a procedure changes.
