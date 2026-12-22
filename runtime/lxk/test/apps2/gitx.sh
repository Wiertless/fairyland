# git: submodules, hooks, worktrees, a clone over git daemon
. "$(dirname "$0")/lib2.sh"
export GIT_AUTHOR_NAME=a GIT_AUTHOR_EMAIL=a@example.com GIT_COMMITTER_NAME=a GIT_COMMITTER_EMAIL=a@example.com
git config --global protocol.file.allow always; git config --global init.defaultBranch main
chk init sh -c 'git init -q lib && cd lib && echo l > l && git add l && git commit -qm l && cd .. && git init -q top && cd top && echo t > t && git add t && git commit -qm t'
cd top
chk submodule-add timeout 60 git submodule add -q ../lib sub
chk commit git commit -qm sub
printf '#!/bin/sh\ngrep -q bad t && { echo refused; exit 1; }\nexit 0\n' > .git/hooks/pre-commit
printf '#!/bin/sh\nsed -i "s/^/[hook] /" "$1"\n' > .git/hooks/commit-msg
printf '#!/bin/sh\necho ran >> ../post\n' > .git/hooks/post-commit
chmod +x .git/hooks/*
is pre-commit 'refused' sh -c 'echo bad > t; git commit -qam bad 2>&1; true'
is hooks '[hook] good ran' sh -c 'echo good > t && git commit -qam good && echo $(git log -1 --format=%s) $(cat ../post)'
cd ..
is clone-recurse 'l t:good' sh -c 'timeout 60 git clone -q --recurse-submodules top c && echo $(cat c/sub/l) t:$(cat c/t)'
is foreach 'sub' sh -c 'git -C c submodule foreach -q "echo \$name"'
is worktree 'wt good' sh -c 'git -C c worktree add -q -b wt ../wt && echo $(git -C wt branch --show-current) $(cat wt/t)'
bg daemon git daemon --base-path="$D" --export-all --reuseaddr --listen=127.0.0.1 --port=19418
up 19418
is daemon-clone 'good' sh -c 'timeout 60 git clone -q git://127.0.0.1:19418/top d && cat d/t'
is fsck '' sh -c 'git -C c fsck --no-progress --no-dangling 2>&1 && git -C c gc -q 2>&1'
finish
