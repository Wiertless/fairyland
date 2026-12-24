# Handoff (2026-12-24)

`next` collects finished work; it goes into `m2-lxk` when a macOS run shows nothing worse than before. **Nothing since
`8542983` has run on the iPad.**

## Where things run
- Work happens in the toolbox `dev` on the user's server, at the same paths as on the laptop. `.claude/BRIEF.md` has the
  rules for agents, `.claude/newtree.sh` makes a worktree, `.claude/check.sh` is the compile check.
- The iPad and the signing key are at the laptop: installing and device tests happen there. `spikes/app/ipad.sh` runs the
  whole queue of `docs/IPAD_TESTS.md` that needs no eyes, survives crashes of the app and writes a report. The rootfs for
  it comes from the workflow `ipad-root` (push to the branch of that name).

## CI
- macOS machines are scarce. A few questions: edit `.github/quick.sh` (not merged), then `.claude/quick.sh NAME`. The full
  suites run on `next`, `m2-lxk`, `main` and `full/NAME`. Logs: `~/.cache/fairyland/ci/`.
- "The job was not acquired by Runner" is no test result; `.claude/watch.sh` starts the run again.
- A newer push to a branch cancels its older runs.

## Agents and their branches (worktrees in `.claude/worktrees/`)
| Branch | Work |
|---|---|
| `ltp` | Linux Test Project against real Linux, then the missing calls it covers |
| `phosh-ci` | Phosh session on a macOS runner, screenshots, injected input |
| `perf` | benchmarks against native macOS, the largest costs |
| `apps2` | second suite of real packages |
| `boot` | stock init and OpenRC as pid 1 |
| `namespaces` | namespaces, new mount API, bubblewrap, Flatpak |
| `glibc` | Debian, Fedora, Arch |
| `lxconv-audit` | is every conversion right? |
| `gui-apps`, `vulkan` | programs under labwc; MoltenVK and Zink |
| `app` | the iPad app: review, daily use |
| `review2`, `stress` | review of merged code; stress-ng, fuzzing, soak |

Review each diff before merging: locks (kernel.c's `sl` is taken before every other server lock), the KICK handler, vfork
children, recycled host processes. Two branches that are right can be wrong together: a merge on 2026-12-23 marked every
thread that had vforked as gone, and it lost its signals. Only the macOS run showed it.

## Rules to keep
- Fix guest bugs in `runtime/lxk` / `tools/lxconv`, never in GTK/Phosh/Alpine code.
- Write the guest test first and run it on real Linux, with musl too (it hides some errors of the kernel).
- No `Co-Authored-By` lines in commits or PRs.
- Never `podman kill --all` or prune: the user's toolboxes are podman containers.
- Every new `runtime/lxk/*.c` needs a symlink `spikes/app/Sources/Spikes/lxk_<name>.c` or the app will not link.

## Open
- iPad: `docs/IPAD_TESTS.md`, none run. **Import a newly built rootfs**: older tars have no owners and set-id bits, so
  `su` and `sudo` cannot work with them.
- Known gaps by priority: `docs/SYSCALLS.md`. Phosh: `docs/PHOSH.md` 4b.
- Moving `spikes/app/` to `app/` waits for the iPad tests.

### The sound suite on the shared Macs (Dec 24)
`sound` in apps fails now and then, with and without `lx_nap` (run 51527583438). Two things, both through dmix
(its ring: 16384 frames, 341 ms):
- A tone's peak is about double. Traced (run 51538540256, 1 of 60): under 10 ms are loud, exactly one ring after the
  start. So the player most likely filled the ring's first frames only after they had been played and silenced, and the
  next round was added to them. A stall of a few ms at the start is enough. Not compared with Linux.
- A tone is 1.66 s long instead of 2 (runs 51520177965, 51534857000): exactly one ring is missing. Cause unknown; it did
  not come in those 60. Open.
