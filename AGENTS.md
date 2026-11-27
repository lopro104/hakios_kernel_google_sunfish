# Working on ios-sweet

- Read `NOTES.md` before starting; it contains the project goal, hardware facts,
  current blocker, local artifact locations and the next concrete action.
- The user switches agents frequently. Update the active handoff in `NOTES.md`
  after each milestone and before stopping. Record commits, CI run IDs, exact
  build/boot results and unfinished work. Distinguish observations from guesses.
- Commit completed changes. Use `gh` for GitHub Actions kernel builds and logs.
  Local single-file cross-compiles are useful before spending a CI run.
- Device bring-up uses temporary `fastboot boot` images. Preserve the Android
  installation and partition backups. The user approved (2026-10-15) using
  internal UFS for iOS and said Android may be deleted: the iOS root goes
  into the existing `userdata` partition (no GPT changes). Keep bootloaders,
  recovery, modem, persist and the backups intact, and confirm each
  destructive step with the user before running it.
- Keep device dumps, serial numbers and downloaded Apple artifacts out of git.
- Two boards share this tree: `sweet` (Redmi Note 10 Pro, the default) and
  `sunfish` (Pixel 4a, see `docs/SUNFISH.md`). Keep changes working for both:
  board-specific kernel code checks the ADT root compatible (`google,sunfish`),
  and the shim/ADT take `DEVICE=sunfish` / `--device sunfish`.

## Rules for fixing iOS on this hardware

- An Apple component that crashes, spins or draws wrong is our bug until shown
  otherwise: something our kernel, drivers, IOSurface, Metal plug-in or device
  tree provides is missing or wrong, and the same gap will break other
  components. Find that contract and fix it at the source; don't stub out or
  special-case the component that happened to fail first. (Example: the
  Clownfish wallpaper's black quarter was IOSurface's extended-pixel order,
  not the HEVC decoder.) Patch Apple code only where it is right for Apple's
  hardware and wrong for ours.
- Don't accept an Apple service that keeps a core or the GPU busy, or a job
  removed to hide it, as "just how it is": iOS is built on assumptions we
  should meet. Find out what we do wrong.
- No logging on hot paths (per frame, draw, swap, touch event, syscall,
  allocation, shader compile) unless behind a diagnostic boot-arg that is off
  by default. Error paths and one-time summaries are fine.
