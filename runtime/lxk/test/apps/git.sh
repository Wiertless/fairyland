# git: init, commit, branch, merge, conflict, clone over file://, hooks, gc, fsck
. "$(dirname "$0")/lib.sh"
export HOME=$D GIT_PAGER=cat
g() { git -c protocol.file.allow=always "$@"; }
git config --global user.name t; git config --global user.email t@example.com; git config --global init.defaultBranch main
is init-commit 'one' sh -c 'git init -q r && cd r && seq 100 > f && git add f && git commit -qm one && git log --format=%s'
cd r
is branch-merge 'merge
two
three
one
top bottom' sh -c 'git checkout -qb side && sed -i "1s/.*/top/" f && git commit -qam two && git checkout -q main && sed -i "\$s/.*/bottom/" f && git commit -qam three && git merge -q side -m merge >/dev/null && git log --format=%s --topo-order | grep -v x && echo $(sed -n "1p;\$p" f)' 
is conflict 'CONFLICT UU' sh -c 'git checkout -qb c1 && echo a > g && git add g && git commit -qm a && git checkout -q main && echo b > g && git add g && git commit -qm b; git merge c1 >m 2>&1 && exit 1; echo $(grep -o ^CONFLICT m) $(git status --porcelain g | cut -c1-2 | sed s/AA/UU/); git merge --abort'
printf '#!/bin/sh\necho hooked >> ../hook.log\n' > .git/hooks/pre-commit; chmod +x .git/hooks/pre-commit
is hook 'hooked' sh -c 'echo c >> g && git commit -qam c && cat ../hook.log'
cd ..
is clone-file 'same 6' sh -c 'git clone -q "file://$PWD/r" c && cd c && [ "$(git rev-parse HEAD)" = "$(git -C ../r rev-parse HEAD)" ] && echo same $(git rev-list --count HEAD)'
is push-pull 'pushed' sh -c 'cd c && git checkout -qb pushed && echo p > p && git add p && git commit -qm pushed && git push -q origin pushed && git -C ../r log -1 --format=%s pushed'
is gc 'ok count: 0' sh -c 'cd r && git gc -q && git fsck --full 2>&1 | grep -v "^Checking\|dangling"; echo ok $(git count-objects -v | grep "^count:")'
is diff-archive 'p
6' sh -c 'cd c && git diff --name-only HEAD~1 && git archive HEAD | tar -x -C "$(mktemp -d -p ..)" && git log --oneline main | wc -l'
finish
