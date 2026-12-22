# Handoff (2026-12-22, evening)

State: branch `m2-lxk`, pushed. Everything finished so far is merged there. **Nothing since `8542983` has run on the
iPad**, and the merge `eb3b891` (permissions + syscall audit) has not passed macOS CI yet.

## Last results on macOS
- `lxk` (guest tests, `runtime/lxk/test/run.sh`): 137 passed, 1 failed at `1d8c3ff`. The failure (`jobctl`) was a signal
  lost just before a blocking host call; fixed after it (`rekick` in `signal.c`, test `sigrace`), not confirmed yet.
- `apps` (real packages, `runtime/lxk/test/apps.sh`): 18 of 23 at `699d6ac`. bash, nginx, redis and s6 are fixed since,
  not confirmed yet. ssh fails for an unknown reason: sshd's session process ends before the banner. A failing suite
  uploads its full output and a syscall trace (`apps/trace.sh`) as the artifact `apps-logs`.

## CI
- macOS runners are scarce. "The job was not acquired by Runner" is not a test result: `gh run rerun RUN --failed`.
- A newer push to a branch cancels its older `lxk` and `apps` runs (`concurrency:`). Docs-only pushes start neither.
- Every guest test runs under a 60 s limit (`limited` in `run.sh`), so a hang names itself.

## Agents and their branches (worktrees in `.claude/worktrees/`)
| Branch | Work |
|---|---|
| `phosh-ci` | Phosh session on a macOS runner, screenshots, injected input; pushes its own branch |
| `sound` | ALSA card (`/dev/snd`), host audio in the app and in lxkrun |
| `mid-gaps` | seqpacket, control messages, inotify, epoll, CPU timers, prctl, mqueue, ptrace for strace |
| `apps2` | second suite of real packages |
| `speed` | path lookups, process start, server round trips; pushes its own branch |

Review each diff before merging: locks (kernel.c's `sl` is taken before every other server lock), the KICK handler, vfork
children, recycled host processes. The old `worktree-agent-*` branches and directories are merged and can be deleted.

## Rules to keep
- Fix guest bugs in `runtime/lxk` / `tools/lxconv`, never in GTK/Phosh/Alpine code.
- Write the guest test first and run it on real Linux; several "lxk failures" were tests that fail there too.
- Guest tests must build with musl (no `linux/*.h`): `sh runtime/lxk/test/guest/build.sh ROOT`.
- No `Co-Authored-By` lines in commits or PRs.
- Run everything in the `dev` toolbox: `toolbox run -c dev <cmd>`. Never `podman kill --all` or prune: the toolboxes are
  podman containers.
- Compile check: `make -C runtime/lxk check CAPSTONE=$PWD/spikes/app/Vendor/capstone/include`.
- Every new `runtime/lxk/*.c` needs a symlink `spikes/app/Sources/Spikes/lxk_<name>.c` or the app will not link.

## Open
- iPad: `docs/IPAD_TESTS.md`, rows 1-21, none run. Memory row (9) and luajit JIT first. **Import a newly built rootfs**:
  older tars have no owners and set-id bits, so `su` and `sudo` cannot work with them.
- Known gaps by priority: `docs/SYSCALLS.md`. Phosh: `docs/PHOSH.md` 4b.
- Deferred until the iPad tests pass: moving `spikes/app/` to `app/`; Vulkan through MoltenVK (M7).
- cgroup `cpu.stat` omits exited processes; no `memory.max`.
