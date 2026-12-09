# game_bin

`default.xex` goes here, locally only. It is The Witcher 2's own executable and
is not part of this repository: the tree is public and the game's code is not
ours to publish. `.gitignore` keeps it out.

To regenerate the recompiled sources, drop your own copy of the XEX here and run
`python3 tools/recomp_xex.py`. CI does not do that: it restores `generated_src`
from the Actions cache (key pinned in `.github/workflows/build.yml`), because a
public runner has no copy of the game and should not be given one.
