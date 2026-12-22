# Handoff (2026-12-22)

State: branch `m2-lxk`, tip `15bb9e7`, pushed. All agent worktrees are merged; branches `worktree-agent-*` and dirs in `.claude/worktrees/` can be deleted.

## Waiting on
- `lxk` CI (macOS runner, workflow `.github/workflows/lxk.yml`) for `15bb9e7`. It is the first real test of everything merged today. Earlier runs were cancelled (queue backlog); one failed on a Docker `toomanyrequests` rate limit, not on code.
  Check: `toolbox run -c dev gh run list -w lxk -L 3`. If it fails, `gh run view <id> --log-failed`.
- iPad tests: `docs/IPAD_TESTS.md` (rows 1-13, none run). Run memory row (9) and luajit JIT first.

## Rules to keep
- Fix guest bugs in `runtime/lxk` / `tools/lxconv`, never in GTK/Phosh/Alpine code.
- No `Co-Authored-By` lines in commits or PRs.
- Run everything in the `dev` toolbox: `toolbox run -c dev <cmd>`.
- Compile check: `make -C runtime/lxk check CAPSTONE=$PWD/spikes/app/Vendor/capstone/include`.
- Every new `runtime/lxk/*.c` needs a symlink `spikes/app/Sources/Spikes/lxk_<name>.c` or the app will not link.
- Worktree agents start from a stale base: tell them to `git merge m2-lxk` first.

## Open
- `tee` returns EINVAL; mount API returns ENOSYS; `CLONE_PIDFD` unsupported.
- Phosh gaps (`docs/PHOSH.md` 4b): no uevents, brightness writes do nothing, no network-change events, no interface ioctls, no /dev/snd, /run not cleared.
- cgroup `cpu.stat` omits exited processes; no `memory.max`.
- `connect` is not restarted after a signal.
- elogind run on device is untested (IPAD_TESTS rows 3-4).
