# Project Americas: start here

Before doing anything else, read [docs/HANDOFF.md](docs/HANDOFF.md) in full (it is short). Its
section 1, the ground rules, binds every agent and overrides your own habits; section 2 is the only
way to build, test, run the game, run the shader service and prebuild; section 4 is the current state.

The essentials, so they are never missed:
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
